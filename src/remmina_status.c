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

/* Tells which of the saved servers can be reached, by opening a TCP connection to
 * the port of the profile and closing it again. */

#include "config.h"

#include <gio/gio.h>
#include <string.h>

#include "remmina_file.h"
#include "remmina_file_manager.h"
#include "remmina_public.h"
#include "remmina_status.h"
#include "remmina/remmina_trace_calls.h"

#define INTERVAL_SECONDS 60
#define TIMEOUT_SECONDS  4

static const struct {
	const gchar *	protocol;
	gint		port;
} default_ports[] = {
	{ "RDP",   3389 }, { "VNC",  5900 }, { "GVNC", 5900 }, { "SPICE", 5900 }, { "SSH",  22 }, { "SFTP", 22 },
	{ "SCP",   22 },   { "X2GO", 22 },   { "FTP",  21 },   { "FTPES", 21 },   { "FTPS", 990 },
};

static RemminaStatusFunc status_changed;
static GCancellable *cancellable;
static guint timer;
static guint pending;

static void on_connected(GObject *source, GAsyncResult *result, gpointer data)
{
	TRACE_CALL(__func__);
	gchar *filename = data;
	GError *error = NULL;
	GSocketConnection *connection = g_socket_client_connect_to_host_finish(G_SOCKET_CLIENT(source), result, &error);
	gboolean canceled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	pending--;
	if (connection) {
		g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
		g_object_unref(connection);
	}
	if (!canceled && status_changed)
		status_changed(filename, error ? "No" : "Yes");
	g_clear_error(&error);
	g_free(filename);
}

static void check_file(gpointer data, gpointer user_data)
{
	TRACE_CALL(__func__);
	RemminaFile *file = data;
	const gchar *server = remmina_file_get_string(file, "server");
	const gchar *protocol = remmina_file_get_string(file, "protocol");
	GSocketClient *client;
	gchar *host = NULL;
	gint port = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(default_ports); i++)
		if (g_strcmp0(protocol, default_ports[i].protocol) == 0)
			port = default_ports[i].port;
	if (remmina_file_get_int(file, "ssh_tunnel_enabled", FALSE)) {
		/* Behind a tunnel only the SSH server can be seen from here */
		const gchar *tunnel = remmina_file_get_string(file, "ssh_tunnel_server");

		if (tunnel && tunnel[0])
			server = tunnel;
		port = 22;
	}
	if (!port || !server || !server[0] || strstr(server, "://"))
		return;
	remmina_public_get_server_port(server, port, &host, &port);
	if (host && host[0] && port > 0 && port < 65536) {
		client = g_socket_client_new();
		g_socket_client_set_timeout(client, TIMEOUT_SECONDS);
		g_socket_client_set_enable_proxy(client, FALSE);
		pending++;
		g_socket_client_connect_to_host_async(client, host, port, cancellable, on_connected,
						      g_strdup(remmina_file_get_filename(file)));
		g_object_unref(client);
	}
	g_free(host);
}

static gboolean check_all(gpointer data)
{
	TRACE_CALL(__func__);
	if (!pending)
		remmina_file_manager_iterate(check_file, NULL);
	return G_SOURCE_CONTINUE;
}

void remmina_status_start(RemminaStatusFunc changed)
{
	TRACE_CALL(__func__);
	remmina_status_stop();
	status_changed = changed;
	cancellable = g_cancellable_new();
	timer = g_timeout_add_seconds(INTERVAL_SECONDS, check_all, NULL);
	check_all(NULL);
}

void remmina_status_stop(void)
{
	TRACE_CALL(__func__);
	status_changed = NULL;
	if (timer)
		g_source_remove(timer);
	timer = 0;
	if (cancellable) {
		g_cancellable_cancel(cancellable);
		g_clear_object(&cancellable);
	}
}
