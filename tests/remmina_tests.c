/*
 * Tests for the file transfer engine and Wake-on-LAN. See tests/README.md.
 *
 *   remmina-tests units       no network needed
 *   remmina-tests transfer    needs the servers that run_transfer_tests.py starts
 *
 * The engine is included as source, so its static functions can be tested.
 */
#include "../src/remmina_transfer_plugin.c"
#include "../src/remmina_wol.h"

static gint tests, failures;
static const gchar *root;       /* the folder the test servers share */
static GMainLoop *loop;

/* Print the result, and the error text when a check fails */
static void check(gboolean ok, gchar **error, const gchar *format, ...)
{
	va_list args;
	gchar *text;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	tests++;
	if (!ok)
		failures++;
	g_print("  %s %s%s%s\n", ok ? "ok  " : "FAIL", text, !ok && error && *error ? " - " : "",
		!ok && error && *error ? *error : "");
	if (error)
		g_clear_pointer(error, g_free);
	g_free(text);
}

static Entry *find(GPtrArray *entries, const gchar *name)
{
	for (guint i = 0; entries && i < entries->len; i++) {
		Entry *e = g_ptr_array_index(entries, i);

		if (g_strcmp0(e->name, name) == 0)
			return e;
	}
	return NULL;
}

static gboolean same_content(const gchar *a, const gchar *b)
{
	gchar *x = NULL, *y = NULL;
	gsize n = 0, m = 0;
	gboolean same = g_file_get_contents(a, &x, &n, NULL) && g_file_get_contents(b, &y, &m, NULL) &&
			n == m && memcmp(x, y, n) == 0;

	g_free(x);
	g_free(y);
	return same;
}

static GPtrArray *list(Worker *w, const gchar *path, gchar **real, gchar **error)
{
	GPtrArray *entries = g_ptr_array_new_with_free_func(entry_free);

	if (remote_list(w, path, entries, real, error))
		return entries;
	g_ptr_array_unref(entries);
	return NULL;
}

/* A path in the shared folder. Never freed: this is a short-lived program. */
static gchar *in_root(const gchar *name)
{
	return g_build_filename(root, name, NULL);
}

/* ----------------------------------- Units ----------------------------------- */

static void test_parsers(void)
{
	GPtrArray *a = g_ptr_array_new_with_free_func(entry_free);

	g_print("== Folder listings\n");
	parse_ls("total 3\n"
		 "drwxr-xr-x    2 0        0            4096 Jan  5  2024 a b\r\n"
		 "-rw-r--r--+ 1 joe staff 12 Dec 30 10:00 x -> y\n"
		 "lrwxrwxrwx 1 joe staff 12 Dec 30 10:00 l -> y\n"
		 "-rw-r--r-- 1 joe 77 Mar  1 2023 nogroup\n"
		 "crw-rw---- 1 root tty 4, 0 Jan 1 2024 tty\n"
		 "-rw-r--r-- 1 a b 5 Jan 1 2024 ../../evil\n"
		 "01-02-24  03:04PM       <DIR>          win dir\n"
		 "01-02-2024  12:04AM   55 w.txt\n"
		 "rubbish\n", a);
	check(a->len == 6, NULL, "only the usable lines are kept (%u of 6)", a->len);
	check(find(a, "a b") != NULL, NULL, "Unix: spaces in a name");
	check(find(a, "x -> y") != NULL, NULL, "Unix: an arrow in the name of a file");
	check(find(a, "l") && find(a, "l")->type == REMMINA_FTP_FILE_TYPE_LINK, NULL, "Unix: link");
	check(find(a, "nogroup") && find(a, "nogroup")->size == 77, NULL, "Unix: no group column");
	check(find(a, "win dir") && find(a, "win dir")->type == REMMINA_FTP_FILE_TYPE_DIR, NULL, "Windows: folder");
	check(find(a, "w.txt") && find(a, "w.txt")->size == 55, NULL, "Windows: file");
	check(!find(a, "../../evil"), NULL, "a path is not accepted as a name");
	g_ptr_array_unref(a);

	a = g_ptr_array_new_with_free_func(entry_free);
	parse_mlsd("type=cdir;modify=20240101000000; .\r\n"
		   "Type=file;Size=9;Modify=20240102030405.123;UNIX.mode=0640; a b;c=d\r\n"
		   "type=OS.unix=slink:/x;size=1; s\r\n"
		   "type=file; ../../../etc/x\r\n", a);
	check(a->len == 2, NULL, "MLSD: only the usable lines are kept (%u of 2)", a->len);
	check(find(a, "a b;c=d") && find(a, "a b;c=d")->size == 9, NULL, "MLSD: odd characters in a name");
	check(find(a, "s") && find(a, "s")->type == REMMINA_FTP_FILE_TYPE_LINK, NULL, "MLSD: link");
	g_ptr_array_unref(a);
}

static void test_wol(void)
{
	static const gchar *good[] = { "00:11:22:aa:bb:cc", "00-11-22-AA-BB-CC", "0011.22aa.bbcc", "001122aabbcc", NULL };
	static const gchar *bad[] = { "", "00:11:22:aa:bb", "00:11:22:aa:bb:cc:dd", "00:11:22:aa:bb:cg", "server", NULL };
	static const guint8 expected[6] = { 0x00, 0x11, 0x22, 0xaa, 0xbb, 0xcc };
	guint8 bytes[6];
	GError *error = NULL;

	g_print("== Wake-on-LAN\n");
	for (gint i = 0; good[i]; i++) {
		memset(bytes, 0, 6);
		check(remmina_wol_parse_mac(good[i], bytes) && memcmp(bytes, expected, 6) == 0, NULL, "accepts %s", good[i]);
	}
	for (gint i = 0; bad[i]; i++)
		check(!remmina_wol_parse_mac(bad[i], bytes), NULL, "refuses “%s”", bad[i]);
	check(!remmina_wol_parse_mac(NULL, bytes), NULL, "refuses a missing address");
	check(!remmina_wol_send("nonsense", NULL, &error) && error, NULL, "sending to a bad address is an error");
	g_clear_error(&error);
}

/* --------------------------------- Transfers --------------------------------- */

static TransferSession *new_ftp(TransferKind kind, const gchar *port_variable, const gchar *user, const gchar *password)
{
	TransferSession *s = session_new(kind);

	s->host = g_strdup("127.0.0.1");
	s->port = atoi(g_getenv(port_variable));
	s->user = g_strdup(user);
	s->password = g_strdup(password);
	return s;
}

static void test_files(Worker *w, const gchar *local)
{
	static const gchar *names[] = { "big.bin", "it's a $file;x.txt", "ünï côde.txt", "-dash", "empty", NULL };
	gchar *error = NULL;

	for (gint i = 0; names[i]; i++) {
		gchar *remote = g_build_filename(root, "t", names[i], NULL);
		gchar *file = g_build_filename(local, names[i], NULL);
		gchar *copy = g_strdup_printf("%s/t/up %s", root, names[i]);
		gboolean ok = download_file(w, remote, file, &error);

		check(ok && same_content(file, remote), &error, "download %s", names[i]);
		ok = upload_file(w, file, copy, &error);
		check(ok && same_content(file, copy), &error, "upload %s", names[i]);
		ok = remote_delete(w, copy, REMMINA_FTP_FILE_TYPE_FILE, &error);
		check(ok && access(copy, F_OK) != 0, &error, "delete it");
	}
}

static void test_resume(Worker *w, const gchar *local)
{
	const gsize start = 1234567;
	gchar *big = in_root("t/big.bin"), *partial = in_root("t/partial"), *file = g_build_filename(local, "part", NULL);
	gchar *data = NULL, *error = NULL;
	gsize size = 0;
	gboolean ok;

	g_file_get_contents(big, &data, &size, NULL);
	g_file_set_contents(file, data, start, NULL);
	w->file = fopen(file, "ab");
	ok = ftp_get(w, big, start, &error);
	fclose(w->file);
	check(ok && same_content(file, big), &error, "resume a download");

	g_file_set_contents(partial, data, start, NULL);
	w->file = fopen(big, "rb");
	fseek(w->file, start, SEEK_SET);
	ok = ftp_put(w, partial, size, start, &error);
	fclose(w->file);
	w->file = NULL;
	check(ok && same_content(partial, big), &error, "resume an upload");
	unlink(partial);
	g_free(data);
}

static void test_folders(Worker *w, const gchar *local, gboolean mlsd)
{
	gchar *folder = in_root("t/new d'ir"), *renamed = in_root("t/re named"), *uploaded = in_root("uploaded");
	gchar *tree = g_build_filename(local, "tree", NULL), *deep = g_build_filename(tree, "sub dir/deep/d.txt", NULL);
	gchar *error = NULL, *command;
	RemminaFTPTask task = { .taskid = 1 };
	guint links = 0;
	gboolean ok;

	check(remote_mkdir(w, folder, FALSE, &error), &error, "new folder");
	check(!remote_mkdir(w, folder, FALSE, &error), &error, "a second one with that name is refused");
	check(remote_mkdir(w, folder, TRUE, &error), &error, "unless that is allowed");
	ok = remote_rename(w, folder, renamed, &error);
	check(ok && access(renamed, F_OK) == 0, &error, "rename");
	ok = remote_delete(w, renamed, REMMINA_FTP_FILE_TYPE_DIR, &error);
	check(ok && access(renamed, F_OK) != 0, &error, "delete a folder");

	w->task = &task;
	ok = transfer_dir(w, in_root("t"), tree, FALSE, &links, &error);
	check(ok && same_content(deep, in_root("t/sub dir/deep/d.txt")), &error, "download a folder (%u links skipped)", links);
	links = 0;
	task.size = 0;
	ok = transfer_dir(w, uploaded, tree, TRUE, &links, &error);
	check(ok && same_content(deep, in_root("uploaded/sub dir/deep/d.txt")) &&
	      same_content(in_root("uploaded/big.bin"), in_root("t/big.bin")), &error, "upload a folder");
	command = g_strdup_printf("rm -rf '%s'", uploaded);
	if (system(command) != 0)
		g_printerr("could not remove %s\n", uploaded);

	links = 0;
	ok = transfer_dir(w, in_root("loop"), g_build_filename(local, "loop", NULL), FALSE, &links, &error);
	if (mlsd)
		/* This server reports the link as a folder. See "Known limits" in the README. */
		check(!ok, &error, "a link to its own parent folder ends with an error, not in an endless download");
	else
		check(ok && links == 1, &error, "a link to its own parent folder is skipped");
	g_clear_pointer(&error, g_free);
	w->task = NULL;
}

static void test_server(TransferSession *s, const gchar *label, gboolean mlsd)
{
	Worker w = { .s = s };
	RemminaFTPTask task = { .taskid = 1 };
	gchar *error = NULL, *real = NULL, *local = in_root("local-XXXXXX"), *none = g_build_filename(local, "none", NULL);
	GPtrArray *entries;
	Entry *e;
	gboolean ok;

	g_print("== %s\n", label);
	s->home = g_strdup(root);
	if (!g_mkdtemp(local))
		g_error("cannot create %s", local);
	none = g_build_filename(local, "none", NULL);

	entries = list(&w, in_root("t"), &real, &error);
	check(entries != NULL, &error, "list a folder");
	if (!entries)
		return;
	e = find(entries, "big.bin");
	check(e && e->size == 5000000 && e->type == REMMINA_FTP_FILE_TYPE_FILE, NULL, "size and type of a file");
	check(e && llabs((long long)e->mtime - time(NULL)) < 7200, NULL, "time of a file");
	e = find(entries, "sub dir");
	check(e && e->type == REMMINA_FTP_FILE_TYPE_DIR, NULL, "folder");
	e = find(entries, "lnk");
	check(e && (mlsd || e->type == REMMINA_FTP_FILE_TYPE_LINK), NULL, "link");
	check(find(entries, ".hidden") != NULL, NULL, "hidden file");
	g_ptr_array_unref(entries);

	test_files(&w, local);
	if (s->kind != KIND_SCP)
		test_resume(&w, local);
	test_folders(&w, local, mlsd);

	entries = list(&w, in_root("none"), NULL, &error);
	check(!entries && error, NULL, "a missing folder is an error");
	g_clear_pointer(&error, g_free);
	ok = download_file(&w, in_root("none"), none, &error);
	check(!ok && error && access(none, F_OK) != 0, NULL, "a missing file is an error and leaves nothing behind");
	g_clear_pointer(&error, g_free);

	w.task = &task;
	s->canceled_task = task.taskid;
	ok = download_file(&w, in_root("t/big.bin"), g_build_filename(local, "canceled", NULL), &error);
	check(!ok, NULL, "cancel a download");
	g_clear_pointer(&error, g_free);
	s->canceled_task = 0;
	w.task = NULL;
	entries = list(&w, in_root("t"), NULL, &error);
	check(entries != NULL, &error, "the connection still works after that");
	g_clear_pointer(&entries, g_ptr_array_unref);
}

static CURLcode try_login(TransferSession *s)
{
	Worker w = { .s = s };
	CURL *c = ftp_begin(&w, "/", TRUE);

	curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
	return curl_easy_perform(c);
}

static void test_tls(TransferKind kind, const gchar *port_variable, const gchar *label)
{
	TransferSession *s = new_ftp(kind, port_variable, "tester", "pw secret");
	ServerCert cert = { 0 };
	CURLcode rc;

	g_print("== %s certificate\n", label);
	rc = try_login(s);
	check(rc == CURLE_PEER_FAILED_VERIFICATION, NULL, "a self-signed certificate is not trusted by itself (%d)", rc);
	check(fetch_cert(s, &cert), NULL, "it can be read to show it: %s", cert.subject ? cert.subject : "");
	s->tls_pin = g_strdup("sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=");
	rc = try_login(s);
	check(rc == CURLE_SSL_PINNEDPUBKEYNOTMATCH, NULL, "a different one than was accepted is refused (%d)", rc);
	g_free(s->tls_pin);
	s->tls_pin = g_strdup(cert.pin);
	test_server(s, label, TRUE);
}

static void test_scp(void)
{
	TransferSession *s = session_new(KIND_SCP);
	RemminaSFTP *sftp = g_new0(RemminaSFTP, 1);
	ssh_session ssh = ssh_new();
	ssh_key key = NULL;
	gint port = atoi(g_getenv("SSH_PORT"));
	gboolean ok;

	ssh_options_set(ssh, SSH_OPTIONS_HOST, "127.0.0.1");
	ssh_options_set(ssh, SSH_OPTIONS_PORT, &port);
	ssh_options_set(ssh, SSH_OPTIONS_USER, g_get_user_name());
	ok = ssh_connect(ssh) == SSH_OK &&
	     ssh_pki_import_privkey_file(g_getenv("SSH_KEY"), NULL, NULL, NULL, &key) == SSH_OK &&
	     ssh_userauth_publickey(ssh, NULL, key) == SSH_AUTH_SUCCESS;
	g_print("== SSH\n");
	check(ok, NULL, "log in %s", ok ? "" : ssh_get_error(ssh));
	if (!ok)
		return;
	sftp->ssh.session = ssh;
	s->ssh = sftp;
	test_server(s, "SCP, on a server without SFTP", FALSE);
}

static gpointer run_transfers(gpointer data)
{
	Worker w = { 0 };
	GPtrArray *entries;
	gchar *error = NULL, *path;
	CURLcode rc;

	test_server(new_ftp(KIND_FTP, "FTP_LIST_PORT", "tester", "pw secret"), "FTP, server with only LIST", FALSE);
	test_server(new_ftp(KIND_FTP, "FTP_PORT", "tester", "pw secret"), "FTP, server with MLSD", TRUE);

	g_print("== FTP safety\n");
	w.s = new_ftp(KIND_FTP, "FTP_PORT", "tester", "pw secret");
	path = g_strdup_printf("/x\r\nRMD %s/t", root);
	check(!ftp_command_path(&w, "DELE", path, &error), NULL, "a line break in a name is refused");
	g_clear_pointer(&error, g_free);
	w.s = new_ftp(KIND_FTP, "FTP_PORT", "", "");
	w.curl = NULL;
	entries = list(&w, "/", NULL, &error);
	check(entries != NULL, &error, "anonymous login");
	rc = try_login(new_ftp(KIND_FTP, "FTP_PORT", "tester", "wrong"));
	check(rc == CURLE_LOGIN_DENIED, NULL, "a wrong password is recognized (%d)", rc);
	rc = try_login(new_ftp(KIND_FTPES, "FTP_PORT", "tester", "pw secret"));
	check(rc != CURLE_OK, NULL, "FTPES never falls back to an unencrypted login (%d)", rc);

	test_tls(KIND_FTPES, "FTPES_PORT", "FTPES (explicit TLS)");
	test_tls(KIND_FTPS, "FTPS_PORT", "FTPS (implicit TLS)");
	test_scp();
	g_main_loop_quit(loop);
	return NULL;
}

int main(int argc, char **argv)
{
	const gchar *mode = argc > 1 ? argv[1] : "";

	setvbuf(stdout, NULL, _IOLBF, 0);
	setlocale(LC_ALL, "");
	signal(SIGPIPE, SIG_IGN);
	curl_global_init(CURL_GLOBAL_ALL);
	if (strcmp(mode, "units") == 0) {
		test_parsers();
		test_wol();
	} else if (strcmp(mode, "transfer") == 0 && (root = g_getenv("TEST_ROOT"))) {
		loop = g_main_loop_new(NULL, FALSE);
		g_thread_unref(g_thread_new("tests", run_transfers, NULL));
		g_main_loop_run(loop);
	} else {
		g_printerr("usage: %s units | transfer (through run_transfer_tests.py)\n", argv[0]);
		return 2;
	}
	g_print("\n%d checks, %d failed\n", tests, failures);
	return failures ? 1 : 0;
}
