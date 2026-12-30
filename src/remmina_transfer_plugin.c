/*
 * Remmina - The GTK+ Remote Desktop Client
 * Copyright (C) 2010 Vic Lee
 * Copyright (C) 2014-2015 Antenore Gatta, Fabio Castelli, Giovanni Panozzo
 * Copyright (C) 2016-2023 Antenore Gatta, Giovanni Panozzo
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 *  In addition, as a special exception, the copyright holders give
 *  permission to link the code of portions of this program with the
 *  OpenSSL library under certain conditions as described in each
 *  individual source file, and distribute linked combinations
 *  including the two.
 *  You must obey the GNU General Public License in all respects
 *  for all of the code used other than OpenSSL. *  If you modify
 *  file(s) with this exception, you may extend this exception to your
 *  version of the file(s), but you are not obligated to do so. *  If you
 *  do not wish to do so, delete this exception statement from your
 *  version. *  If you delete this exception statement from all source
 *  files in the program, then also delete it here.
 *
 */

/* SCP, FTP, FTPES (explicit TLS) and FTPS (implicit TLS) with the same file
 * browser as SFTP.
 *
 * Every connection has two worker threads, one for browsing and one for
 * transfers, so that neither blocks the other or the user interface. Workers
 * never touch widgets: they go through main_sync() or g_idle_add(). The
 * TransferSession is reference counted because workers can outlive the tab. */

#define _FILE_OFFSET_BITS 64

#include "config.h"

#include <curl/curl.h>
#include <errno.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "remmina_file.h"
#include "remmina_ftp_client.h"
#include "remmina_log.h"
#include "remmina_plugin_manager.h"
#include "remmina_public.h"
#include "remmina_ssh.h"
#include "remmina_sftp_plugin.h"
#include "remmina_transfer_plugin.h"
#include "remmina/remmina_trace_calls.h"

#define FEATURE_SHOW_HIDDEN     1
#define FEATURE_OVERWRITE_ALL   2
#define FEATURE_RESUME_ALL      3

#define MAX_DEPTH               64
#define CHUNK                   32768
#define TLS_PIN_KEY             "ftp_tls_pin"
#define TLS_FINGERPRINT_KEY     "ftp_tls_fingerprint"

#define GET_PLUGIN_DATA(gp) ((TransferPluginData *)g_object_get_data(G_OBJECT(gp), "plugin-data"))

static RemminaPluginService *remmina_plugin_service = NULL;

typedef enum { KIND_SCP, KIND_FTP, KIND_FTPES, KIND_FTPS } TransferKind;

typedef struct {
	gint			refs;
	TransferKind		kind;
	gint			abort;          /* atomic */
	gint			canceled_task;  /* atomic, id of the task to stop */
	gint			running_task;   /* atomic */
	gint			no_mlsd;        /* atomic */
	gint			any_tls;        /* atomic, do not insist on TLS 1.2 */

	RemminaFTPClient *	client;         /* main thread only, NULL once the tab is gone */
	gchar *			home;

	GAsyncQueue *		browse_jobs;
	GAsyncQueue *		transfer_jobs;

	/* FTP */
	gchar *			host;
	gint			port;
	gchar *			user;
	gchar *			password;
	gchar *			tls_pin;
	gboolean		active_mode;

#ifdef HAVE_LIBSSH
	/* SCP: one SSH session, one channel per operation */
	RemminaSFTP *		ssh;
	GMutex			ssh_lock;
#endif
} TransferSession;

typedef struct {
	RemminaFTPClient *	client;
	TransferSession *	session;
	pthread_t		thread;
	gboolean		thread_started;
} TransferPluginData;

/* State private to one thread */
typedef struct {
	TransferSession *	s;
	CURL *			curl;
	gchar			curl_error[CURL_ERROR_SIZE];
	gchar			reply[256];     /* last error reply from the FTP server */
	RemminaFTPTask *	task;
	guint64			done;
	gint64			last_update;
	FILE *			file;
	gboolean		file_error;
} Worker;

typedef enum { JOB_QUIT, JOB_LIST, JOB_DELETE, JOB_MKDIR, JOB_RENAME, JOB_TRANSFER } JobType;

typedef struct {
	JobType type;
	gint	filetype;
	gchar * path;
	gchar * path2;
} Job;

typedef struct {
	gint	type;
	gchar * name;
	guint64 size;
	gchar * user;
	gchar * group;
	gint	mode;
	gint	mtime;
} Entry;

/* ------------------------------ Life cycle ------------------------------ */

static void entry_free(gpointer data)
{
	Entry *e = data;

	g_free(e->name);
	g_free(e->user);
	g_free(e->group);
	g_free(e);
}

static void job_free(gpointer data)
{
	Job *job = data;

	g_free(job->path);
	g_free(job->path2);
	g_free(job);
}

static TransferSession *session_new(TransferKind kind)
{
	TransferSession *s = g_new0(TransferSession, 1);

	s->refs = 1;
	s->kind = kind;
	s->browse_jobs = g_async_queue_new_full(job_free);
	s->transfer_jobs = g_async_queue_new_full(job_free);
#ifdef HAVE_LIBSSH
	g_mutex_init(&s->ssh_lock);
#endif
	return s;
}

static TransferSession *session_ref(TransferSession *s)
{
	g_atomic_int_inc(&s->refs);
	return s;
}

static void session_unref(TransferSession *s)
{
	if (!g_atomic_int_dec_and_test(&s->refs))
		return;
#ifdef HAVE_LIBSSH
	if (s->ssh)
		remmina_sftp_free(s->ssh);
	g_mutex_clear(&s->ssh_lock);
#endif
	g_async_queue_unref(s->browse_jobs);
	g_async_queue_unref(s->transfer_jobs);
	g_free(s->home);
	g_free(s->host);
	g_free(s->user);
	g_free(s->password);
	g_free(s->tls_pin);
	g_free(s);
}

static void push_job(GAsyncQueue *queue, JobType type, gint filetype, const gchar *path, const gchar *path2)
{
	Job *job = g_new0(Job, 1);

	job->type = type;
	job->filetype = filetype;
	job->path = g_strdup(path);
	job->path2 = g_strdup(path2);
	g_async_queue_push(queue, job);
}

static gboolean stopped(Worker *w)
{
	return g_atomic_int_get(&w->s->abort) ||
	       (w->task && g_atomic_int_get(&w->s->canceled_task) == w->task->taskid);
}

/* ------------------------- Calls to the main thread ------------------------- */

typedef struct {
	TransferSession *	s;
	void			(*func)(TransferSession *s, gpointer data);
	gpointer		data;
	GMutex			lock;
	GCond			cond;
	gboolean		done;
} MainCall;

static gboolean main_call_run(gpointer data)
{
	MainCall *call = data;

	call->func(call->s, call->data);
	g_mutex_lock(&call->lock);
	call->done = TRUE;
	g_cond_signal(&call->cond);
	g_mutex_unlock(&call->lock);
	return G_SOURCE_REMOVE;
}

/* Run func on the main thread and wait for it. s->client can be NULL there. */
static void main_sync(TransferSession *s, void (*func)(TransferSession *, gpointer), gpointer data)
{
	MainCall call = { .s = s, .func = func, .data = data };

	g_mutex_init(&call.lock);
	g_cond_init(&call.cond);
	g_idle_add_full(G_PRIORITY_DEFAULT, main_call_run, &call, NULL);
	g_mutex_lock(&call.lock);
	while (!call.done)
		g_cond_wait(&call.cond, &call.lock);
	g_mutex_unlock(&call.lock);
	g_mutex_clear(&call.lock);
	g_cond_clear(&call.cond);
}

typedef struct {
	TransferSession *	s;
	gchar *			path;
	GPtrArray *		entries;
	gchar *			message;
} BrowseResult;

static gboolean browse_result_show(gpointer data)
{
	TRACE_CALL(__func__);
	BrowseResult *r = data;
	RemminaFTPClient *client = r->s->client;
	guint i;

	if (client && r->entries) {
		remmina_ftp_client_clear_file_list(client);
		for (i = 0; i < r->entries->len; i++) {
			Entry *e = g_ptr_array_index(r->entries, i);

			remmina_ftp_client_add_file(client,
						    REMMINA_FTP_FILE_COLUMN_TYPE, e->type,
						    REMMINA_FTP_FILE_COLUMN_NAME, e->name,
						    REMMINA_FTP_FILE_COLUMN_SIZE, (gfloat)e->size,
						    REMMINA_FTP_FILE_COLUMN_USER, e->user,
						    REMMINA_FTP_FILE_COLUMN_GROUP, e->group,
						    REMMINA_FTP_FILE_COLUMN_PERMISSION, e->mode,
						    REMMINA_FTP_FILE_COLUMN_MODIFIED, e->mtime,
						    -1);
		}
		remmina_ftp_client_set_dir(client, r->path);
	}
	if (client && r->message) {
		GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(client))),
							   GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
							   "%s", r->message);

		g_signal_connect(dialog, "response", G_CALLBACK(gtk_widget_destroy), NULL);
		gtk_widget_show(dialog);
	}
	if (r->entries)
		g_ptr_array_unref(r->entries);
	g_free(r->path);
	g_free(r->message);
	session_unref(r->s);
	g_free(r);
	return G_SOURCE_REMOVE;
}

/* Takes ownership of path, entries and message */
static void post_result(TransferSession *s, gchar *path, GPtrArray *entries, gchar *message)
{
	BrowseResult *r = g_new0(BrowseResult, 1);

	r->s = session_ref(s);
	r->path = path;
	r->entries = entries;
	r->message = message;
	g_idle_add(browse_result_show, r);
}

static void main_get_task(TransferSession *s, gpointer data)
{
	RemminaFTPTask *task;

	if (!s->client)
		return;
	task = remmina_ftp_client_get_waiting_task(s->client);
	if (task) {
		task->status = REMMINA_FTP_TASK_STATUS_RUN;
		task->donesize = 0;
		g_atomic_int_set(&s->running_task, task->taskid);
		remmina_ftp_client_update_task(s->client, task);
	}
	*(RemminaFTPTask **)data = task;
}

static void main_update_task(TransferSession *s, gpointer data)
{
	if (s->client)
		remmina_ftp_client_update_task(s->client, data);
}

static void main_free_task(TransferSession *s, gpointer data)
{
	RemminaFTPTask *task = data;

	gtk_tree_row_reference_free(task->rowref);
	remmina_ftp_task_free(task);
}

enum { ANSWER_SKIP, ANSWER_OVERWRITE, ANSWER_RESUME };

typedef struct {
	const gchar *	name;
	gint		answer;
} ExistsQuestion;

static void main_ask_exists(TransferSession *s, gpointer data)
{
	TRACE_CALL(__func__);
	ExistsQuestion *q = data;
	GtkWidget *dialog;
	gint response;

	q->answer = ANSWER_SKIP;
	if (!s->client)
		return;
	if (remmina_ftp_client_get_overwrite_status(s->client)) {
		q->answer = ANSWER_OVERWRITE;
		return;
	}
	if (s->kind != KIND_SCP && remmina_ftp_client_get_resume_status(s->client)) {
		q->answer = ANSWER_RESUME;
		return;
	}
	dialog = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(s->client))),
					GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
					GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
					// TRANSLATORS: The placeholder %s is a file name
					_("“%s” already exists in the target folder"), q->name);
	gtk_dialog_add_button(GTK_DIALOG(dialog), _("Skip"), GTK_RESPONSE_CANCEL);
	/* The SCP protocol has no way to continue a partial file */
	if (s->kind != KIND_SCP)
		gtk_dialog_add_button(GTK_DIALOG(dialog), _("Resume"), GTK_RESPONSE_APPLY);
	gtk_dialog_add_button(GTK_DIALOG(dialog), _("Overwrite"), GTK_RESPONSE_ACCEPT);
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	if (response != GTK_RESPONSE_NONE)
		gtk_widget_destroy(dialog);
	if (response == GTK_RESPONSE_ACCEPT)
		q->answer = ANSWER_OVERWRITE;
	else if (response == GTK_RESPONSE_APPLY)
		q->answer = ANSWER_RESUME;
}

static void progress(Worker *w, guint64 bytes)
{
	gint64 now = g_get_monotonic_time();

	w->done += bytes;
	if (!w->task)
		return;
	w->task->donesize = (gfloat)w->done;
	if (now - w->last_update > 150000) {
		w->last_update = now;
		main_sync(w->s, main_update_task, w->task);
	}
}

/* --------------------------- Directory listings --------------------------- */

/* Names come from the server and end up in local paths: never let one leave the folder */
static gboolean name_is_safe(const gchar *name)
{
	return name && name[0] && strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && !strpbrk(name, "/\r\n");
}

static void add_entry(GPtrArray *out, gint type, const gchar *name, guint64 size, const gchar *user,
		      const gchar *group, gint mode, gint mtime)
{
	Entry *e;

	if (!name_is_safe(name))
		return;
	e = g_new0(Entry, 1);
	e->type = type;
	e->name = g_utf8_make_valid(name, -1);
	e->size = type == REMMINA_FTP_FILE_TYPE_DIR ? 0 : size;
	e->user = g_utf8_make_valid(user ? user : "", -1);
	e->group = g_utf8_make_valid(group ? group : "", -1);
	e->mode = mode | (type == REMMINA_FTP_FILE_TYPE_DIR ? 040000 : 0);
	e->mtime = mtime;
	g_ptr_array_add(out, e);
}

static gint utc_time(gint year, gint month, gint day, gint hour, gint minute, gint second)
{
	GDateTime *t = g_date_time_new_utc(year, month, day, hour, minute, second);
	gint64 value = 0;

	if (t) {
		value = g_date_time_to_unix(t);
		g_date_time_unref(t);
	}
	return (gint)CLAMP(value, 0, G_MAXINT);
}

/* "type=file;size=12;modify=20260102030405;UNIX.mode=0644; name" (RFC 3659) */
static void parse_mlsd(const gchar *text, GPtrArray *out)
{
	gchar **lines = g_strsplit(text, "\n", -1);
	gint i, j;

	for (i = 0; lines[i]; i++) {
		gchar *line = g_strchomp(lines[i]);
		gchar *name = strchr(line, ' ');
		gchar **facts;
		const gchar *user = NULL, *group = NULL;
		guint64 size = 0;
		gint type = REMMINA_FTP_FILE_TYPE_FILE, mode = 0, mtime = 0;
		gint y, mo, d, h, mi, se;
		gboolean skip = FALSE;

		if (!name)
			continue;
		*name++ = '\0';
		facts = g_strsplit(line, ";", -1);
		for (j = 0; facts[j]; j++) {
			gchar *value = strchr(facts[j], '=');

			if (!value)
				continue;
			*value++ = '\0';
			if (g_ascii_strcasecmp(facts[j], "type") == 0) {
				if (g_ascii_strcasecmp(value, "dir") == 0)
					type = REMMINA_FTP_FILE_TYPE_DIR;
				else if (g_ascii_strncasecmp(value, "OS.unix=s", 9) == 0)
					type = REMMINA_FTP_FILE_TYPE_LINK;
				else if (g_ascii_strcasecmp(value, "cdir") == 0 || g_ascii_strcasecmp(value, "pdir") == 0)
					skip = TRUE;
			} else if (g_ascii_strcasecmp(facts[j], "size") == 0) {
				size = g_ascii_strtoull(value, NULL, 10);
			} else if (g_ascii_strcasecmp(facts[j], "modify") == 0) {
				if (sscanf(value, "%4d%2d%2d%2d%2d%2d", &y, &mo, &d, &h, &mi, &se) == 6)
					mtime = utc_time(y, mo, d, h, mi, se);
			} else if (g_ascii_strcasecmp(facts[j], "unix.mode") == 0) {
				mode = strtol(value, NULL, 8) & 0777;
			} else if (g_ascii_strcasecmp(facts[j], "unix.owner") == 0 || g_ascii_strcasecmp(facts[j], "unix.uid") == 0) {
				user = value;
			} else if (g_ascii_strcasecmp(facts[j], "unix.group") == 0 || g_ascii_strcasecmp(facts[j], "unix.gid") == 0) {
				group = value;
			}
		}
		if (!skip)
			add_entry(out, type, name, size, user, group, mode, mtime);
		g_strfreev(facts);
	}
	g_strfreev(lines);
}

/* The output of "ls -l", or of an IIS server. Times are taken as UTC. */
static void parse_ls(const gchar *text, GPtrArray *out)
{
	static const gchar months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	GRegex *unix_line = g_regex_new("^([-dl])([rwxsStT-]{9})[.+@]?\\s+\\d+\\s+(\\S+)\\s+(?:(\\S+)\\s+)?(\\d+)\\s+"
					"([A-Z][a-z]{2})\\s+(\\d{1,2})\\s+(?:(\\d{4})|(\\d{1,2}):(\\d{2}))\\s(.+)$",
					G_REGEX_RAW, 0, NULL);
	GRegex *dos_line = g_regex_new("^(\\d\\d)-(\\d\\d)-(\\d{2,4})\\s+(\\d\\d):(\\d\\d)\\s*([AP]M)?\\s+(<DIR>|\\d+)\\s+(.+)$",
				       G_REGEX_RAW, 0, NULL);
	GDateTime *now = g_date_time_new_now_utc();
	gchar **lines = g_strsplit(text, "\n", -1);
	gint i, j;

	for (i = 0; lines[i]; i++) {
		gchar *line = lines[i];
		gsize len = strlen(line);
		GMatchInfo *m = NULL;

		if (len && line[len - 1] == '\r')
			line[len - 1] = '\0';
		if (g_regex_match(unix_line, line, 0, &m)) {
			gchar *f[12];
			const gchar *mon;
			gchar *arrow;
			gint type, mode = 0, month, year;

			for (j = 0; j < 12; j++)
				f[j] = g_match_info_fetch(m, j);
			type = f[1][0] == 'd' ? REMMINA_FTP_FILE_TYPE_DIR :
			       f[1][0] == 'l' ? REMMINA_FTP_FILE_TYPE_LINK : REMMINA_FTP_FILE_TYPE_FILE;
			for (j = 0; j < 9; j++)
				if (f[2][j] != '-' && f[2][j] != 'S' && f[2][j] != 'T')
					mode |= 0400 >> j;
			if (type == REMMINA_FTP_FILE_TYPE_LINK && (arrow = strstr(f[11], " -> ")))
				*arrow = '\0';
			mon = strstr(months, f[6]);
			month = mon ? (gint)(mon - months) / 3 + 1 : 1;
			if (f[8][0]) {
				year = atoi(f[8]);
			} else {
				/* No year means within the last twelve months */
				year = g_date_time_get_year(now);
				if (utc_time(year, month, atoi(f[7]), atoi(f[9]), atoi(f[10]), 0) >
				    g_date_time_to_unix(now) + 86400)
					year--;
			}
			add_entry(out, type, f[11], g_ascii_strtoull(f[5], NULL, 10), f[3], f[4], mode,
				  utc_time(year, month, atoi(f[7]), atoi(f[9]), atoi(f[10]), 0));
			for (j = 0; j < 12; j++)
				g_free(f[j]);
		} else {
			g_match_info_free(m);
			m = NULL;
			if (g_regex_match(dos_line, line, 0, &m)) {
				gchar *f[9];
				gint year, hour;
				gboolean dir;

				for (j = 0; j < 9; j++)
					f[j] = g_match_info_fetch(m, j);
				year = atoi(f[3]);
				if (year < 100)
					year += year < 70 ? 2000 : 1900;
				hour = atoi(f[4]);
				if (f[6][0])
					hour = hour % 12 + (f[6][0] == 'P' ? 12 : 0);
				dir = f[7][0] == '<';
				add_entry(out, dir ? REMMINA_FTP_FILE_TYPE_DIR : REMMINA_FTP_FILE_TYPE_FILE, f[8],
					  dir ? 0 : g_ascii_strtoull(f[7], NULL, 10), NULL, NULL, 0,
					  utc_time(year, atoi(f[1]), atoi(f[2]), hour, atoi(f[5]), 0));
				for (j = 0; j < 9; j++)
					g_free(f[j]);
			}
		}
		g_match_info_free(m);
	}
	g_strfreev(lines);
	g_date_time_unref(now);
	g_regex_unref(unix_line);
	g_regex_unref(dos_line);
}

/* ---------------------------------- FTP ---------------------------------- */

static size_t on_ftp_reply(char *data, size_t size, size_t count, void *user)
{
	Worker *w = user;
	size_t len = size * count;

	if (len > 4 && (data[0] == '4' || data[0] == '5') && g_ascii_isdigit(data[1]) && g_ascii_isdigit(data[2])) {
		g_strlcpy(w->reply, data, MIN(len + 1, sizeof(w->reply)));
		g_strchomp(w->reply);
	}
	return len;
}

static size_t on_ftp_discard(char *data, size_t size, size_t count, void *user)
{
	return size * count;
}

static size_t on_ftp_text(char *data, size_t size, size_t count, void *user)
{
	GString *text = user;

	/* A listing larger than this is not a listing */
	if (text->len > 64 * 1024 * 1024)
		return 0;
	g_string_append_len(text, data, size * count);
	return size * count;
}

static size_t on_ftp_save(char *data, size_t size, size_t count, void *user)
{
	Worker *w = user;

	if (fwrite(data, 1, size * count, w->file) != size * count) {
		w->file_error = TRUE;
		return 0;
	}
	progress(w, size * count);
	return size * count;
}

static size_t on_ftp_send(char *data, size_t size, size_t count, void *user)
{
	Worker *w = user;
	size_t len = fread(data, 1, size * count, w->file);

	if (len == 0 && ferror(w->file)) {
		w->file_error = TRUE;
		return CURL_READFUNC_ABORT;
	}
	progress(w, len);
	return len;
}

static int on_ftp_tick(void *user, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
	return stopped(user);
}

/* Prepare the handle for a new request; it keeps its connection open */
static CURL *ftp_begin(Worker *w, const gchar *path, gboolean dir)
{
	TransferSession *s = w->s;
	gchar *escaped, *url;

	if (!w->curl)
		w->curl = curl_easy_init();
	else
		curl_easy_reset(w->curl);
	w->curl_error[0] = '\0';
	w->reply[0] = '\0';

	/* %2F makes the path absolute instead of relative to the login folder */
	while (*path == '/')
		path++;
	escaped = g_uri_escape_string(path, "/", FALSE);
	url = g_strdup_printf("%s://%s%s%s:%d/%%2F%s%s", s->kind == KIND_FTPS ? "ftps" : "ftp",
			      strchr(s->host, ':') ? "[" : "", s->host, strchr(s->host, ':') ? "]" : "", s->port,
			      escaped, dir ? "/" : "");
	curl_easy_setopt(w->curl, CURLOPT_URL, url);
	g_free(url);
	g_free(escaped);

	if (s->user && s->user[0]) {
		curl_easy_setopt(w->curl, CURLOPT_USERNAME, s->user);
		curl_easy_setopt(w->curl, CURLOPT_PASSWORD, s->password ? s->password : "");
	}
	curl_easy_setopt(w->curl, CURLOPT_ERRORBUFFER, w->curl_error);
	curl_easy_setopt(w->curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(w->curl, CURLOPT_CONNECTTIMEOUT, 15L);
	curl_easy_setopt(w->curl, CURLOPT_FTP_RESPONSE_TIMEOUT, 60L);
	curl_easy_setopt(w->curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
	curl_easy_setopt(w->curl, CURLOPT_LOW_SPEED_TIME, 90L);
	curl_easy_setopt(w->curl, CURLOPT_TCP_KEEPALIVE, 1L);
	curl_easy_setopt(w->curl, CURLOPT_FTP_FILEMETHOD, (long)CURLFTPMETHOD_SINGLECWD);
	curl_easy_setopt(w->curl, CURLOPT_HEADERFUNCTION, on_ftp_reply);
	curl_easy_setopt(w->curl, CURLOPT_HEADERDATA, w);
	curl_easy_setopt(w->curl, CURLOPT_WRITEFUNCTION, on_ftp_discard);
	curl_easy_setopt(w->curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(w->curl, CURLOPT_XFERINFOFUNCTION, on_ftp_tick);
	curl_easy_setopt(w->curl, CURLOPT_XFERINFODATA, w);
	if (s->active_mode)
		curl_easy_setopt(w->curl, CURLOPT_FTPPORT, "-");
	if (s->kind != KIND_FTP) {
		/* Encrypt both the login and the files, or fail */
		curl_easy_setopt(w->curl, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
		/* Servers want every file transfer to resume the TLS session of the
		 * login. The one-time tickets of TLS 1.3 make that fail now and then. */
		if (!g_atomic_int_get(&s->any_tls))
			curl_easy_setopt(w->curl, CURLOPT_SSLVERSION,
					 (long)(CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_TLSv1_2));
		if (s->tls_pin) {
			/* The user accepted this very key, whoever signed it */
			curl_easy_setopt(w->curl, CURLOPT_SSL_VERIFYPEER, 0L);
			curl_easy_setopt(w->curl, CURLOPT_SSL_VERIFYHOST, 0L);
			curl_easy_setopt(w->curl, CURLOPT_PINNEDPUBLICKEY, s->tls_pin);
		}
	}
	return w->curl;
}

static gchar *ftp_error(Worker *w, CURLcode rc)
{
	const gchar *text = w->reply[0] ? w->reply : w->curl_error[0] ? w->curl_error : curl_easy_strerror(rc);

	return g_utf8_make_valid(text, -1);
}

static gboolean ftp_perform(Worker *w, gchar **error)
{
	CURLcode rc = curl_easy_perform(w->curl);

	if (rc == CURLE_OK)
		return TRUE;
	if (error)
		*error = ftp_error(w, rc);
	return FALSE;
}

static gboolean ftp_list_with(Worker *w, const gchar *path, const gchar *command, GString *text, gchar **error)
{
	CURL *c = ftp_begin(w, path, TRUE);

	g_string_truncate(text, 0);
	curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, command);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_ftp_text);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, text);
	return ftp_perform(w, error);
}

static gboolean ftp_list(Worker *w, const gchar *path, GPtrArray *out, gchar **error)
{
	GString *text = g_string_new(NULL);
	gboolean ok = FALSE;

	if (!g_atomic_int_get(&w->s->no_mlsd)) {
		ok = ftp_list_with(w, path, "MLSD", text, error);
		if (ok) {
			parse_mlsd(text->str, out);
			g_string_free(text, TRUE);
			return TRUE;
		}
		/* Only "command not understood" is a reason to try the old way */
		if (strncmp(w->reply, "50", 2) != 0) {
			g_string_free(text, TRUE);
			return FALSE;
		}
		g_clear_pointer(error, g_free);
		g_atomic_int_set(&w->s->no_mlsd, 1);
	}
	/* Ask for hidden files too. Servers that do not know -a fail or find nothing. */
	if (ftp_list_with(w, path, "LIST -a", text, NULL)) {
		parse_ls(text->str, out);
		ok = out->len > 0;
	}
	if (!ok) {
		ok = ftp_list_with(w, path, "LIST", text, error);
		if (ok)
			parse_ls(text->str, out);
	}
	g_string_free(text, TRUE);
	return ok;
}

static gint64 ftp_size(Worker *w, const gchar *path)
{
	CURL *c = ftp_begin(w, path, FALSE);
	curl_off_t size = -1;

	curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
	if (curl_easy_perform(c) != CURLE_OK || w->reply[0])
		return -1;
	curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &size);
	return size;
}

static gboolean ftp_command(Worker *w, const gchar *first, const gchar *second, gchar **error)
{
	CURL *c;
	struct curl_slist *list = NULL;
	gboolean ok;

	/* A line break would start another command */
	if (strpbrk(first, "\r\n") || (second && strpbrk(second, "\r\n"))) {
		*error = g_strdup(_("The name contains a line break"));
		return FALSE;
	}
	c = ftp_begin(w, w->s->home ? w->s->home : "/", TRUE);
	list = curl_slist_append(list, first);
	if (second)
		list = curl_slist_append(list, second);
	curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
	curl_easy_setopt(c, CURLOPT_QUOTE, list);
	ok = ftp_perform(w, error);
	curl_easy_setopt(c, CURLOPT_QUOTE, NULL);
	curl_slist_free_all(list);
	return ok;
}

static gboolean ftp_command_path(Worker *w, const gchar *verb, const gchar *path, gchar **error)
{
	gchar *command = g_strconcat(verb, " ", path, NULL);
	gboolean ok = ftp_command(w, command, NULL, error);

	g_free(command);
	return ok;
}

static gboolean ftp_get(Worker *w, const gchar *path, guint64 offset, gchar **error)
{
	CURL *c = ftp_begin(w, path, FALSE);

	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_ftp_save);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, w);
	curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)offset);
	return ftp_perform(w, error);
}

static gboolean ftp_put(Worker *w, const gchar *path, guint64 size, guint64 offset, gchar **error)
{
	CURL *c = ftp_begin(w, path, FALSE);

	curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
	curl_easy_setopt(c, CURLOPT_READFUNCTION, on_ftp_send);
	curl_easy_setopt(c, CURLOPT_READDATA, w);
	/* The file is already positioned at the offset: just append the rest */
	curl_easy_setopt(c, CURLOPT_APPEND, offset > 0 ? 1L : 0L);
	curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)(size - offset));
	return ftp_perform(w, error);
}

static gboolean ftp_mkdir(Worker *w, const gchar *path, gboolean exist_ok, gchar **error)
{
	CURL *c;

	if (ftp_command_path(w, "MKD", path, error))
		return TRUE;
	if (!exist_ok)
		return FALSE;
	c = ftp_begin(w, path, TRUE);
	curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
	if (curl_easy_perform(c) != CURLE_OK)
		return FALSE;
	g_clear_pointer(error, g_free);
	return TRUE;
}

/* ---------------------------------- SCP ---------------------------------- */

#ifdef HAVE_LIBSSH

static gchar *ssh_problem(Worker *w)
{
	const gchar *text;

	g_mutex_lock(&w->s->ssh_lock);
	text = ssh_get_error(REMMINA_SSH(w->s->ssh)->session);
	g_mutex_unlock(&w->s->ssh_lock);
	return g_utf8_make_valid(text && text[0] ? text : _("The connection was closed"), -1);
}

static ssh_channel ssh_exec(Worker *w, const gchar *command)
{
	ssh_channel ch;

	g_mutex_lock(&w->s->ssh_lock);
	ch = ssh_channel_new(REMMINA_SSH(w->s->ssh)->session);
	if (ch && (ssh_channel_open_session(ch) != SSH_OK || ssh_channel_request_exec(ch, command) != SSH_OK)) {
		ssh_channel_free(ch);
		ch = NULL;
	}
	g_mutex_unlock(&w->s->ssh_lock);
	return ch;
}

static void ssh_done(Worker *w, ssh_channel ch)
{
	g_mutex_lock(&w->s->ssh_lock);
	ssh_channel_close(ch);
	ssh_channel_free(ch);
	g_mutex_unlock(&w->s->ssh_lock);
}

/* Returns the bytes read, 0 at the end, or -1. Lets the other thread in while waiting. */
static gint ssh_read(Worker *w, ssh_channel ch, void *buf, guint len, gboolean is_stderr)
{
	while (!stopped(w)) {
		gint n;
		gboolean eof;

		g_mutex_lock(&w->s->ssh_lock);
		n = ssh_channel_read_timeout(ch, buf, len, is_stderr, 50);
		/* ssh_channel_is_eof() is no use here: it stays false while the other
		 * stream has unread data, such as an error message */
		eof = n == 0 && (ssh_channel_poll(ch, is_stderr) == SSH_EOF || ssh_channel_is_closed(ch));
		g_mutex_unlock(&w->s->ssh_lock);
		if (n > 0)
			return n;
		if (eof)
			return 0;
		if (n < 0 && n != SSH_AGAIN)
			return -1;
		g_usleep(1000);
	}
	return -1;
}

static gboolean ssh_write(Worker *w, ssh_channel ch, const void *data, gsize len)
{
	const gchar *p = data;

	while (len > 0) {
		gint n;

		if (stopped(w))
			return FALSE;
		g_mutex_lock(&w->s->ssh_lock);
		n = ssh_channel_write(ch, p, len);
		g_mutex_unlock(&w->s->ssh_lock);
		if (n <= 0)
			return FALSE;
		p += n;
		len -= n;
	}
	return TRUE;
}

static gchar *ssh_stderr(Worker *w, ssh_channel ch)
{
	GString *text = g_string_new(NULL);
	gchar buf[1024];
	gint n;
	gchar *valid;

	while (text->len < 4096 && (n = ssh_read(w, ch, buf, sizeof(buf), TRUE)) > 0)
		g_string_append_len(text, buf, n);
	valid = g_utf8_make_valid(g_strstrip(text->str), -1);
	g_string_free(text, TRUE);
	return valid;
}

static gboolean ssh_run(Worker *w, const gchar *command, GString *out, gchar **error)
{
	ssh_channel ch = ssh_exec(w, command);
	gchar buf[8192], *message;
	gint n, status, tries;

	if (!ch) {
		*error = ssh_problem(w);
		return FALSE;
	}
	while ((n = ssh_read(w, ch, buf, sizeof(buf), FALSE)) > 0)
		if (out)
			g_string_append_len(out, buf, n);
	if (n < 0) {
		*error = stopped(w) ? g_strdup(_("Canceled")) : ssh_problem(w);
		ssh_done(w, ch);
		return FALSE;
	}
	message = ssh_stderr(w, ch);
	/* The exit status can arrive just after the end of the output */
	for (tries = 0, status = -1; tries < 40; tries++) {
		g_mutex_lock(&w->s->ssh_lock);
		status = ssh_channel_get_exit_status(ch);
		if (status == -1)
			ssh_channel_poll_timeout(ch, 50, 0);
		g_mutex_unlock(&w->s->ssh_lock);
		if (status != -1)
			break;
	}
	ssh_done(w, ch);
	if (status == 0) {
		g_free(message);
		return TRUE;
	}
	if (!message[0]) {
		g_free(message);
		// TRANSLATORS: The placeholder is the exit status of a command run on the server
		message = g_strdup_printf(_("The command failed on the server (status %d)"), status);
	}
	*error = message;
	return FALSE;
}

static gboolean ssh_run_path(Worker *w, const gchar *command, const gchar *path, gchar **error)
{
	gchar *quoted = g_shell_quote(path);
	gchar *full = g_strconcat(command, " ", quoted, NULL);
	gboolean ok = ssh_run(w, full, NULL, error);

	g_free(full);
	g_free(quoted);
	return ok;
}

static gboolean scp_list(Worker *w, const gchar *path, GPtrArray *out, gchar **real, gchar **error)
{
	GString *text = g_string_new(NULL);
	gchar *quoted = g_shell_quote(path);
	gchar *command = g_strdup_printf("cd %s && pwd && env LC_ALL=C TZ=UTC0 ls -la", quoted);
	gchar *listing = NULL;
	gboolean ok = ssh_run(w, command, text, error);

	/* ls also fails when it could not read some entry: show the others */
	listing = strchr(text->str, '\n');
	if (listing && text->str[0] == '/') {
		*listing++ = '\0';
		if (ok || strncmp(listing, "total", 5) == 0) {
			if (!ok)
				g_clear_pointer(error, g_free);
			ok = TRUE;
			parse_ls(listing, out);
			if (real)
				*real = g_strdup(text->str);
		}
	} else if (ok) {
		*error = g_strdup(_("The server sent an unexpected reply"));
		ok = FALSE;
	}
	g_string_free(text, TRUE);
	g_free(command);
	g_free(quoted);
	return ok;
}

static gint64 scp_size(Worker *w, const gchar *path)
{
	GString *text = g_string_new(NULL);
	GPtrArray *entries = g_ptr_array_new_with_free_func(entry_free);
	gchar *slash = strrchr(path, '/');
	gchar *dir = g_strndup(path, slash - path);
	gchar *qdir = g_shell_quote(dir[0] ? dir : "/"), *qname = g_shell_quote(slash + 1);
	gchar *command = g_strdup_printf("cd %s && env LC_ALL=C ls -ld ./%s", qdir, qname);
	gchar *error = NULL, *p;
	gint64 size = -1;

	if (ssh_run(w, command, text, &error)) {
		/* Drop the "./" that protects names starting with a dash */
		p = strstr(text->str, " ./");
		if (p)
			g_string_erase(text, p + 1 - text->str, 2);
		parse_ls(text->str, entries);
		if (entries->len)
			size = ((Entry *)g_ptr_array_index(entries, 0))->size;
	}
	g_free(error);
	g_ptr_array_unref(entries);
	g_string_free(text, TRUE);
	g_free(command);
	g_free(qdir);
	g_free(qname);
	g_free(dir);
	return size;
}

static gboolean scp_line(Worker *w, ssh_channel ch, GString *line)
{
	gchar c;

	while (line->len < 8192 && ssh_read(w, ch, &c, 1, FALSE) == 1) {
		if (c == '\n')
			return TRUE;
		g_string_append_c(line, c);
	}
	return FALSE;
}

/* Handles an error report from the other side, or a missing scp command */
static gboolean scp_fail(Worker *w, ssh_channel ch, gint code, gchar **error)
{
	GString *line = g_string_new(NULL);

	if (code == 1 || code == 2)
		scp_line(w, ch, line);
	if (line->len) {
		*error = g_utf8_make_valid(line->str, -1);
	} else if (stopped(w)) {
		*error = g_strdup(_("Canceled"));
	} else {
		*error = ssh_stderr(w, ch);
		if (!(*error)[0]) {
			g_free(*error);
			*error = ssh_problem(w);
		}
	}
	g_string_free(line, TRUE);
	ssh_done(w, ch);
	return FALSE;
}

static gint scp_byte(Worker *w, ssh_channel ch)
{
	guchar c;

	return ssh_read(w, ch, &c, 1, FALSE) == 1 ? c : -1;
}

static gboolean scp_get(Worker *w, const gchar *path, gchar **error)
{
	gchar *quoted = g_shell_quote(path);
	gchar *command = g_strconcat("scp -f ", quoted, NULL);
	ssh_channel ch = ssh_exec(w, command);
	GString *header;
	gchar *buf;
	guint mode;
	guint64 left;
	gint c = 0;
	gboolean ok;

	g_free(command);
	g_free(quoted);
	if (!ch) {
		*error = ssh_problem(w);
		return FALSE;
	}
	if (!ssh_write(w, ch, "", 1) || (c = scp_byte(w, ch)) != 'C')
		return scp_fail(w, ch, c, error);
	header = g_string_new(NULL);
	ok = scp_line(w, ch, header) && sscanf(header->str, "%o %" G_GUINT64_FORMAT, &mode, &left) == 2;
	g_string_free(header, TRUE);
	if (!ok || !ssh_write(w, ch, "", 1))
		return scp_fail(w, ch, 0, error);

	buf = g_malloc(CHUNK);
	while (left > 0) {
		gint n = ssh_read(w, ch, buf, MIN(left, CHUNK), FALSE);

		if (n <= 0) {
			g_free(buf);
			return scp_fail(w, ch, 0, error);
		}
		if (fwrite(buf, 1, n, w->file) != (gsize)n) {
			w->file_error = TRUE;
			g_free(buf);
			ssh_done(w, ch);
			*error = g_strdup(g_strerror(errno));
			return FALSE;
		}
		left -= n;
		progress(w, n);
	}
	g_free(buf);
	if ((c = scp_byte(w, ch)) != 0)
		return scp_fail(w, ch, c, error);
	ssh_write(w, ch, "", 1);
	ssh_done(w, ch);
	return TRUE;
}

static gboolean scp_put(Worker *w, const gchar *path, guint64 size, guint mode, gchar **error)
{
	gchar *quoted = g_shell_quote(path);
	gchar *command = g_strconcat("scp -t ", quoted, NULL);
	ssh_channel ch;
	gchar *header, *buf;
	guint64 left = size;
	gint c;
	gboolean ok;

	if (strpbrk(path, "\r\n")) {
		g_free(command);
		g_free(quoted);
		*error = g_strdup(_("The name contains a line break"));
		return FALSE;
	}
	ch = ssh_exec(w, command);
	g_free(command);
	g_free(quoted);
	if (!ch) {
		*error = ssh_problem(w);
		return FALSE;
	}
	if ((c = scp_byte(w, ch)) != 0)
		return scp_fail(w, ch, c, error);
	header = g_strdup_printf("C%04o %" G_GUINT64_FORMAT " %s\n", mode & 0777, size, strrchr(path, '/') + 1);
	ok = ssh_write(w, ch, header, strlen(header));
	g_free(header);
	if (!ok || (c = scp_byte(w, ch)) != 0)
		return scp_fail(w, ch, ok ? c : 0, error);

	buf = g_malloc(CHUNK);
	while (left > 0) {
		gsize n = fread(buf, 1, MIN(left, CHUNK), w->file);

		if (n == 0) {
			/* The announced size can no longer be delivered */
			w->file_error = TRUE;
			g_free(buf);
			ssh_done(w, ch);
			*error = g_strdup(_("The local file changed while it was being sent"));
			return FALSE;
		}
		if (!ssh_write(w, ch, buf, n)) {
			g_free(buf);
			return scp_fail(w, ch, 0, error);
		}
		left -= n;
		progress(w, n);
	}
	g_free(buf);
	if (!ssh_write(w, ch, "", 1) || (c = scp_byte(w, ch)) != 0)
		return scp_fail(w, ch, c, error);
	ssh_done(w, ch);
	return TRUE;
}

#endif

/* ------------------------- Either of the protocols ------------------------- */

static gboolean remote_list(Worker *w, const gchar *path, GPtrArray *out, gchar **real, gchar **error)
{
#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP)
		return scp_list(w, path, out, real, error);
#endif
	if (!ftp_list(w, path, out, error))
		return FALSE;
	if (real)
		*real = g_strdup(path);
	return TRUE;
}

static gint64 remote_size(Worker *w, const gchar *path)
{
#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP)
		return scp_size(w, path);
#endif
	return ftp_size(w, path);
}

static gboolean remote_mkdir(Worker *w, const gchar *path, gboolean exist_ok, gchar **error)
{
#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP)
		return ssh_run_path(w, exist_ok ? "mkdir -p" : "mkdir", path, error);
#endif
	return ftp_mkdir(w, path, exist_ok, error);
}

static gboolean remote_delete(Worker *w, const gchar *path, gint type, gchar **error)
{
	gboolean dir = type == REMMINA_FTP_FILE_TYPE_DIR;

#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP)
		return ssh_run_path(w, dir ? "rmdir" : "rm -f", path, error);
#endif
	return ftp_command_path(w, dir ? "RMD" : "DELE", path, error);
}

static gboolean remote_rename(Worker *w, const gchar *from, const gchar *to, gchar **error)
{
	gchar *a, *b;
	gboolean ok;

#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP) {
		gchar *qa = g_shell_quote(from), *qb = g_shell_quote(to);

		a = g_strdup_printf("mv %s %s", qa, qb);
		ok = ssh_run(w, a, NULL, error);
		g_free(a);
		g_free(qa);
		g_free(qb);
		return ok;
	}
#endif
	a = g_strconcat("RNFR ", from, NULL);
	b = g_strconcat("RNTO ", to, NULL);
	ok = ftp_command(w, a, b, error);
	g_free(a);
	g_free(b);
	return ok;
}

/* --------------------------------- Transfers --------------------------------- */

static gint ask_exists(Worker *w, const gchar *name)
{
	ExistsQuestion q = { name, ANSWER_SKIP };

	main_sync(w->s, main_ask_exists, &q);
	return q.answer;
}

static gboolean download_file(Worker *w, const gchar *remote, const gchar *local, gchar **error)
{
	gchar *base = g_path_get_basename(local);
	GStatBuf st;
	gboolean existed = g_stat(local, &st) == 0;
	guint64 offset = 0;
	gboolean ok;

	if (existed && st.st_size > 0) {
		switch (ask_exists(w, base)) {
		case ANSWER_SKIP:
			g_free(base);
			return TRUE;
		case ANSWER_RESUME:
			offset = st.st_size;
			break;
		}
	}
	g_free(base);
	w->file_error = FALSE;
	w->file = g_fopen(local, offset ? "ab" : "wb");
	if (!w->file) {
		// TRANSLATORS: The placeholder %s is a file path
		*error = g_strdup_printf(_("Could not create the file “%s”."), local);
		return FALSE;
	}
	w->done += offset;
#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP)
		ok = scp_get(w, remote, error);
	else
#endif
	ok = ftp_get(w, remote, offset, error);
	if (fclose(w->file) != 0)
		w->file_error = TRUE;
	w->file = NULL;
	if (w->file_error) {
		g_free(*error);
		*error = g_strdup_printf(_("Could not save the file “%s”."), local);
		ok = FALSE;
	}
	/* Leave no empty file behind, but keep a partial one so that it can be resumed */
	if (!ok && !existed && g_stat(local, &st) == 0 && st.st_size == 0)
		g_unlink(local);
	return ok;
}

static gboolean upload_file(Worker *w, const gchar *local, const gchar *remote, gchar **error)
{
	GStatBuf st;
	gint64 existing = remote_size(w, remote);
	guint64 offset = 0;
	gboolean ok;

	if (existing > 0) {
		switch (ask_exists(w, strrchr(remote, '/') + 1)) {
		case ANSWER_SKIP:
			return TRUE;
		case ANSWER_RESUME:
			offset = existing;
			break;
		}
	}
	w->file_error = FALSE;
	w->file = g_fopen(local, "rb");
	if (!w->file || fstat(fileno(w->file), &st) != 0) {
		// TRANSLATORS: The placeholder %s is a file path
		*error = g_strdup_printf(_("Could not open the file “%s”."), local);
		if (w->file)
			fclose(w->file);
		w->file = NULL;
		return FALSE;
	}
	if (offset >= (guint64)st.st_size && offset > 0) {
		/* Nothing left to send */
		fclose(w->file);
		w->file = NULL;
		w->done += st.st_size;
		return TRUE;
	}
	if (offset)
		fseeko(w->file, offset, SEEK_SET);
	w->done += offset;
#ifdef HAVE_LIBSSH
	if (w->s->kind == KIND_SCP)
		ok = scp_put(w, remote, st.st_size, st.st_mode, error);
	else
#endif
	ok = ftp_put(w, remote, st.st_size, offset, error);
	fclose(w->file);
	w->file = NULL;
	return ok;
}

/* Fill dirs and files with paths below root, parents first */
static gboolean walk_remote(Worker *w, const gchar *root, const gchar *sub, GPtrArray *dirs, GPtrArray *files,
			    guint *links, gint depth, gchar **error)
{
	gchar *path = sub ? g_strconcat(root, "/", sub, NULL) : g_strdup(root);
	GPtrArray *entries = g_ptr_array_new_with_free_func(entry_free);
	gboolean ok = depth < MAX_DEPTH;
	guint i;

	if (!ok)
		*error = g_strdup(_("The folders are nested too deeply"));
	else
		ok = remote_list(w, path, entries, NULL, error);
	for (i = 0; ok && i < entries->len; i++) {
		Entry *e = g_ptr_array_index(entries, i);
		gchar *rel = sub ? g_strconcat(sub, "/", e->name, NULL) : g_strdup(e->name);

		if (stopped(w)) {
			*error = g_strdup(_("Canceled"));
			ok = FALSE;
			g_free(rel);
		} else if (e->type == REMMINA_FTP_FILE_TYPE_DIR) {
			g_ptr_array_add(dirs, rel);
			ok = walk_remote(w, root, rel, dirs, files, links, depth + 1, error);
		} else if (e->type == REMMINA_FTP_FILE_TYPE_LINK) {
			/* It could lead back up and never end */
			(*links)++;
			g_free(rel);
		} else {
			g_ptr_array_add(files, rel);
			w->task->size += (gfloat)e->size;
		}
	}
	g_ptr_array_unref(entries);
	g_free(path);
	return ok;
}

static gboolean walk_local(Worker *w, const gchar *root, const gchar *sub, GPtrArray *dirs, GPtrArray *files,
			   guint *links, gint depth, gchar **error)
{
	gchar *path = sub ? g_build_filename(root, sub, NULL) : g_strdup(root);
	GDir *dir = depth < MAX_DEPTH ? g_dir_open(path, 0, NULL) : NULL;
	const gchar *name;
	gboolean ok = dir != NULL;

	if (!dir)
		// TRANSLATORS: The placeholder %s is a folder path
		*error = g_strdup_printf(_("Could not open the folder “%s”."), path);
	while (ok && (name = g_dir_read_name(dir))) {
		gchar *full = g_build_filename(path, name, NULL);
		gchar *rel = sub ? g_build_filename(sub, name, NULL) : g_strdup(name);
		GStatBuf st;

		if (g_lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) {
			(*links)++;
			g_free(rel);
		} else if (S_ISDIR(st.st_mode)) {
			g_ptr_array_add(dirs, rel);
			ok = walk_local(w, root, rel, dirs, files, links, depth + 1, error);
		} else if (S_ISREG(st.st_mode)) {
			g_ptr_array_add(files, rel);
			w->task->size += (gfloat)st.st_size;
		} else {
			g_free(rel);
		}
		g_free(full);
		if (ok && stopped(w)) {
			*error = g_strdup(_("Canceled"));
			ok = FALSE;
		}
	}
	if (dir)
		g_dir_close(dir);
	g_free(path);
	return ok;
}

static gboolean transfer_dir(Worker *w, const gchar *remote, const gchar *local, gboolean upload, guint *links, gchar **error)
{
	GPtrArray *dirs = g_ptr_array_new_with_free_func(g_free);
	GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
	gboolean ok;
	guint i;

	w->task->size = 0;
	g_ptr_array_add(dirs, g_strdup(""));
	ok = upload ? walk_local(w, local, NULL, dirs, files, links, 0, error) :
	     walk_remote(w, remote, NULL, dirs, files, links, 0, error);
	for (i = 0; ok && i < dirs->len + files->len; i++) {
		gboolean is_dir = i < dirs->len;
		const gchar *rel = is_dir ? g_ptr_array_index(dirs, i) : g_ptr_array_index(files, i - dirs->len);
		gchar *r = rel[0] ? g_strconcat(remote, "/", rel, NULL) : g_strdup(remote);
		gchar *l = g_build_filename(local, rel, NULL);

		if (stopped(w)) {
			*error = g_strdup(_("Canceled"));
			ok = FALSE;
		} else if (is_dir && upload) {
			ok = remote_mkdir(w, r, TRUE, error);
		} else if (is_dir) {
			ok = g_mkdir_with_parents(l, 0755) == 0;
			if (!ok)
				// TRANSLATORS: The placeholder %s is a folder path
				*error = g_strdup_printf(_("Could not create the folder “%s”."), l);
		} else {
			ok = upload ? upload_file(w, l, r, error) : download_file(w, r, l, error);
		}
		g_free(r);
		g_free(l);
	}
	g_ptr_array_unref(dirs);
	g_ptr_array_unref(files);
	return ok;
}

static void run_task(Worker *w, RemminaFTPTask *task)
{
	TRACE_CALL(__func__);
	gchar *remote = remmina_public_combine_path(task->remotedir, task->name);
	gchar *local = g_build_filename(task->localdir ? task->localdir : "/", task->name, NULL);
	gboolean upload = task->tasktype == REMMINA_FTP_TASK_TYPE_UPLOAD;
	gchar *error = NULL;
	guint links = 0;
	gboolean ok;

	w->task = task;
	w->done = 0;
	w->last_update = 0;
	if (task->type == REMMINA_FTP_FILE_TYPE_DIR)
		ok = transfer_dir(w, remote, local, upload, &links, &error);
	else
		ok = upload ? upload_file(w, local, remote, &error) : download_file(w, remote, local, &error);

	task->status = ok ? REMMINA_FTP_TASK_STATUS_FINISH : REMMINA_FTP_TASK_STATUS_ERROR;
	g_free(task->tooltip);
	task->tooltip = error;
	if (ok && links)
		task->tooltip = g_strdup_printf(ngettext("%u link was skipped", "%u links were skipped", links), links);
	main_sync(w->s, main_update_task, task);
	if (upload)
		/* Ignored unless this folder is still open */
		push_job(w->s->browse_jobs, JOB_LIST, 1, task->remotedir, NULL);
	w->task = NULL;
	g_free(remote);
	g_free(local);
}

static void worker_clear(Worker *w)
{
	if (w->curl)
		curl_easy_cleanup(w->curl);
	session_unref(w->s);
}

static gpointer transfer_thread(gpointer data)
{
	TRACE_CALL(__func__);
	Worker w = { .s = data };
	gboolean quit = FALSE;

	while (!quit) {
		Job *job = g_async_queue_pop(w.s->transfer_jobs);

		quit = job->type == JOB_QUIT;
		job_free(job);
		while (!quit && !g_atomic_int_get(&w.s->abort)) {
			RemminaFTPTask *task = NULL;

			main_sync(w.s, main_get_task, &task);
			if (!task)
				break;
			run_task(&w, task);
			g_atomic_int_set(&w.s->running_task, 0);
			main_sync(w.s, main_free_task, task);
		}
	}
	worker_clear(&w);
	return NULL;
}

static void main_is_current_dir(TransferSession *s, gpointer data)
{
	gchar **path = data;
	gchar *dir = s->client ? remmina_ftp_client_get_dir(s->client) : NULL;

	if (g_strcmp0(dir, *path) != 0)
		*path = NULL;
	g_free(dir);
}

static gpointer browse_thread(gpointer data)
{
	TRACE_CALL(__func__);
	Worker w = { .s = data };
	gboolean quit = FALSE;

	while (!quit) {
		Job *job = g_async_queue_pop(w.s->browse_jobs);
		gchar *error = NULL, *real = NULL;
		GPtrArray *entries = NULL;
		const gchar *current;

		if (g_atomic_int_get(&w.s->abort))
			job->type = JOB_QUIT;
		switch (job->type) {
		case JOB_QUIT:
			quit = TRUE;
			break;
		case JOB_LIST:
			current = job->path;
			if (job->filetype)
				main_sync(w.s, main_is_current_dir, &current);
			if (!current)
				break;
			entries = g_ptr_array_new_with_free_func(entry_free);
			if (remote_list(&w, job->path, entries, &real, &error)) {
				post_result(w.s, real, entries, NULL);
			} else {
				g_ptr_array_unref(entries);
				// TRANSLATORS: The placeholders are a folder path and an error message
				post_result(w.s, NULL, NULL, g_strdup_printf(_("Could not open the folder “%s”. %s"), job->path, error));
			}
			break;
		case JOB_DELETE:
			if (!remote_delete(&w, job->path, job->filetype, &error))
				// TRANSLATORS: The placeholders are a file path and an error message
				post_result(w.s, NULL, NULL, g_strdup_printf(_("Could not delete “%s”. %s"), job->path, error));
			break;
		case JOB_MKDIR:
			if (!remote_mkdir(&w, job->path, FALSE, &error))
				// TRANSLATORS: The placeholders are a folder path and an error message
				post_result(w.s, NULL, NULL, g_strdup_printf(_("Could not create the folder “%s”. %s"), job->path, error));
			break;
		case JOB_RENAME:
			if (!remote_rename(&w, job->path, job->path2, &error))
				// TRANSLATORS: The placeholders are a file path and an error message
				post_result(w.s, NULL, NULL, g_strdup_printf(_("Could not rename “%s”. %s"), job->path, error));
			break;
		default:
			break;
		}
		g_free(error);
		job_free(job);
	}
	worker_clear(&w);
	return NULL;
}

/* ------------------------------ Browser signals ------------------------------ */

static void on_open_dir(RemminaFTPClient *client, const gchar *dir, TransferSession *s)
{
	TRACE_CALL(__func__);
	gchar *current, *path;

	if (!dir || !dir[0]) {
		path = g_strdup(s->home);
	} else {
		current = remmina_ftp_client_get_dir(client);
		path = g_canonicalize_filename(dir, current ? current : "/");
		g_free(current);
	}
	push_job(s->browse_jobs, JOB_LIST, 0, path, NULL);
	g_free(path);
}

static void on_new_task(RemminaFTPClient *client, TransferSession *s)
{
	TRACE_CALL(__func__);
	push_job(s->transfer_jobs, JOB_TRANSFER, 0, NULL, NULL);
}

static gboolean on_cancel_task(RemminaFTPClient *client, gint taskid, TransferSession *s)
{
	TRACE_CALL(__func__);
	GtkWidget *dialog;
	gint response;

	if (g_atomic_int_get(&s->running_task) != taskid)
		return TRUE;
	dialog = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(client))),
					GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_YES_NO,
					_("Are you sure you want to cancel the file transfer in progress?"));
	response = gtk_dialog_run(GTK_DIALOG(dialog));
	gtk_widget_destroy(dialog);
	if (response != GTK_RESPONSE_YES)
		return FALSE;
	g_atomic_int_set(&s->canceled_task, taskid);
	return TRUE;
}

/* The browser refreshes right after these, which queues a listing behind them */
static gboolean on_delete_file(RemminaFTPClient *client, gint type, const gchar *path, TransferSession *s)
{
	push_job(s->browse_jobs, JOB_DELETE, type, path, NULL);
	return TRUE;
}

static gboolean on_make_dir(RemminaFTPClient *client, const gchar *path, TransferSession *s)
{
	push_job(s->browse_jobs, JOB_MKDIR, 0, path, NULL);
	return TRUE;
}

static gboolean on_rename_file(RemminaFTPClient *client, const gchar *from, const gchar *to, TransferSession *s)
{
	push_job(s->browse_jobs, JOB_RENAME, 0, from, to);
	return TRUE;
}

static void on_client_destroy(GtkWidget *widget, TransferSession *s)
{
	TRACE_CALL(__func__);
	s->client = NULL;
	g_atomic_int_set(&s->abort, 1);
	push_job(s->browse_jobs, JOB_QUIT, 0, NULL, NULL);
	push_job(s->transfer_jobs, JOB_QUIT, 0, NULL, NULL);
}

/* --------------------------------- Connecting --------------------------------- */

typedef struct {
	gchar * subject;
	gchar * issuer;
	gchar * fingerprint;
	gchar * pin;
} ServerCert;

static void server_cert_clear(ServerCert *cert)
{
	g_free(cert->subject);
	g_free(cert->issuer);
	g_free(cert->fingerprint);
	g_free(cert->pin);
	memset(cert, 0, sizeof(*cert));
}

static gboolean parse_cert(const gchar *pem, ServerCert *cert)
{
	BIO *bio = BIO_new_mem_buf(pem, -1);
	X509 *x = PEM_read_bio_X509(bio, NULL, NULL, NULL);
	guchar digest[EVP_MAX_MD_SIZE];
	guint len = 0, i;
	guchar *spki = NULL;
	gint spki_len;
	gchar name[512], *b64;
	GString *hex;

	BIO_free(bio);
	if (!x)
		return FALSE;
	X509_NAME_oneline(X509_get_subject_name(x), name, sizeof(name));
	cert->subject = g_markup_escape_text(name, -1);
	X509_NAME_oneline(X509_get_issuer_name(x), name, sizeof(name));
	cert->issuer = g_markup_escape_text(name, -1);
	X509_digest(x, EVP_sha256(), digest, &len);
	hex = g_string_new(NULL);
	for (i = 0; i < len; i++)
		g_string_append_printf(hex, "%s%02x", i ? ":" : "", digest[i]);
	cert->fingerprint = g_string_free(hex, FALSE);
	spki_len = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(x), &spki);
	if (spki_len > 0) {
		EVP_Digest(spki, spki_len, digest, &len, EVP_sha256(), NULL);
		b64 = g_base64_encode(digest, len);
		cert->pin = g_strconcat("sha256//", b64, NULL);
		g_free(b64);
	}
	OPENSSL_free(spki);
	X509_free(x);
	return cert->pin != NULL;
}

/* Look at the server's certificate. The impossible pin ends the connection
 * right after the handshake, before a user name or password is sent. */
static gboolean fetch_cert(TransferSession *s, ServerCert *cert)
{
	TRACE_CALL(__func__);
	Worker w = { .s = s };
	CURL *c = ftp_begin(&w, "/", TRUE);
	struct curl_certinfo *info = NULL;
	struct curl_slist *item;
	gboolean ok = FALSE;

	curl_easy_setopt(c, CURLOPT_USERNAME, NULL);
	curl_easy_setopt(c, CURLOPT_PASSWORD, NULL);
	curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
	curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
	curl_easy_setopt(c, CURLOPT_PINNEDPUBLICKEY, "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=");
	curl_easy_setopt(c, CURLOPT_CERTINFO, 1L);
	curl_easy_perform(c);
	curl_easy_getinfo(c, CURLINFO_CERTINFO, &info);
	if (info && info->num_of_certs > 0)
		for (item = info->certinfo[0]; item && !ok; item = item->next)
			if (g_str_has_prefix(item->data, "Cert:"))
				ok = parse_cert(item->data + 5, cert);
	curl_easy_cleanup(c);
	return ok;
}

static gboolean ask_password(RemminaProtocolWidget *gp, TransferSession *s, RemminaFile *file)
{
	TRACE_CALL(__func__);
	gboolean no_saving = remmina_plugin_service->file_get_int(file, "disablepasswordstoring", FALSE);
	gint response = remmina_plugin_service->protocol_plugin_init_auth(
		gp, (no_saving ? 0 : REMMINA_MESSAGE_PANEL_FLAG_SAVEPASSWORD) | REMMINA_MESSAGE_PANEL_FLAG_USERNAME,
		_("Enter FTP credentials"), s->user, s->password, NULL, NULL);
	gboolean save;

	if (response != GTK_RESPONSE_OK)
		return FALSE;
	g_free(s->user);
	g_free(s->password);
	s->user = remmina_plugin_service->protocol_plugin_init_get_username(gp);
	s->password = remmina_plugin_service->protocol_plugin_init_get_password(gp);
	save = remmina_plugin_service->protocol_plugin_init_get_savepassword(gp);
	remmina_plugin_service->file_set_string(file, "username", s->user);
	remmina_plugin_service->file_set_string(file, "password", save ? s->password : NULL);
	return TRUE;
}

/* Returns FALSE when the connection must not go on */
static gboolean ask_certificate(RemminaProtocolWidget *gp, TransferSession *s, RemminaFile *file, gboolean changed)
{
	TRACE_CALL(__func__);
	ServerCert cert = { 0 };
	gint response, state;
	gboolean ok;

	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &state);
	ok = fetch_cert(s, &cert);
	pthread_setcancelstate(state, NULL);
	if (!ok) {
		remmina_plugin_service->protocol_plugin_set_error(gp, "%s", _("Could not read the certificate of the server"));
		return FALSE;
	}
	if (changed)
		response = remmina_plugin_service->protocol_plugin_changed_certificate(
			gp, cert.subject, cert.issuer, cert.fingerprint,
			remmina_plugin_service->file_get_string(file, TLS_FINGERPRINT_KEY));
	else
		response = remmina_plugin_service->protocol_plugin_init_certificate(gp, cert.subject, cert.issuer, cert.fingerprint);
	if (response == GTK_RESPONSE_OK) {
		g_free(s->tls_pin);
		s->tls_pin = g_strdup(cert.pin);
		remmina_plugin_service->file_set_string(file, TLS_PIN_KEY, cert.pin);
		remmina_plugin_service->file_set_string(file, TLS_FINGERPRINT_KEY, cert.fingerprint);
	}
	server_cert_clear(&cert);
	return response == GTK_RESPONSE_OK;
}

static gboolean ftp_connect(RemminaProtocolWidget *gp, TransferSession *s, RemminaFile *file)
{
	TRACE_CALL(__func__);
	remmina_plugin_service->get_server_port(remmina_plugin_service->file_get_string(file, "server"),
						s->kind == KIND_FTPS ? 990 : 21, &s->host, &s->port);
	s->user = g_strdup(remmina_plugin_service->file_get_string(file, "username"));
	s->password = g_strdup(remmina_plugin_service->file_get_string(file, "password"));
	s->active_mode = remmina_plugin_service->file_get_int(file, "ftp_active", FALSE);
	if (s->kind != KIND_FTP) {
		s->tls_pin = g_strdup(remmina_plugin_service->file_get_string(file, TLS_PIN_KEY));
		if (s->tls_pin && !g_str_has_prefix(s->tls_pin, "sha256//"))
			g_clear_pointer(&s->tls_pin, g_free);
	}
	if (s->user && s->user[0] && !(s->password && s->password[0]) && !ask_password(gp, s, file))
		return FALSE;

	while (!g_atomic_int_get(&s->abort)) {
		Worker w = { .s = s };
		CURL *c;
		CURLcode rc;
		gchar *entry = NULL, *error, *url;
		gint state;

		/* curl must not be interrupted halfway; closing the tab sets s->abort instead */
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &state);
		c = ftp_begin(&w, "", TRUE);
		/* Stay in the login folder, "/" may be off limits */
		url = g_strdup_printf("%s://%s%s%s:%d/", s->kind == KIND_FTPS ? "ftps" : "ftp",
				      strchr(s->host, ':') ? "[" : "", s->host, strchr(s->host, ':') ? "]" : "", s->port);
		curl_easy_setopt(c, CURLOPT_URL, url);
		curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
		g_free(url);
		rc = curl_easy_perform(c);
		if (rc == CURLE_OK) {
			curl_easy_getinfo(c, CURLINFO_FTP_ENTRY_PATH, &entry);
			g_free(s->home);
			s->home = g_strdup(entry && entry[0] == '/' ? entry : "/");
		}
		error = ftp_error(&w, rc);
		curl_easy_cleanup(c);
		pthread_setcancelstate(state, NULL);

		if (rc == CURLE_OK) {
			g_free(error);
			return TRUE;
		}
		if (rc == CURLE_SSL_CONNECT_ERROR && s->kind != KIND_FTP && !g_atomic_int_get(&s->any_tls)) {
			/* Perhaps a server that only accepts TLS 1.3 */
			g_atomic_int_set(&s->any_tls, 1);
			g_free(error);
			continue;
		}
		if (rc == CURLE_LOGIN_DENIED) {
			g_free(error);
			if (!ask_password(gp, s, file))
				return FALSE;
			continue;
		}
		if (s->kind != KIND_FTP && (rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_PINNEDPUBKEYNOTMATCH)) {
			g_free(error);
			if (!ask_certificate(gp, s, file, rc == CURLE_SSL_PINNEDPUBKEYNOTMATCH))
				return FALSE;
			continue;
		}
		if (!g_atomic_int_get(&s->abort))
			remmina_plugin_service->protocol_plugin_set_error(gp, "%s", error);
		g_free(error);
		return FALSE;
	}
	return FALSE;
}

#ifdef HAVE_LIBSSH
static gboolean scp_connect(RemminaProtocolWidget *gp, TransferSession *s, RemminaFile *file)
{
	TRACE_CALL(__func__);
	Worker w = { .s = s };
	RemminaSFTP *conn;
	RemminaSSH *ssh;
	GString *out;
	gchar *error = NULL;
	gint ret;

	/* RemminaSFTP is used for its SSH connection only, no SFTP is started */
	conn = remmina_sftp_new_from_file(file);
	ssh = REMMINA_SSH(conn);
	if (!remmina_plugin_sftp_start_direct_tunnel(gp, &ssh->tunnel_entrance_host, &ssh->tunnel_entrance_port))
		return FALSE;
	while (1) {
		if (!remmina_ssh_init_session(ssh)) {
			remmina_plugin_service->protocol_plugin_set_error(gp, "%s", ssh->error);
			remmina_sftp_free(conn);
			return FALSE;
		}
		ret = remmina_ssh_auth_gui(ssh, gp, file);
		if (ret == REMMINA_SSH_AUTH_SUCCESS)
			break;
		if (ret == REMMINA_SSH_AUTH_RECONNECT) {
			if (ssh->session) {
				ssh_disconnect(ssh->session);
				ssh_free(ssh->session);
				ssh->session = NULL;
			}
			g_free(ssh->callback);
			continue;
		}
		if (ret != REMMINA_SSH_AUTH_USERCANCEL)
			remmina_plugin_service->protocol_plugin_set_error(gp, "%s", ssh->error);
		remmina_sftp_free(conn);
		return FALSE;
	}
	s->ssh = conn;

	out = g_string_new(NULL);
	if (!ssh_run(&w, "pwd", out, &error)) {
		remmina_plugin_service->protocol_plugin_set_error(gp, "%s", error);
		g_free(error);
		g_string_free(out, TRUE);
		return FALSE;
	}
	g_strstrip(out->str);
	s->home = g_strdup(out->str[0] == '/' ? out->str : "/");
	g_string_free(out, TRUE);
	return TRUE;
}
#endif

typedef struct {
	TransferSession *	s;
	gchar *			start;
} StartData;

static gboolean start_browsing(gpointer data)
{
	StartData *d = data;

	if (d->s->client)
		on_open_dir(d->s->client, d->start, d->s);
	session_unref(d->s);
	g_free(d->start);
	g_free(d);
	return G_SOURCE_REMOVE;
}

static gpointer connect_thread(gpointer data)
{
	TRACE_CALL(__func__);
	RemminaProtocolWidget *gp = data;
	TransferPluginData *gpdata = GET_PLUGIN_DATA(gp);
	TransferSession *s = gpdata->session;
	RemminaFile *file = remmina_plugin_service->protocol_plugin_get_file(gp);
	StartData *start;
	gboolean ok;

	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
#ifdef HAVE_LIBSSH
	if (s->kind == KIND_SCP)
		ok = scp_connect(gp, s, file);
	else
#endif
	ok = ftp_connect(gp, s, file);
	if (!ok) {
		remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);
		return NULL;
	}
	g_thread_unref(g_thread_new("remmina-browse", browse_thread, session_ref(s)));
	g_thread_unref(g_thread_new("remmina-transfer", transfer_thread, session_ref(s)));
	start = g_new0(StartData, 1);
	start->s = session_ref(s);
	start->start = g_strdup(remmina_plugin_service->file_get_string(file, "execpath"));
	g_idle_add(start_browsing, start);
	remmina_plugin_service->protocol_plugin_signal_connection_opened(gp);
	return NULL;
}

/* ----------------------------------- Plugin ----------------------------------- */

static void on_client_realize(GtkWidget *widget, RemminaProtocolWidget *gp)
{
	TRACE_CALL(__func__);
	remmina_ftp_client_load_state(REMMINA_FTP_CLIENT(widget), remmina_plugin_service->protocol_plugin_get_file(gp));
}

static void apply_preferences(RemminaProtocolWidget *gp)
{
	TRACE_CALL(__func__);
	TransferPluginData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *file = remmina_plugin_service->protocol_plugin_get_file(gp);

	remmina_ftp_client_set_show_hidden(gpdata->client, remmina_plugin_service->file_get_int(file, "showhidden", FALSE));
	remmina_ftp_client_set_overwrite_status(gpdata->client, remmina_plugin_service->file_get_int(file, "overwrite_all", FALSE));
	remmina_ftp_client_set_resume_status(gpdata->client, remmina_plugin_service->file_get_int(file, "resume_all", FALSE));
}

static void plugin_data_free(gpointer data)
{
	TransferPluginData *gpdata = data;

	session_unref(gpdata->session);
	g_free(gpdata);
}

static void remmina_transfer_init(RemminaProtocolWidget *gp)
{
	TRACE_CALL(__func__);
	TransferPluginData *gpdata = g_new0(TransferPluginData, 1);
	RemminaFile *file = remmina_plugin_service->protocol_plugin_get_file(gp);
	const gchar *protocol = remmina_plugin_service->file_get_string(file, "protocol");
	TransferSession *s;

	s = session_new(g_strcmp0(protocol, "SCP") == 0 ? KIND_SCP :
			g_strcmp0(protocol, "FTPES") == 0 ? KIND_FTPES :
			g_strcmp0(protocol, "FTPS") == 0 ? KIND_FTPS : KIND_FTP);
	gpdata->session = s;
	gpdata->client = REMMINA_FTP_CLIENT(remmina_ftp_client_new());
	s->client = gpdata->client;
	g_object_set_data_full(G_OBJECT(gp), "plugin-data", gpdata, plugin_data_free);
	apply_preferences(gp);

	g_signal_connect(gpdata->client, "open-dir", G_CALLBACK(on_open_dir), s);
	g_signal_connect(gpdata->client, "new-task", G_CALLBACK(on_new_task), s);
	g_signal_connect(gpdata->client, "cancel-task", G_CALLBACK(on_cancel_task), s);
	g_signal_connect(gpdata->client, "delete-file", G_CALLBACK(on_delete_file), s);
	g_signal_connect(gpdata->client, "make-dir", G_CALLBACK(on_make_dir), s);
	g_signal_connect(gpdata->client, "rename-file", G_CALLBACK(on_rename_file), s);
	/* The session stays alive as long as the widget can call into it */
	g_signal_connect_data(gpdata->client, "destroy", G_CALLBACK(on_client_destroy), session_ref(s),
			      (GClosureNotify)(void (*)(void))session_unref, 0);
	g_signal_connect(gpdata->client, "realize", G_CALLBACK(on_client_realize), gp);

	gtk_widget_show(GTK_WIDGET(gpdata->client));
	gtk_container_add(GTK_CONTAINER(gp), GTK_WIDGET(gpdata->client));
	remmina_plugin_service->protocol_plugin_register_hostkey(gp, GTK_WIDGET(gpdata->client));
}

static gboolean remmina_transfer_open_connection(RemminaProtocolWidget *gp)
{
	TRACE_CALL(__func__);
	TransferPluginData *gpdata = GET_PLUGIN_DATA(gp);

	remmina_plugin_service->protocol_plugin_set_expand(gp, TRUE);
	remmina_plugin_service->protocol_plugin_set_width(gp, 860);
	remmina_plugin_service->protocol_plugin_set_height(gp, 560);
	gpdata->thread_started = pthread_create(&gpdata->thread, NULL, connect_thread, gp) == 0;
	if (!gpdata->thread_started)
		remmina_plugin_service->protocol_plugin_set_error(gp, "%s", _("Could not start a thread"));
	return gpdata->thread_started;
}

static gboolean remmina_transfer_close_connection(RemminaProtocolWidget *gp)
{
	TRACE_CALL(__func__);
	TransferPluginData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *file = remmina_plugin_service->protocol_plugin_get_file(gp);

	g_atomic_int_set(&gpdata->session->abort, 1);
	if (gpdata->thread_started) {
		/* It could be waiting for an answer to a password prompt */
		pthread_cancel(gpdata->thread);
		pthread_join(gpdata->thread, NULL);
		gpdata->thread_started = FALSE;
	}
	remmina_ftp_client_save_state(gpdata->client, file);
	/* Never start the next session with overwriting turned on */
	remmina_plugin_service->file_set_int(file, "overwrite_all", FALSE);
	remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);
	return FALSE;
}

static gboolean remmina_transfer_query_feature(RemminaProtocolWidget *gp, const RemminaProtocolFeature *feature)
{
	TRACE_CALL(__func__);
	return TRUE;
}

static void remmina_transfer_call_feature(RemminaProtocolWidget *gp, const RemminaProtocolFeature *feature)
{
	TRACE_CALL(__func__);
	if (feature->id == REMMINA_PROTOCOL_FEATURE_TOOL_SSH)
		remmina_plugin_service->open_connection(
			remmina_file_dup_temp_protocol(remmina_plugin_service->protocol_plugin_get_file(gp), "SSH"),
			NULL, NULL, NULL);
	else
		apply_preferences(gp);
}

#define PREFERENCE_FEATURES \
	{ REMMINA_PROTOCOL_FEATURE_TYPE_PREF, FEATURE_SHOW_HIDDEN, GINT_TO_POINTER(REMMINA_PROTOCOL_FEATURE_PREF_CHECK), \
	  "showhidden", N_("Show Hidden Files") }, \
	{ REMMINA_PROTOCOL_FEATURE_TYPE_PREF, FEATURE_OVERWRITE_ALL, GINT_TO_POINTER(REMMINA_PROTOCOL_FEATURE_PREF_CHECK), \
	  "overwrite_all", N_("Overwrite all files") }

static const RemminaProtocolFeature ftp_features[] = {
	PREFERENCE_FEATURES,
	{ REMMINA_PROTOCOL_FEATURE_TYPE_PREF, FEATURE_RESUME_ALL, GINT_TO_POINTER(REMMINA_PROTOCOL_FEATURE_PREF_CHECK),
	  "resume_all", N_("Resume all file transfers") },
	{ REMMINA_PROTOCOL_FEATURE_TYPE_END, 0, NULL, NULL, NULL }
};

static const RemminaProtocolSetting ftp_basic_settings[] = {
	{ REMMINA_PROTOCOL_SETTING_TYPE_SERVER,	  "server",	NULL,				FALSE, "_ftp._tcp", NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_TEXT,	  "username",	N_("Username"),			FALSE, NULL,
	  N_("Leave empty to connect anonymously"), NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_PASSWORD, "password",	N_("Password"),			FALSE, NULL, NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_TEXT,	  "execpath",	N_("Start in folder"),		FALSE, NULL, NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_CHECK,	  "ftp_active", N_("Use active mode"),		FALSE, NULL,
	  N_("Only for old servers that cannot use passive mode"), NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_END,	  NULL,		NULL,				FALSE, NULL, NULL, NULL, NULL }
};

#define TRANSFER_PLUGIN(plugin_name, description, settings, ssh_settings, features) { \
		REMMINA_PLUGIN_TYPE_PROTOCOL, plugin_name, description, GETTEXT_PACKAGE, VERSION, \
		"org.remmina.Remmina-sftp-symbolic", "org.remmina.Remmina-sftp-symbolic", \
		settings, NULL, ssh_settings, features, \
		remmina_transfer_init, remmina_transfer_open_connection, remmina_transfer_close_connection, \
		remmina_transfer_query_feature, remmina_transfer_call_feature, NULL, NULL, NULL, NULL }

static RemminaProtocolPlugin transfer_plugins[] = {
	TRANSFER_PLUGIN("FTP", N_("FTP - File Transfer (not encrypted)"), ftp_basic_settings,
			REMMINA_PROTOCOL_SSH_SETTING_NONE, ftp_features),
	TRANSFER_PLUGIN("FTPES", N_("FTPES - FTP over explicit TLS"), ftp_basic_settings,
			REMMINA_PROTOCOL_SSH_SETTING_NONE, ftp_features),
	TRANSFER_PLUGIN("FTPS", N_("FTPS - FTP over implicit TLS"), ftp_basic_settings,
			REMMINA_PROTOCOL_SSH_SETTING_NONE, ftp_features),
};

#ifdef HAVE_LIBSSH
static const RemminaProtocolFeature scp_features[] = {
	PREFERENCE_FEATURES,
	{ REMMINA_PROTOCOL_FEATURE_TYPE_TOOL, REMMINA_PROTOCOL_FEATURE_TOOL_SSH, N_("Connect via SSH from a new terminal"),
	  "utilities-terminal", NULL },
	{ REMMINA_PROTOCOL_FEATURE_TYPE_END, 0, NULL, NULL, NULL }
};

static gpointer ssh_auth[] = {
	"0", N_("Password"),
	"1", N_("SSH identity file"),
	"2", N_("SSH agent"),
	"3", N_("Public key (automatic)"),
	"4", N_("Kerberos (GSSAPI)"),
	NULL
};

static const RemminaProtocolSetting scp_basic_settings[] = {
	{ REMMINA_PROTOCOL_SETTING_TYPE_SERVER,	  "server",	      NULL,				    FALSE, "_ssh._tcp", NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_TEXT,	  "username",	      N_("Username"),			    FALSE, NULL,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_PASSWORD, "password",	      N_("Password"),			    FALSE, NULL,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_SELECT,	  "ssh_auth",	      N_("Authentication type"),	    FALSE, ssh_auth,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_FILE,	  "ssh_privatekey",   N_("SSH identity file"),		    FALSE, NULL,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_PASSWORD, "ssh_passphrase",   N_("Password to unlock private key"), FALSE, NULL,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_TEXT,	  "execpath",	      N_("Start in folder"),		    FALSE, NULL,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_TEXT,	  "ssh_proxycommand", N_("SSH Proxy Command"),		    FALSE, NULL,	NULL, NULL, NULL },
	{ REMMINA_PROTOCOL_SETTING_TYPE_END,	  NULL,		      NULL,				    FALSE, NULL,	NULL, NULL, NULL }
};

static RemminaProtocolPlugin scp_plugin =
	TRANSFER_PLUGIN("SCP", N_("SCP - Secure Copy over SSH"), scp_basic_settings,
			REMMINA_PROTOCOL_SSH_SETTING_TUNNEL, scp_features);
#endif

void remmina_transfer_plugin_register(void)
{
	TRACE_CALL(__func__);
	guint i;

	remmina_plugin_service = &remmina_plugin_manager_service;
#ifdef HAVE_LIBSSH
	remmina_plugin_service->register_plugin((RemminaPlugin *)&scp_plugin);
#endif
	for (i = 0; i < G_N_ELEMENTS(transfer_plugins); i++)
		remmina_plugin_service->register_plugin((RemminaPlugin *)&transfer_plugins[i]);
}
