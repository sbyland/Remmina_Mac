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
