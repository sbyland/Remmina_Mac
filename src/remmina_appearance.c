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

#include <gtk/gtk.h>

#include "remmina_appearance.h"
#include "remmina_log.h"
#include "remmina_pref.h"
#include "remmina/remmina_trace_calls.h"
#ifdef WITH_MACOS_BUNDLE
#include "remmina_macos.h"
#endif

static GSimpleAction *appearance_action;
static GtkCssProvider *palette_provider;
static gboolean gtk_prefers_dark;

static GtkCssProvider *load_css(GtkCssProvider *provider, const gchar *name)
{
	TRACE_CALL(__func__);
	GError *error = NULL;
	GBytes *css;
	gchar *path = g_strconcat("/org/remmina/Remmina/src/../data/ui/", name, NULL);

	/* gtk_css_provider_load_from_resource() would resolve the ".." that is
	 * part of the resource name, and then not find it */
	css = g_resources_lookup_data(path, G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
	if (css) {
		gtk_css_provider_load_from_data(provider, g_bytes_get_data(css, NULL), g_bytes_get_size(css), NULL);
		g_bytes_unref(css);
	} else {
		g_warning("Cannot load %s: %s", name, error->message);
		g_error_free(error);
	}
	g_free(path);
	return provider;
}

static void remmina_appearance_apply(void)
{
	TRACE_CALL(__func__);
	gboolean dark;

	switch (remmina_pref.color_scheme) {
	case REMMINA_COLOR_SCHEME_LIGHT:
		dark = FALSE;
		break;
	case REMMINA_COLOR_SCHEME_DARK:
		dark = TRUE;
		break;
	default:
#ifdef WITH_MACOS_BUNDLE
		dark = remmina_macos_system_is_dark();
#else
		dark = gtk_prefers_dark;
#endif
	}

#ifdef WITH_MACOS_BUNDLE
	/* Keeps the native title bars and file dialogs in step */
	remmina_macos_set_appearance(remmina_pref.color_scheme == REMMINA_COLOR_SCHEME_SYSTEM, dark);
#endif
	REMMINA_DEBUG("Using the %s theme", dark ? "dark" : "light");
	g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", dark, NULL);
	load_css(palette_provider, dark ? "remmina-dark.css" : "remmina-light.css");
	g_simple_action_set_state(appearance_action, g_variant_new_int32(remmina_pref.color_scheme));
}

static void add_provider(GtkCssProvider *provider)
{
	TRACE_CALL(__func__);
	/* Above the few rules that rcw.c installs at application priority */
	gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
						  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
}

static void on_appearance_activated(GSimpleAction *action, GVariant *param, gpointer data)
{
	TRACE_CALL(__func__);
	remmina_appearance_set_scheme(g_variant_get_int32(param));
}

GAction *remmina_appearance_get_action(void)
{
	TRACE_CALL(__func__);
	return G_ACTION(appearance_action);
}

void remmina_appearance_init(void)
{
	TRACE_CALL(__func__);
	GtkCssProvider *style;

	appearance_action = g_simple_action_new_stateful("appearance", G_VARIANT_TYPE_INT32,
							 g_variant_new_int32(remmina_pref.color_scheme));
	g_signal_connect(appearance_action, "activate", G_CALLBACK(on_appearance_activated), NULL);
	g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &gtk_prefers_dark, NULL);

	palette_provider = gtk_css_provider_new();
	add_provider(palette_provider);
	style = load_css(gtk_css_provider_new(), "remmina.css");
	add_provider(style);
	g_object_unref(style);

#ifdef WITH_MACOS_BUNDLE
	g_object_set(gtk_settings_get_default(), "gtk-decoration-layout", "close,minimize,maximize:", NULL);
	style = load_css(gtk_css_provider_new(), "remmina-macos.css");
	add_provider(style);
	g_object_unref(style);
	remmina_macos_watch_appearance(remmina_appearance_apply);
#endif
	remmina_appearance_apply();
}

void remmina_appearance_set_scheme(gint scheme)
{
	TRACE_CALL(__func__);
	if (scheme < REMMINA_COLOR_SCHEME_SYSTEM || scheme > REMMINA_COLOR_SCHEME_DARK)
		return;
	if (scheme != remmina_pref.color_scheme) {
		remmina_pref.color_scheme = scheme;
		remmina_pref_save();
	}
	remmina_appearance_apply();
}
