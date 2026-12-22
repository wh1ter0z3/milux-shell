// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-device.h: the per-device settings of the MiLux shell, for the C apps.
 *
 * A setting is looked up in the environment first (MILUX_BACKLIGHT=... milux-home), then in the
 * shell-sourceable KEY=value file $MILUX_DEVICE_CONF (default /etc/milux-shell/device.conf), which the
 * device package installs. A missing file or key means "not set": the callers then auto-detect or leave the
 * feature out. Values may be quoted ("..." or '...'); an unquoted value ends at the first blank, so a
 * trailing "# comment" works as in the shell.
 *
 * The same copy of this header is in every app that reads device.conf (milux-home, milux-settings,
 * milux-camera); keep them identical. The shell scripts use ui/milux-device.sh.
 */
#ifndef MILUX_DEVICE_H
#define MILUX_DEVICE_H

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MILUX_DEVICE_CONF_DEFAULT "/etc/milux-shell/device.conf"

/* KEY's value into out (empty when unset); returns 1 when set and non-empty */
static int milux_conf(const char *key, char *out, size_t n)
{
	const char *e = getenv(key);
	if (!n) return 0;
	out[0] = 0;
	if (e) { snprintf(out, n, "%s", e); return out[0] != 0; }
	const char *path = getenv("MILUX_DEVICE_CONF");
	FILE *f = fopen(path && *path ? path : MILUX_DEVICE_CONF_DEFAULT, "re");
	if (!f) return 0;
	char line[512];
	size_t kl = strlen(key);
	while (fgets(line, sizeof line, f)) {
		char *s = line;
		while (*s == ' ' || *s == '\t') s++;
		if (!strncmp(s, "export ", 7)) s += 7;
		if (strncmp(s, key, kl) || s[kl] != '=') continue;
		s += kl + 1;
		char *end;
		if (*s == '"' || *s == '\'') {
			char q = *s++;
			end = strchr(s, q);
			if (!end) end = s + strcspn(s, "\r\n");
		} else end = s + strcspn(s, " \t\r\n");
		*end = 0;
		snprintf(out, n, "%s", s);   /* the last assignment wins, as in the shell */
	}
	fclose(f);
	return out[0] != 0;
}

/* integer setting, def when unset or not a number */
static int milux_conf_int(const char *key, int def)
{
	char b[32], *end;
	if (!milux_conf(key, b, sizeof b)) return def;
	long v = strtol(b, &end, 10);
	return end != b ? (int)v : def;
}

/* "/sys/class/<cls>/<name>" for the configured KEY when it exists, else the first entry of the class whose
 * "type" file starts with type1 or type2 (any entry when both are NULL). Returns 1 when found. */
static int milux_sysfs_dev(const char *cls, const char *key, const char *type1, const char *type2, char *out, size_t n)
{
	char name[128], p[512], t[32];
	out[0] = 0;
	if (key && milux_conf(key, name, sizeof name)) {
		snprintf(p, sizeof p, "/sys/class/%s/%s", cls, name);
		if (!access(p, F_OK)) { snprintf(out, n, "%s", p); return 1; }
	}
	snprintf(p, sizeof p, "/sys/class/%s", cls);
	DIR *d = opendir(p);
	if (!d) return 0;
	struct dirent *e;
	char best[256] = "";
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		if (type1 || type2) {
			snprintf(p, sizeof p, "/sys/class/%s/%s/type", cls, e->d_name);
			FILE *f = fopen(p, "re");
			if (!f) continue;
			int ok = fgets(t, sizeof t, f) != NULL;
			fclose(f);
			if (!ok || !((type1 && !strncmp(t, type1, strlen(type1))) || (type2 && !strncmp(t, type2, strlen(type2)))))
				continue;
		}
		/* readdir order is arbitrary: take the alphabetically first match so the choice is stable */
		if (!best[0] || strcmp(e->d_name, best) < 0) snprintf(best, sizeof best, "%s", e->d_name);
	}
	closedir(d);
	if (!best[0]) return 0;
	snprintf(out, n, "/sys/class/%s/%s", cls, best);
	return 1;
}

#endif
