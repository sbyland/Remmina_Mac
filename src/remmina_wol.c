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

#include "config.h"

#include <gio/gio.h>
#include <glib/gi18n.h>
#include <string.h>

#include "remmina_public.h"
#include "remmina_wol.h"
#include "remmina/remmina_trace_calls.h"

gboolean remmina_wol_parse_mac(const gchar *mac, guint8 bytes[6])
{
	TRACE_CALL(__func__);
	gint digits = 0;
	guint8 value[6] = { 0 };

	/* 00:11:22:aa:bb:cc, 00-11-22-AA-BB-CC, 0011.22aa.bbcc or 001122aabbcc */
	for (; mac && *mac; mac++) {
		if (g_ascii_isxdigit(*mac)) {
			if (digits == 12)
				return FALSE;
			value[digits / 2] = value[digits / 2] << 4 | g_ascii_xdigit_value(*mac);
			digits++;
		} else if (!strchr(":-. ", *mac)) {
			return FALSE;
		}
	}
	if (digits != 12)
		return FALSE;
	if (bytes)
		memcpy(bytes, value, 6);
	return TRUE;
}

static gboolean send_to(GSocket *socket, GInetAddress *address, const guint8 *packet, gsize size, GError **error)
{
	GSocketAddress *target = g_inet_socket_address_new(address, 9);
	gboolean ok = g_socket_send_to(socket, target, (const gchar *)packet, size, NULL, error) == (gssize)size;

	g_object_unref(target);
	return ok;
}

gboolean remmina_wol_send(const gchar *mac, const gchar *server, GError **error)
{
	TRACE_CALL(__func__);
	guint8 bytes[6], packet[102];
	GSocket *socket;
	GInetAddress *address;
	GError *first_error = NULL;
	gchar *host = NULL;
	gint i, port;
	gboolean sent = FALSE;

	if (!remmina_wol_parse_mac(mac, bytes)) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _("“%s” is not a valid MAC address"), mac ? mac : "");
		return FALSE;
	}
	memset(packet, 0xff, 6);
	for (i = 1; i <= 16; i++)
		memcpy(packet + i * 6, bytes, 6);

	socket = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, error);
	if (!socket)
		return FALSE;
	g_socket_set_broadcast(socket, TRUE);

	address = g_inet_address_new_from_string("255.255.255.255");
	sent = send_to(socket, address, packet, sizeof(packet), &first_error);
	g_object_unref(address);

	/* That only leaves through the default interface. Also address the network
	 * of the server, which helps with a VPN or several network cards. */
	if (server && server[0]) {
		remmina_public_get_server_port(server, 0, &host, &port);
		address = host ? g_inet_address_new_from_string(host) : NULL;
		if (address && g_inet_address_get_family(address) == G_SOCKET_FAMILY_IPV4) {
			guint8 ip[4];

			memcpy(ip, g_inet_address_to_bytes(address), 4);
			ip[3] = 255;
			g_object_unref(address);
			address = g_inet_address_new_from_bytes(ip, G_SOCKET_FAMILY_IPV4);
			if (send_to(socket, address, packet, sizeof(packet), NULL))
				sent = TRUE;
		}
		g_clear_object(&address);
		g_free(host);
	}
	g_object_unref(socket);

	if (sent)
		g_clear_error(&first_error);
	else
		g_propagate_error(error, first_error);
	return sent;
}
