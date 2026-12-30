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

/* Apps opened from Finder inherit a nearly empty environment (no Homebrew in
 * PATH, no XDG_DATA_DIRS), so everything GTK needs is set up here. */

#include "config.h"

#include <limits.h>
#include <mach-o/dyld.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#include <glib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "remmina_macos.h"

static void set_dir(const char *name, const char *root, const char *sub)
{
	char path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s%s", root, sub) < (int)sizeof(path))
		setenv(name, path, 1);
}

static void prepend_path(const char *name, const char *first, const char *fallback)
{
	const char *old = getenv(name);
	size_t len;
	char *value;

	if (!old || !*old)
		old = fallback;
	len = strlen(first) + strlen(old) + 2;
	value = malloc(len);
	if (!value)
		return;
	snprintf(value, len, "%s:%s", first, old);
	setenv(name, value, 1);
	free(value);
}

void remmina_macos_bundle_init(void)
{
	static const char marker[] = "/Contents/MacOS/";
	char raw[PATH_MAX], exe[PATH_MAX], share[PATH_MAX + 64];
	uint32_t size = sizeof(raw);
	char *p, *last = NULL;

	if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, exe))
		return;
	for (p = exe; (p = strstr(p, marker)); p++)
		last = p;
	if (!last)
		return;
	*last = '\0';
	if (strlen(exe) + 64 > sizeof(raw))
		return;

	set_dir("REMMINA_RUNTIME_DATADIR", exe, "/Contents/Resources/share");
	set_dir("REMMINA_RUNTIME_LOCALEDIR", exe, "/Contents/Resources/share/locale");
	set_dir("REMMINA_RUNTIME_PLUGINDIR", exe, "/Contents/Resources/lib/remmina/plugins");
	set_dir("REMMINA_RUNTIME_UIDIR", exe, "/Contents/Resources/share/remmina/ui");
	set_dir("REMMINA_RUNTIME_THEMEDIR", exe, "/Contents/Resources/share/remmina/theme");
	set_dir("REMMINA_RUNTIME_TERM_CS_DIR", exe, "/Contents/Resources/share/remmina/theme");
	set_dir("REMMINA_RUNTIME_EXTERNAL_TOOLS_DIR", exe, "/Contents/Resources/share/remmina/external_tools");

	snprintf(share, sizeof(share), "%s/Contents/Resources/share", exe);
	prepend_path("XDG_DATA_DIRS", REMMINA_DEPS_PREFIX "/share", "/usr/local/share:/usr/share");
	prepend_path("XDG_DATA_DIRS", share, "/usr/share");
	prepend_path("PATH", REMMINA_DEPS_PREFIX "/bin", "/usr/bin:/bin:/usr/sbin:/sbin");
}

#ifdef __APPLE__

static void (*appearance_changed)(void);

int remmina_macos_system_is_dark(void)
{
	char style[16] = "";
	CFPropertyListRef value;

	CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
	value = CFPreferencesCopyAppValue(CFSTR("AppleInterfaceStyle"), kCFPreferencesAnyApplication);
	if (value) {
		if (CFGetTypeID(value) == CFStringGetTypeID())
			CFStringGetCString(value, style, sizeof(style), kCFStringEncodingUTF8);
		CFRelease(value);
	}
	return strcmp(style, "Dark") == 0;
}

void remmina_macos_set_appearance(int follow_system, int dark)
{
	/* [NSApp setAppearance:[NSAppearance appearanceNamed:name]] */
	id app = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("NSApplication"),
						    sel_registerName("sharedApplication"));
	id appearance = NULL;

	if (!follow_system)
		appearance = ((id (*)(Class, SEL, CFStringRef))objc_msgSend)(
			objc_getClass("NSAppearance"), sel_registerName("appearanceNamed:"),
			dark ? CFSTR("NSAppearanceNameDarkAqua") : CFSTR("NSAppearanceNameAqua"));
	((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("setAppearance:"), appearance);
}

static gboolean on_appearance_settled(gpointer data)
{
	(void)data;
	appearance_changed();
	return G_SOURCE_REMOVE;
}

static void on_appearance_notification(CFNotificationCenterRef center, void *observer, CFNotificationName name,
				       const void *object, CFDictionaryRef info)
{
	(void)center; (void)observer; (void)name; (void)object; (void)info;
	/* The preference may be written just after the notification is sent */
	g_timeout_add(200, on_appearance_settled, NULL);
}

void remmina_macos_watch_appearance(void (*changed)(void))
{
	appearance_changed = changed;
	CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, on_appearance_notification,
					CFSTR("AppleInterfaceThemeChangedNotification"), NULL,
					CFNotificationSuspensionBehaviorDeliverImmediately);
}

#else /* lets the bundle layout be tested on other systems */

int remmina_macos_system_is_dark(void)
{
	return 0;
}

void remmina_macos_set_appearance(int follow_system, int dark)
{
	(void)follow_system; (void)dark;
}

void remmina_macos_watch_appearance(void (*changed)(void))
{
	(void)changed;
}

#endif
