// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-settings: the MiLux settings app (Sxmo on sway, Xiaomi Mi Pad 1).
 *
 * Plain Wayland client: wl_shm + xdg-shell, no toolkit, no GL. Text by stb_truetype (with a glyph
 * cache), images by stb_image. Same look as milux-home / mocha-radio / the keyboard theme.
 *
 * Memory: the window is rendered at the output scale (crisp text) into one wl_shm buffer that is
 * dropped (munmap) 2 s after the last redraw, once sway has released it: sway keeps its own
 * texture, so the idle RSS stays a few MB. Every frame is a full redraw.
 *
 * Everything that talks to the system (nmcli, bluetoothctl, pactl, tuned-adm, sxmo_jobs.sh,
 * brightnessctl, milux-home --reload) runs in a child process whose output is collected from the
 * poll loop: the UI never blocks. Wallpaper thumbnails are made by a forked child too and cached
 * in ~/.cache/milux-settings/.
 *
 * Usage: milux-settings [wallpaper|display|wifi|bluetooth|remote|sound|apps|notifications|power|security|privacy|storage|
 *                        time|keyboard|update|developer|about|pin-change|pin-setup]
 * A second start focuses the running window (and switches it to the given page).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <glob.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <pwd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "milux-device.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include <stb_image.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

#define VERSION "0.1"
#define LOGO_PATH "/usr/share/milux/milux-logo.png"

/* ---------- theme: the MiLux dark / light scheme ----------
 * ~/.config/milux/scheme ("dark" / "light", written by milux-theme) is watched with inotify and the window
 * re-rendered; the mode (dark / light / auto) is ~/.config/milux/theme, chosen on the Display page. */
static struct { uint32_t bg, card, press, sep, text, dim, off, accent, onacc, scont, outline, side; int light, mode; } th;
#define C_BG     th.bg
#define C_CARD   th.card
#define C_PRESS  th.press
#define C_SEP    th.sep
#define C_ACCENT th.accent
#define C_TEXT   th.text
#define C_DIM    th.dim
#define C_OFF    th.off
#define C_RED    0xff6b6b
#define C_GREEN  0x4cd08a
#define C_WHITE  0xffffff

static void theme_path(const char *f, char *out, size_t n)
{
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/milux/%s", x, f);
	else snprintf(out, n, "%s/.config/milux/%s", h ? h : "/tmp", f);
}

static void theme_load(void)
{
	char p[PATH_MAX], b[256] = "";
	theme_path("scheme", p, sizeof p);
	FILE *f = fopen(p, "re");
	if (f) { if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f); }
	th.light = !strncmp(b, "light", 5);
	if (th.light) { th.bg = 0xf2f2f7; th.card = 0xffffff; th.press = 0xe3e4ea; th.sep = 0xdcdde3; th.text = 0x17181d; th.dim = 0x6e7180; th.off = 0xc7c9d1; }
	else { th.bg = 0x15161a; th.card = 0x24262e; th.press = 0x353845; th.sep = 0x30323c; th.text = 0xf2f2f5; th.dim = 0x9a9caa; th.off = 0x4a4d58; }
	th.accent = 0x4f7cff; th.onacc = 0xffffff; th.scont = th.off; th.outline = th.dim;
	th.side = th.light ? 0xfafafc : 0x1c1d23;
	/* Material 3 roles from the wallpaper (milux-home writes them for the scheme in effect) */
	theme_path("palette", p, sizeof p);
	if ((f = fopen(p, "re"))) {
		char k[64]; unsigned v; int ok = 0;
		while (fgets(b, sizeof b, f)) {
			if (!strncmp(b, "scheme=", 7)) ok = (strncmp(b + 7, "light", 5) == 0) == th.light;
			if (!ok || sscanf(b, "%63[a-z_]=%x", k, &v) != 2) continue;
			if (!strcmp(k, "surface")) th.bg = v;
			else if (!strcmp(k, "surface_container")) th.card = v;
			else if (!strcmp(k, "surface_container_highest")) th.off = v;
			else if (!strcmp(k, "outline_variant")) th.sep = v;
			else if (!strcmp(k, "on_surface")) th.text = v;
			else if (!strcmp(k, "on_surface_variant")) th.dim = v;
			else if (!strcmp(k, "primary")) th.accent = v;
			else if (!strcmp(k, "on_primary")) th.onacc = v;
			else if (!strcmp(k, "secondary_container")) th.scont = v;
			else if (!strcmp(k, "outline")) th.outline = v;
			else if (!strcmp(k, "surface_container_low")) th.side = v;
		}
		fclose(f);
		/* pressed rows: an M3 state layer, on-surface at 12 % over the card */
		uint32_t o = 0;
		for (int sh = 0; sh < 24; sh += 8) o |= (((th.card >> sh & 255) * 225 + (th.text >> sh & 255) * 30) / 255) << sh;
		th.press = o;
	}
	th.mode = 0;
	theme_path("theme", p, sizeof p);
	if ((f = fopen(p, "re"))) {
		while (fgets(b, sizeof b, f)) if (!strncmp(b, "mode=", 5)) th.mode = !strncmp(b + 5, "light", 5) ? 1 : !strncmp(b + 5, "auto", 4) ? 2 : 0;
		fclose(f);
	}
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* MILUX_SETTINGS_STATS=1: one line per presented frame on stderr at exit (bench/tools: start time, render time, damaged px) */
static int stats_on, dbg;
static struct { long long t, us, px; } *stats;
static int nstats;
static long long now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}
static void stat_frame(long long t0, long long px)
{
	if (!stats_on) return;
	if (!stats) stats = calloc(20000, sizeof *stats);
	if (stats && nstats < 20000) { stats[nstats].t = t0; stats[nstats].us = now_us() - t0; stats[nstats].px = px; nstats++; }
}
static void stat_dump(void)
{
	for (int i = 0; i < nstats; i++) fprintf(stderr, "F %lld %lld %lld\n", stats[i].t, stats[i].us, stats[i].px);
}

/* ================= small helpers ================= */
static char homedir[PATH_MAX], cachedir[PATH_MAX], rundir[PATH_MAX];

static void trim(char *s)
{
	char *p = s;
	while (*p && isspace((unsigned char)*p)) p++;
	if (p != s) memmove(s, p, strlen(p) + 1);
	size_t n = strlen(s);
	while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static void mkdirs(const char *path)
{
	char t[PATH_MAX];
	snprintf(t, sizeof t, "%s", path);
	for (char *p = t + 1; *p; p++)
		if (*p == '/') { *p = 0; mkdir(t, 0755); *p = '/'; }
	mkdir(t, 0755);
}

static int read_small(const char *p, char *b, size_t n)
{
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) { b[0] = 0; return -1; }
	ssize_t r = read(fd, b, n - 1);
	close(fd);
	if (r < 0) { b[0] = 0; return -1; }
	b[r] = 0;
	return (int)r;
}

static long long read_ll(const char *p, long long def)
{
	char b[64];
	if (read_small(p, b, sizeof b) <= 0) return def;
	return atoll(b);
}

static void read_line(const char *p, char *out, size_t n)
{
	read_small(p, out, n);
	out[strcspn(out, "\n")] = 0;
}

static int in_path(const char *cmd)
{
	const char *path = getenv("PATH");
	char d[PATH_MAX];
	if (!path) path = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
	while (*path) {
		const char *e = strchr(path, ':');
		size_t n = e ? (size_t)(e - path) : strlen(path);
		snprintf(d, sizeof d, "%.*s/%s", (int)n, path, cmd);
		if (access(d, X_OK) == 0) return 1;
		path += n + (e ? 1 : 0);
	}
	return 0;
}

/* last non-empty line of a command's output (for error messages) */
static void last_line(const char *out, char *dst, size_t n)
{
	const char *best = NULL, *p = out;
	size_t bl = 0;
	while (p && *p) {
		const char *e = strchr(p, '\n');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		int blank = 1;
		for (size_t i = 0; i < l; i++) if (!isspace((unsigned char)p[i])) blank = 0;
		if (!blank) { best = p; bl = l; }
		p = e ? e + 1 : NULL;
	}
	if (!best) { dst[0] = 0; return; }
	snprintf(dst, n, "%.*s", (int)bl, best);
	trim(dst);
}

static void human_bytes(unsigned long long b, char *out, size_t n)
{
	if (b >= 1000ULL * 1000 * 1000) snprintf(out, n, "%.1f GB", b / 1e9);
	else if (b >= 1000ULL * 1000) snprintf(out, n, "%.0f MB", b / 1e6);
	else snprintf(out, n, "%llu kB", b / 1000);
}

static void human_dur(long s, char *out, size_t n)
{
	if (s < 60) snprintf(out, n, "%ld s", s);
	else if (s < 3600) snprintf(out, n, "%ld min", s / 60);
	else if (s < 86400) snprintf(out, n, "%ld h %ld min", s / 3600, s / 60 % 60);
	else snprintf(out, n, "%ld d %ld h", s / 86400, s / 3600 % 24);
}

/* ================= wayland state ================= */
static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_touch *touch;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct wl_output *output;
static struct wl_surface *surf;
static struct xdg_surface *xsurf;
static struct xdg_toplevel *top;
static struct zwp_text_input_manager_v3 *tim;
static struct zwp_text_input_v3 *ti;
static struct xkb_context *xctx;
static struct xkb_keymap *xkeymap;
static struct xkb_state *xstate;

static int W = 768, H = 1024, S = 1, out_scale = 1, forced_scale;
static int mode_w, mode_h;
static int configured, quit, activated;
static struct wl_subcompositor *subc;
static struct wp_viewporter *vporter;
/* the drawing target: one layer buffer seen through a window onto the whole surface (device px). pix is offset so
 * that pix[y * pstride + x] addresses window coordinates; the clip never leaves [tx0,tx1) x [ty0,ty1). */
static uint32_t *pix;
static int pstride, tx0, ty0, tx1, ty1;
static int frame_pending, dirty = 1;
static int sdirty, sbdirty;              /* only the page's scroll / only the sidebar changed */
static int shown;                        /* something was presented (page slides only from then on) */
static long long last_draw;

/* ================= drawing primitives (device px, XRGB target) ================= */
static int cx0, cy0, cx1, cy1;
static void clip_set(int x0, int y0, int x1, int y1)
{
	cx0 = x0 < tx0 ? tx0 : x0; cy0 = y0 < ty0 ? ty0 : y0;
	cx1 = x1 > tx1 ? tx1 : x1; cy1 = y1 > ty1 ? ty1 : y1;
}
static void clip_reset(void) { clip_set(tx0, ty0, tx1, ty1); }

static inline uint32_t mul8(uint32_t a, uint32_t b) { uint32_t t = a * b + 128; return (t + (t >> 8)) >> 8; }

static inline void px_over(uint32_t *d, uint32_t rgb, int A)
{
	if (A <= 0) return;
	if (A >= 255) { *d = 0xff000000u | rgb; return; }
	uint32_t o = *d, ia = 255 - A;
	uint32_t r = mul8(rgb >> 16 & 255, A) + mul8(o >> 16 & 255, ia);
	uint32_t g = mul8(rgb >> 8 & 255, A) + mul8(o >> 8 & 255, ia);
	uint32_t b = mul8(rgb & 255, A) + mul8(o & 255, ia);
	*d = 0xff000000u | r << 16 | g << 8 | b;
}

static inline void blend(int x, int y, uint32_t rgb, int a)
{
	if (x < cx0 || y < cy0 || x >= cx1 || y >= cy1 || a <= 0) return;
	px_over(&pix[y * pstride + x], rgb, a);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb, int a)
{
	int x0 = x < cx0 ? cx0 : x, x1 = x + w > cx1 ? cx1 : x + w;
	int y0 = y < cy0 ? cy0 : y, y1 = y + h > cy1 ? cy1 : y + h;
	if (x1 <= x0 || y1 <= y0) return;
	if (a >= 255) {
		uint32_t v = 0xff000000u | rgb;
		for (int j = y0; j < y1; j++) { uint32_t *p = &pix[j * pstride + x0]; for (int i = x0; i < x1; i++) *p++ = v; }
		return;
	}
	for (int j = y0; j < y1; j++)
		for (int i = x0; i < x1; i++) px_over(&pix[j * pstride + i], rgb, a);
}

/* corner mask: 1 = top-left, 2 = top-right, 4 = bottom-left, 8 = bottom-right */
static void round_rect_m(int x, int y, int w, int h, int r, int mask, uint32_t c, int a)
{
	if (r * 2 > h) r = h / 2;
	if (r * 2 > w) r = w / 2;
	if (r <= 0 || !mask) { fill_rect(x, y, w, h, c, a); return; }
	fill_rect(x, y + r, w, h - 2 * r, c, a);
	fill_rect(x + r, y, w - 2 * r, r, c, a);
	fill_rect(x + r, y + h - r, w - 2 * r, r, c, a);
	if (!(mask & 1)) fill_rect(x, y, r, r, c, a);
	if (!(mask & 2)) fill_rect(x + w - r, y, r, r, c, a);
	if (!(mask & 4)) fill_rect(x, y + h - r, r, r, c, a);
	if (!(mask & 8)) fill_rect(x + w - r, y + h - r, r, r, c, a);
	for (int j = 0; j < r; j++)
		for (int i = 0; i < r; i++) {
			float dx = r - i - 0.5f, dy = r - j - 0.5f;
			float cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
			if (cov <= 0) continue;
			int aa = cov >= 1 ? a : (int)(cov * a);
			if (mask & 1) blend(x + i, y + j, c, aa);
			if (mask & 2) blend(x + w - 1 - i, y + j, c, aa);
			if (mask & 4) blend(x + i, y + h - 1 - j, c, aa);
			if (mask & 8) blend(x + w - 1 - i, y + h - 1 - j, c, aa);
		}
}
static void round_rect(int x, int y, int w, int h, int r, uint32_t c, int a) { round_rect_m(x, y, w, h, r, 15, c, a); }

static inline int covf(float d, int a)
{
	float c = 0.5f - d;
	if (c <= 0) return 0;
	if (c >= 1) return a;
	return (int)(c * a);
}

/* capsule (thick line with round caps) */
static void sd_line(float ax, float ay, float bx, float by, float r, uint32_t c, int a)
{
	int x0 = (int)floorf(fminf(ax, bx) - r - 1), x1 = (int)ceilf(fmaxf(ax, bx) + r + 1);
	int y0 = (int)floorf(fminf(ay, by) - r - 1), y1 = (int)ceilf(fmaxf(ay, by) + r + 1);
	float dx = bx - ax, dy = by - ay, ll = dx * dx + dy * dy;
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++) {
			float px = x + 0.5f - ax, py = y + 0.5f - ay;
			float t = ll > 0 ? (px * dx + py * dy) / ll : 0;
			t = t < 0 ? 0 : t > 1 ? 1 : t;
			float qx = px - t * dx, qy = py - t * dy;
			blend(x, y, c, covf(sqrtf(qx * qx + qy * qy) - r, a));
		}
}

static void sd_disc(float cx, float cy, float r, uint32_t c, int a)
{
	for (int y = (int)floorf(cy - r - 1); y <= (int)ceilf(cy + r + 1); y++)
		for (int x = (int)floorf(cx - r - 1); x <= (int)ceilf(cx + r + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			blend(x, y, c, covf(sqrtf(dx * dx + dy * dy) - r, a));
		}
}

/* ring arc between angles a0..a1 (degrees, 0 = right, 90 = up), round caps */
static void sd_arc(float cx, float cy, float r, float w, float a0, float a1, uint32_t c, int a)
{
	float hw = w / 2, R = r + hw + 1;
	float e0x = cx + r * cosf(a0 * (float)M_PI / 180), e0y = cy - r * sinf(a0 * (float)M_PI / 180);
	float e1x = cx + r * cosf(a1 * (float)M_PI / 180), e1y = cy - r * sinf(a1 * (float)M_PI / 180);
	for (int y = (int)floorf(cy - R); y <= (int)ceilf(cy + R); y++)
		for (int x = (int)floorf(cx - R); x <= (int)ceilf(cx + R); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			float ang = atan2f(-dy, dx) * 180 / (float)M_PI;
			float d;
			int in = 0;
			for (int k = -1; k <= 1 && !in; k++) { float aa = ang + 360 * k; if (aa >= a0 && aa <= a1) in = 1; }
			if (in) d = fabsf(sqrtf(dx * dx + dy * dy) - r) - hw;
			else {
				float ux = x + 0.5f - e0x, uy = y + 0.5f - e0y, vx = x + 0.5f - e1x, vy = y + 0.5f - e1y;
				d = sqrtf(fminf(ux * ux + uy * uy, vx * vx + vy * vy)) - hw;
			}
			blend(x, y, c, covf(d, a));
		}
}

static float sd_rbox_d(float px, float py, float cx, float cy, float hw, float hh, float r)
{
	float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
	float ox = fmaxf(qx, 0), oy = fmaxf(qy, 0);
	return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
}

/* rounded box outline (stroke inside the box) */
static void sd_rbox_stroke(float x0, float y0, float x1, float y1, float r, float sw, uint32_t c, int a)
{
	float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hw = (x1 - x0) / 2, hh = (y1 - y0) / 2;
	float m = fmaxf(r, sw) + 2;
	for (int y = (int)floorf(y0) - 1; y <= (int)ceilf(y1) + 1; y++)
		for (int x = (int)floorf(x0) - 1; x <= (int)ceilf(x1) + 1; x++) {
			if (x > x0 + m && x < x1 - m && y > y0 + m && y < y1 - m) { x = (int)(x1 - m); continue; }
			float d = sd_rbox_d(x + 0.5f, y + 0.5f, cx, cy, hw, hh, r);
			d = fabsf(d + sw / 2) - sw / 2;
			blend(x, y, c, covf(d, a));
		}
}

/* triangle, 4x4 supersampled */
static void fill_tri(float ax, float ay, float bx, float by, float qx, float qy, uint32_t c, int a)
{
	int x0 = (int)floorf(fminf(ax, fminf(bx, qx))), x1 = (int)ceilf(fmaxf(ax, fmaxf(bx, qx)));
	int y0 = (int)floorf(fminf(ay, fminf(by, qy))), y1 = (int)ceilf(fmaxf(ay, fmaxf(by, qy)));
	float area = (bx - ax) * (qy - ay) - (by - ay) * (qx - ax);
	if (fabsf(area) < 1e-3f) return;
	float sg = area > 0 ? 1 : -1;
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++) {
			int n = 0;
			for (int j = 0; j < 4; j++)
				for (int i = 0; i < 4; i++) {
					float px = x + (i + 0.5f) / 4, py = y + (j + 0.5f) / 4;
					float e0 = ((bx - ax) * (py - ay) - (by - ay) * (px - ax)) * sg;
					float e1 = ((qx - bx) * (py - by) - (qy - by) * (px - bx)) * sg;
					float e2 = ((ax - qx) * (py - qy) - (ay - qy) * (px - qx)) * sg;
					if (e0 >= 0 && e1 >= 0 && e2 >= 0) n++;
				}
			if (n) blend(x, y, c, a * n / 16);
		}
}

/* ================= text (glyph cache) ================= */
static stbtt_fontinfo font, fallback;
static int have_fallback;

static uint32_t utf8(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t c = *p++;
	if (c >= 0xf0 && p[0] && p[1] && p[2]) { c = (c & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
	else if (c >= 0xe0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
	else if (c >= 0xc0 && p[0]) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
	*s = (const char *)p;
	return c;
}

static stbtt_fontinfo *pick(uint32_t cp, int *glyph)
{
	int g = stbtt_FindGlyphIndex(&font, cp);
	if (!g && have_fallback && (g = stbtt_FindGlyphIndex(&fallback, cp))) { *glyph = g; return &fallback; }
	*glyph = g;
	return &font;
}

typedef struct { uint32_t key; int used; short x0, y0, w, h; uint8_t *bm; } gent;
#define GC_N 2048
static gent gcache[GC_N];
static int gc_count;

static int bold_px(int px) { int b = px / 26; return b < 1 ? 1 : b; }

static gent *glyph_get(stbtt_fontinfo *f, int g, int px, int sub, int bold)
{
	uint32_t key = (uint32_t)g | (uint32_t)(f == &fallback) << 16 | (uint32_t)bold << 17 | (uint32_t)sub << 18 | (uint32_t)px << 20;
	uint32_t h = (key * 2654435761u) >> 21;
	for (;;) {
		gent *e = &gcache[h];
		if (!e->used) break;
		if (e->key == key) return e;
		h = (h + 1) & (GC_N - 1);
	}
	if (gc_count > GC_N * 3 / 4) {
		for (int i = 0; i < GC_N; i++) { free(gcache[i].bm); gcache[i].bm = NULL; gcache[i].used = 0; }
		gc_count = 0;
		h = (key * 2654435761u) >> 21;
	}
	gent *e = &gcache[h];
	float sc = stbtt_ScaleForPixelHeight(f, px), sx = sub / 4.0f;
	int x0, y0, x1, y1;
	stbtt_GetGlyphBitmapBoxSubpixel(f, g, sc, sc, sx, 0, &x0, &y0, &x1, &y1);
	int gw = x1 - x0, gh = y1 - y0, b = bold ? bold_px(px) : 0;
	e->key = key; e->used = 1; e->x0 = x0; e->y0 = y0; e->w = 0; e->h = 0; e->bm = NULL;
	gc_count++;
	if (gw <= 0 || gh <= 0 || gw > 1000 || gh > 1000) return e;
	int w = gw + b;
	uint8_t *bm = calloc((size_t)w * gh, 1);
	if (!bm) return e;
	stbtt_MakeGlyphBitmapSubpixel(f, bm, gw, gh, w, sc, sc, sx, 0, g);
	if (b)
		for (int j = 0; j < gh; j++) {
			uint8_t *r = bm + j * w;
			for (int i = w - 1; i >= 0; i--) {
				int m = r[i];
				for (int k = 1; k <= b && i - k >= 0; k++) if (r[i - k] > m) m = r[i - k];
				r[i] = m;
			}
		}
	e->w = w; e->h = gh; e->bm = bm;
	return e;
}

static int text_width_b(const char *s, int px, int bold)
{
	float w = 0;
	int prev = 0;
	stbtt_fontinfo *pf = NULL;
	while (*s) {
		int g, adv, lsb;
		stbtt_fontinfo *f = pick(utf8(&s), &g);
		float sc = stbtt_ScaleForPixelHeight(f, px);
		if (prev && f == pf) w += sc * stbtt_GetGlyphKernAdvance(f, prev, g);
		stbtt_GetGlyphHMetrics(f, g, &adv, &lsb);
		w += sc * adv + (bold ? bold_px(px) * 0.5f : 0);
		prev = g; pf = f;
	}
	return (int)(w + 0.5f);
}
static int text_width(const char *s, int px) { return text_width_b(s, px, 0); }

static int cap_height(int px)
{
	static int caph;
	if (!caph) { int x0, y0, x1; stbtt_GetCodepointBox(&font, 'H', &x0, &y0, &x1, &caph); if (caph <= 0) caph = 1; }
	return (int)(caph * stbtt_ScaleForPixelHeight(&font, px) + 0.5f);
}

/* draws text with its left edge at x and the middle of the cap height at cy; returns width */
static int draw_text_b(const char *s, int x, int cy, int px, uint32_t c, int bold)
{
	int base = cy + cap_height(px) / 2;
	float pen = x;
	int prev = 0;
	stbtt_fontinfo *pf = NULL;
	while (*s) {
		int g, adv, lsb;
		stbtt_fontinfo *f = pick(utf8(&s), &g);
		float sc = stbtt_ScaleForPixelHeight(f, px);
		if (prev && f == pf) pen += sc * stbtt_GetGlyphKernAdvance(f, prev, g);
		stbtt_GetGlyphHMetrics(f, g, &adv, &lsb);
		int ip = (int)floorf(pen), sub = (int)((pen - ip) * 4) & 3;
		gent *e = glyph_get(f, g, px, sub, bold);
		if (e->bm) {
			int ox = ip + e->x0, oy = base + e->y0;
			if (!(ox >= cx1 || oy >= cy1 || ox + e->w <= cx0 || oy + e->h <= cy0))
				for (int j = 0; j < e->h; j++) {
					int yy = oy + j;
					if (yy < cy0 || yy >= cy1) continue;
					const uint8_t *r = e->bm + j * e->w;
					uint32_t *d = &pix[yy * pstride];
					for (int i = 0; i < e->w; i++) {
						int xx = ox + i;
						if (r[i] && xx >= cx0 && xx < cx1) px_over(&d[xx], c, r[i]);
					}
				}
		}
		pen += sc * adv + (bold ? bold_px(px) * 0.5f : 0);
		prev = g; pf = f;
	}
	return (int)(pen - x + 0.5f);
}
static int draw_text(const char *s, int x, int cy, int px, uint32_t c) { return draw_text_b(s, x, cy, px, c, 0); }

/* copies s into out, shortened with an ellipsis to fit maxw */
static void fit_text(const char *s, int px, int bold, int maxw, char *out, size_t n)
{
	snprintf(out, n, "%s", s);
	if (text_width_b(out, px, bold) <= maxw) return;
	size_t len = strlen(out);
	char tmp[512];
	while (len > 1) {
		len--;
		while (len > 0 && ((unsigned char)out[len] & 0xc0) == 0x80) len--;
		snprintf(tmp, sizeof tmp, "%.*s…", (int)len, out);
		if (text_width_b(tmp, px, bold) <= maxw) {
			while (len > 0 && out[len - 1] == ' ') len--;
			snprintf(out, n, "%.*s…", (int)len, s);
			return;
		}
	}
	snprintf(out, n, "…");
}

static int draw_text_fit(const char *s, int x, int cy, int px, uint32_t c, int bold, int maxw)
{
	char t[512];
	if (maxw <= 0) return 0;
	fit_text(s, px, bold, maxw, t, sizeof t);
	return draw_text_b(t, x, cy, px, c, bold);
}

/* word wrap: calls fn for each line; returns the number of lines */
static int wrap_text(const char *s, int px, int maxw, void (*fn)(const char *, int, void *), void *ctx)
{
	char line[512], word[256];
	int n = 0;
	line[0] = 0;
	const char *p = s;
	while (*p) {
		if (*p == '\n') { if (fn) fn(line, n, ctx); n++; line[0] = 0; p++; continue; }
		size_t wl = strcspn(p, " \n");
		snprintf(word, sizeof word, "%.*s", (int)(wl < sizeof word - 1 ? wl : sizeof word - 1), p);
		char cand[768];
		snprintf(cand, sizeof cand, "%s%s%s", line, line[0] ? " " : "", word);
		if (line[0] && text_width(cand, px) > maxw) {
			if (fn) fn(line, n, ctx);
			n++;
			snprintf(line, sizeof line, "%s", word);
		} else snprintf(line, sizeof line, "%s", cand);
		p += wl;
		while (*p == ' ') p++;
	}
	if (line[0]) { if (fn) fn(line, n, ctx); n++; }
	return n;
}

/* ================= images ================= */
/* cover-crop + box filter: RGB (3 bytes) src -> XRGB dst (dw x dh) */
static void scale_cover(const uint8_t *src, int sw, int sh, int comp, uint32_t *dst, int dw, int dh)
{
	double s = fmax((double)dw / sw, (double)dh / sh);
	double cw = dw / s, ch = dh / s, ox = (sw - cw) / 2, oy = (sh - ch) / 2;
	for (int y = 0; y < dh; y++) {
		int ya = (int)(oy + y * ch / dh), yb = (int)(oy + (y + 1) * ch / dh);
		if (yb <= ya) yb = ya + 1;
		if (ya < 0) ya = 0;
		if (yb > sh) yb = sh;
		if (ya >= yb) ya = yb - 1;
		for (int x = 0; x < dw; x++) {
			int xa = (int)(ox + x * cw / dw), xb = (int)(ox + (x + 1) * cw / dw);
			if (xb <= xa) xb = xa + 1;
			if (xa < 0) xa = 0;
			if (xb > sw) xb = sw;
			if (xa >= xb) xa = xb - 1;
			unsigned acc[3] = { 0, 0, 0 }, n = 0;
			for (int j = ya; j < yb; j++) {
				const uint8_t *p = src + ((size_t)j * sw + xa) * comp;
				for (int i = xa; i < xb; i++, p += comp) { acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2]; n++; }
			}
			dst[(size_t)y * dw + x] = 0xff000000u | (acc[0] / n) << 16 | (acc[1] / n) << 8 | (acc[2] / n);
		}
	}
}

/* nearest-neighbour blit of an XRGB image scaled to w x h, with rounded corners */
static void blit_img(const uint32_t *img, int iw, int ih, int x, int y, int w, int h, int r)
{
	if (w <= 0 || h <= 0) return;
	for (int j = 0; j < h; j++) {
		int yy = y + j;
		if (yy < cy0 || yy >= cy1) continue;
		const uint32_t *srow = img + (size_t)(j * ih / h) * iw;
		uint32_t *d = &pix[yy * pstride];
		int cy_ = j < r ? r - j : (j >= h - r ? j - (h - r - 1) : 0);
		for (int i = 0; i < w; i++) {
			int xx = x + i;
			if (xx < cx0 || xx >= cx1) continue;
			uint32_t v = srow[i * iw / w];
			int cxx = i < r ? r - i : (i >= w - r ? i - (w - r - 1) : 0);
			if (cy_ && cxx) {
				float dx = cxx - 0.5f, dy = cy_ - 0.5f;
				float c = r - sqrtf(dx * dx + dy * dy) + 0.5f;
				if (c <= 0) continue;
				if (c < 1) { px_over(&d[xx], v & 0xffffff, (int)(c * 255)); continue; }
			}
			d[xx] = v;
		}
	}
}

static uint32_t *load_ppm(const char *path, int *w, int *h)
{
	FILE *f = fopen(path, "rbe");
	if (!f) return NULL;
	int mx;
	if (fscanf(f, "P6 %d %d %d", w, h, &mx) != 3 || *w <= 0 || *h <= 0 || *w > 4096 || *h > 4096 || mx != 255) { fclose(f); return NULL; }
	fgetc(f);
	size_t n = (size_t)*w * *h;
	uint8_t *rgb = malloc(n * 3);
	uint32_t *out = malloc(n * 4);
	if (!rgb || !out || fread(rgb, 3, n, f) != n) { free(rgb); free(out); fclose(f); return NULL; }
	fclose(f);
	for (size_t i = 0; i < n; i++) out[i] = 0xff000000u | rgb[i * 3] << 16 | rgb[i * 3 + 1] << 8 | rgb[i * 3 + 2];
	free(rgb);
	return out;
}

/* ================= jobs (async child processes) ================= */
typedef void (*job_cb)(int tag, int arg, int status, char *out);
typedef struct { pid_t pid; int fd, tag, arg; job_cb cb; char *out; size_t len, cap; } job;
#define NJOB 24
static job jobs[NJOB];
#define J_ERR 1      /* also capture stderr */

static void child_reset(void)
{
	sigset_t s;
	sigemptyset(&s);
	sigprocmask(SIG_SETMASK, &s, NULL);
	signal(SIGPIPE, SIG_DFL);
	setsid();
}

static int job_running(int tag)
{
	for (int i = 0; i < NJOB; i++) if (jobs[i].pid > 0 && jobs[i].tag == tag) return 1;
	return 0;
}

/* starts argv; cb == NULL: fire and forget (output discarded, not tracked) */
static int spawn(job_cb cb, int tag, int arg, int flags, char *const argv[])
{
	int slot = -1;
	if (cb) {
		for (int i = 0; i < NJOB; i++) if (jobs[i].pid <= 0) { slot = i; break; }
		if (slot < 0) { fprintf(stderr, "milux-settings: too many jobs, dropping %s\n", argv[0]); return 0; }
	}
	int p[2] = { -1, -1 };
	if (cb && pipe2(p, O_CLOEXEC) < 0) return 0;
	pid_t pid = fork();
	if (pid < 0) { if (cb) { close(p[0]); close(p[1]); } return 0; }
	if (pid == 0) {
		child_reset();
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0);
		dup2(cb ? p[1] : nul, 1);
		dup2(cb && (flags & J_ERR) ? p[1] : nul, 2);
		execvp(argv[0], argv);
		_exit(127);
	}
	if (!cb) return 1;
	close(p[1]);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	job *j = &jobs[slot];
	j->pid = pid; j->fd = p[0]; j->tag = tag; j->arg = arg; j->cb = cb; j->len = 0;
	j->cap = 4096; j->out = malloc(j->cap);
	if (j->out) j->out[0] = 0;
	return 1;
}

static int run(job_cb cb, int tag, int arg, int flags, ...)
{
	char *argv[32];
	int n = 0;
	va_list ap;
	va_start(ap, flags);
	while (n < 31 && (argv[n] = va_arg(ap, char *))) n++;
	va_end(ap);
	argv[n] = NULL;
	return spawn(cb, tag, arg, flags, argv);
}

/* sh -c script with positional args ($1 ...) */
static int run_sh(job_cb cb, int tag, int arg, int flags, const char *script, ...)
{
	char *argv[32];
	int n = 0;
	argv[n++] = "sh"; argv[n++] = "-c"; argv[n++] = (char *)script; argv[n++] = "sh";
	va_list ap;
	va_start(ap, script);
	while (n < 31 && (argv[n] = va_arg(ap, char *))) n++;
	va_end(ap);
	argv[n] = NULL;
	return spawn(cb, tag, arg, flags, argv);
}

/* forked function (no exec): used for thumbnails */
static int spawn_fn(job_cb cb, int tag, int arg, void (*fn)(void))
{
	int slot = -1;
	for (int i = 0; i < NJOB; i++) if (jobs[i].pid <= 0) { slot = i; break; }
	if (slot < 0) return 0;
	pid_t pid = fork();
	if (pid < 0) return 0;
	if (pid == 0) {
		child_reset();
		nice(10);
		fn();
		_exit(0);
	}
	job *j = &jobs[slot];
	j->pid = pid; j->fd = -1; j->tag = tag; j->arg = arg; j->cb = cb; j->len = 0; j->cap = 0; j->out = NULL;
	return 1;
}

static void job_read(job *j)
{
	for (;;) {
		if (!j->out) { char tmp[4096]; ssize_t r = read(j->fd, tmp, sizeof tmp); if (r > 0) continue; if (r == 0) { close(j->fd); j->fd = -1; } return; }
		if (j->cap - j->len < 2048 && j->cap < (1 << 20)) {
			char *n = realloc(j->out, j->cap * 2);
			if (n) { j->out = n; j->cap *= 2; }
		}
		size_t room = j->cap - j->len - 1;
		if (!room) { char tmp[4096]; if (read(j->fd, tmp, sizeof tmp) <= 0) { close(j->fd); j->fd = -1; return; } continue; }
		ssize_t r = read(j->fd, j->out + j->len, room);
		if (r > 0) { j->len += r; j->out[j->len] = 0; continue; }
		if (r == 0) { close(j->fd); j->fd = -1; }
		return;
	}
}

static void reap(void)
{
	int st;
	pid_t pid;
	while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
		for (int i = 0; i < NJOB; i++) {
			if (jobs[i].pid != pid) continue;
			job j = jobs[i];
			if (j.fd >= 0) { job_read(&j); if (j.fd >= 0) close(j.fd); }
			jobs[i].pid = 0; jobs[i].fd = -1; jobs[i].out = NULL;
			int status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
			char empty[1] = "";
			if (j.cb) j.cb(j.tag, j.arg, status, j.out ? j.out : empty);
			free(j.out);
			dirty = 1;
			break;
		}
	}
}

/* ================= pages & state ================= */
enum { PG_MAIN, PG_WALL, PG_DISPLAY, PG_WIFI, PG_WIFI_NET, PG_WIFI_PASS, PG_BT, PG_BT_DEV, PG_SOUND, PG_POWER, PG_ABOUT, PG_PIN, PG_PINPAD,
	PG_PRIV, PG_WELCOME, PG_DONE, PG_TIME, PG_TZREG, PG_TZ, PG_REMOTE, PG_DEFAPPS, PG_DEFAPP, PG_NOTIF, PG_STORAGE, PG_LANG, PG_UPDATE,
	PG_DEV, PG_CRYPT, PG_N };
static const char *page_title[PG_N] = { "Settings", "Wallpaper", "Display", "Wi‑Fi", "Network", "Password", "Bluetooth", "Device",
	"Sound", "Battery & power", "About", "Security & lock screen", "PIN", "Privacy & location", "Welcome", "All set", "Date & time",
	"Time zone", "Time zone", "Remote access", "Default apps", "Default app", "Notifications", "Storage", "Language & keyboard",
	"Software update", "Developer options", "Protect your files" };
/* First-run setup (`milux-settings welcome`): the pages below in order, each with Next; no split view. Started
 * by the session for a new user (~/.config/milux/welcome-pending, written at image build); "Start using MiLux"
 * removes that file. Closing the window early leaves it, so the setup comes back at the next login. */
static int wz;
static const int wz_steps[] = { PG_WELCOME, PG_WIFI, PG_TIME, PG_PIN, PG_CRYPT, PG_DISPLAY, PG_WALL, PG_DONE };
#define WZ_N ((int)(sizeof wz_steps / sizeof wz_steps[0]))
static int stack[8], depth;
static float sstk[8];                    /* the scroll position of each page under the top one */
/* Landscape split view (iPadOS-style): the page list in a floating sidebar (SBW wide, with a search
 * field), the selected page beside it in the content region CX0..CX0+CW, its title centred. Portrait:
 * the list is the root page and pages are pushed over it. PX0: the x of the page being drawn (it
 * differs from CX0 while a pushed page slides). */
static int split, SBW, CX0, CW, PX0;
static void regions(void);
/* push / pop slide: the new page comes in from the right over the old one (Material 3 emphasized
 * decelerate), back slides it out (emphasized accelerate); both pages are drawn into the one buffer */
static struct { int on, push, from, redo; long long t0; } nav;
static int nav_quiet;                    /* no slide (sidebar selection, startup, external page changes) */
static char srch[64];                    /* the sidebar's search text */
static void go_page(int pg);
static void push_page(int pg);
static float scroll_y;
#define PAGE (stack[depth])

enum { IC_NONE, IC_WALL, IC_DISPLAY, IC_WIFI, IC_BT, IC_SOUND, IC_BATT, IC_ABOUT, IC_LOCK, IC_PRIV, IC_TIME, IC_REMOTE, IC_APPS,
	IC_NOTIF, IC_STORAGE, IC_LANG, IC_UPDATE, IC_DEV, IC_AIR, IC_SENS, IC_N };
static const uint32_t icon_col[] = { 0, 0x8f62f0, 0xf09a1f, 0x3d7bff, 0x2563d8, 0xf0507f, 0x2fb457, 0x7d7f8c, 0x5b6170, 0x1f9d8f,
	0xe5533d, 0x2a9d8f, 0x7a5af8, 0xef4444, 0x6b7280, 0x0ea5e9, 0x22a06b, 0x64748b, 0xf59e0b, 0x8b5cf6 };

/* ---- wallpapers ---- */
typedef struct { char path[PATH_MAX]; char name[96]; char cache[PATH_MAX]; uint32_t *img; int iw, ih, state, user; } wpitem;
static wpitem *wps;
static int nwp, wp_gen_running;
static char wp_current[PATH_MAX], wp_status[160];
#define TH_W 300
#define TH_H 400

/* ---- display ---- */
static char bl_dir[PATH_MAX];
static int bl_max, bl_cur = -1, bl_writable, bl_noperm, rot_on = -1, noidle, nosuspend;
static int autobl = -1;   /* milux-autobrightness (device-xiaomi-mocha): -1 not installed */
static long long rot_recheck;

/* ---- wifi ---- */
typedef struct { char ssid[96]; int signal; char sec[48]; int inuse, saved; char uuid[48]; } wnet;
static struct {
	int radio, listed, scanning;
	char dev[32], conn[96], ip[64], gw[64], mac[32], status[200];
	wnet net[64]; int nnet;
	struct { char ssid[96], uuid[48]; } saved[64]; int nsaved;
} wifi = { .radio = -1 };
static wnet wsel;
static char pw[128];
static int pw_show, field_focus;

/* ---- privacy & location: opt-in Wi-Fi location (GeoClue + BeaconDB) and the weather's place ----
 * ~/.config/milux/location: "on" / "off" (missing = off). On: the GeoClue agent runs (sxmo_hook_start.sh
 * starts it at login only when on) and apps may ask for the position. Off: the agent is stopped, so
 * GeoClue refuses every app and nothing is ever sent. ~/.config/milux/weather: city, lat, lon of the
 * place set by hand (looked up with Open-Meteo's geocoding), used by the home screen's weather. */
#define GEO_AGENT "/usr/libexec/geoclue-2.0/demos/agent"
static struct { int on, have; double lat, lon; char place[160], status[200]; } loc;
static char cityq[96];

/* ---- bluetooth ---- */
typedef struct { char mac[24]; char name[96]; int paired, connected, seen, named; } btdev;
static struct {
	int powered, present, scanning, busy;
	btdev dev[48]; int ndev;
	char status[200];
	long long scan_until;
} bt = { .powered = -1, .present = -1 };
static btdev bsel;

/* ---- sound ---- */
static struct { int vol, mute, mic_vol, mic_mute, have_mic; char sink_desc[128], port_desc[128], port_avail[48], src_desc[128], status[160]; } snd = { -1, -1, -1, -1, -1, "", "", "", "", "" };

/* ---- power ---- */
static char bat_dir[PATH_MAX], chg_dir[PATH_MAX], ina_path[PATH_MAX], profile[64], pwr_status[200];
static int profile_busy;

/* ---- about ---- */
static uint32_t *logo;
static int logo_w, logo_h, logo_tried;

/* ---- coalesced slider commands ---- */
enum { CO_BL, CO_VOL, CO_MIC, CO_N };
static struct { int want, sent, busy; } co[CO_N] = { { -1, -1, 0 }, { -1, -1, 0 }, { -1, -1, 0 } };

/* job tags */
enum { T_BL, T_ROT, T_ROTSET, T_WRADIO, T_WLIST, T_WSAVED, T_WDEV, T_WSCAN, T_WACT, T_BTSHOW, T_BTDEV, T_BTPAIRED, T_BTCONN,
	T_BTSCAN, T_BTACT, T_SVOL, T_SMUTE, T_SINKS, T_SRC, T_SSET, T_PROF, T_THUMBS, T_RELOAD, T_PINST, T_PINREQ, T_LOCKSET, T_PICON,
	T_GEO, T_LOCSET, T_TZ, T_AIR, T_RA, T_SSHSET, T_REACH, T_DAQ, T_DASET, T_DND, T_DNDSET, T_DU, T_CLEAR, T_KBD, T_UPD, T_BUGREP, T_DEVMODE,
	T_LOG, T_MIC, T_SSHPW, T_SSHKEY, T_USBNET, T_SENS };

static void refresh_page(int pg);
static void push_page(int pg);
static void pop_page(void);
static void ti_update(void);


/* ================= wallpaper page ================= */
static uint64_t fnv(const char *s, uint64_t h)
{
	while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
	return h;
}

static void norm_wall(const char *in, char *out, size_t n)
{
	snprintf(out, n, "%s", in);
	char *p = strstr(out, "-landscape");
	if (p) { char t[PATH_MAX]; snprintf(t, sizeof t, "%.*s-portrait%s", (int)(p - out), out, p + 10); snprintf(out, n, "%s", t); }
}

static void conf_path(char *p, size_t n)
{
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && *x) snprintf(p, n, "%s/milux/home.conf", x);
	else snprintf(p, n, "%s/.config/milux/home.conf", homedir);
}

static void read_current_wall(void)
{
	char p[PATH_MAX], line[PATH_MAX + 64];
	conf_path(p, sizeof p);
	wp_current[0] = 0;
	FILE *f = fopen(p, "re");
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		trim(line);
		if (line[0] == '#') continue;
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = line, *v = eq + 1;
		trim(k); trim(v);
		if (strcmp(k, "wallpaper")) continue;
		if (v[0] == '~' && v[1] == '/') snprintf(wp_current, sizeof wp_current, "%s%s", homedir, v + 1);
		else snprintf(wp_current, sizeof wp_current, "%s", v);
	}
	fclose(f);
}

static int is_current_wall(const wpitem *w)
{
	char a[PATH_MAX], b[PATH_MAX];
	if (!wp_current[0]) return 0;
	norm_wall(w->path, a, sizeof a);
	norm_wall(wp_current, b, sizeof b);
	return !strcmp(a, b);
}

static int wp_cmp(const void *a, const void *b)
{
	const wpitem *x = a, *y = b;
	if (x->user != y->user) return x->user - y->user;
	return strcasecmp(x->name, y->name);
}

static void add_wall(const char *path, const char *name, int user)
{
	if (nwp >= 80) return;
	struct stat sb;
	if (stat(path, &sb) || !S_ISREG(sb.st_mode)) return;
	for (int i = 0; i < nwp; i++) if (!strcmp(wps[i].path, path)) return;
	wpitem *n = realloc(wps, sizeof *wps * (nwp + 1));
	if (!n) return;
	wps = n;
	wpitem *w = &wps[nwp++];
	memset(w, 0, sizeof *w);
	snprintf(w->path, sizeof w->path, "%s", path);
	snprintf(w->name, sizeof w->name, "%s", name);
	w->user = user;
	char key[PATH_MAX + 64];
	snprintf(key, sizeof key, "%s|%lld|%lld", path, (long long)sb.st_mtime, (long long)sb.st_size);
	snprintf(w->cache, sizeof w->cache, "%s/%016llx.ppm", cachedir, (unsigned long long)fnv(key, 1469598103934665603ULL));
}

static int has_ext(const char *n, int png_ok)
{
	const char *d = strrchr(n, '.');
	if (!d) return 0;
	return !strcasecmp(d, ".jpg") || !strcasecmp(d, ".jpeg") || (png_ok && !strcasecmp(d, ".png"));
}

static void scan_dir_walls(const char *dir, int user, int png_ok, int builtin)
{
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' || !has_ext(e->d_name, png_ok)) continue;
		char name[96], path[PATH_MAX];
		snprintf(name, sizeof name, "%s", e->d_name);
		char *dot = strrchr(name, '.');
		if (dot) *dot = 0;
		if (builtin) {
			if (strstr(name, "-landscape") || strstr(name, "-light-")) continue;   /* one entry per name; day variants are automatic */
			char *p = strstr(name, "-portrait");
			if (p) *p = 0;
			if (name[0]) name[0] = toupper((unsigned char)name[0]);
		}
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		add_wall(path, name, user);
	}
	closedir(d);
}

static void free_walls(void)
{
	for (int i = 0; i < nwp; i++) free(wps[i].img);
	free(wps); wps = NULL; nwp = 0;
}

/* runs in a forked child: makes the missing 300x400 thumbnails */
static void thumbs_child(void)
{
	mkdirs(cachedir);
	for (int i = 0; i < nwp; i++) {
		if (!access(wps[i].cache, R_OK)) continue;
		int w, h, n;
		uint8_t *img = stbi_load(wps[i].path, &w, &h, &n, 3);
		if (!img) continue;
		uint32_t *t = malloc(TH_W * TH_H * 4);
		uint8_t *rgb = malloc(TH_W * TH_H * 3);
		if (t && rgb) {
			scale_cover(img, w, h, 3, t, TH_W, TH_H);
			for (int k = 0; k < TH_W * TH_H; k++) { rgb[k * 3] = t[k] >> 16; rgb[k * 3 + 1] = t[k] >> 8; rgb[k * 3 + 2] = t[k]; }
			char tmp[PATH_MAX + 8];
			snprintf(tmp, sizeof tmp, "%s.tmp", wps[i].cache);
			FILE *f = fopen(tmp, "wbe");
			if (f) {
				fprintf(f, "P6\n%d %d\n255\n", TH_W, TH_H);
				int ok = fwrite(rgb, 3, TH_W * TH_H, f) == TH_W * TH_H;
				if (fclose(f) == 0 && ok) rename(tmp, wps[i].cache);
				else unlink(tmp);
			}
		}
		free(t); free(rgb);
		stbi_image_free(img);
	}
}

static void load_thumbs(void)
{
	for (int i = 0; i < nwp; i++) {
		if (wps[i].img) continue;
		int w, h;
		uint32_t *img = load_ppm(wps[i].cache, &w, &h);
		if (img) { wps[i].img = img; wps[i].iw = w; wps[i].ih = h; wps[i].state = 1; }
		else if (!wp_gen_running) wps[i].state = 2;
	}
}

static void thumbs_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status; (void)out;
	wp_gen_running = 0;
	if (PAGE == PG_WALL) load_thumbs();
}

static void open_wallpapers(void)
{
	free_walls();
	char p[PATH_MAX];
	scan_dir_walls("/usr/share/milux/wallpapers", 0, 1, 1);
	snprintf(p, sizeof p, "%s/Pictures/Wallpapers", homedir);
	scan_dir_walls(p, 1, 1, 0);
	snprintf(p, sizeof p, "%s/Pictures", homedir);
	scan_dir_walls(p, 1, 0, 0);
	qsort(wps, nwp, sizeof *wps, wp_cmp);
	read_current_wall();
	int missing = 0;
	for (int i = 0; i < nwp; i++) if (access(wps[i].cache, R_OK)) missing = 1;
	if (missing && !wp_gen_running) { wp_gen_running = spawn_fn(thumbs_done, T_THUMBS, 0, thumbs_child); }
	load_thumbs();
	wp_status[0] = 0;
}

static void reload_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	if (status) { char l[160]; last_line(out, l, sizeof l); snprintf(wp_status, sizeof wp_status, "Saved; the home screen did not reload (%s)", l[0] ? l : "not running?"); }
}

static void set_wallpaper(const wpitem *w)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8], dir[PATH_MAX];
	conf_path(p, sizeof p);
	snprintf(dir, sizeof dir, "%s", p);
	char *sl = strrchr(dir, '/');
	if (sl) { *sl = 0; mkdirs(dir); }
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *in = fopen(p, "re"), *out = fopen(tmp, "we");
	if (!out) { snprintf(wp_status, sizeof wp_status, "Cannot write %s: %s", p, strerror(errno)); if (in) fclose(in); return; }
	int done = 0;
	char line[PATH_MAX + 256];
	if (in) {
		while (fgets(line, sizeof line, in)) {
			char t[PATH_MAX + 256];
			snprintf(t, sizeof t, "%s", line);
			trim(t);
			char *eq = strchr(t, '=');
			if (t[0] != '#' && eq) {
				*eq = 0;
				trim(t);
				if (!strcmp(t, "wallpaper")) {
					if (!done) fprintf(out, "wallpaper=%s\n", w->path);
					done = 1;
					continue;
				}
			}
			fputs(line, out);
			size_t l = strlen(line);
			if (l && line[l - 1] != '\n') fputc('\n', out);
		}
		fclose(in);
	}
	if (!done) fprintf(out, "wallpaper=%s\n", w->path);
	if (fclose(out) != 0 || rename(tmp, p) != 0) { snprintf(wp_status, sizeof wp_status, "Cannot save %s", p); unlink(tmp); return; }
	snprintf(wp_current, sizeof wp_current, "%s", w->path);
	snprintf(wp_status, sizeof wp_status, "Wallpaper set: %s", w->name);
	run(reload_done, T_RELOAD, 0, J_ERR, "milux-home", "--reload", NULL);
}

/* ================= display ================= */
/* MILUX_BACKLIGHT from device.conf, else the first backlight */
static void find_backlight(void)
{
	milux_sysfs_dev("backlight", "MILUX_BACKLIGHT", NULL, NULL, bl_dir, sizeof bl_dir);
}

static void read_backlight(void)
{
	char p[PATH_MAX + 32];
	if (!bl_dir[0]) find_backlight();
	if (!bl_dir[0]) { bl_cur = -1; return; }
	snprintf(p, sizeof p, "%s/max_brightness", bl_dir);
	bl_max = (int)read_ll(p, 0);
	snprintf(p, sizeof p, "%s/brightness", bl_dir);
	if (!co[CO_BL].busy) bl_cur = (int)read_ll(p, -1);
	bl_writable = access(p, W_OK) == 0;
}

static void bl_done(int tag, int arg, int status, char *out);
static void vol_done(int tag, int arg, int status, char *out);

static void co_kick(int k)
{
	if (co[k].busy || co[k].want < 0 || co[k].want == co[k].sent) return;
	int v = co[k].want;
	char a[32];
	co[k].sent = v;
	switch (k) {
	case CO_BL:
		if (bl_writable) {
			char p[PATH_MAX + 32];
			snprintf(p, sizeof p, "%s/brightness", bl_dir);
			int fd = open(p, O_WRONLY | O_CLOEXEC);
			if (fd >= 0) { int n = snprintf(a, sizeof a, "%d", v); if (write(fd, a, n) == n) { close(fd); return; } close(fd); }
		}
		snprintf(a, sizeof a, "%d", v);
		co[k].busy = run_sh(bl_done, T_BL, v, J_ERR, "brightnessctl -q set \"$1\" 2>/dev/null || exec sudo -n brightnessctl -q set \"$1\"", a, NULL);
		break;
	case CO_VOL:
		snprintf(a, sizeof a, "%d%%", v);
		co[k].busy = run(vol_done, T_SSET, k, J_ERR, "pactl", "set-sink-volume", "@DEFAULT_SINK@", a, NULL);
		break;
	case CO_MIC:
		snprintf(a, sizeof a, "%d%%", v);
		co[k].busy = run(vol_done, T_SSET, k, J_ERR, "pactl", "set-source-volume", "@DEFAULT_SOURCE@", a, NULL);
		break;
	}
}

static void co_set(int k, int v) { co[k].want = v; co_kick(k); }

static void bl_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)out;
	co[CO_BL].busy = 0;
	bl_noperm = status != 0;
	co_kick(CO_BL);
}

static void rot_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)out;
	rot_on = status == 0;
}

static void sxmo_flag_path(const char *name, char *p, size_t n)
{
	const char *xc = getenv("XDG_CACHE_HOME");
	if (xc && *xc) snprintf(p, n, "%s/sxmo/%s", xc, name);
	else snprintf(p, n, "%s/.cache/sxmo/%s", homedir, name);
}

static void read_autobl(void);

static void read_display(void)
{
	char p[PATH_MAX];
	read_backlight();
	read_autobl();
	sxmo_flag_path("sxmo.noidle", p, sizeof p);
	noidle = access(p, F_OK) == 0;
	sxmo_flag_path("sxmo.nosuspend", p, sizeof p);
	nosuspend = access(p, F_OK) == 0;
	if (!job_running(T_ROT)) run(rot_done, T_ROT, 0, 0, "sxmo_jobs.sh", "running", "autorotate", "-q", NULL);
}

static void sxmo_flag(const char *name, int on)
{
	char p[PATH_MAX];
	sxmo_flag_path("", p, sizeof p);
	mkdirs(p);
	sxmo_flag_path(name, p, sizeof p);
	if (on) { int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
	else unlink(p);
}

/* Automatic brightness: ~/.config/milux/autobrightness ("on"/"off", watched by milux-autobrightness) over the
 * system default /etc/milux/autobrightness.conf (enabled=1/0). */
static void autobl_path(char *p, size_t n)
{
	const char *xc = getenv("XDG_CONFIG_HOME");
	if (xc && *xc) snprintf(p, n, "%s/milux/autobrightness", xc);
	else snprintf(p, n, "%s/.config/milux/autobrightness", homedir);
}

static void read_autobl(void)
{
	char p[PATH_MAX], b[256];
	autobl = -1;
	if (access("/usr/libexec/milux-autobrightness", X_OK)) return;
	autobl = 1;
	FILE *f = fopen("/etc/milux/autobrightness.conf", "r");
	if (f) {
		while (fgets(b, sizeof b, f)) if (!strncmp(b, "enabled=", 8)) autobl = atoi(b + 8) != 0;
		fclose(f);
	}
	autobl_path(p, sizeof p);
	if ((f = fopen(p, "r"))) {
		if (fgets(b, sizeof b, f)) autobl = !strncmp(b, "on", 2) || b[0] == '1';
		fclose(f);
	}
}

static void write_autobl(int on)
{
	char p[PATH_MAX], d[PATH_MAX];
	autobl_path(p, sizeof p);
	snprintf(d, sizeof d, "%s", p);
	char *sl = strrchr(d, '/');
	if (sl) { *sl = 0; mkdirs(d); }
	FILE *f = fopen(p, "w");
	if (f) { fputs(on ? "on\n" : "off\n", f); fclose(f); }
}

/* ================= wifi ================= */
/* splits an `nmcli -t` line in place (':' separated, '\' escapes) */
static int split_t(char *s, char **f, int max)
{
	int n = 0;
	char *w = s;
	f[n++] = w;
	for (char *r = s; *r; r++) {
		if (*r == '\\' && r[1]) { *w++ = *++r; continue; }
		if (*r == ':' && n < max) { *w++ = 0; f[n++] = w; continue; }
		*w++ = *r;
	}
	*w = 0;
	return n;
}

static void wifi_mark_saved(void)
{
	for (int i = 0; i < wifi.nnet; i++) {
		wifi.net[i].saved = 0; wifi.net[i].uuid[0] = 0;
		for (int k = 0; k < wifi.nsaved; k++)
			if (!strcmp(wifi.saved[k].ssid, wifi.net[i].ssid)) { wifi.net[i].saved = 1; snprintf(wifi.net[i].uuid, sizeof wifi.net[i].uuid, "%s", wifi.saved[k].uuid); }
	}
}

static int wnet_cmp(const void *a, const void *b)
{
	const wnet *x = a, *y = b;
	if (x->inuse != y->inuse) return y->inuse - x->inuse;
	if (x->saved != y->saved) return y->saved - x->saved;
	return y->signal - x->signal;
}

static void wifi_cb(int tag, int arg, int status, char *out)
{
	(void)arg;
	char *save, *line;
	switch (tag) {
	case T_WRADIO:
		if (!status) wifi.radio = strstr(out, "enabled") != NULL;
		break;
	case T_WLIST:
		wifi.nnet = 0;
		for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			char *f[6];
			if (split_t(line, f, 4) < 4 || !f[0][0]) continue;
			int sig = atoi(f[1]), inuse = f[3][0] == '*', dup = -1;
			for (int i = 0; i < wifi.nnet; i++) if (!strcmp(wifi.net[i].ssid, f[0])) dup = i;
			if (dup >= 0) {
				if (sig > wifi.net[dup].signal) wifi.net[dup].signal = sig;
				if (inuse) wifi.net[dup].inuse = 1;
				continue;
			}
			if (wifi.nnet >= 64) continue;
			wnet *w = &wifi.net[wifi.nnet++];
			memset(w, 0, sizeof *w);
			snprintf(w->ssid, sizeof w->ssid, "%s", f[0]);
			w->signal = sig; w->inuse = inuse;
			snprintf(w->sec, sizeof w->sec, "%s", strcmp(f[2], "--") ? f[2] : "");
		}
		wifi.listed = 1;
		wifi_mark_saved();
		qsort(wifi.net, wifi.nnet, sizeof wifi.net[0], wnet_cmp);
		break;
	case T_WSAVED:
		wifi.nsaved = 0;
		for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			char *f[3];
			if (split_t(line, f, 2) < 2 || wifi.nsaved >= 64) continue;
			snprintf(wifi.saved[wifi.nsaved].uuid, sizeof wifi.saved[0].uuid, "%s", f[0]);
			snprintf(wifi.saved[wifi.nsaved].ssid, sizeof wifi.saved[0].ssid, "%s", f[1]);
			wifi.nsaved++;
		}
		wifi_mark_saved();
		qsort(wifi.net, wifi.nnet, sizeof wifi.net[0], wnet_cmp);
		break;
	case T_WDEV: {
		/* blocks of GENERAL.DEVICE..., keep the wifi one */
		char dev[32] = "", type[32] = "", conn[96] = "", ip[64] = "", gw[64] = "", mac[32] = "";
		int found = 0;
		wifi.dev[0] = wifi.conn[0] = wifi.ip[0] = wifi.gw[0] = wifi.mac[0] = 0;
		for (line = strtok_r(out, "\n", &save); ; line = strtok_r(NULL, "\n", &save)) {
			if (!line || !strncmp(line, "GENERAL.DEVICE:", 15)) {
				if (!found && !strcmp(type, "wifi")) {
					found = 1;
					snprintf(wifi.dev, sizeof wifi.dev, "%s", dev); snprintf(wifi.conn, sizeof wifi.conn, "%s", conn);
					snprintf(wifi.ip, sizeof wifi.ip, "%s", ip); snprintf(wifi.gw, sizeof wifi.gw, "%s", gw);
					snprintf(wifi.mac, sizeof wifi.mac, "%s", mac);
				}
				dev[0] = type[0] = conn[0] = ip[0] = gw[0] = mac[0] = 0;
				if (!line) break;
			}
			char *c = strchr(line, ':');
			if (!c) continue;
			*c = 0;
			char *v = c + 1;
			if (!strcmp(line, "GENERAL.DEVICE")) snprintf(dev, sizeof dev, "%s", v);
			else if (!strcmp(line, "GENERAL.TYPE")) snprintf(type, sizeof type, "%s", v);
			else if (!strcmp(line, "GENERAL.CONNECTION")) snprintf(conn, sizeof conn, "%s", v);
			else if (!strncmp(line, "IP4.ADDRESS", 11) && !ip[0]) snprintf(ip, sizeof ip, "%s", v);
			else if (!strcmp(line, "IP4.GATEWAY")) snprintf(gw, sizeof gw, "%s", v);
			else if (!strcmp(line, "GENERAL.HWADDR")) { snprintf(mac, sizeof mac, "%s", v); }
		}
		break;
	}
	}
}

static void wifi_dev_refresh(void)
{
	run(wifi_cb, T_WDEV, 0, 0, "nmcli", "-t", "-f", "GENERAL.DEVICE,GENERAL.TYPE,GENERAL.CONNECTION,GENERAL.HWADDR,IP4.ADDRESS,IP4.GATEWAY", "dev", "show", NULL);
}

static void wifi_refresh(void)
{
	if (!job_running(T_WRADIO)) run(wifi_cb, T_WRADIO, 0, 0, "nmcli", "-t", "radio", "wifi", NULL);
	if (!job_running(T_WLIST)) run(wifi_cb, T_WLIST, 0, 0, "nmcli", "-t", "-f", "SSID,SIGNAL,SECURITY,IN-USE", "dev", "wifi", "list", NULL);
	if (!job_running(T_WSAVED))
		run_sh(wifi_cb, T_WSAVED, 0, 0,
			"nmcli -t -f UUID,TYPE con show | while IFS=: read -r u t; do [ \"$t\" = 802-11-wireless ] && "
			"printf '%s:%s\\n' \"$u\" \"$(nmcli -g 802-11-wireless.ssid con show \"$u\" | sed 's/\\\\/\\\\\\\\/g;s/:/\\\\:/g')\"; done", NULL);
	if (!job_running(T_WDEV)) wifi_dev_refresh();
}

static void wscan_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status; (void)out;
	wifi.scanning = 0;
	wifi_refresh();
}

static void wact_done(int tag, int arg, int status, char *out)
{
	(void)tag;
	char l[200];
	last_line(out, l, sizeof l);
	if (status) snprintf(wifi.status, sizeof wifi.status, "Failed: %s", l[0] ? l : "error");
	else if (arg == 1) snprintf(wifi.status, sizeof wifi.status, "Connected to %s", wsel.ssid);
	else snprintf(wifi.status, sizeof wifi.status, "%s", arg == 2 ? "Disconnected" : arg == 3 ? "Network forgotten" : "Done");
	if (arg == 1 && !status && (PAGE == PG_WIFI_PASS || PAGE == PG_WIFI_NET)) { while (depth > 0 && PAGE != PG_WIFI) pop_page(); }
	wifi_refresh();
}

static void wifi_connect(const char *password)
{
	snprintf(wifi.status, sizeof wifi.status, "Connecting to %s…", wsel.ssid);
	if (wsel.saved && wsel.uuid[0] && !password) run(wact_done, T_WACT, 1, J_ERR, "nmcli", "con", "up", "uuid", wsel.uuid, NULL);
	else if (password) run(wact_done, T_WACT, 1, J_ERR, "nmcli", "dev", "wifi", "connect", wsel.ssid, "password", (char *)password, NULL);
	else run(wact_done, T_WACT, 1, J_ERR, "nmcli", "dev", "wifi", "connect", wsel.ssid, NULL);
}

static int wifi_secure(const wnet *w) { return w->sec[0] != 0; }

/* ================= bluetooth ================= */
static btdev *bt_find(const char *mac)
{
	for (int i = 0; i < bt.ndev; i++) if (!strcmp(bt.dev[i].mac, mac)) return &bt.dev[i];
	return NULL;
}

static int bt_cmp(const void *a, const void *b)
{
	const btdev *x = a, *y = b;
	if (x->paired != y->paired) return y->paired - x->paired;
	if (x->connected != y->connected) return y->connected - x->connected;
	return strcasecmp(x->name, y->name);
}

static void bt_cb(int tag, int arg, int status, char *out)
{
	(void)arg;
	char *save, *line;
	if (tag == T_BTSHOW) {
		bt.present = !status && strstr(out, "Controller") != NULL;
		bt.powered = strstr(out, "Powered: yes") != NULL;
		return;
	}
	/* "Device AA:BB:.. Name" lines */
	for (int i = 0; i < bt.ndev; i++) {
		if (tag == T_BTDEV) bt.dev[i].seen = 0;
		if (tag == T_BTPAIRED) bt.dev[i].paired = 0;
		if (tag == T_BTCONN) bt.dev[i].connected = 0;
	}
	for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "Device ", 7) || strlen(line) < 24) continue;
		char mac[24];
		snprintf(mac, sizeof mac, "%.17s", line + 7);
		btdev *d = bt_find(mac);
		if (!d && tag == T_BTDEV && bt.ndev < 48) {
			d = &bt.dev[bt.ndev++];
			memset(d, 0, sizeof *d);
			snprintf(d->mac, sizeof d->mac, "%s", mac);
		}
		if (!d) continue;
		if (tag == T_BTDEV) {
			const char *nm = line + 24 + (line[24] == ' ' ? 1 : 0);
			snprintf(d->name, sizeof d->name, "%s", nm[0] ? nm : mac);
			/* BlueZ names a device it has no name for after its address ("AA-BB-.."): most are
			 * Bluetooth LE advertisers (phones, watches, trackers) that never send one */
			char dash[24];
			snprintf(dash, sizeof dash, "%s", mac);
			for (char *c = dash; *c; c++) if (*c == ':') *c = '-';
			d->named = nm[0] && strcmp(nm, mac) && strcmp(nm, dash);
			d->seen = 1;
		}
		if (tag == T_BTPAIRED) d->paired = 1;
		if (tag == T_BTCONN) d->connected = 1;
	}
	if (tag == T_BTDEV) {   /* drop devices that went away */
		int j = 0;
		for (int i = 0; i < bt.ndev; i++) if (bt.dev[i].seen) bt.dev[j++] = bt.dev[i];
		bt.ndev = j;
		/* paired/connected lists follow the device list */
		run(bt_cb, T_BTPAIRED, 0, 0, "bluetoothctl", "devices", "Paired", NULL);
		run(bt_cb, T_BTCONN, 0, 0, "bluetoothctl", "devices", "Connected", NULL);
	}
	qsort(bt.dev, bt.ndev, sizeof bt.dev[0], bt_cmp);
	btdev *s = bt_find(bsel.mac);
	if (s) bsel = *s;
}

static void bt_refresh(void)
{
	if (!job_running(T_BTSHOW)) run(bt_cb, T_BTSHOW, 0, 0, "bluetoothctl", "show", NULL);
	if (!job_running(T_BTDEV)) run(bt_cb, T_BTDEV, 0, 0, "bluetoothctl", "devices", NULL);
}

static void btact_done(int tag, int arg, int status, char *out)
{
	(void)tag;
	char l[200];
	last_line(out, l, sizeof l);
	bt.busy = 0;
	static const char *what[] = { "Done", "Connected", "Disconnected", "Device removed", "Paired and connected", "Bluetooth on", "Bluetooth off" };
	if (status) snprintf(bt.status, sizeof bt.status, "Failed: %s", l[0] ? l : "error");
	else snprintf(bt.status, sizeof bt.status, "%s", what[arg >= 0 && arg < 7 ? arg : 0]);
	if (!status && arg == 3 && PAGE == PG_BT_DEV) pop_page();
	bt_refresh();
	/* the status bar's Bluetooth icon (on / connected / off) follows at once */
	run(NULL, 0, 0, 0, "sxmo_hook_statusbar.sh", "bluetooth", NULL);
}

static void btscan_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status; (void)out;
	bt.scanning = 0;
	bt_refresh();
}

/* ================= sound ================= */
static int pct_of(const char *s)
{
	const char *p = strchr(s, '%');
	if (!p) return -1;
	const char *q = p;
	while (q > s && isdigit((unsigned char)q[-1])) q--;
	return q < p ? atoi(q) : -1;
}

static void snd_cb(int tag, int arg, int status, char *out)
{
	(void)status;
	switch (tag) {
	case T_SVOL:
		if (arg == 0 && !co[CO_VOL].busy) snd.vol = pct_of(out);
		if (arg == 1 && !co[CO_MIC].busy) snd.mic_vol = pct_of(out);
		break;
	case T_SMUTE:
		if (arg == 0) snd.mute = strstr(out, "yes") != NULL;
		else snd.mic_mute = strstr(out, "yes") != NULL;
		break;
	case T_SINKS: {
		/* first line: default sink name; then `pactl list sinks` */
		char *save, *line, defname[160] = "", name[160] = "", aport[96] = "";
		struct { char id[96], desc[96], av[32]; } ports[8];
		int np = 0, in_ports = 0, first = 1, mine = 0;
		snd.sink_desc[0] = snd.port_desc[0] = snd.port_avail[0] = 0;
		for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			if (first) { snprintf(defname, sizeof defname, "%s", line); trim(defname); first = 0; continue; }
			char t[256];
			snprintf(t, sizeof t, "%s", line);
			trim(t);
			if (!strncmp(line, "Sink #", 6)) { name[0] = 0; in_ports = 0; mine = 0; continue; }
			if (!strncmp(t, "Name: ", 6)) { snprintf(name, sizeof name, "%s", t + 6); mine = !strcmp(name, defname); }
			else if (!strncmp(t, "Description: ", 13) && mine) snprintf(snd.sink_desc, sizeof snd.sink_desc, "%s", t + 13);
			else if (!strncmp(t, "Ports:", 6)) in_ports = 1;
			else if (!strncmp(t, "Active Port: ", 13)) { in_ports = 0; if (mine) snprintf(aport, sizeof aport, "%s", t + 13); }
			else if (in_ports && mine && line[0] == '\t' && line[1] == '\t' && line[2] != '\t') {
				char *c = strstr(t, ": ");
				if (!c) continue;
				*c = 0;
				char *d = c + 2, *paren = strstr(d, " (");
				char pd[128];
				snprintf(pd, sizeof pd, "%.*s", paren ? (int)(paren - d) : (int)strlen(d), d);
				const char *av = strstr(d, "not available") ? "not plugged in" : strstr(d, "availability unknown") ? "" : strstr(d, "available") ? "plugged in" : "";
				if (np < 8) {
					snprintf(ports[np].id, sizeof ports[0].id, "%s", t);
					snprintf(ports[np].desc, sizeof ports[0].desc, "%s", pd);
					snprintf(ports[np].av, sizeof ports[0].av, "%s", av);
					np++;
				}
			}
		}
		for (int i = 0; i < np; i++)
			if (!strcmp(ports[i].id, aport) || (i == 0 && !aport[0])) {
				snprintf(snd.port_desc, sizeof snd.port_desc, "%s", ports[i].desc);
				snprintf(snd.port_avail, sizeof snd.port_avail, "%s", ports[i].av);
			}
		break;
	}
	case T_SRC: {
		/* first line: default source; then `pactl list short sources` */
		char *save, *line, def[160] = "";
		int first = 1, real = 0;
		for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			if (first) { snprintf(def, sizeof def, "%s", line); trim(def); first = 0; continue; }
			char *f[3], *s2;
			f[0] = strtok_r(line, "\t", &s2); f[1] = strtok_r(NULL, "\t", &s2);
			if (f[1] && !strstr(f[1], ".monitor")) real++;
		}
		snd.have_mic = real > 0 && !strstr(def, ".monitor");
		snprintf(snd.src_desc, sizeof snd.src_desc, "%s", def);
		if (snd.have_mic) {
			run(snd_cb, T_SVOL, 1, 0, "pactl", "get-source-volume", "@DEFAULT_SOURCE@", NULL);
			run(snd_cb, T_SMUTE, 1, 0, "pactl", "get-source-mute", "@DEFAULT_SOURCE@", NULL);
		}
		break;
	}
	}
}

static void vol_done(int tag, int arg, int status, char *out)
{
	(void)tag;
	co[arg].busy = 0;
	if (status) { char l[120]; last_line(out, l, sizeof l); snprintf(snd.status, sizeof snd.status, "pactl: %s", l); }
	co_kick(arg);
}

static void smute_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)status; (void)out;
	if (arg == 0) run(snd_cb, T_SMUTE, 0, 0, "pactl", "get-sink-mute", "@DEFAULT_SINK@", NULL);
	else run(snd_cb, T_SMUTE, 1, 0, "pactl", "get-source-mute", "@DEFAULT_SOURCE@", NULL);
}

static void snd_refresh(void)
{
	run(snd_cb, T_SVOL, 0, 0, "pactl", "get-sink-volume", "@DEFAULT_SINK@", NULL);
	run(snd_cb, T_SMUTE, 0, 0, "pactl", "get-sink-mute", "@DEFAULT_SINK@", NULL);
	run_sh(snd_cb, T_SINKS, 0, 0, "pactl get-default-sink; LC_ALL=C pactl list sinks", NULL);
	run_sh(snd_cb, T_SRC, 0, 0, "pactl get-default-source; pactl list short sources", NULL);
}

/* ================= power ================= */
/* battery and charger: MILUX_BATTERY / MILUX_CHARGER from device.conf, else the first power supply of type
 * Battery / USB or Mains. Battery power meter: MILUX_POWER_METER, a directory holding hwmonN/power1_input
 * (unset: none, the battery's own power_now/current_now is used) */
static void find_power(void)
{
	milux_sysfs_dev("power_supply", "MILUX_BATTERY", "Battery", NULL, bat_dir, sizeof bat_dir);
	milux_sysfs_dev("power_supply", "MILUX_CHARGER", "USB", "Mains", chg_dir, sizeof chg_dir);
	ina_path[0] = 0;
	char base[PATH_MAX - 64];
	if (!milux_conf("MILUX_POWER_METER", base, sizeof base)) return;
	DIR *d = opendir(base);
	if (d) {
		struct dirent *e;
		while ((e = readdir(d))) {
			if (strncmp(e->d_name, "hwmon", 5)) continue;
			snprintf(ina_path, sizeof ina_path, "%s/%s/power1_input", base, e->d_name);
			break;
		}
		closedir(d);
	}
}

static long long bat_ll(const char *f, long long def)
{
	char p[PATH_MAX + 64];
	if (!bat_dir[0]) return def;
	snprintf(p, sizeof p, "%s/%s", bat_dir, f);
	return read_ll(p, def);
}

static void bat_str(const char *f, char *out, size_t n)
{
	char p[PATH_MAX + 64];
	out[0] = 0;
	if (!bat_dir[0]) return;
	snprintf(p, sizeof p, "%s/%s", bat_dir, f);
	read_line(p, out, n);
}

static void read_profile(void)
{
	read_line("/etc/tuned/active_profile", profile, sizeof profile);
	trim(profile);
}

static void prof_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	profile_busy = 0;
	if (status) { char l[160]; last_line(out, l, sizeof l); snprintf(pwr_status, sizeof pwr_status, "tuned-adm failed: %s", l[0] ? l : "error"); }
	else pwr_status[0] = 0;
	read_profile();
}

/* ================= date & time ================= */
/* The time zone is /etc/localtime (a link into /usr/share/zoneinfo), set with timedatectl: polkit lets wheel users of
 * the local active session do it (50-milux-timezone.rules), sudo as a fallback. The zones are tzdb's zone1970.tab,
 * grouped by their first part (Asia, Europe, ...). */
#define TZ_MAX 400
static char tz_cur[64], tz_status[160], tz_zone[TZ_MAX][40];
static int tz_n, tz_reg, tz_busy;
static const char *const tz_regs[] = { "Africa", "America", "Antarctica", "Asia", "Atlantic", "Australia", "Europe", "Indian",
	"Pacific" };
#define TZ_NREG ((int)(sizeof tz_regs / sizeof tz_regs[0]))

static void read_tz(void)
{
	char l[PATH_MAX];
	ssize_t n = readlink("/etc/localtime", l, sizeof l - 1);
	tz_cur[0] = 0;
	if (n > 0) {
		l[n] = 0;
		const char *z = strstr(l, "zoneinfo/");
		snprintf(tz_cur, sizeof tz_cur, "%s", z ? z + 9 : l);
	}
	if (!tz_cur[0]) snprintf(tz_cur, sizeof tz_cur, "UTC");
}

static int tz_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void load_zones(void)
{
	if (tz_n) return;
	FILE *f = fopen("/usr/share/zoneinfo/zone1970.tab", "re");
	char line[512];
	if (!f) return;
	while (tz_n < TZ_MAX && fgets(line, sizeof line, f)) {
		if (line[0] == '#') continue;
		char *z = strchr(line, '\t');                  /* country codes, coordinates, zone[, comment] */
		if (z) z = strchr(z + 1, '\t');
		if (!z) continue;
		z++;
		z[strcspn(z, "\t\n")] = 0;
		if (z[0] && strlen(z) < sizeof tz_zone[0]) snprintf(tz_zone[tz_n++], sizeof tz_zone[0], "%s", z);
	}
	fclose(f);
	qsort(tz_zone, tz_n, sizeof tz_zone[0], tz_cmp);
}

/* "America/Argentina/Buenos_Aires" -> "Argentina / Buenos Aires" */
static void tz_city(const char *z, char *out, size_t n)
{
	const char *c = strchr(z, '/');
	snprintf(out, n, "%s", c ? c + 1 : z);
	for (char *p = out; *p; p++) if (*p == '_') *p = ' ';
	char *sl = strchr(out, '/');
	if (sl && strlen(out) + 3 < n) { memmove(sl + 3, sl + 1, strlen(sl + 1) + 1); sl[0] = ' '; sl[1] = '/'; sl[2] = ' '; }
}

static void tz_now(char *out, size_t n)
{
	time_t t = time(NULL);
	struct tm tm;
	setenv("TZ", ":/etc/localtime", 1);            /* musl keeps the first zone it loaded: read it again */
	tzset();
	unsetenv("TZ");
	localtime_r(&t, &tm);
	strftime(out, n, "%A %e %B %Y, %H:%M %Z", &tm);
}

static void tz_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	tz_busy = 0;
	if (status) { char l[160]; last_line(out, l, sizeof l); snprintf(tz_status, sizeof tz_status, "Couldn’t set the time zone: %s", l[0] ? l : "error"); }
	else {
		tz_status[0] = 0;
		/* running programs keep the zone they started with: the home screen's clock is restarted */
		run_sh(NULL, T_TZ, 0, 0, "command -v superctl >/dev/null && superctl restart milux_home >/dev/null 2>&1", NULL);
	}
	read_tz();
}

/* ================= about ================= */
static void load_logo(void)
{
	if (logo_tried) return;
	logo_tried = 1;
	int w, h, n;
	uint8_t *img = stbi_load(LOGO_PATH, &w, &h, &n, 3);
	if (!img) return;
	/* crop to the drawing (non-white pixels) plus a margin */
	int x0 = w, y0 = h, x1 = -1, y1 = -1;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			const uint8_t *p = img + ((size_t)y * w + x) * 3;
			if (p[0] + p[1] + p[2] < 600) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
		}
	if (x1 < 0) { x0 = y0 = 0; x1 = w - 1; y1 = h - 1; }
	int m = (x1 - x0) / 40;
	x0 = x0 - m < 0 ? 0 : x0 - m; y0 = y0 - m < 0 ? 0 : y0 - m;
	x1 = x1 + m >= w ? w - 1 : x1 + m; y1 = y1 + m >= h ? h - 1 : y1 + m;
	int cw = x1 - x0 + 1, ch = y1 - y0 + 1;
	logo = malloc((size_t)cw * ch * 4);
	if (logo) {
		for (int y = 0; y < ch; y++)
			for (int x = 0; x < cw; x++) {
				const uint8_t *p = img + ((size_t)(y + y0) * w + x + x0) * 3;
				logo[y * cw + x] = 0xff000000u | p[0] << 16 | p[1] << 8 | p[2];
			}
		logo_w = cw; logo_h = ch;
	}
	stbi_image_free(img);
}

/* ================= PIN & encryption =================
 * The PIN is the login password and, once the home is encrypted, the fscrypt passphrase too. Changes go through
 * milux-pinctl (root, socket-activated at /run/milux-pinctl.sock): it checks the current PIN, re-wraps the fscrypt
 * protector and sets the password together. The PIN never appears on a command line: the request is written to
 * the socket by a forked child of this process. */
#define PIN_MIN 4
#define PIN_MAX 16
#define SEC_MAX 64
/* PM_INIT: the first secret of a fresh image (no old one; milux-pinctl INIT2). PM_FILES: the current secret, to turn
 * on file encryption (milux-pinctl FILES -> milux-encrypt-files). PM_SETUP: the old whole-home encryption (CLI). */
enum { PM_CHANGE, PM_SETUP, PM_INIT, PM_FILES };
enum { PS_CUR, PS_NEW, PS_CONFIRM, PS_WORKING, PS_DONE };
/* lock types (milux-pinctl / milux-lock): the strings are what milux-pinctl stores */
enum { ET_PIN, ET_PATTERN, ET_PASSWORD };
static const char *const et_name[3] = { "pin", "pattern", "password" };
static const char *const et_label[3] = { "PIN", "Pattern", "Password" };
static const char *const et_note[3] = {
	"4–16 digits · quick; short PINs are the easiest to guess if someone copies the storage",
	"Connect 4 or more dots · quick; only about 390,000 patterns exist, as weak as a 6-digit PIN",
	"Letters, digits and symbols · the strongest; recommended when your files are encrypted" };
static struct {
	int known, encrypted, lock_on, mode, stage, err, pinset, grace;     /* pinset: 0 while the image's first PIN is unset */
	int type, ntype, etype, unlocked;                             /* current type, chosen type, type being entered */
	char setup[16], files[16], cur[SEC_MAX + 1], nw[SEC_MAX + 1], entry[SEC_MAX + 1], msg[240];
	char rec[40];                                                 /* the recovery passphrase, shown once */
} pn;
static char pin_req[320];
static int pat_drag;                                              /* drawing a pattern on PG_PINPAD */

static void pinctl_child(void)
{
	char b[512];
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "/run/milux-pinctl.sock");
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		explicit_bzero(pin_req, sizeof pin_req);
		puts("ERR fail The PIN service (milux-pinctl.socket) is not running");
		return;
	}
	size_t n = strlen(pin_req);
	if (write(fd, pin_req, n) != (ssize_t)n) { explicit_bzero(pin_req, sizeof pin_req); puts("ERR fail send"); return; }
	explicit_bzero(pin_req, sizeof pin_req);
	shutdown(fd, SHUT_WR);
	ssize_t r, k = 0;
	while (k < (ssize_t)sizeof b - 1 && (r = read(fd, b + k, sizeof b - 1 - k)) > 0) k += r;
	b[k > 0 ? k : 0] = 0;
	fputs(k > 0 ? b : "ERR fail no reply\n", stdout);
	fflush(stdout);
}

/* forked function with its stdout collected like a command's (the request stays out of argv) */
static int spawn_fn_out(job_cb cb, int tag, int arg, void (*fn)(void))
{
	int slot = -1;
	for (int i = 0; i < NJOB; i++) if (jobs[i].pid <= 0) { slot = i; break; }
	if (slot < 0) return 0;
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0) return 0;
	pid_t pid = fork();
	if (pid < 0) { close(p[0]); close(p[1]); return 0; }
	if (pid == 0) {
		child_reset();
		dup2(p[1], 1);
		fn();
		_exit(0);
	}
	close(p[1]);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	job *j = &jobs[slot];
	j->pid = pid; j->fd = p[0]; j->tag = tag; j->arg = arg; j->cb = cb; j->len = 0;
	j->cap = 4096; j->out = malloc(j->cap);
	if (j->out) j->out[0] = 0;
	return 1;
}

static void pin_lock_conf(char *p, size_t n)
{
	const char *xc = getenv("XDG_CONFIG_HOME");
	if (xc && *xc) snprintf(p, n, "%s/milux/lock.conf", xc);
	else snprintf(p, n, "%s/.config/milux/lock.conf", homedir);
}

/* "Lock after": seconds the screen may be off before the lock comes up (lock.conf grace=, read by milux-lockctl) */
static const int la_sec[] = { 0, 5, 30, 60, 300 };
static const char *const la_label[] = { "Immediately", "After 5 seconds", "After 30 seconds", "After 1 minute", "After 5 minutes" };
#define LA_N 5

static void lock_after_set(int i)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8];
	if (i < 0 || i >= LA_N) return;
	pin_lock_conf(p, sizeof p);
	snprintf(tmp, sizeof tmp, "%s.new", p);
	FILE *f = fopen(tmp, "we");
	if (!f) return;
	fprintf(f, "# MiLux PIN lock: seconds the screen may be off before the lock comes up again (0 = immediately)\ngrace=%d\n", la_sec[i]);
	if (fclose(f) == 0) rename(tmp, p); else unlink(tmp);
	pn.grace = la_sec[i];
}

static int et_of(const char *t) { return !strcmp(t, "pattern") ? ET_PATTERN : !strcmp(t, "password") ? ET_PASSWORD : ET_PIN; }

static void pinst_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status;
	int e = 0, ps = 1, ul = 0;             /* older milux-pinctl: no pinset field, a PIN is set */
	char st[16] = "", ty[16] = "pin", fi[16] = "off";
	if (sscanf(out, "OK encrypted=%d setup=%15s pinset=%d type=%15s files=%15s unlocked=%d", &e, st, &ps, ty, fi, &ul) >= 2) {
		pn.encrypted = e; snprintf(pn.setup, sizeof pn.setup, "%s", st); pn.known = 1; pn.pinset = ps;
		pn.type = et_of(ty); snprintf(pn.files, sizeof pn.files, "%s", fi); pn.unlocked = ul;
	}
	else { pn.known = -1; snprintf(pn.msg, sizeof pn.msg, "%s", out); pn.msg[strcspn(pn.msg, "\n")] = 0; }
}

static void pin_refresh(void)
{
	char p[PATH_MAX];
	pin_lock_conf(p, sizeof p);
	pn.lock_on = access(p, F_OK) == 0;
	pn.grace = 30;                          /* milux-lockctl's default when lock.conf has no grace= line */
	FILE *lf = fopen(p, "re");
	if (lf) {
		char ln[128];
		while (fgets(ln, sizeof ln, lf)) if (!strncmp(ln, "grace=", 6)) pn.grace = atoi(ln + 6);
		fclose(lf);
	}
	if (job_running(T_PINST)) return;
	snprintf(pin_req, sizeof pin_req, "STATUS\n");
	spawn_fn_out(pinst_done, T_PINST, 0, pinctl_child);
}

static void pin_wipe(void)
{
	pat_drag = 0;
	explicit_bzero(pn.cur, sizeof pn.cur);
	explicit_bzero(pn.nw, sizeof pn.nw);
	explicit_bzero(pn.entry, sizeof pn.entry);
}

static void pinreq_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)status;
	out[strcspn(out, "\n")] = 0;
	pn.err = 0;
	if (!strncmp(out, "OK", 2) && arg == PM_FILES) {
		/* "OK <recovery passphrase>": shown once on the Protect your files page */
		snprintf(pn.rec, sizeof pn.rec, "%s", out[2] == ' ' ? out + 3 : "");
		explicit_bzero(out, strlen(out));
		snprintf(pn.files, sizeof pn.files, "running");
		pn.stage = PS_DONE;
		pn.msg[0] = 0;
		pin_refresh();
		if (PAGE == PG_PINPAD) pop_page();
		return;
	}
	if (!strncmp(out, "OK", 2)) {
		pn.stage = PS_DONE;
		if (arg == PM_CHANGE || arg == PM_INIT) pn.type = pn.ntype;
		snprintf(pn.msg, sizeof pn.msg, "%s", arg == PM_SETUP ?
			"Encryption has started. Your session closes in a moment; the files are copied into an encrypted folder "
			"(a few minutes), then the PIN screen appears: enter your new PIN." : arg == PM_INIT ?
			(pn.ntype == ET_PIN ? "Your PIN is set. It unlocks the lock screen and is your password for sudo." :
			 pn.ntype == ET_PATTERN ? "Your pattern is set. It unlocks the lock screen; for sudo type its dots as digits "
				"(1 2 3 / 4 5 6 / 7 8 9, top left first)." :
			 "Your password is set. It unlocks the lock screen and is your password for sudo.") :
			pn.encrypted ? "Changed. It unlocks the lock screen and your encrypted files." : "Changed.");
		if (arg == PM_INIT) pn.pinset = 1;
		pin_refresh();
		return;
	}
	const char *m = out;
	if (!strncmp(m, "ERR ", 4)) m += 4;
	if (!strncmp(m, "wrong", 5)) {
		pn.stage = PS_CUR; pn.err = 1; pn.etype = pn.type;
		snprintf(pn.msg, sizeof pn.msg, "%s", pn.type == ET_PATTERN ? "Wrong pattern" : pn.type == ET_PASSWORD ? "Wrong password" : "Wrong PIN");
	} else if (!strncmp(m, "lockout", 7)) {
		pn.stage = PS_CUR; pn.err = 1; pn.etype = pn.type;
		long s = atol(m + 7);
		snprintf(pn.msg, sizeof pn.msg, "Too many attempts. Try again in %ld s", s < 1 ? 1 : s);
	} else {
		const char *sp = strchr(m, ' ');
		pn.stage = arg == PM_CHANGE || arg == PM_FILES ? PS_CUR : PS_NEW; pn.err = 1;
		pn.etype = pn.stage == PS_CUR ? pn.type : pn.ntype;
		snprintf(pn.msg, sizeof pn.msg, "%s", sp ? sp + 1 : m);
	}
}

static void pin_start(int mode, int ntype)
{
	pin_wipe();
	pn.mode = mode;
	pn.ntype = ntype;
	pn.stage = mode == PM_CHANGE || mode == PM_FILES ? PS_CUR : PS_NEW;
	pn.etype = pn.stage == PS_CUR ? pn.type : ntype;
	pn.err = 0; pn.msg[0] = 0;
	pw_show = 0;
	push_page(PG_PINPAD);
}

static void hexcat(char *d, size_t n, const char *s)
{
	static const char hx[] = "0123456789abcdef";
	size_t k = strlen(d);
	for (const unsigned char *c = (const unsigned char *)s; *c && k + 3 < n; c++) { d[k++] = hx[*c >> 4]; d[k++] = hx[*c & 15]; }
	d[k] = 0;
}

static void pin_send(void)
{
	pin_wipe();
	pn.stage = PS_WORKING;
	field_focus = 0; ti_update();
	if (!spawn_fn_out(pinreq_done, T_PINREQ, pn.mode, pinctl_child)) {
		explicit_bzero(pin_req, sizeof pin_req);
		pn.stage = pn.mode == PM_CHANGE || pn.mode == PM_FILES ? PS_CUR : PS_NEW; pn.err = 1;
		pn.etype = pn.stage == PS_CUR ? pn.type : pn.ntype;
		snprintf(pn.msg, sizeof pn.msg, "Could not start the request");
	}
	explicit_bzero(pin_req, sizeof pin_req);     /* the child has its own copy */
}

static void pin_submit(void)
{
	size_t n = strlen(pn.entry);
	if (n < 4) {
		pn.err = 1;
		snprintf(pn.msg, sizeof pn.msg, "%s", pn.etype == ET_PATTERN ? "Connect at least 4 dots" :
			pn.etype == ET_PASSWORD ? "The password needs at least 4 characters" : "The PIN has 4 to 16 digits");
		explicit_bzero(pn.entry, sizeof pn.entry);
		return;
	}
	if (pn.etype == ET_PASSWORD && (pn.entry[0] == ' ' || pn.entry[n - 1] == ' ') && pn.stage != PS_CUR) {
		pn.err = 1; snprintf(pn.msg, sizeof pn.msg, "No spaces at the start or the end, please");
		return;
	}
	pn.err = 0; pn.msg[0] = 0;
	switch (pn.stage) {
	case PS_CUR:
		snprintf(pn.cur, sizeof pn.cur, "%s", pn.entry);
		if (pn.mode == PM_FILES) {
			snprintf(pin_req, sizeof pin_req, "FILES ");
			hexcat(pin_req, sizeof pin_req, pn.cur);
			strcat(pin_req, "\n");
			pin_send();
			break;
		}
		pn.stage = PS_NEW;
		pn.etype = pn.ntype;
		break;
	case PS_NEW:
		snprintf(pn.nw, sizeof pn.nw, "%s", pn.entry);
		pn.stage = PS_CONFIRM;
		break;
	case PS_CONFIRM:
		if (strcmp(pn.entry, pn.nw)) {
			pn.stage = PS_NEW; pn.err = 1;
			snprintf(pn.msg, sizeof pn.msg, "%s", pn.etype == ET_PATTERN ? "The patterns did not match. Draw a new one again." :
				pn.etype == ET_PASSWORD ? "The passwords did not match. Choose a new one again." :
				"The PINs did not match. Choose a new PIN again.");
			explicit_bzero(pn.nw, sizeof pn.nw);
			break;
		}
		if (pn.mode == PM_SETUP) snprintf(pin_req, sizeof pin_req, "SETUP %s\n", pn.nw);
		else if (pn.mode == PM_INIT) {
			snprintf(pin_req, sizeof pin_req, "INIT2 %s ", et_name[pn.ntype]);
			hexcat(pin_req, sizeof pin_req, pn.nw);
			strcat(pin_req, "\n");
		} else {
			snprintf(pin_req, sizeof pin_req, "SET %s ", et_name[pn.ntype]);
			hexcat(pin_req, sizeof pin_req, pn.cur);
			strcat(pin_req, " ");
			hexcat(pin_req, sizeof pin_req, pn.nw);
			strcat(pin_req, "\n");
		}
		pin_send();
		break;
	}
	explicit_bzero(pn.entry, sizeof pn.entry);
}

static void pin_key(int k)
{
	if (pn.stage == PS_WORKING) return;
	if (pn.etype != ET_PIN && pn.stage != PS_DONE) { if (k == 11) pin_submit(); return; }
	if (pn.stage == PS_DONE) { if (k == 11) pop_page(); return; }
	size_t n = strlen(pn.entry);
	static const char kc[12] = { '1', '2', '3', '4', '5', '6', '7', '8', '9', '<', '0', '>' };
	char c = kc[k];
	if (c >= '0' && c <= '9') { if (n < PIN_MAX && n < sizeof pn.entry - 1) { pn.entry[n] = c; pn.entry[n + 1] = 0; } if (!pn.err) pn.msg[0] = 0; }
	else if (c == '<') { if (n) pn.entry[n - 1] = 0; }
	else pin_submit();
}

static void lockset_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)out;
	if (status) snprintf(pn.msg, sizeof pn.msg, "milux-lockctl failed (%d)", status);
	pin_refresh();
}

/* ================= privacy & location ================= */
static void milux_cfg_path(const char *f, char *p, size_t n)   /* ~/.config/milux/<f> */
{
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && *x) snprintf(p, n, "%s/milux/%s", x, f);
	else snprintf(p, n, "%s/.config/milux/%s", homedir, f);
}

static void loc_read(void)
{
	char p[PATH_MAX], b[16];
	milux_cfg_path("location", p, sizeof p);
	read_line(p, b, sizeof b);
	loc.on = !strcmp(b, "on");
	milux_cfg_path("weather", p, sizeof p);
	loc.have = 0; loc.place[0] = 0;
	FILE *f = fopen(p, "re");
	if (!f) return;
	char line[256];
	int got = 0;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (!strncmp(line, "city=", 5)) snprintf(loc.place, sizeof loc.place, "%s", line + 5);
		else if (!strncmp(line, "lat=", 4)) { loc.lat = strtod(line + 4, NULL); got |= 1; }
		else if (!strncmp(line, "lon=", 4)) { loc.lon = strtod(line + 4, NULL); got |= 2; }
	}
	fclose(f);
	loc.have = got == 3;
}

static void locset_done(int tag, int arg, int status, char *out) { (void)tag; (void)arg; (void)status; (void)out; dirty = 1; }

static void loc_set(int on)
{
	char p[PATH_MAX];
	milux_cfg_path("location", p, sizeof p);
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", p);
	char *sl = strrchr(dir, '/');
	if (sl) { *sl = 0; mkdirs(dir); }
	FILE *f = fopen(p, "we");
	if (f) { fprintf(f, "%s\n", on ? "on" : "off"); fclose(f); }
	loc.on = on;
	/* the agent: started detached (it outlives Settings), stopped by its exe path (the name "agent" is generic);
	 * off also forgets the position the home screen cached */
	if (on) run_sh(locset_done, T_LOCSET, 0, 0,
		"for p in $(pidof agent); do [ \"$(readlink /proc/$p/exe)\" = \"$1\" ] && exit 0; done; "
		"[ -x \"$1\" ] && setsid -f \"$1\" </dev/null >/dev/null 2>&1", GEO_AGENT, NULL);
	else run_sh(locset_done, T_LOCSET, 0, 0,
		"for p in $(pidof agent); do [ \"$(readlink /proc/$p/exe)\" = \"$1\" ] && kill $p; done; "
		"rm -f \"${XDG_CACHE_HOME:-$HOME/.cache}/milux/location\"; exit 0", GEO_AGENT, NULL);
}

/* minimal JSON field reads from Open-Meteo's geocoding answer (first result only) */
static int json_num(const char *s, const char *key, double *v)
{
	char k[48];
	snprintf(k, sizeof k, "\"%s\":", key);
	const char *q = strstr(s, k);
	if (!q) return 0;
	*v = strtod(q + strlen(k), NULL);
	return 1;
}
static void json_str(const char *s, const char *key, char *out, size_t n)
{
	char k[48];
	snprintf(k, sizeof k, "\"%s\":\"", key);
	const char *q = strstr(s, k);
	out[0] = 0;
	if (!q) return;
	q += strlen(k);
	size_t i = 0;
	while (*q && *q != '"' && i + 1 < n) { if (*q == '\\' && q[1]) q++; out[i++] = *q++; }
	out[i] = 0;
}

static void geo_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	const char *r = out ? strstr(out, "\"results\"") : NULL;
	double lat, lon;
	if (status != 0 || !out) { snprintf(loc.status, sizeof loc.status, "Couldn’t reach Open-Meteo. Check the Wi‑Fi connection."); dirty = 1; return; }
	if (!r || !json_num(r, "latitude", &lat) || !json_num(r, "longitude", &lon)) {
		snprintf(loc.status, sizeof loc.status, "No place called “%s” was found.", cityq); dirty = 1; return;
	}
	char name[96], adm[96], ctry[96], place[160], p[PATH_MAX];
	json_str(r, "name", name, sizeof name);
	json_str(r, "admin1", adm, sizeof adm);
	json_str(r, "country", ctry, sizeof ctry);
	snprintf(place, sizeof place, "%s%s%s", name[0] ? name : cityq, ctry[0] ? ", " : "", ctry[0] ? ctry : adm);
	milux_cfg_path("weather", p, sizeof p);
	char tmp[PATH_MAX + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "we");
	if (f) {
		fprintf(f, "# MiLux weather place (Settings → Privacy & location)\ncity=%s\nlat=%.4f\nlon=%.4f\n", place, lat, lon);
		fclose(f);
		rename(tmp, p);
	}
	loc_read();
	cityq[0] = 0;
	snprintf(loc.status, sizeof loc.status, "Weather is now shown for %s.", place);
	dirty = 1;
}

static void geo_lookup(void)
{
	if (!cityq[0] || job_running(T_GEO)) return;
	snprintf(loc.status, sizeof loc.status, "Looking up “%s”…", cityq);
	static char q[128];
	snprintf(q, sizeof q, "name=%s", cityq);
	run(geo_done, T_GEO, 0, 0, "curl", "-sf", "--max-time", "15", "-G", "https://geocoding-api.open-meteo.com/v1/search",
		"--data-urlencode", q, "-d", "count=1", "-d", "language=en", "-d", "format=json", NULL);
}

/* ================= airplane mode ================= */
/* ~/.config/milux/airplane exists while airplane mode is on and holds the radios' states from before (wifi=enabled|
 * disabled, bt=on|off): off restores exactly those. Wi-Fi through NetworkManager, Bluetooth through bluetoothctl, both
 * allowed to the local session without root. Turning a radio back on by hand while it is on is fine (as on Android). */
static int air_on, air_busy;

static void air_read(void)
{
	char p[PATH_MAX];
	milux_cfg_path("airplane", p, sizeof p);
	air_on = access(p, F_OK) == 0;
}

static void air_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status; (void)out;
	air_busy = 0;
	air_read();
	refresh_page(PAGE);
}

static void air_set(int on)
{
	char p[PATH_MAX], d[PATH_MAX];
	if (air_busy) return;
	milux_cfg_path("", d, sizeof d);
	mkdirs(d);
	milux_cfg_path("airplane", p, sizeof p);
	air_busy = 1;
	air_on = on;
	if (on) run_sh(air_done, T_AIR, 1, J_ERR,
		"w=$(nmcli -t radio wifi 2>/dev/null); b=off; timeout 5 bluetoothctl show 2>/dev/null | grep -q 'Powered: yes' && b=on; "
		"printf 'wifi=%s\\nbt=%s\\n' \"${w:-enabled}\" \"$b\" > \"$1\"; nmcli radio wifi off; "
		"[ $b = on ] && timeout 10 bluetoothctl power off >/dev/null; exit 0", p, NULL);
	else run_sh(air_done, T_AIR, 0, J_ERR,
		"w=$(sed -n 's/^wifi=//p' \"$1\" 2>/dev/null); b=$(sed -n 's/^bt=//p' \"$1\" 2>/dev/null); rm -f \"$1\"; "
		"[ \"$w\" != disabled ] && nmcli radio wifi on; "
		"[ \"$b\" = on ] && { rfkill unblock bluetooth 2>/dev/null; timeout 10 bluetoothctl power on >/dev/null; }; exit 0", p, NULL);
}

/* ================= sensors off ================= */
/* milux-sensors (this package): "off" closes the cameras and the microphone at the device level (milux-sensors-root
 * through polkit-allowed units), stops the location agent, auto-rotate and automatic brightness; with full privacy
 * (~/.config/milux/sensors-full) also the radios (as airplane mode, ~/.config/milux/airplane) and the FM radio. "on"
 * puts back exactly what it turned off. ~/.config/milux/sensors-off exists while the sensors are off. The quick
 * settings tile runs the same command. */
static int sens_on, sens_busy, sens_full;
static char sens_msg[200];

static void sens_read(void)
{
	char p[PATH_MAX], b[16];
	milux_cfg_path("sensors-off", p, sizeof p);
	sens_on = access(p, F_OK) == 0;
	milux_cfg_path("sensors-full", p, sizeof p);
	read_line(p, b, sizeof b);
	sens_full = !strcmp(b, "on");
}

static void sens_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	sens_busy = 0;
	if (status) {
		char *l = strrchr(out, '\n');
		while (l && l > out && !l[1]) { *l = 0; l = strrchr(out, '\n'); }
		snprintf(sens_msg, sizeof sens_msg, "Could not switch: %s", l ? l + 1 : out[0] ? out : "milux-sensors failed");
	} else sens_msg[0] = 0;
	sens_read();
	refresh_page(PAGE);
}

static void sens_set(int on)                  /* on: the switch "Sensors off" on */
{
	if (sens_busy) return;
	sens_busy = 1;
	sens_on = on;
	sens_msg[0] = 0;
	run(sens_done, T_SENS, on, J_ERR, "milux-sensors", on ? "off" : "on", NULL);
}

static void sens_full_set(int on)
{
	char p[PATH_MAX], d[PATH_MAX];
	milux_cfg_path("", d, sizeof d);
	mkdirs(d);
	milux_cfg_path("sensors-full", p, sizeof p);
	FILE *f = fopen(p, "we");
	if (f) { fputs(on ? "on\n" : "off\n", f); fclose(f); }
	sens_full = on;
	dirty = 1;
}

static const char *sens_sub(void)
{
	if (sens_on) return sens_full ? "Cameras, microphone, location, radios off" : "Cameras, microphone, location off";
	return sens_full ? "Turns sensors and radios off" : "Turns cameras, microphone, location off";
}

/* ================= remote access ================= */
/* SSH server: sshd.service, switched (and enabled / disabled for the next boots) by the oneshot units milux-ssh-on /
 * milux-ssh-off, which polkit lets wheel users of the local active session start (50-milux-settings.rules); no sudo.
 * Stay reachable: ~/.config/milux/reachable + the kernel wakelock milux_reachable (sxmo_wakelock.sh, Sxmo's doas rule),
 * taken again at login by sxmo_hook_start.sh: the tablet never suspends, so Wi-Fi stays up with the screen off (power
 * saving on the BCM4354 is off anyway: device-xiaomi-mocha's NetworkManager config). */
static struct { int active, enabled, busy, reach, lock, wd, usb, pw, nkeys; char v4[64], v6[80], usb4[64], status[200], pwend[16], keymsg[200]; } ra = { .active = -1, .enabled = -1, .wd = -1, .nkeys = -1 };

static void ra_cb(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status;
	ra.v4[0] = ra.v6[0] = ra.usb4[0] = 0;
	int v6tmp = 1;
	for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) {
		if (!strncmp(l, "ssh ", 4)) ra.active = !strcmp(l + 4, "active");
		else if (!strncmp(l, "en ", 3)) ra.enabled = !strcmp(l + 3, "enabled");
		else if (!strncmp(l, "wd ", 3)) ra.wd = !strcmp(l + 3, "active") ? 1 : !strcmp(l + 3, "inactive") || !strcmp(l + 3, "failed") ? 0 : -1;
		else if (!strncmp(l, "usb ", 4)) ra.usb = atoi(l + 4) == 1;
		else if (!strncmp(l, "pw ", 3)) {            /* "pw active 13:02:11": the password window, started at */
			char st[16] = "", t0[16] = "";
			int hh, mm, ss;
			sscanf(l + 3, "%15s %15s", st, t0);
			ra.pw = !strcmp(st, "active") || !strcmp(st, "activating");
			ra.pwend[0] = 0;
			if (ra.pw && sscanf(t0, "%d:%d:%d", &hh, &mm, &ss) == 3) {
				int e = (hh * 3600 + mm * 60 + ss + 600) % 86400;
				snprintf(ra.pwend, sizeof ra.pwend, "%02d:%02d", e / 3600, e / 60 % 60);
			}
		}
		else {
			char ifn[32], fam[16], addr[80];                 /* ip -o addr: "3: wlan0    inet 10.0.0.2/24 brd ... scope global ..." */
			if (sscanf(l, "%*s %31s %15s %79s", ifn, fam, addr) != 3) continue;
			char *sl = strchr(addr, '/');
			if (sl) *sl = 0;
			int wl = !strncmp(ifn, "wl", 2) || (wifi.dev[0] && !strcmp(ifn, wifi.dev));
			if (wl && !strcmp(fam, "inet") && !ra.v4[0]) snprintf(ra.v4, sizeof ra.v4, "%s", addr);
			else if (wl && !strcmp(fam, "inet6") && strstr(l, "scope global")) {
				int tmp = strstr(l, "temporary") != NULL;          /* the stable address, not a privacy one */
				if (!ra.v6[0] || (v6tmp && !tmp)) { snprintf(ra.v6, sizeof ra.v6, "%s", addr); v6tmp = tmp; }
			} else if (!strcmp(ifn, "usb0") && !strcmp(fam, "inet") && !ra.usb4[0]) snprintf(ra.usb4, sizeof ra.usb4, "%s", addr);
		}
	}
}

/* Stay reachable = WoWLAN while asleep (device package: mocha-wowlan, /etc/mocha/wowlan.conf + wowlan.conf.d/, last
 * WOWLAN= wins). ra.lock: the mocha-wowlan tooling exists (else the switch is off and greyed out). */
static void ra_read_reach(void)
{
	glob_t g;
	char line[256];
	int on = 0;
	ra.lock = access("/usr/sbin/mocha-wowlan", X_OK) == 0;
	const char *files[64];
	int n = 0;
	files[n++] = "/etc/mocha/wowlan.conf";
	if (glob("/etc/mocha/wowlan.conf.d/*.conf", 0, NULL, &g) == 0)
		for (size_t i = 0; i < g.gl_pathc && n < 64; i++) files[n++] = g.gl_pathv[i];
	for (int i = 0; i < n; i++) {
		FILE *f = fopen(files[i], "re");
		if (!f) continue;
		while (fgets(line, sizeof line, f))
			if (!strncmp(line, "WOWLAN=", 7)) on = atoi(line + 7) == 1;
		fclose(f);
	}
	if (n > 1) globfree(&g);
	ra.reach = ra.lock && on;
}

/* keys that may log in: the lines of ~/.ssh/authorized_keys that look like a public key */
static void ra_keys(void)
{
	char p[PATH_MAX], line[8192];
	snprintf(p, sizeof p, "%s/.ssh/authorized_keys", homedir);
	FILE *f = fopen(p, "re");
	ra.nkeys = 0;
	if (!f) return;
	while (fgets(line, sizeof line, f))
		if (strstr(line, "ssh-") || strstr(line, "ecdsa-") || strstr(line, "sk-")) ra.nkeys++;
	fclose(f);
}

static void ra_refresh(void)
{
	ra_read_reach();
	if (!job_running(T_RA))
		run_sh(ra_cb, T_RA, 0, 0, "echo \"ssh $(systemctl is-active sshd.service 2>/dev/null)\"; "
			"echo \"en $(systemctl is-enabled sshd.service 2>/dev/null)\"; "
			"echo \"wd $(systemctl is-active mocha-wifi-watchdog.service 2>/dev/null)\"; "
			"echo \"usb $(cat /sys/class/net/usb0/carrier 2>/dev/null)\"; "
			"echo \"pw $(systemctl is-active milux-ssh-password.service 2>/dev/null) "
			"$(systemctl show -P ExecMainStartTimestamp milux-ssh-password.service 2>/dev/null | cut -d' ' -f3)\"; "
			"ip -o addr show 2>/dev/null", NULL);
	ra_keys();
}

static void ssh_done(int tag, int arg, int status, char *out)
{
	(void)tag;
	ra.busy = 0;
	if (status) {
		char l[160];
		last_line(out, l, sizeof l);
		snprintf(ra.status, sizeof ra.status, "Couldn’t turn SSH %s: %s", arg ? "on" : "off", l[0] ? l : "error");
	} else ra.status[0] = 0;
	ra_refresh();
}

static void ssh_set(int on)
{
	if (ra.busy) return;
	ra.busy = 1;
	snprintf(ra.status, sizeof ra.status, "%s", on ? "Starting the SSH server…" : "Stopping the SSH server…");
	run(ssh_done, T_SSHSET, on, J_ERR, "systemctl", "start", on ? "milux-ssh-on.service" : "milux-ssh-off.service", NULL);
}

static void reach_done(int tag, int arg, int status, char *out) { (void)tag; (void)arg; (void)status; (void)out; ra_read_reach(); dirty = 1; }

/* milux-wowlan-on/-off (device package, polkit like the SSH units): WOWLAN=1/0 in wowlan.conf.d + arm/disarm now */
static void reach_set(int on)
{
	if (!ra.lock) return;
	ra.reach = on;
	run(reach_done, T_REACH, on, J_ERR, "systemctl", "start", on ? "milux-wowlan-on.service" : "milux-wowlan-off.service", NULL);
}

/* SSH password logins for 10 minutes (milux-ssh-password.service, polkit: start/stop): long enough for ssh-copy-id;
 * otherwise sshd only takes keys (milux-security's sshd_config.d/40-milux.conf) */
static void sshpw_done(int tag, int arg, int status, char *out)
{
	(void)tag;
	if (status) {
		char l[160];
		last_line(out, l, sizeof l);
		snprintf(ra.status, sizeof ra.status, "Couldn’t %s password login: %s", arg ? "allow" : "end", l[0] ? l : "error");
	} else ra.status[0] = 0;
	ra_refresh();
}

static void sshpw_set(int on)
{
	if (job_running(T_SSHPW)) return;
	run(sshpw_done, T_SSHPW, on, J_ERR, "systemctl", on ? "start" : "stop", "milux-ssh-password.service", NULL);
}

/* a public key from the clipboard (wl-paste) into ~/.ssh/authorized_keys: one line, a known key type, not there yet */
static void sshkey_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	char l[200];
	last_line(out, l, sizeof l);
	snprintf(ra.keymsg, sizeof ra.keymsg, "%s", l[0] ? l : status ? "Couldn’t add the key" : "Key added");
	ra_keys();
	dirty = 1;
}

static void sshkey_add(void)
{
	if (job_running(T_SSHKEY)) return;
	ra.keymsg[0] = 0;
	run_sh(sshkey_done, T_SSHKEY, 0, J_ERR,
		"set -f\n"
		"k=$(wl-paste -n 2>/dev/null | head -c 16384 | tr -d '\\r' | head -n 1 | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')\n"
		"case $k in \"ssh-ed25519 \"*|\"ssh-rsa \"*|\"ecdsa-sha2-\"*|\"sk-ssh-ed25519@openssh.com \"*|\"sk-ecdsa-sha2-\"*) ;;\n"
		"*) echo 'The clipboard holds no public key: copy the one line of your id_ed25519.pub'; exit 1 ;; esac\n"
		"if command -v ssh-keygen >/dev/null && ! printf '%s\\n' \"$k\" | ssh-keygen -l -f - >/dev/null 2>&1; then echo 'That is not a valid public key'; exit 1; fi\n"
		"umask 077; mkdir -p \"$HOME/.ssh\" && chmod 700 \"$HOME/.ssh\" || exit 1\n"
		"f=\"$HOME/.ssh/authorized_keys\"\n"
		"set -- $k\n"
		"if [ -f \"$f\" ] && grep -qF -- \"$2\" \"$f\"; then echo 'This key is already there'; exit 0; fi\n"
		"printf '%s\\n' \"$k\" >> \"$f\" && chmod 600 \"$f\" && echo \"Key added: ${3:-$1}\"\n", NULL);
}

/* ================= default apps ================= */
/* The .desktop files in ~/.local/share/applications and /usr/share/applications; a category's candidates are the apps
 * whose MimeType has its key type. The current default: xdg-mime query; setting one: xdg-mime default (writes
 * ~/.config/mimeapps.list) for every type of the category the app lists (all video/... for a video player). */
typedef struct { char id[96], name[96]; char *mime; int hide; } dapp;   /* hide: NoDisplay, only for the name */
static dapp *da;
static int nda, da_sel, da_busy;
static const struct { const char *label, *key, *types; } dacat[] = {
	{ "Web browser", "x-scheme-handler/https", "x-scheme-handler/http x-scheme-handler/https text/html application/xhtml+xml" },
	{ "Video player", "video/mp4", "video/" },
	{ "Image viewer", "image/jpeg", "image/" },
	{ "Music player", "audio/mpeg", "audio/" },
	{ "Text editor", "text/plain", "text/plain" } };
#define NDACAT ((int)(sizeof dacat / sizeof dacat[0]))
static char da_cur[NDACAT][96], da_status[200];

static int mime_has(const char *list, const char *t)       /* ';'-separated list contains t */
{
	size_t n = strlen(t);
	for (const char *p = list; p && *p; ) {
		const char *e = strchr(p, ';');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		if (l == n && !strncmp(p, t, n)) return 1;
		p = e ? e + 1 : NULL;
	}
	return 0;
}

static int da_cmp(const void *a, const void *b) { return strcasecmp(((const dapp *)a)->name, ((const dapp *)b)->name); }

static void da_free(void)
{
	for (int i = 0; i < nda; i++) free(da[i].mime);
	free(da); da = NULL; nda = 0;
}

static void da_scan(void)
{
	char dirs[2][PATH_MAX];
	const char *xd = getenv("XDG_DATA_HOME");
	if (xd && *xd) snprintf(dirs[0], sizeof dirs[0], "%s/applications", xd);
	else snprintf(dirs[0], sizeof dirs[0], "%s/.local/share/applications", homedir);
	snprintf(dirs[1], sizeof dirs[1], "/usr/share/applications");
	da_free();
	int cap = 0;
	for (int k = 0; k < 2; k++) {
		DIR *d = opendir(dirs[k]);
		if (!d) continue;
		struct dirent *e;
		while ((e = readdir(d))) {
			size_t l = strlen(e->d_name);
			if (l < 9 || l >= sizeof da[0].id || strcmp(e->d_name + l - 8, ".desktop")) continue;
			int dup = 0;                                       /* the user's copy wins */
			for (int i = 0; i < nda; i++) if (!strcmp(da[i].id, e->d_name)) dup = 1;
			if (dup) continue;
			char p[PATH_MAX + 128], line[8192], name[96] = "";
			snprintf(p, sizeof p, "%s/%s", dirs[k], e->d_name);
			FILE *f = fopen(p, "re");
			if (!f) continue;
			char *mime = NULL;
			int in = 0, hide = 0, app = 0;
			while (fgets(line, sizeof line, f)) {
				line[strcspn(line, "\r\n")] = 0;
				if (line[0] == '[') { in = !strcmp(line, "[Desktop Entry]"); continue; }
				if (!in) continue;
				if (!strncmp(line, "Name=", 5) && !name[0]) snprintf(name, sizeof name, "%s", line + 5);
				else if (!strncmp(line, "MimeType=", 9) && !mime) mime = strdup(line + 9);
				else if (!strcmp(line, "NoDisplay=true") || !strcmp(line, "Hidden=true")) hide = 1;
				else if (!strcmp(line, "Type=Application")) app = 1;
			}
			fclose(f);
			if (!mime || !app || !name[0]) { free(mime); continue; }
			if (nda == cap) {
				dapp *n = realloc(da, (cap = cap ? cap * 2 : 32) * sizeof *da);
				if (!n) { free(mime); break; }
				da = n;
			}
			snprintf(da[nda].id, sizeof da[0].id, "%s", e->d_name);
			snprintf(da[nda].name, sizeof da[0].name, "%s", name);
			da[nda].hide = hide;
			da[nda++].mime = mime;
		}
		closedir(d);
	}
	if (nda) qsort(da, nda, sizeof *da, da_cmp);
}

static int da_handles(const dapp *a, int c)
{
	if (a->hide) return 0;
	if (mime_has(a->mime, dacat[c].key)) return 1;
	if (c == 0) return mime_has(a->mime, "text/html");      /* a browser that does not list https */
	return 0;
}

static const char *da_name(const char *id)
{
	for (int i = 0; i < nda; i++) if (!strcmp(da[i].id, id)) return da[i].name;
	return id[0] ? id : "None";
}

static void daq_cb(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status;
	int c = 0;
	for (char *p = out; c < NDACAT && p; c++) {
		char *e = strchr(p, '\n');
		if (e) *e = 0;
		snprintf(da_cur[c], sizeof da_cur[0], "%s", p);
		trim(da_cur[c]);
		p = e ? e + 1 : NULL;
	}
}

static void da_refresh(void)
{
	if (!nda) da_scan();
	if (job_running(T_DAQ)) return;
	run_sh(daq_cb, T_DAQ, 0, 0, "for t; do printf '%s\\n' \"$(xdg-mime query default \"$t\" 2>/dev/null)\"; done",
		dacat[0].key, dacat[1].key, dacat[2].key, dacat[3].key, dacat[4].key, NULL);
}

static void daset_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	da_busy = 0;
	if (status) { char l[160]; last_line(out, l, sizeof l); snprintf(da_status, sizeof da_status, "Couldn’t set it: %s", l[0] ? l : "error"); }
	else da_status[0] = 0;
	da_refresh();
}

static void da_set(int c, const dapp *a)
{
	char types[8192];
	size_t n = snprintf(types, sizeof types, "%s", dacat[c].key);
	int prefix = dacat[c].types[strlen(dacat[c].types) - 1] == '/';
	for (const char *p = a->mime; *p && n < sizeof types - 200; ) {
		const char *e = strchr(p, ';');
		size_t l = e ? (size_t)(e - p) : strlen(p);
		char t[160];
		snprintf(t, sizeof t, "%.*s", (int)(l < sizeof t - 1 ? l : sizeof t - 1), p);
		int want = 0;
		if (t[0] && strcmp(t, dacat[c].key)) {
			if (prefix) want = !strncmp(t, dacat[c].types, strlen(dacat[c].types));
			else { char pad[200]; snprintf(pad, sizeof pad, " %s ", t); char all[300]; snprintf(all, sizeof all, " %s ", dacat[c].types); want = strstr(all, pad) != NULL; }
		}
		if (want) n += snprintf(types + n, sizeof types - n, " %s", t);
		if (!e) break;
		p = e + 1;
	}
	da_busy = 1;
	snprintf(da_cur[c], sizeof da_cur[0], "%s", a->id);
	run_sh(daset_done, T_DASET, c, J_ERR, "xdg-mime default \"$1\" $2", a->id, types, NULL);
}

/* ================= notifications (dunst) ================= */
static struct { int paused, waiting, history; } nt = { -1, -1, -1 };

static void nt_cb(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status;
	char *l1 = strtok(out, "\n"), *l2 = l1 ? strtok(NULL, "\n") : NULL, *l3 = l2 ? strtok(NULL, "\n") : NULL;
	nt.paused = l1 && !strcmp(l1, "true") ? 1 : l1 && !strcmp(l1, "false") ? 0 : -1;
	nt.waiting = l2 ? atoi(l2) : -1;
	nt.history = l3 ? atoi(l3) : -1;
}

static void nt_refresh(void)
{
	if (!job_running(T_DND))
		run_sh(nt_cb, T_DND, 0, 0, "dunstctl is-paused 2>/dev/null && dunstctl count waiting 2>/dev/null && dunstctl count history 2>/dev/null", NULL);
}

static void ntset_done(int tag, int arg, int status, char *out) { (void)tag; (void)arg; (void)status; (void)out; nt_refresh(); }

/* ================= storage ================= */
/* The root file system (statvfs) and, in the background (du, idle priority), what the big folders take. Clearing caches
 * removes only regenerated data: Smedio's thumbnails, yt-dlp's cache and the freedesktop thumbnail cache. */
enum { SK_VID, SK_PIC, SK_MUS, SK_DL, SK_DOC, SK_CACHE, SK_HOME, SK_APK, SK_CLEAR, SK_N };
static struct { unsigned long long tot, used, fr; long long kb[SK_N]; int have, confirm; char status[200]; } stg;
#define CLEAR_DIRS "smedio/thumbs yt-dlp thumbnails"

static void du_cb(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status;
	static const char *const key[SK_N] = { "Videos", "Pictures", "Music", "Downloads", "Documents", "cache", "home", "apk", "clear" };
	for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) {
		char k[32];
		long long v;
		if (sscanf(l, "%31s %lld", k, &v) != 2) continue;
		for (int i = 0; i < SK_N; i++) if (!strcmp(k, key[i])) stg.kb[i] = v;
	}
	stg.have = 1;
}

static void st_refresh(void)
{
	struct statvfs v;
	if (!statvfs("/", &v)) {
		stg.tot = (unsigned long long)v.f_blocks * v.f_frsize;
		stg.fr = (unsigned long long)v.f_bavail * v.f_frsize;
		stg.used = (unsigned long long)(v.f_blocks - v.f_bfree) * v.f_frsize;
	}
	if (job_running(T_DU)) return;
	run_sh(du_cb, T_DU, 0, 0,
		"k() { du -sk \"$1\" 2>/dev/null | tail -1 | cut -f1; }; c=${XDG_CACHE_HOME:-$HOME/.cache}; cd \"$HOME\" || exit 1; "
		"for d in Videos Pictures Music Downloads Documents; do echo \"$d $(k $d)\"; done; echo \"cache $(k \"$c\")\"; "
		"echo \"home $(k .)\"; echo \"apk $(k /var/cache/apk)\"; "
		"t=0; for d in " CLEAR_DIRS "; do n=$(k \"$c/$d\"); t=$((t + ${n:-0})); done; echo \"clear $t\"", NULL);
}

static void clear_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)out;
	char b[32];
	human_bytes((unsigned long long)stg.kb[SK_CLEAR] * 1024, b, sizeof b);
	if (status) snprintf(stg.status, sizeof stg.status, "Some caches could not be removed.");
	else snprintf(stg.status, sizeof stg.status, "Caches cleared (%s).", b);
	st_refresh();
}

/* ================= language & keyboard ================= */
/* The on-screen keyboard is wvkbd, started only by milux-kbd with ~/.config/milux/keyboard.args (milux-theme writes it:
 * colours, sizes, layers) followed by ~/.config/milux/keyboard.user: this page writes the latter (wvkbd takes the last
 * value of an option, so it overrides height and layers) and restarts the keyboard. */
static const char *const kb_lay[] = { "cyrillic", "greek", "arabic", "hebrew", "persian", "georgian" };
static const char *const kb_layname[] = { "Cyrillic", "Greek", "Arabic", "Hebrew", "Persian", "Georgian" };
#define KB_NLAY ((int)(sizeof kb_lay / sizeof kb_lay[0]))
static const int kb_hgt[3][2] = { { 250, 200 }, { 300, 240 }, { 360, 290 } };    /* portrait, landscape px: small, default, large */
static struct { int height, extra; char lang[64]; } kb = { 1, 0, "" };

static void kb_read(void)
{
	char p[PATH_MAX], b[1024];
	milux_cfg_path("keyboard.user", p, sizeof p);
	kb.height = 1; kb.extra = 0;
	if (read_small(p, b, sizeof b) > 0) {
		char *h = strstr(b, "-H ");
		if (h) { int v = atoi(h + 3); kb.height = v < 275 ? 0 : v > 330 ? 2 : 1; }
		char *l = strstr(b, "-l ");
		if (l) for (int i = 0; i < KB_NLAY; i++) {
			char *e = l + 3 + strcspn(l + 3, " \n"), *q = strstr(l + 3, kb_lay[i]);
			if (q && q < e) kb.extra |= 1 << i;
		}
	}
	const char *lg = getenv("LANG");
	kb.lang[0] = 0;
	if (lg && *lg) snprintf(kb.lang, sizeof kb.lang, "%s", lg);
	else {
		FILE *f = fopen("/etc/locale.conf", "re");
		char line[128];
		while (f && fgets(line, sizeof line, f)) if (!strncmp(line, "LANG=", 5)) { snprintf(kb.lang, sizeof kb.lang, "%s", line + 5); trim(kb.lang); }
		if (f) fclose(f);
	}
	if (!kb.lang[0]) snprintf(kb.lang, sizeof kb.lang, "C.UTF-8");
}

static void kb_write(void)
{
	char p[PATH_MAX], d[PATH_MAX], lp[160] = "full,special,emoji", ll[200] = "landscape,landscapespecial,emoji";
	milux_cfg_path("", d, sizeof d);
	mkdirs(d);
	milux_cfg_path("keyboard.user", p, sizeof p);
	for (int i = 0; i < KB_NLAY; i++)
		if (kb.extra & 1 << i) {
			size_t a = strlen(lp), b = strlen(ll);
			snprintf(lp + a, sizeof lp - a, ",%s", kb_lay[i]);
			snprintf(ll + b, sizeof ll - b, ",%s", kb_lay[i]);
		}
	if (kb.height == 1 && !kb.extra) unlink(p);
	else {
		FILE *f = fopen(p, "we");
		if (f) {
			fprintf(f, "-H %d -L %d -l %s --landscape-layers %s\n", kb_hgt[kb.height][0], kb_hgt[kb.height][1], lp, ll);
			fclose(f);
		}
	}
	/* a running keyboard is restarted with the new arguments (milux-kbd keeps it to one instance) */
	run_sh(NULL, T_KBD, 0, 0, "pgrep -x wvkbd-mobintl >/dev/null || exit 0; for k in \"$HOME/.local/bin/milux-kbd\" "
		"/usr/libexec/milux-shell/milux-kbd; do [ -x \"$k\" ] && exec \"$k\" restart; done", NULL);
}

/* a readable name for the usual locales; the raw one otherwise */
static void lang_name(const char *l, char *out, size_t n)
{
	static const struct { const char *c, *n; } m[] = { { "en_US", "English (United States)" }, { "en_GB", "English (United Kingdom)" },
		{ "en_IN", "English (India)" }, { "de_DE", "Deutsch" }, { "fr_FR", "Français" }, { "es_ES", "Español" }, { "C", "English (C)" } };
	for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) {
		size_t k = strlen(m[i].c);
		if (!strncmp(l, m[i].c, k) && (l[k] == 0 || l[k] == '.' || l[k] == '@')) { snprintf(out, n, "%s", m[i].n); return; }
	}
	snprintf(out, n, "%s", l);
}

/* ================= software update ================= */
/* apk needs root: the units milux-update-check / milux-update-apply (started through polkit, 50-milux-settings.rules)
 * run /usr/libexec/milux-update, which writes its progress to /run/milux-update/: state (checking, available, uptodate,
 * installing, done, failed), count, list (one "pkg (old -> new)" per line), checked (epoch s) and log. */
#define UPD_DIR "/run/milux-update"
static struct { char state[32], last[200], status[200], list[40][120]; int count, nlist, confirm; long checked; long long poll_until; time_t started; } up;

static void up_read(void)
{
	char b[256];
	struct stat sb;
	/* just started: the unit has not written its state yet, the old one is stale */
	if (now_ms() < up.poll_until && (stat(UPD_DIR "/state", &sb) || sb.st_mtime < up.started)) return;
	read_line(UPD_DIR "/state", up.state, sizeof up.state);
	read_line(UPD_DIR "/count", b, sizeof b);
	up.count = b[0] ? atoi(b) : -1;
	read_line(UPD_DIR "/checked", b, sizeof b);
	up.checked = atol(b);
	up.nlist = 0;
	FILE *f = fopen(UPD_DIR "/list", "re");
	char line[256];
	while (f && up.nlist < 40 && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (line[0]) snprintf(up.list[up.nlist++], sizeof up.list[0], "%s", line);
	}
	if (f) fclose(f);
	up.last[0] = 0;
	if ((f = fopen(UPD_DIR "/log", "re"))) {                 /* the last line: progress while installing, the error after */
		while (fgets(line, sizeof line, f)) { line[strcspn(line, "\n")] = 0; if (line[0]) snprintf(up.last, sizeof up.last, "%s", line); }
		fclose(f);
	}
}

static int up_running(void) { return !strcmp(up.state, "checking") || !strcmp(up.state, "installing") || now_ms() < up.poll_until; }

static void upd_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	if (status) {
		char l[160];
		last_line(out, l, sizeof l);
		snprintf(up.status, sizeof up.status, "Couldn’t start it: %s", l[0] ? l : "error");
		up.poll_until = 0;
	}
	up_read();
}

static void up_start(int apply)
{
	if (up_running()) return;
	up.status[0] = 0;
	snprintf(up.state, sizeof up.state, "%s", apply ? "installing" : "checking");
	up.poll_until = now_ms() + 5000;
	up.started = time(NULL);                         /* the unit writes its state within a moment */
	run(upd_done, T_UPD, apply, J_ERR, "systemctl", "start", "--no-block", apply ? "milux-update-apply.service" : "milux-update-check.service", NULL);
}

/* ================= developer options ================= */
/* Hidden until About > Version is tapped 7 times (as on Android), then kept on in ~/.config/milux/devopts. */
static int devopts, ver_taps, ndevlog, devlog_busy;
static long long ver_t;
static char about_note[160], devlog[40][200];

static void devopts_read(void)
{
	char p[PATH_MAX], b[16];
	milux_cfg_path("devopts", p, sizeof p);
	read_line(p, b, sizeof b);
	devopts = !strcmp(b, "on");
}

static void devopts_set(int on)
{
	char p[PATH_MAX], d[PATH_MAX];
	milux_cfg_path("", d, sizeof d);
	mkdirs(d);
	milux_cfg_path("devopts", p, sizeof p);
	if (on) { FILE *f = fopen(p, "we"); if (f) { fputs("on\n", f); fclose(f); } }
	else unlink(p);
	devopts = on;
}

/* USB networking (usb0, 172.16.42.1, DHCP for the computer): off unless switched on here; milux-security's
 * milux-usbnet-on/-off units (polkit) bind/unbind the USB gadget and open/close usb0 in the firewall. The state is
 * /etc/milux/usbnet (kept across reboots). Turning developer options off turns it off too. */
static int usbnet_on(void) { return access("/etc/milux/usbnet", F_OK) == 0; }
static char usbnet_msg[200];

static void usbnet_done(int tag, int arg, int status, char *out)
{
	(void)tag;
	if (status) {
		char l[160];
		last_line(out, l, sizeof l);
		snprintf(usbnet_msg, sizeof usbnet_msg, "Couldn’t turn USB networking %s: %s", arg ? "on" : "off", l[0] ? l : "error");
	} else usbnet_msg[0] = 0;
	dirty = 1;
}

static void usbnet_set(int on)
{
	if (job_running(T_USBNET)) return;
	run(usbnet_done, T_USBNET, on, J_ERR, "systemctl", "start", on ? "milux-usbnet-on.service" : "milux-usbnet-off.service", NULL);
}

static int devmode_on(void)
{
	char p[PATH_MAX];
	milux_cfg_path("devmode", p, sizeof p);
	return access(p, F_OK) == 0;
}

static void devmode_done(int tag, int arg, int status, char *out) { (void)tag; (void)arg; (void)status; (void)out; read_display(); dirty = 1; }

static void devlog_cb(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	devlog_busy = 0;
	ndevlog = 0;
	for (char *l = strtok(out, "\n"); l && ndevlog < 40; l = strtok(NULL, "\n")) {
		/* "Dec 24 05:48:29 host unit[pid]: message" -> "05:48:29 unit[pid]: message" */
		char mon[8], tm_[16], host[64];
		int day, off = 0;
		if (sscanf(l, "%7s %d %15s %63s %n", mon, &day, tm_, host, &off) == 4 && off > 0 && strchr(tm_, ':'))
			snprintf(devlog[ndevlog++], sizeof devlog[0], "%s %s", tm_, l + off);
		else snprintf(devlog[ndevlog++], sizeof devlog[0], "%s", l);
	}
	if (!ndevlog) snprintf(devlog[ndevlog++], sizeof devlog[0], "%s", status ? "Couldn’t read the system log." : "No warnings in this boot.");
}

/* ================= privacy: camera and microphone in use ================= */
/* Not switches: apps run with the user's rights. This shows who has a camera device (/dev/video*, /dev/media*) open
 * right now (the user's own processes, from /proc) and which apps record from a microphone (PulseAudio source outputs
 * that are not a monitor of an output). */
static char cam_use[160], mic_use[160];
static int mic_known;

static void cam_scan(void)
{
	cam_use[0] = 0;
	DIR *d = opendir("/proc");
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0])) continue;
		char fdd[64];
		snprintf(fdd, sizeof fdd, "/proc/%s/fd", e->d_name);
		DIR *fd = opendir(fdd);
		if (!fd) continue;
		struct dirent *x;
		int hit = 0;
		while (!hit && (x = readdir(fd))) {
			char lp[128], t[64];
			snprintf(lp, sizeof lp, "%s/%s", fdd, x->d_name);
			ssize_t n = readlink(lp, t, sizeof t - 1);
			if (n <= 0) continue;
			t[n] = 0;
			hit = !strncmp(t, "/dev/video", 10) || !strncmp(t, "/dev/media", 10);
		}
		closedir(fd);
		if (!hit) continue;
		char cp[64], comm[32];
		snprintf(cp, sizeof cp, "/proc/%s/comm", e->d_name);
		read_line(cp, comm, sizeof comm);
		if (comm[0] && !strstr(cam_use, comm) && strlen(cam_use) + strlen(comm) + 3 < sizeof cam_use)
			snprintf(cam_use + strlen(cam_use), sizeof cam_use - strlen(cam_use), "%s%s", cam_use[0] ? ", " : "", comm);
	}
	closedir(d);
}

static void mic_cb(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	char mon[32][8];
	int nmon = 0, src = -1;
	mic_use[0] = 0;
	mic_known = status == 0;
	for (char *l = strtok(out, "\n"); l; l = strtok(NULL, "\n")) {
		if (!strncmp(l, "mon ", 4) && nmon < 32) snprintf(mon[nmon++], sizeof mon[0], "%s", l + 4);
		else if (!strncmp(l, "src ", 4)) {
			src = 1;
			for (int i = 0; i < nmon; i++) if (!strcmp(mon[i], l + 4)) src = 0;
		} else if (!strncmp(l, "app ", 4) && src == 1) {
			const char *a = l + 4;
			if (!strstr(mic_use, a) && strlen(mic_use) + strlen(a) + 3 < sizeof mic_use)
				snprintf(mic_use + strlen(mic_use), sizeof mic_use - strlen(mic_use), "%s%s", mic_use[0] ? ", " : "", a);
			src = -1;
		}
	}
}

static void priv_use_refresh(void)
{
	cam_scan();
	if (!job_running(T_MIC))
		run_sh(mic_cb, T_MIC, 0, 0, "command -v pactl >/dev/null || exit 1; pactl list sources short 2>/dev/null | "
			"awk '$2 ~ /\\.monitor$/ {print \"mon \" $1}'; pactl list source-outputs 2>/dev/null | "
			"sed -n 's/^[[:space:]]*Source: /src /p; s/^[[:space:]]*application.name = \"\\(.*\\)\"$/app \\1/p'", NULL);
}

/* ================= rows (page model) ================= */
enum { R_SECTION, R_NAV, R_TOGGLE, R_SLIDER, R_INFO, R_BUTTON, R_RADIO, R_NOTE, R_THUMBS, R_LOGO, R_FIELD, R_KEYPAD };
enum { A_NONE, A_PAGE, A_WALL, A_BL, A_ROT, A_NOIDLE, A_NOSUSP, A_WRADIO, A_WSCAN, A_WNET, A_WCONNECT, A_WDISC, A_WFORGET, A_PWSHOW,
	A_PWCONNECT, A_FIELD, A_BTPOWER, A_BTSCAN, A_BTDEV, A_BTCONNECT, A_BTDISC, A_BTREMOVE, A_BTPAIR, A_VOL, A_MUTE, A_MIC, A_MICMUTE, A_PROF,
	A_PINCHANGE, A_PINSETUP, A_LOCK, A_LOCKAFTER, A_PINKEY, A_THEME, A_LOC, A_GEOFIND, A_WXCLEAR, A_AUTOBL, A_WZNEXT, A_WZDONE, A_TZREG, A_TZ,
	A_AIR, A_SENS, A_SENSFULL, A_SSH, A_REACH, A_DACAT, A_DAPP, A_DND, A_NTCLEAR, A_STCLEAR, A_STYES, A_STNO, A_KBH, A_KBLAY, A_UPCHECK, A_UPAPPLY, A_UPYES, A_UPNO,
	A_VERTAP, A_BUGREP, A_DEVOPTS, A_DEVMODE, A_DEVLOG, A_PININIT, A_SSHPW, A_SSHKEY, A_USBNET, A_FILESON, A_RECDONE, A_PINOK };
typedef struct {
	int type, act, arg, icon, on, val, dis, style, sig, lock;
	char t[128], s[480], v[200];
	int y, h, card, gfirst, glast, twoline;
} row;
#define MAXROWS 200
static row rows[MAXROWS];
static int nrows, content_h, colx, colw;
#define HDR 64
/* every list row is its own rounded item, the same radius on all four corners, a small gap between the
 * rows of a group instead of separators: even, round everywhere */
#define ROW_R 18
#define ROW_GAP 4

static row *add(int type, int act, int arg, const char *t)
{
	if (nrows >= MAXROWS) return &rows[MAXROWS - 1];
	row *r = &rows[nrows++];
	memset(r, 0, sizeof *r);
	r->type = type; r->act = act; r->arg = arg; r->sig = -1;
	snprintf(r->t, sizeof r->t, "%s", t ? t : "");
	return r;
}
static void add_section(const char *t) { add(R_SECTION, 0, 0, t); }
static row *add_nav(int act, int arg, int icon, const char *t, const char *s, const char *v)
{
	row *r = add(R_NAV, act, arg, t);
	r->icon = icon;
	snprintf(r->s, sizeof r->s, "%s", s ? s : "");
	snprintf(r->v, sizeof r->v, "%s", v ? v : "");
	return r;
}
static row *add_toggle(int act, const char *t, const char *s, int on, int dis)
{
	row *r = add(R_TOGGLE, act, 0, t);
	snprintf(r->s, sizeof r->s, "%s", s ? s : "");
	r->on = on; r->dis = dis;
	return r;
}
static void add_slider(int act, const char *t, int val, int dis)
{
	row *r = add(R_SLIDER, act, 0, t);
	r->val = val < 0 ? 0 : val > 100 ? 100 : val; r->dis = dis || val < 0;
}
static void add_info(const char *t, const char *v)
{
	row *r = add(R_INFO, 0, 0, t);
	snprintf(r->v, sizeof r->v, "%s", v && v[0] ? v : "—");
}
static void add_button(int act, int arg, const char *t, int style, int dis)
{
	row *r = add(R_BUTTON, act, arg, t);
	r->style = style; r->dis = dis;
}
static void add_radio(int act, int arg, const char *t, const char *s, int on)
{
	row *r = add(R_RADIO, act, arg, t);
	snprintf(r->s, sizeof r->s, "%s", s ? s : "");
	r->on = on;
}
static void add_note(const char *t) { if (t && t[0]) add(R_NOTE, 0, 0, NULL), snprintf(rows[nrows - 1].s, sizeof rows[0].s, "%s", t); }

static int is_card(int type) { return type == R_NAV || type == R_TOGGLE || type == R_SLIDER || type == R_INFO || type == R_RADIO || type == R_FIELD; }
static int tappable(const row *r)
{
	if (r->dis) return 0;
	return r->type == R_NAV || r->type == R_TOGGLE || r->type == R_BUTTON || r->type == R_RADIO || r->type == R_FIELD ||
		(r->type == R_INFO && r->act);                     /* About > Version counts taps */
}

/* ---- per-page builders ---- */
static void build_main(void)
{
	char s[128];
	/* wallpaper name */
	char wn[96] = "Default gradient";
	if (wp_current[0]) {
		const char *b = strrchr(wp_current, '/');
		snprintf(wn, sizeof wn, "%s", b ? b + 1 : wp_current);
		char *p = strstr(wn, "-portrait");
		if (!p) p = strstr(wn, "-landscape");
		if (!p) p = strrchr(wn, '.');
		if (p) *p = 0;
		if (strncmp(wp_current, "/usr/share/milux/", 17) == 0 && wn[0]) wn[0] = toupper((unsigned char)wn[0]);
	}
	add_section("Connections");
	{
		int con = wifi.conn[0] && strcmp(wifi.conn, "--") && wifi.ip[0];
		add_nav(A_PAGE, PG_WIFI, IC_WIFI, "Wi‑Fi", wifi.radio == 0 ? "Off" : con ? wifi.conn : wifi.radio < 0 ? "" : "Not connected", NULL);
	}
	{
		int nc = 0;
		for (int i = 0; i < bt.ndev; i++) if (bt.dev[i].connected > 0) nc++;
		if (bt.present == 0) snprintf(s, sizeof s, "No adapter");
		else if (bt.powered < 0) s[0] = 0;
		else if (!bt.powered) snprintf(s, sizeof s, "Off");
		else if (nc) snprintf(s, sizeof s, "On · %d connected", nc);
		else snprintf(s, sizeof s, "On");
		add_nav(A_PAGE, PG_BT, IC_BT, "Bluetooth", s, NULL);
	}
	add_toggle(A_AIR, "Airplane mode", air_on ? "Wi‑Fi and Bluetooth off" : "Turns Wi‑Fi and Bluetooth off", air_on, air_busy)->icon = IC_AIR;
	add_toggle(A_SENS, "Sensors off", sens_sub(), sens_on, sens_busy)->icon = IC_SENS;
	add_nav(A_PAGE, PG_REMOTE, IC_REMOTE, "Remote access", ra.active < 0 ? "SSH" : ra.active ? (ra.reach ? "SSH on · stays reachable" : "SSH on") : "SSH off", NULL);
	add_section("Display & sound");
	if (bl_cur >= 0 && bl_max > 0) snprintf(s, sizeof s, "Brightness %d %%", (bl_cur * 100 + bl_max / 2) / bl_max);
	else snprintf(s, sizeof s, "Brightness, rotation, screen");
	add_nav(A_PAGE, PG_DISPLAY, IC_DISPLAY, "Display", s, NULL);
	add_nav(A_PAGE, PG_WALL, IC_WALL, "Wallpaper", wn, NULL);
	if (snd.mute > 0) snprintf(s, sizeof s, "Muted");
	else if (snd.vol >= 0) snprintf(s, sizeof s, "Volume %d %%", snd.vol);
	else s[0] = 0;
	add_nav(A_PAGE, PG_SOUND, IC_SOUND, "Sound", s, NULL);
	add_section("Apps & notifications");
	add_nav(A_PAGE, PG_DEFAPPS, IC_APPS, "Default apps", "Browser, video, pictures, music, text", NULL);
	add_nav(A_PAGE, PG_NOTIF, IC_NOTIF, "Notifications", nt.paused > 0 ? "Do not disturb on" : "", NULL);
	add_section(NULL);
	{
		char st[32];
		long long cap = bat_ll("capacity", -1);
		bat_str("status", st, sizeof st);
		if (cap >= 0) snprintf(s, sizeof s, "%lld %% · %s", cap, st[0] ? st : "Unknown");
		else snprintf(s, sizeof s, "No battery found");
		add_nav(A_PAGE, PG_POWER, IC_BATT, "Battery & power", s, NULL);
	}
	add_section("Security & privacy");
	add_nav(A_PAGE, PG_PIN, IC_LOCK, "Security & lock screen",
		pn.known == 1 && !pn.pinset ? "No PIN yet · choose one" : pn.known == 1 ? (pn.encrypted ? (pn.lock_on ? "Files encrypted · lock on" : "Files encrypted") : (pn.lock_on ? "Lock on · files not encrypted" : "Not set up")) : "", NULL);
	add_nav(A_PAGE, PG_CRYPT, IC_LOCK, "Protect your files", pn.known != 1 ? "" : !strcmp(pn.files, "running") ? "Encrypting…" :
		pn.encrypted ? "On · Adiantum" : "Off", NULL);
	add_nav(A_PAGE, PG_PRIV, IC_PRIV, "Privacy & location", loc.on ? "Wi‑Fi location on" : "Location off", NULL);
	add_section(NULL);
	{
		struct statvfs v;
		s[0] = 0;
		if (!statvfs("/", &v)) {
			char a[32], b[32];
			human_bytes((unsigned long long)v.f_bavail * v.f_frsize, a, sizeof a);
			human_bytes((unsigned long long)v.f_blocks * v.f_frsize, b, sizeof b);
			snprintf(s, sizeof s, "%s free of %s", a, b);
		}
		add_nav(A_PAGE, PG_STORAGE, IC_STORAGE, "Storage", s, NULL);
	}
	add_section("System");
	{
		char now[32], tm_s[96];
		time_t t = time(NULL);
		struct tm tm;
		setenv("TZ", ":/etc/localtime", 1);
		tzset();
		unsetenv("TZ");
		localtime_r(&t, &tm);
		strftime(now, sizeof now, "%H:%M", &tm);
		if (!tz_cur[0]) read_tz();
		snprintf(tm_s, sizeof tm_s, "%s · %s", now, tz_cur);
		add_nav(A_PAGE, PG_TIME, IC_TIME, "Date & time", tm_s, NULL);
	}
	add_nav(A_PAGE, PG_LANG, IC_LANG, "Language & keyboard", "On-screen keyboard", NULL);
	add_nav(A_PAGE, PG_UPDATE, IC_UPDATE, "Software update", !strcmp(up.state, "available") && up.count > 0 ? "Updates available" : "", NULL);
	if (devopts) add_nav(A_PAGE, PG_DEV, IC_DEV, "Developer options", "", NULL);
	{
		char os[96] = "MiLux";
		FILE *f = fopen("/usr/lib/os-release", "re");
		if (f) {
			char line[256], name[64] = "", ver[64] = "";
			while (fgets(line, sizeof line, f)) {
				line[strcspn(line, "\n")] = 0;
				char *v = strchr(line, '=');
				if (!v) continue;
				*v++ = 0;
				if (*v == '"') { v++; v[strcspn(v, "\"")] = 0; }
				if (!strcmp(line, "NAME")) snprintf(name, sizeof name, "%s", v);
				else if (!strcmp(line, "VERSION")) snprintf(ver, sizeof ver, "%s", v);
			}
			fclose(f);
			if (name[0]) snprintf(os, sizeof os, "%s %s", name, ver);
		}
		add_nav(A_PAGE, PG_ABOUT, IC_ABOUT, "About", os, NULL);
	}
}

static const char *files_text(void)
{
	if (pn.known != 1) return pn.known < 0 ? "Unknown" : "…";
	if (!strcmp(pn.files, "running")) return "Encrypting…";
	if (!strcmp(pn.files, "on")) return pn.unlocked ? "Encrypted · unlocked" : "Encrypted · locked";
	if (!strcmp(pn.files, "partial")) return "Encrypted (some folders skipped)";
	if (!strcmp(pn.files, "home")) return "Home folder encrypted";
	if (!strcmp(pn.files, "failed")) return "Not encrypted (the last try failed)";
	return pn.encrypted ? "Encrypted" : "Not encrypted";
}

static void build_pin(void)
{
	if (pn.known == 1 && !pn.pinset) {      /* fresh image: no secret yet (the login password is random, known to nobody) */
		add_section("Screen lock");
		add_info("Unlock with", "Not chosen yet");
		add_note("Choose how you unlock the tablet. It is also your password for sudo, and has to be set before Remote "
			"access (SSH) can be turned on. You can change it later.");
		add_section("Choose a method");
		for (int t = 0; t < 3; t++) add_nav(A_PININIT, t, IC_NONE, et_label[t], et_note[t], NULL);
		return;
	}
	add_section("Screen lock");
	add_info("Unlock with", pn.known == 1 ? et_label[pn.type] : "…");
	add_toggle(A_LOCK, "Lock when the screen goes off", pn.lock_on ? (pn.grace <= 0 ? "Immediately" : pn.grace < 60 ? "After a few seconds" : "After a while") : "Off", pn.lock_on, job_running(T_LOCKSET));
	if (pn.lock_on && !job_running(T_LOCKSET)) {
		add_section("Lock after");
		for (int i = 0; i < LA_N; i++) add_radio(A_LOCKAFTER, i, la_label[i], NULL, pn.grace == la_sec[i]);
		add_note("How long the screen may be off before the lock comes up. Pressing the power button and waking the tablet "
			"again within this time skips the lock.");
	}
	if (pn.encrypted && !pn.lock_on) add_note("Your files are encrypted, so the tablet always starts behind the lock screen.");
	if (pn.known == 1) {
		add_section("Change how you unlock");
		for (int t = 0; t < 3; t++) add_nav(A_PINCHANGE, t, IC_NONE, et_label[t], et_note[t], t == pn.type ? "Current" : NULL);
		add_note(pn.encrypted ? "The new one also unlocks your encrypted files (their key is re-wrapped, nothing is re-encrypted)." :
			"You confirm with the current one first.");
	}
	add_section("Your files");
	add_info("Encryption", files_text());
	add_nav(A_PAGE, PG_CRYPT, IC_NONE, "Protect your files", pn.encrypted ? "What is encrypted, recovery, speed" :
		"Encrypt your personal folders with Adiantum", NULL);
	if (pn.known < 0) add_note(pn.msg);
}

/* "Protect your files": first-run step and Settings > Security. Numbers measured on the Mi Pad 1 (r217 kernel,
 * 2026-12-26, loop-mounted ext4 test image on the eMMC, 3 runs, cold caches; ~/mocha-crypt/bench-adiantum.sh). */
static void build_crypt(void)
{
	if (pn.rec[0]) {
		add_section("Your recovery passphrase");
		add_info("Recovery passphrase", pn.rec);
		add_note("Write it down now and keep it away from the tablet. It is shown only this once and is not stored "
			"anywhere. If you forget your PIN, pattern or password, it is the only way back to your files "
			"(milux-encrypt-files --recover). Your files are being encrypted in the background meanwhile.");
		add_button(A_RECDONE, 0, "I have written it down", 1, 0);
		return;
	}
	add_section("Status");
	add_info("Your files", files_text());
	if (!strcmp(pn.files, "partial"))
		add_note("Some folders could not be encrypted (not enough free space, or an error while copying); they were left "
			"as they were, nothing was lost. Details: /var/log/milux-encrypt-files.log.");
	int on = pn.encrypted || !strcmp(pn.files, "running");
	if (!on) {
		add_section(NULL);
		add_button(A_FILESON, 0, "Encrypt my files", 1, pn.known != 1 || !pn.pinset);
		if (pn.known == 1 && !pn.pinset) add_note("Choose your PIN, pattern or password first.");
		if (pn.known == 1 && pn.pinset && pn.type != ET_PASSWORD) {
			add_note(pn.type == ET_PIN ? "You unlock with a PIN. Someone who copies the storage can try every PIN on a PC "
				"within minutes for 4–6 digits. A password (8 or more characters) makes that impractical." :
				"You unlock with a pattern. There are only about 390,000 patterns: someone who copies the storage can try "
				"them all on a PC within minutes. A password (8 or more characters) makes that impractical.");
			add_button(A_PINCHANGE, ET_PASSWORD, "Switch to a password first", 0, 0);
		}
	}
	add_section("What it does");
	add_note("Your Documents, Downloads, Music, Pictures, Videos, Desktop and Templates folders, your browser profile "
		"and app data are encrypted with Adiantum (ext4 encryption built into the kernel). They stay locked from power-on "
		"until you unlock the lock screen; the tablet always starts behind it. Power off and they are locked again. "
		"Settings, Wi‑Fi and apps keep working behind the lock screen.");
	add_note("Files you already have are copied into the encrypted folders and checked before the originals are "
		"deleted; this needs free space for the largest folder. You keep using the tablet meanwhile.");
	add_note("You get a recovery passphrase once, to write down. Changing your PIN, pattern or password later "
		"keeps your files: only the key's wrapping changes.");
	add_section("Speed (measured on this tablet)");
	add_info("Writing", "37.6 MB/s · same as before");
	add_info("Reading a big file", "128 MB/s instead of 135 (−5 %)");
	add_info("Opening a 375 MB photo folder", "4.4 s instead of 3.4 s (+31 %)");
	add_info("Listing 3,000 files", "0.25 s instead of 0.17 s");
	add_note("The storage is the limit for writing. Reading costs processor time: about 26 % of the four cores "
		"instead of 14 % while reading at full speed, so big copies use a little more battery. Unlocking at start "
		"takes about two seconds.");
	add_section("What it does not protect");
	add_note("System settings (Wi‑Fi passwords in /etc), the system itself and app settings in ~/.config stay readable "
		"by someone who takes the storage out. Nothing protects data while the tablet is on and unlocked.");
}

static int wz_step(int pg)
{
	for (int i = 0; i < WZ_N; i++) if (wz_steps[i] == pg) return i;
	return -1;
}

static void build_welcome(void)
{
	add(R_LOGO, 0, 0, NULL);
	snprintf(rows[nrows - 1].t, sizeof rows[0].t, "Welcome to MiLux");
	snprintf(rows[nrows - 1].s, sizeof rows[0].s, "Linux for the Xiaomi Mi Pad 1");
	add_section(NULL);
	add_note("A few steps to get the tablet ready: Wi‑Fi, how you unlock it (PIN, pattern or password), file encryption, "
		"light or dark look and a wallpaper. Every step but the lock can be skipped, and all of it can be changed later in Settings.");
	add_section(NULL);
	add_button(A_WZNEXT, 0, "Get started", 1, 0);
}

static void build_done(void)
{
	add(R_LOGO, 0, 0, NULL);
	snprintf(rows[nrows - 1].t, sizeof rows[0].t, "You're all set");
	snprintf(rows[nrows - 1].s, sizeof rows[0].s, "Enjoy MiLux");
	add_section(NULL);
	add_note("Swipe down from the top edge for quick settings (Wi‑Fi, brightness, EasyEye night light). "
		"Settings is on the home screen whenever you want to change something.");
	add_section(NULL);
	add_button(A_WZDONE, 0, "Start using MiLux", 1, 0);
}

static void wz_next(void)
{
	int i = wz_step(PAGE);
	if (PAGE == PG_PIN && pn.known == 1 && !pn.pinset) return;
	if (PAGE == PG_CRYPT && pn.rec[0]) return;                  /* write the recovery passphrase down first */
	if (i >= 0 && i + 1 < WZ_N) push_page(wz_steps[i + 1]);
}

static void wz_finish(void)
{
	char p[PATH_MAX];
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && *x) snprintf(p, sizeof p, "%s/milux/welcome-pending", x);
	else snprintf(p, sizeof p, "%s/.config/milux/welcome-pending", homedir);
	unlink(p);
	quit = 1;
}

static void build_priv(void)
{
	char s[200];
	add_section("Sensors off");
	add_toggle(A_SENS, "Sensors off", sens_sub(), sens_on, sens_busy);
	add_toggle(A_SENSFULL, "Full privacy", "Sensors off also turns Wi‑Fi, Bluetooth and the FM radio off", sens_full, sens_busy || sens_on);
	add_note(sens_msg[0] ? sens_msg : "Sensors off closes both cameras to every app (the video decoder keeps working), switches the "
		"microphones off in the sound chip and mutes them, stops Wi‑Fi location, and pauses auto-rotate (the screen stays as it "
		"is) and automatic brightness. Speakers and headphones keep playing. Turning it back on restores exactly what was on. "
		"Change Full privacy while Sensors off is off.");
	add_section("Location");
	add_toggle(A_LOC, "Use Wi‑Fi location", loc.on ? "Apps may ask where the tablet is" : "Off · no app can see where you are", loc.on, job_running(T_LOCSET));
	add_note("This tablet has no GPS. With Wi‑Fi location on, when an app (such as the weather on the home screen) asks "
		"where you are, the IDs of the Wi‑Fi networks nearby are sent to BeaconDB (beacondb.net), a free public service, "
		"which answers with an approximate position. Nothing is sent while no app asks, and nothing about you is stored there. "
		"Turn it off and nothing is sent at all.");
	add_section("Weather");
	if (loc.on) snprintf(s, sizeof s, "%s", loc.have ? "Your location (Wi‑Fi), else the city below" : "Your location (Wi‑Fi)");
	else snprintf(s, sizeof s, "%s", loc.have ? loc.place : "Not set");
	add_info("Weather for", loc.on ? "Your location" : loc.have ? loc.place : "Not set");
	if (loc.have) add_info("City", loc.place);
	add(R_FIELD, A_FIELD, 1, NULL);
	add_button(A_GEOFIND, 0, job_running(T_GEO) ? "Looking up…" : "Set city", 1, !cityq[0] || job_running(T_GEO));
	if (loc.have) add_button(A_WXCLEAR, 0, "Remove the city", 0, 0);
	add_note(loc.status[0] ? loc.status : "Type a city for the weather on the home screen. The name is looked up once with "
		"Open-Meteo (open-meteo.com), which also provides the forecast; no Wi‑Fi data is sent for this.");
	add_section("Camera & microphone");
	add_info("Camera", cam_use[0] ? cam_use : "Not in use");
	add_info("Microphone", !mic_known ? "Unknown" : mic_use[0] ? mic_use : "Not in use");
	add_note("Shows what uses them right now. Apps run with your rights: there are no per-app switches.");
	(void)s;
}

static const char *pin_title(void)
{
	static char t[96];
	const char *what = et_label[pn.etype];
	if (pn.stage == PS_CUR) snprintf(t, sizeof t, pn.etype == ET_PATTERN ? "Draw your current pattern" : "Enter your current %s", pn.etype == ET_PIN ? "PIN" : "password");
	else if (pn.stage == PS_NEW) snprintf(t, sizeof t, pn.etype == ET_PATTERN ? "Draw a new pattern" : "Choose a %s", pn.etype == ET_PIN ? "PIN" : "password");
	else if (pn.stage == PS_CONFIRM) snprintf(t, sizeof t, pn.etype == ET_PATTERN ? "Draw the pattern again" : "Enter the %s again", pn.etype == ET_PIN ? "PIN" : "password");
	else if (pn.stage == PS_WORKING) snprintf(t, sizeof t, "%s", pn.mode == PM_SETUP || pn.mode == PM_FILES ? "Starting the encryption…" : "Saving…");
	else snprintf(t, sizeof t, pn.mode == PM_SETUP ? "Encryption started" : "%s set", pn.mode == PM_SETUP ? "" : et_label[pn.ntype]);
	(void)what;
	return t;
}

static void build_pinpad(void)
{
	if (pn.etype == ET_PASSWORD && pn.stage <= PS_CONFIRM) {
		add_section(pin_title());
		add(R_FIELD, A_FIELD, 2, NULL);
		add_toggle(A_PWSHOW, "Show password", NULL, pw_show, 0);
		add_button(A_PINOK, 0, pn.stage == PS_CONFIRM || pn.mode == PM_FILES ? "OK" : "Continue", 1, strlen(pn.entry) < 4);
		if (pn.msg[0]) add_note(pn.msg);
		else if (pn.stage == PS_NEW) add_note("4 to 64 characters. Longer is stronger: 8 or more mixing letters and digits.");
		return;
	}
	add(R_KEYPAD, A_PINKEY, 0, NULL);
}

static void build_wall(void)
{
	int nb = 0, nu = 0;
	for (int i = 0; i < nwp; i++) { if (wps[i].user) nu++; else nb++; }
	add_section("MiLux wallpapers");
	if (nb) add(R_THUMBS, A_WALL, 0, NULL);
	else add_note("No built-in wallpapers found in /usr/share/milux/wallpapers.");
	add_section("Your pictures");
	if (nu) add(R_THUMBS, A_WALL, 1, NULL);
	else add_note("Put JPEG or PNG pictures into ~/Pictures/Wallpapers (or JPEGs into ~/Pictures) to see them here.");
	if (wp_gen_running) add_note("Making thumbnails…");
	add_note(wp_status);
}

static void build_display(void)
{
	char s[160];
	add_section("Appearance");
	add_radio(A_THEME, 0, "Dark", NULL, th.mode == 0);
	add_radio(A_THEME, 1, "Light", NULL, th.mode == 1);
	add_radio(A_THEME, 2, "Automatic", "Light by day (07:00–19:00), dark at night", th.mode == 2);
	add_section("Brightness");
	add_slider(A_BL, "Screen brightness", bl_cur >= 0 && bl_max > 0 ? (bl_cur * 100 + bl_max / 2) / bl_max : -1, bl_cur < 0);
	if (bl_noperm)
		add_note("No permission to change the backlight. Add the user to the \"video\" group (brightnessctl's udev rule makes the backlight group-writable).");
	if (autobl >= 0)
		add_toggle(A_AUTOBL, "Automatic brightness", "Follows the light sensor; moving the slider shifts its level", autobl > 0, 0);
	add_section("Screen");
	add_toggle(A_ROT, "Auto-rotate", rot_on < 0 ? "Checking…" : "Follow the accelerometer (Sxmo autorotate)", rot_on > 0, rot_on < 0);
	add_toggle(A_NOIDLE, "Keep screen on", "Never dim, lock or turn off the screen when idle", noidle, 0);
	const char *it = getenv("SXMO_UNLOCK_IDLE_TIME");
	if (noidle) snprintf(s, sizeof s, "Never (keep screen on)");
	else { long t = it && *it ? atol(it) : 120; char d[32]; human_dur(t, d, sizeof d); snprintf(s, sizeof s, "%s of inactivity", d); }
	add_info("Screen timeout", s);
	add_section("Scale");
	if (mode_w > 0) snprintf(s, sizeof s, "%d × %d px", mode_w, mode_h);
	else snprintf(s, sizeof s, "%d × %d px", W * out_scale, H * out_scale);
	add_info("Panel resolution", s);
	snprintf(s, sizeof s, "%d× · %d × %d logical", out_scale, W, H);
	add_info("UI scale", s);
	add_note("The scale is set by sway (\"output * scale 2\" in ~/.config/sxmo/sway).");
}

static void sig_text(const wnet *w, char *s, size_t n)
{
	snprintf(s, n, "%s%s%s", w->inuse ? "Connected" : w->saved ? "Saved" : "", (w->inuse || w->saved) ? " · " : "",
		w->sec[0] ? w->sec : "Open");
}

static void build_wifi(void)
{
	char s[200];
	add_toggle(A_WRADIO, "Wi‑Fi", wifi.radio < 0 ? "Checking…" : wifi.radio ? (wifi.conn[0] && wifi.ip[0] ? "Connected" : "On") : "Off", wifi.radio > 0, wifi.radio < 0);
	if (wifi.radio == 0) { add_note(wifi.status); return; }
	int cur = -1;
	for (int i = 0; i < wifi.nnet; i++) if (wifi.net[i].inuse) cur = i;
	if (cur >= 0 || (wifi.conn[0] && wifi.ip[0])) {
		add_section("Connected");
		if (cur >= 0) {
			char ip[64];
			snprintf(ip, sizeof ip, "%s", wifi.ip);
			ip[strcspn(ip, "/")] = 0;
			snprintf(s, sizeof s, "%s%s%s", ip[0] ? "IP " : "", ip, ip[0] ? "" : "Connected");
			row *r = add_nav(A_WNET, cur, IC_NONE, wifi.net[cur].ssid, s, NULL);
			r->sig = wifi.net[cur].signal; r->lock = wifi_secure(&wifi.net[cur]);
		} else {
			char ip[64];
			snprintf(ip, sizeof ip, "%s", wifi.ip);
			ip[strcspn(ip, "/")] = 0;
			add_info(wifi.conn, ip);
		}
	}
	add_section("Networks");
	add_button(A_WSCAN, 0, wifi.scanning ? "Scanning…" : "Scan for networks", 0, wifi.scanning);
	int shown = 0;
	for (int i = 0; i < wifi.nnet; i++) {
		if (i == cur) continue;
		sig_text(&wifi.net[i], s, sizeof s);
		row *r = add_nav(A_WNET, i, IC_NONE, wifi.net[i].ssid, s, NULL);
		r->sig = wifi.net[i].signal; r->lock = wifi_secure(&wifi.net[i]);
		shown++;
	}
	if (!shown) add_note(wifi.listed ? "No other networks found." : "Looking for networks…");
	add_note(wifi.status);
}

static void build_wifi_net(void)
{
	char s[96];
	int connected = 0;
	for (int i = 0; i < wifi.nnet; i++) if (!strcmp(wifi.net[i].ssid, wsel.ssid)) { wsel.inuse = wifi.net[i].inuse; wsel.signal = wifi.net[i].signal; wsel.saved = wifi.net[i].saved; snprintf(wsel.uuid, sizeof wsel.uuid, "%s", wifi.net[i].uuid); }
	connected = wsel.inuse;
	add_section(wsel.ssid);
	add_info("Status", connected ? "Connected" : wsel.saved ? "Saved, not connected" : "Not saved");
	snprintf(s, sizeof s, "%d %%", wsel.signal);
	add_info("Signal", s);
	add_info("Security", wsel.sec[0] ? wsel.sec : "Open (no password)");
	if (connected) {
		add_info("IP address", wifi.ip);
		add_info("Gateway", wifi.gw);
		add_info("Interface", wifi.dev);
		add_info("MAC address", wifi.mac);
	}
	add_section(NULL);
	if (!connected) add_button(A_WCONNECT, 0, "Connect", 1, job_running(T_WACT));
	else add_button(A_WDISC, 0, "Disconnect", 0, job_running(T_WACT));
	if (wsel.saved) add_button(A_WFORGET, 0, "Forget this network", 2, job_running(T_WACT));
	add_note(wifi.status);
}

static void build_wifi_pass(void)
{
	char s[160];
	snprintf(s, sizeof s, "Password for “%s”", wsel.ssid);
	add_section(s);
	add(R_FIELD, A_FIELD, 0, NULL);
	add_toggle(A_PWSHOW, "Show password", NULL, pw_show, 0);
	add_section(NULL);
	add_button(A_PWCONNECT, 0, job_running(T_WACT) ? "Connecting…" : "Connect", 1, strlen(pw) < 8 && wifi_secure(&wsel) ? 1 : job_running(T_WACT));
	if (wifi_secure(&wsel) && strlen(pw) < 8) add_note("WPA passwords have at least 8 characters.");
	add_note(wifi.status);
}

static void build_bt(void)
{
	char s[160];
	if (bt.present == 0) { add_note("No Bluetooth adapter found (is bluetoothd running?)."); add_note(bt.status); return; }
	add_toggle(A_BTPOWER, "Bluetooth", bt.powered < 0 ? "Checking…" : bt.powered ? "On" : "Off", bt.powered > 0, bt.powered < 0 || bt.busy);
	if (bt.powered <= 0) { add_note(bt.status); return; }
	add_section("Paired devices");
	int np = 0;
	for (int i = 0; i < bt.ndev; i++) {
		if (bt.dev[i].paired <= 0) continue;
		add_nav(A_BTDEV, i, IC_NONE, bt.dev[i].name, bt.dev[i].connected > 0 ? "Connected" : "Not connected", NULL);
		np++;
	}
	if (!np) add_note("No paired devices.");
	add_section("Other devices");
	if (bt.scanning) {
		long left = (long)((bt.scan_until - now_ms()) / 1000);
		snprintf(s, sizeof s, "Scanning… %ld s", left < 0 ? 0 : left);
		add_button(A_BTSCAN, 0, s, 0, 1);
	} else add_button(A_BTSCAN, 0, "Scan for devices", 0, bt.busy);
	int no = 0;
	for (int pass = 0; pass < 2; pass++)            /* named devices first, then the ones without a name */
		for (int i = 0; i < bt.ndev; i++) {
			if (bt.dev[i].paired > 0 || bt.dev[i].named != !pass) continue;
			if (pass) {
				snprintf(s, sizeof s, "%s · tap to pair", bt.dev[i].mac);
				add_nav(A_BTPAIR, i, IC_NONE, "Unnamed device", s, NULL);
			} else add_nav(A_BTPAIR, i, IC_NONE, bt.dev[i].name, "Tap to pair", NULL);
			no++;
		}
	if (!no && !bt.scanning) add_note("Make the other device visible, then scan.");
	add_note(bt.status);
}

static void build_bt_dev(void)
{
	add_section(bsel.name);
	add_info("Address", bsel.mac);
	add_info("Status", bsel.connected > 0 ? "Connected" : "Not connected");
	add_section(NULL);
	if (bsel.connected > 0) add_button(A_BTDISC, 0, "Disconnect", 0, bt.busy);
	else add_button(A_BTCONNECT, 0, bt.busy ? "Working…" : "Connect", 1, bt.busy);
	add_button(A_BTREMOVE, 0, "Forget this device", 2, bt.busy);
	add_note(bt.status);
}

static void build_sound(void)
{
	char s[200];
	add_section("Output");
	add_slider(A_VOL, "Volume", snd.vol, snd.vol < 0);
	add_toggle(A_MUTE, "Mute", NULL, snd.mute > 0, snd.mute < 0);
	snprintf(s, sizeof s, "%s%s%s%s", snd.port_desc[0] ? snd.port_desc : "—", snd.port_avail[0] ? " (" : "", snd.port_avail, snd.port_avail[0] ? ")" : "");
	add_info("Output port", s);
	add_info("Device", snd.sink_desc);
	add_section("Microphone");
	if (snd.have_mic > 0) {
		add_slider(A_MIC, "Microphone volume", snd.mic_vol, snd.mic_vol < 0);
		add_toggle(A_MICMUTE, "Mute microphone", NULL, snd.mic_mute > 0, snd.mic_mute < 0);
		add_info("Input", snd.src_desc);
	} else add_note(snd.have_mic < 0 ? "Checking…" : "No microphone input available (only the output monitor).");
	add_note(snd.status);
}

static void build_power(void)
{
	char s[200], st[32], hl[32];
	if (!bat_dir[0]) add_note("No battery found.");
	else {
		long long cap = bat_ll("capacity", -1);
		bat_str("status", st, sizeof st);
		add_section("Battery");
		snprintf(s, sizeof s, "%lld %%", cap);
		add_info("Charge", cap >= 0 ? s : NULL);
		add_info("State", st);
		long long tte = bat_ll("time_to_empty_now", -1), ttf = bat_ll("time_to_full_now", -1);
		if (!strcmp(st, "Discharging") && tte > 0) { human_dur((long)tte, s, sizeof s); add_info("Time left", s); }
		else if (!strcmp(st, "Charging") && ttf > 0) { human_dur((long)ttf, s, sizeof s); add_info("Time to full", s); }
		long long cf = bat_ll("charge_full", -1), cd = bat_ll("charge_full_design", -1);
		bat_str("health", hl, sizeof hl);
		if (cf > 0 && cd > 0) snprintf(s, sizeof s, "%lld %% · %lld of %lld mAh%s%s", cf * 100 / cd, cf / 1000, cd / 1000, hl[0] ? " · " : "", hl);
		else snprintf(s, sizeof s, "%s", hl);
		add_info("Health", s);
		long long cyc = bat_ll("cycle_count", -1);
		if (cyc >= 0) { snprintf(s, sizeof s, "%lld", cyc); add_info("Charge cycles", s); }
		long long uv = bat_ll("voltage_now", -1), ua = bat_ll("current_now", 0);
		if (uv > 0) { snprintf(s, sizeof s, "%.2f V · %+.2f A · %+.2f W", uv / 1e6, ua / 1e6, uv / 1e6 * ua / 1e6); add_info("Battery", s); }
		long long t = bat_ll("temp", -10000);
		if (t > -1000) { snprintf(s, sizeof s, "%.1f °C", t / 10.0); add_info("Temperature", s); }
	}
	if (ina_path[0]) {
		long long uw = read_ll(ina_path, -1);
		if (uw >= 0) { snprintf(s, sizeof s, "%.2f W", uw / 1e6); add_info("System power (INA230)", s); }
	}
	if (chg_dir[0]) {
		char p[PATH_MAX + 32];
		snprintf(p, sizeof p, "%s/online", chg_dir);
		int on = (int)read_ll(p, 0);
		snprintf(p, sizeof p, "%s/input_current_limit", chg_dir);
		long long lim = read_ll(p, -1);
		if (on && lim > 0) snprintf(s, sizeof s, "Connected · input limit %.1f A", lim / 1e6);
		else snprintf(s, sizeof s, "%s", on ? "Connected" : "Not connected");
		add_info("Charger", s);
	}
	add_section("Sleep");
	add_toggle(A_NOSUSP, "Prevent suspend", "The tablet stays awake with the screen off", nosuspend, 0);
	add_section("Power profile");
	static const char *pn[] = { "balanced", "throughput-performance", "powersave" };
	static const char *pt[] = { "Balanced", "Performance", "Power saver" };
	static const char *ps[] = { "Ondemand, I/O wait not counted as load", "Eager ondemand: fastest response", "Lazy ondemand: longest battery life" };
	int known = 0;
	for (int i = 0; i < 3; i++) {
		add_radio(A_PROF, i, pt[i], ps[i], !strcmp(profile, pn[i]));
		if (!strcmp(profile, pn[i])) known = 1;
	}
	if (profile_busy) add_note("Switching profile…");
	else if (!known && profile[0]) { snprintf(s, sizeof s, "Active tuned profile: %s", profile); add_note(s); }
	else if (!profile[0]) add_note("tuned is not running (no active profile).");
	add_note(pwr_status);
}

static void build_time(void)
{
	char s[160];
	tz_now(s, sizeof s);
	add_section(NULL);
	add_info("Now", s);
	add_info("Set automatically", "From the network (NTP)");
	add_section(NULL);
	add_nav(A_PAGE, PG_TZREG, IC_NONE, "Time zone", tz_cur, NULL);
	if (wz && !tz_busy && !tz_status[0]) add_note("Choose your time zone: the clock is set from the network once Wi‑Fi is on.");
	if (tz_busy) add_note("Setting the time zone…");
	add_note(tz_status);
}

static void build_tzreg(void)
{
	add_radio(A_TZ, -1, "UTC", "Coordinated Universal Time", !strcmp(tz_cur, "UTC") || !strcmp(tz_cur, "Etc/UTC"));
	add_section(NULL);
	for (int i = 0; i < TZ_NREG; i++) {
		size_t l = strlen(tz_regs[i]);
		int on = !strncmp(tz_cur, tz_regs[i], l) && tz_cur[l] == '/';
		add_nav(A_TZREG, i, IC_NONE, tz_regs[i], on ? tz_cur + l + 1 : "", NULL);
	}
	if (!tz_n) add_note("No time zone list found (tzdata missing?).");
	add_note(tz_status);
}

static void build_tz(void)
{
	char c[80];
	size_t l = strlen(tz_regs[tz_reg]);
	for (int i = 0; i < tz_n && nrows < MAXROWS - 2; i++) {
		if (strncmp(tz_zone[i], tz_regs[tz_reg], l) || tz_zone[i][l] != '/') continue;
		tz_city(tz_zone[i], c, sizeof c);
		add_radio(A_TZ, i, c, NULL, !strcmp(tz_cur, tz_zone[i]));
	}
	if (tz_busy) add_note("Setting the time zone…");
	add_note(tz_status);
}

static void build_remote(void)
{
	char s[200];
	int nopin = pn.known == 1 && !pn.pinset;
	add_section("SSH");
	if (ra.active < 0) snprintf(s, sizeof s, "Checking…");
	else if (nopin && !ra.active) snprintf(s, sizeof s, "Choose your PIN first (Security & lock screen)");
	else snprintf(s, sizeof s, "%s", ra.active ? (ra.enabled > 0 ? "Running · starts with the tablet" : "Running") : "Off");
	add_toggle(A_SSH, "SSH server", s, ra.active > 0, ra.active < 0 || ra.busy || (nopin && !ra.active));
	add_toggle(A_REACH, "Stay reachable when the screen is off", !ra.lock ? "Not available on this device" : ra.reach ? "The tablet sleeps; Wi‑Fi stays connected and wakes it" : "Off · Wi‑Fi turns off while the tablet sleeps", ra.reach, !ra.lock || job_running(T_REACH));
	add_note(ra.reach ? "Asleep, the tablet keeps its Wi‑Fi connection and wakes up by itself when something arrives for it "
		"(SSH, notifications). This uses a little more battery than letting Wi‑Fi turn off." :
		"Asleep, Wi‑Fi is off: the longest battery life, but nothing can reach the tablet until you wake it.");
	add_note(ra.status);
	add_section("Connect");
	add_info("Wi‑Fi address", ra.v4[0] ? ra.v4 : "Not connected");
	if (ra.v6[0]) add_info("Wi‑Fi IPv6", ra.v6);
	if (ra.usb4[0]) { snprintf(s, sizeof s, "%s%s", ra.usb4, ra.usb ? "" : " · no cable"); add_info("USB", s); }
	{
		struct passwd *pw_ = getpwuid(getuid());
		const char *u = pw_ ? pw_->pw_name : getenv("USER");
		const char *ip = ra.v4[0] ? ra.v4 : ra.usb4[0] && ra.usb ? ra.usb4 : NULL;
		if (ip) { snprintf(s, sizeof s, "ssh %s@%s", u ? u : "user", ip); add_info("From a computer", s); }
	}
	if (ra.wd >= 0) add_info("Wi‑Fi watchdog", ra.wd ? "On · reconnects after a drop" : "Off");
	add_section("Keys");
	snprintf(s, sizeof s, "%d", ra.nkeys < 0 ? 0 : ra.nkeys);
	add_info("Computers that can log in", ra.nkeys > 0 ? s : "None yet");
	add_button(A_SSHKEY, 0, job_running(T_SSHKEY) ? "Adding…" : "Add a key from the clipboard", 0, job_running(T_SSHKEY));
	add_note(ra.keymsg);
	if (ra.active > 0 && !nopin) {
		if (ra.pw) snprintf(s, sizeof s, "Password login is on until %s · tap to end it now", ra.pwend[0] ? ra.pwend : "10 minutes after it started");
		add_button(A_SSHPW, 0, ra.pw ? s : "Allow password login for 10 minutes", 0, job_running(T_SSHPW));
	}
	add_note("Only computers whose public key is in ~/.ssh/authorized_keys can log in; passwords are not accepted. "
		"To add your computer: copy its public key (the one line of ~/.ssh/id_ed25519.pub) to the tablet's clipboard and "
		"tap Add, or allow password login for 10 minutes and run ssh-copy-id with the address above (your PIN is the password).");
}

static void build_defapps(void)
{
	for (int c = 0; c < NDACAT; c++) add_nav(A_DACAT, c, IC_NONE, dacat[c].label, da_name(da_cur[c]), NULL);
	add_note(da_status);
	add_note("Used when a file or a link is opened (xdg-open).");
}

static void build_defapp(void)
{
	int c = da_sel, any = 0, cur_listed = 0;
	for (int i = 0; i < nda; i++) {
		if (!da_handles(&da[i], c)) continue;
		int on = !strcmp(da[i].id, da_cur[c]);
		cur_listed |= on;
		add_radio(A_DAPP, i, da[i].name, NULL, on);
		any = 1;
	}
	if (da_cur[c][0] && !cur_listed) add_info("Current", da_name(da_cur[c]));
	if (!any) add_note("No installed app opens these files.");
	if (da_busy) add_note("Saving…");
	add_note(da_status);
}

static void build_notif(void)
{
	char s[96];
	add_toggle(A_DND, "Do not disturb", nt.paused < 0 ? "Notifications are not available (dunst is not running)" :
		nt.paused ? "Notifications wait until you turn it off" : "Notifications pop up", nt.paused > 0, nt.paused < 0 || job_running(T_DNDSET));
	if (nt.paused > 0 && nt.waiting > 0) { snprintf(s, sizeof s, "%d", nt.waiting); add_info("Waiting", s); }
	if (nt.history >= 0) { snprintf(s, sizeof s, "%d", nt.history); add_info("In the history", s); }
	add_section(NULL);
	add_button(A_NTCLEAR, 0, "Dismiss all notifications", 0, nt.paused < 0);
	add_note("Do not disturb holds new notifications back; they show when it is turned off.");
}

static void build_storage(void)
{
	char a[32], b[32], s[160];
	add_section(NULL);
	human_bytes(stg.used, a, sizeof a); human_bytes(stg.tot, b, sizeof b);
	snprintf(s, sizeof s, "%s of %s", a, b);
	add_info("Used", s);
	human_bytes(stg.fr, a, sizeof a);
	add_info("Free", a);
	add_section("Used by");
	if (!stg.have) add_note("Measuring…");
	else {
		static const char *const lab[] = { "Videos", "Pictures", "Music", "Downloads", "Documents" };
		long long listed = 0;
		for (int i = SK_VID; i <= SK_DOC; i++) {
			listed += stg.kb[i];
			if (stg.kb[i] < 1024) continue;                     /* empty or missing folders are left out */
			human_bytes((unsigned long long)stg.kb[i] * 1024, a, sizeof a);
			add_info(lab[i], a);
		}
		human_bytes((unsigned long long)stg.kb[SK_CACHE] * 1024, a, sizeof a);
		add_info("App caches", a);
		long long other = stg.kb[SK_HOME] - listed - stg.kb[SK_CACHE];
		human_bytes((unsigned long long)(other > 0 ? other : 0) * 1024, a, sizeof a);
		add_info("Other files and app data", a);
		human_bytes((unsigned long long)stg.kb[SK_APK] * 1024, a, sizeof a);
		add_info("Package cache", a);
		long long sys = (long long)(stg.used / 1024) - stg.kb[SK_HOME] - stg.kb[SK_APK];
		human_bytes((unsigned long long)(sys > 0 ? sys : 0) * 1024, a, sizeof a);
		add_info("System and apps", a);
	}
	add_section("Caches");
	human_bytes((unsigned long long)stg.kb[SK_CLEAR] * 1024, a, sizeof a);
	if (stg.confirm) {
		snprintf(s, sizeof s, "Remove %s of thumbnails and download caches? Your own files are not touched; the caches fill again as needed.", a);
		add_note(s);
		snprintf(s, sizeof s, "Clear %s", a);
		add_button(A_STYES, 0, s, 2, job_running(T_CLEAR));
		add_button(A_STNO, 0, "Cancel", 0, 0);
	} else {
		add_button(A_STCLEAR, 0, job_running(T_CLEAR) ? "Clearing…" : "Clear caches", 0, !stg.have || job_running(T_CLEAR));
		snprintf(s, sizeof s, "Video thumbnails (Smedio), yt-dlp's cache and picture thumbnails: %s.", stg.have ? a : "…");
		add_note(s);
	}
	add_note(stg.status);
}

static void build_lang(void)
{
	char s[160];
	add_section("Language");
	lang_name(kb.lang, s, sizeof s);
	add_info("Language", s);
	add_info("Locale", kb.lang);
	add_note("MiLux and its apps are in English for now.");
	add_section("Keyboard height");
	add_radio(A_KBH, 0, "Small", NULL, kb.height == 0);
	add_radio(A_KBH, 1, "Medium", "Default", kb.height == 1);
	add_radio(A_KBH, 2, "Large", NULL, kb.height == 2);
	add_section("Extra layouts");
	for (int i = 0; i < KB_NLAY; i++) add_toggle(A_KBLAY, kb_layname[i], NULL, kb.extra >> i & 1, 0)->arg = i;
	add_note("English (QWERTY), symbols and emoji are always there; the keyboard's layout key steps through the layouts "
		"turned on here.");
}

static void build_update(void)
{
	char s[200], d[64];
	int run_ = up_running(), inst = !strcmp(up.state, "installing"), chk = !strcmp(up.state, "checking");
	add_section(NULL);
	if (chk) snprintf(s, sizeof s, "Checking for updates…");
	else if (inst) snprintf(s, sizeof s, "Installing updates…");
	else if (!strcmp(up.state, "available")) snprintf(s, sizeof s, "%d update%s available", up.count, up.count == 1 ? "" : "s");
	else if (!strcmp(up.state, "uptodate")) snprintf(s, sizeof s, "The system is up to date");
	else if (!strcmp(up.state, "done")) snprintf(s, sizeof s, "Updates installed");
	else if (!strcmp(up.state, "failed")) snprintf(s, sizeof s, "The last attempt failed");
	else snprintf(s, sizeof s, "Not checked yet");
	add_info("Status", s);
	if (up.checked > 0) {
		time_t t = up.checked;
		struct tm tm;
		localtime_r(&t, &tm);
		strftime(d, sizeof d, "%e %b, %H:%M", &tm);
		add_info("Last check", d);
	}
	if ((inst || !strcmp(up.state, "failed")) && up.last[0]) add_note(up.last);
	add_section(NULL);
	add_button(A_UPCHECK, 0, chk ? "Checking…" : "Check for updates", strcmp(up.state, "available") ? 1 : 0, run_);
	if (!strcmp(up.state, "available") && up.count > 0) {
		if (up.confirm && !run_) {             /* a confirmation step before apk upgrade */
			snprintf(s, sizeof s, "Install %d update%s? It takes a few minutes; keep the tablet charging and don’t turn it off. "
				"Apps keep running meanwhile.", up.count, up.count == 1 ? "" : "s");
			add_note(s);
			snprintf(s, sizeof s, "Install %d update%s", up.count, up.count == 1 ? "" : "s");
			add_button(A_UPYES, 0, s, 1, 0);
			add_button(A_UPNO, 0, "Cancel", 0, 0);
		} else add_button(A_UPAPPLY, 0, inst ? "Installing…" : "Install updates", 1, run_);
	}
	add_note(up.status);
	if (!strcmp(up.state, "done")) add_note("Some changes (kernel, graphics, the desktop) take effect after a restart.");
	if (up.nlist && !inst && strcmp(up.state, "done") && strcmp(up.state, "uptodate")) {
		add_section("Packages");
		for (int i = 0; i < up.nlist; i++) add_note(up.list[i]);
		if (up.count > up.nlist) { snprintf(s, sizeof s, "… and %d more", up.count - up.nlist); add_note(s); }
	}
	add_note("Keep the tablet charging while it installs. Packages come from postmarketOS and Alpine Linux.");
}

static void build_dev(void)
{
	char s[160];
	add_toggle(A_DEVOPTS, "Show developer options", NULL, devopts, 0);
	add_section("Stay awake");
	add_toggle(A_DEVMODE, "Development mode", "No auto-suspend and no idle screen-off (milux-devmode)", devmode_on(), job_running(T_DEVMODE));
	add_toggle(A_NOSUSP, "Prevent suspend", "The tablet stays awake with the screen off", nosuspend, 0);
	add_toggle(A_NOIDLE, "Keep screen on", "Never dim, lock or turn off the screen when idle", noidle, 0);
	add_section("Networking");
	if (!usbnet_on()) snprintf(s, sizeof s, "Off · a computer on USB can't reach the tablet");
	else if (ra.usb4[0]) snprintf(s, sizeof s, "%s · %s", ra.usb4, ra.usb ? "cable connected" : "no cable");
	else snprintf(s, sizeof s, "On");
	add_toggle(A_USBNET, "USB networking", s, usbnet_on(), job_running(T_USBNET));
	if (usbnet_on()) add_note("A computer connected by USB gets an address from the tablet and can reach it at 172.16.42.1 "
		"(SSH too, when it is on in Remote access). Turn it off when you are not developing.");
	add_note(usbnet_msg);
	add_info("Wi‑Fi address", ra.v4[0] ? ra.v4 : "Not connected");
	add_section("System log");
	add_button(A_DEVLOG, 0, devlog_busy ? "Reading…" : ndevlog ? "Read the log again" : "Show recent system log", 0, devlog_busy);
	if (ndevlog) add_note("Warnings and errors since this boot, newest last:");
	for (int i = 0; i < ndevlog; i++) add_note(devlog[i]);
}

/* About > Create bug report: milux-bugreport@USER.service runs /usr/bin/milux-bugreport as root (kernel log, journal,
 * crash records; Wi-Fi names removed) and leaves milux-bugreport-DATE.tar.gz in the user's home (polkit:
 * 50-milux-settings.rules lets a user start it only for their own name) */
static struct { int busy; char status[300]; } bugrep;
static void bugrep_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg;
	char l[240];
	last_line(out, l, sizeof l);
	bugrep.busy = 0;
	const char *b = strrchr(l, '/');
	if (status || !strstr(l, "milux-bugreport-")) snprintf(bugrep.status, sizeof bugrep.status, "Could not create the report%s%s", l[0] ? ": " : ".", l);
	else snprintf(bugrep.status, sizeof bugrep.status, "Saved in your home folder: %s. Attach it to your report.", b ? b + 1 : l);
}

static void build_about(void)
{
	char s[256], os[128] = "MiLux", ver[64] = "", build[64] = "";
	add(R_LOGO, 0, 0, NULL);
	FILE *f = fopen("/usr/lib/os-release", "re");
	if (f) {
		char line[256];
		while (fgets(line, sizeof line, f)) {
			line[strcspn(line, "\n")] = 0;
			char *v = strchr(line, '=');
			if (!v) continue;
			*v++ = 0;
			if (*v == '"') { v++; v[strcspn(v, "\"")] = 0; }
			if (!strcmp(line, "PRETTY_NAME")) snprintf(os, sizeof os, "%s", v);
			else if (!strcmp(line, "VERSION")) snprintf(ver, sizeof ver, "%s", v);
			else if (!strcmp(line, "BUILD_ID")) snprintf(build, sizeof build, "%s", v);
		}
		fclose(f);
	}
	snprintf(rows[nrows - 1].t, sizeof rows[0].t, "%s", os);
	snprintf(rows[nrows - 1].s, sizeof rows[0].s, "%s%s%s", ver, build[0] ? " · " : "", build);
	add_section("Software");
	snprintf(s, sizeof s, "%s%s%s", ver[0] ? ver : "—", build[0] ? " · build " : "", build);
	add_info("Version", s);
	rows[nrows - 1].act = A_VERTAP;
	add_note(about_note);
	struct utsname u;
	if (!uname(&u)) { add_info("Kernel", u.release); add_info("Kernel build", u.version); }
	add_info("Settings app", "milux-settings " VERSION);
	add_section("Help");
	add_button(A_BUGREP, 0, bugrep.busy ? "Collecting the report…" : "Create bug report", 0, bugrep.busy);
	add_note(bugrep.status[0] ? bugrep.status : "Collects versions, logs and crash records (no Wi-Fi names, passwords or your files) into one file in your home folder.");
	add_section("Hardware");
	char model[128] = "";
	read_small("/proc/device-tree/model", model, sizeof model);
	trim(model);
	add_info("Device", model[0] ? model : "Unknown");
	char compat[256] = "";
	int cn = read_small("/proc/device-tree/compatible", compat, sizeof compat);
	for (int i = 0; i < cn - 1; i++) if (!compat[i]) compat[i] = ' ';
	const char *soc = strstr(compat, "tegra124") ? "NVIDIA Tegra K1" : strstr(compat, "tegra") ? "NVIDIA Tegra" : "";
	int ncpu = (int)sysconf(_SC_NPROCESSORS_CONF);
	long long mx = read_ll("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", 0);
	char core[32] = "";
	{
		char ci[4096];
		read_small("/proc/cpuinfo", ci, sizeof ci);
		char *p = strstr(ci, "CPU part");
		if (p && (p = strchr(p, ':'))) {
			long part = strtol(p + 1, NULL, 16);
			snprintf(core, sizeof core, "%s", part == 0xc0f ? "Cortex-A15" : part == 0xc07 ? "Cortex-A7" : part == 0xc09 ? "Cortex-A9" : "ARM");
		}
	}
	if (mx > 0) snprintf(s, sizeof s, "%s%s%d × %s · up to %.2f GHz", soc, soc[0] ? " · " : "", ncpu, core, mx / 1e6);
	else snprintf(s, sizeof s, "%s%s%d × %s", soc, soc[0] ? " · " : "", ncpu, core);
	add_info("Processor", s);
	{
		char gpu[160] = "";
		for (int i = 0; i < 4; i++) {
			char p[96], l[PATH_MAX];
			snprintf(p, sizeof p, "/sys/class/drm/card%d/device/driver", i);
			ssize_t n = readlink(p, l, sizeof l - 1);
			if (n <= 0) continue;
			l[n] = 0;
			const char *b = strrchr(l, '/');
			b = b ? b + 1 : l;
			if (!strcmp(b, "nouveau")) { snprintf(gpu, sizeof gpu, "%s", strstr(compat, "tegra124") ? "GK20A (Kepler, 192 cores) · nouveau" : "nouveau"); break; }
		}
		add_info("Graphics", gpu[0] ? gpu : "—");
	}
	{
		char mi[2048];
		read_small("/proc/meminfo", mi, sizeof mi);
		/* "in use" as free(1) counts it: MemAvailable is far too pessimistic on this 32-bit SoC (it keeps
		 * back the highmem zone reserves), so it reported ~800 MB with ~330 MB really used */
		long long tot = 0, fr = 0, bu = 0, ca = 0, sr = 0;
		char *p;
		if ((p = strstr(mi, "MemTotal:"))) tot = atoll(p + 9);
		if ((p = strstr(mi, "MemFree:"))) fr = atoll(p + 8);
		if ((p = strstr(mi, "Buffers:"))) bu = atoll(p + 8);
		if ((p = strstr(mi, "\nCached:"))) ca = atoll(p + 8);
		if ((p = strstr(mi, "SReclaimable:"))) sr = atoll(p + 13);
		long long used = tot - fr - bu - ca - sr;
		char b[32];
		human_bytes((unsigned long long)(used > 0 ? used : 0) * 1024, b, sizeof b);
		/* RAM is sold in whole GB: 2003164 kB of usable memory is the 2 GB part */
		snprintf(s, sizeof s, "%lld GB · %s in use", (tot + 512 * 1024) / (1024 * 1024), b);
		add_info("Memory", s);
	}
	{
		struct statvfs v;
		if (!statvfs(homedir[0] ? homedir : "/", &v)) {
			unsigned long long tot = (unsigned long long)v.f_blocks * v.f_frsize, fr = (unsigned long long)v.f_bavail * v.f_frsize;
			unsigned long long used = (unsigned long long)(v.f_blocks - v.f_bfree) * v.f_frsize;
			char a[32], b[32], c[32];
			human_bytes(used, a, sizeof a); human_bytes(fr, b, sizeof b); human_bytes(tot, c, sizeof c);
			snprintf(s, sizeof s, "%s used · %s free of %s", a, b, c);
			add_info("Storage", s);
		}
	}
	{
		char up[64];
		read_small("/proc/uptime", up, sizeof up);
		human_dur(atol(up), s, sizeof s);
		add_info("Uptime", s);
	}
	add_note("MiLux: mainline Linux for the Xiaomi Mi Pad 1, based on postmarketOS with Sxmo on sway.");
}

/* ---- layout ---- */
static int thumb_cols(void) { regions(); return CW > H ? 4 : 3; }
static int thumbs_count(int set) { int n = 0; for (int i = 0; i < nwp; i++) if (wps[i].user == set) n++; return n; }
static void thumb_cell(int *cw, int *ch)
{
	int cols = thumb_cols(), gap = 12;
	*cw = (colw - gap * (cols - 1)) / cols;
	*ch = *cw * 4 / 3;
}

static int note_lines;
static void count_line(const char *l, int i, void *c) { (void)l; (void)i; (void)c; note_lines++; }

static void build_rows(void)
{
	nrows = 0;
	switch (PAGE) {
	case PG_MAIN: build_main(); break;
	case PG_WALL: build_wall(); break;
	case PG_DISPLAY: build_display(); break;
	case PG_WIFI: build_wifi(); break;
	case PG_WIFI_NET: build_wifi_net(); break;
	case PG_WIFI_PASS: build_wifi_pass(); break;
	case PG_BT: build_bt(); break;
	case PG_BT_DEV: build_bt_dev(); break;
	case PG_SOUND: build_sound(); break;
	case PG_POWER: build_power(); break;
	case PG_ABOUT: build_about(); break;
	case PG_TIME: build_time(); break;
	case PG_TZREG: build_tzreg(); break;
	case PG_TZ: build_tz(); break;
	case PG_REMOTE: build_remote(); break;
	case PG_DEFAPPS: build_defapps(); break;
	case PG_DEFAPP: build_defapp(); break;
	case PG_NOTIF: build_notif(); break;
	case PG_STORAGE: build_storage(); break;
	case PG_LANG: build_lang(); break;
	case PG_UPDATE: build_update(); break;
	case PG_DEV: build_dev(); break;
	case PG_PIN: build_pin(); break;
	case PG_PINPAD: build_pinpad(); break;
	case PG_CRYPT: build_crypt(); break;
	case PG_PRIV: build_priv(); break;
	case PG_WELCOME: build_welcome(); break;
	case PG_DONE: build_done(); break;
	}
	if (wz && PAGE != PG_WELCOME && PAGE != PG_DONE && wz_step(PAGE) > 0) {     /* a setup step: Next / Skip */
		char t[64];
		add_section(NULL);
		if (PAGE == PG_PIN && pn.known == 1 && !pn.pinset) snprintf(t, sizeof t, "Step %d of %d · choose your PIN to continue", wz_step(PAGE), WZ_N - 2);
		else snprintf(t, sizeof t, "Step %d of %d · Next is at the top right · you can change this later in Settings", wz_step(PAGE), WZ_N - 2);
		add_note(t);
	}
	regions();
	colw = CW - 32 > 680 ? 680 : CW - 32;
	colx = PX0 + (CW - colw) / 2;
	int y = HDR + 12;
	for (int i = 0; i < nrows; i++) {
		row *r = &rows[i];
		r->card = is_card(r->type);
		r->gfirst = r->card && (i == 0 || !rows[i - 1].card);
		r->glast = r->card && (i == nrows - 1 || !rows[i + 1].card);
		if (r->gfirst && i > 0 && rows[i - 1].type != R_SECTION) y += 12;
		if (r->card && !r->gfirst) y += ROW_GAP;            /* separated list items (M3 Expressive) */
		r->y = y;
		switch (r->type) {
		case R_SECTION: r->h = r->t[0] ? (i == 0 ? 36 : 48) : 16; break;
		case R_NAV: case R_TOGGLE: case R_RADIO: r->h = r->s[0] ? 72 : 60; break;
		case R_SLIDER: r->h = 96; break;
		case R_INFO: {
			int tw = text_width(r->t, 17), vw = text_width(r->v, 16);
			r->twoline = tw + vw + 56 > colw;
			r->h = r->twoline ? 72 : 56;
			break;
		}
		case R_BUTTON: if (i > 0 && rows[i - 1].type == R_BUTTON) y += 10, r->y = y; r->h = 56; break;
		case R_NOTE: note_lines = 0; wrap_text(r->s, 15, colw - 16, count_line, NULL); r->h = note_lines * 22 + 20; break;
		case R_THUMBS: {
			int cw, ch, n = thumbs_count(r->arg), cols = thumb_cols();
			thumb_cell(&cw, &ch);
			int nr = (n + cols - 1) / cols;
			r->h = nr * (ch + 40) ;
			break;
		}
		case R_LOGO: r->h = 260; break;
		case R_FIELD: r->h = 64; break;
		case R_KEYPAD: r->h = H - HDR - 24; break;
		}
		y += r->h;
	}
	content_h = y + 24;
}

static float max_scroll(void) { float m = content_h - H; return m > 0 ? m : 0; }

/* ================= drawing ================= */
#define L(v) ((v) * S)

static void draw_chevron(float cx, float cy, float sz, uint32_t c, int left)
{
	float w = sz * 0.12f, d = left ? -1 : 1;
	sd_line(cx - d * sz * 0.2f, cy - sz * 0.4f, cx + d * sz * 0.2f, cy, w, c, 255);
	sd_line(cx + d * sz * 0.2f, cy, cx - d * sz * 0.2f, cy + sz * 0.4f, w, c, 255);
}

static void draw_icon(int ic, float cx, float cy, float s)
{
	uint32_t c = C_WHITE;
	float w = s * 0.035f;
	switch (ic) {
	case IC_WALL:
		sd_rbox_stroke(cx - .30f * s, cy - .24f * s, cx + .30f * s, cy + .24f * s, .06f * s, .06f * s, c, 255);
		fill_tri(cx - .22f * s, cy + .17f * s, cx - .05f * s, cy - .06f * s, cx + .10f * s, cy + .17f * s, c, 255);
		fill_tri(cx + .00f * s, cy + .17f * s, cx + .12f * s, cy + .02f * s, cx + .23f * s, cy + .17f * s, c, 255);
		sd_disc(cx + .13f * s, cy - .09f * s, .055f * s, c, 255);
		break;
	case IC_DISPLAY:
		sd_disc(cx, cy, .15f * s, c, 255);
		for (int k = 0; k < 8; k++) {
			float a = k * (float)M_PI / 4, ca = cosf(a), sa = sinf(a);
			sd_line(cx + ca * .25f * s, cy + sa * .25f * s, cx + ca * .34f * s, cy + sa * .34f * s, w, c, 255);
		}
		break;
	case IC_WIFI: {
		float by = cy + .22f * s;
		sd_disc(cx, by - .02f * s, .055f * s, c, 255);
		for (int k = 1; k <= 3; k++) sd_arc(cx, by, .14f * s * k, .07f * s, 45, 135, c, 255);
		break;
	}
	case IC_BT: {
		float t = cy - .32f * s, b = cy + .32f * s, r = cx + .17f * s, l = cx - .17f * s;
		sd_line(cx, t, cx, b, w, c, 255);
		sd_line(cx, t, r, cy - .16f * s, w, c, 255);
		sd_line(r, cy - .16f * s, l, cy + .16f * s, w, c, 255);
		sd_line(cx, b, r, cy + .16f * s, w, c, 255);
		sd_line(r, cy + .16f * s, l, cy - .16f * s, w, c, 255);
		break;
	}
	case IC_SOUND:
		fill_rect((int)(cx - .30f * s), (int)(cy - .10f * s), (int)(.14f * s), (int)(.20f * s) + 1, c, 255);
		fill_tri(cx - .17f * s, cy - .10f * s, cx + .05f * s, cy - .30f * s, cx + .05f * s, cy + .30f * s, c, 255);
		fill_tri(cx - .17f * s, cy - .10f * s, cx + .05f * s, cy + .30f * s, cx - .17f * s, cy + .10f * s, c, 255);
		sd_arc(cx + .03f * s, cy, .17f * s, .06f * s, -45, 45, c, 255);
		sd_arc(cx + .03f * s, cy, .29f * s, .06f * s, -45, 45, c, 255);
		break;
	case IC_BATT:
		sd_rbox_stroke(cx - .32f * s, cy - .17f * s, cx + .24f * s, cy + .17f * s, .06f * s, .06f * s, c, 255);
		round_rect((int)(cx + .25f * s), (int)(cy - .07f * s), (int)(.07f * s) + 1, (int)(.14f * s), (int)(.03f * s), c, 255);
		round_rect((int)(cx - .25f * s), (int)(cy - .10f * s), (int)(.32f * s), (int)(.20f * s) + 1, (int)(.02f * s), c, 255);
		break;
	case IC_LOCK:
		sd_arc(cx, cy - .08f * s, .13f * s, .055f * s, 0, 180, c, 255);
		sd_line(cx - .13f * s, cy - .08f * s, cx - .13f * s, cy - .02f * s, .0275f * s, c, 255);
		sd_line(cx + .13f * s, cy - .08f * s, cx + .13f * s, cy - .02f * s, .0275f * s, c, 255);
		round_rect((int)(cx - .22f * s), (int)(cy - .03f * s), (int)(.44f * s), (int)(.33f * s), (int)(.05f * s), c, 255);
		break;
	case IC_PRIV:                       /* a location pin */
		sd_disc(cx, cy - .08f * s, .22f * s, c, 255);
		fill_tri(cx - .19f * s, cy + .02f * s, cx + .19f * s, cy + .02f * s, cx, cy + .32f * s, c, 255);
		sd_disc(cx, cy - .08f * s, .08f * s, icon_col[IC_PRIV], 255);
		break;
	case IC_TIME:                       /* a clock */
		sd_arc(cx, cy, .30f * s, .06f * s, -180, 180, c, 255);
		sd_line(cx, cy, cx, cy - .19f * s, w, c, 255);
		sd_line(cx, cy, cx + .13f * s, cy + .06f * s, w, c, 255);
		break;
	case IC_ABOUT:
		sd_arc(cx, cy, .30f * s, .06f * s, -180, 180, c, 255);
		sd_disc(cx, cy - .14f * s, .045f * s, c, 255);
		sd_line(cx, cy - .03f * s, cx, cy + .16f * s, w, c, 255);
		break;
	case IC_REMOTE:                     /* a terminal prompt: ">_" in a frame */
		sd_rbox_stroke(cx - .30f * s, cy - .24f * s, cx + .30f * s, cy + .24f * s, .06f * s, .05f * s, c, 255);
		sd_line(cx - .17f * s, cy - .09f * s, cx - .06f * s, cy, w, c, 255);
		sd_line(cx - .06f * s, cy, cx - .17f * s, cy + .09f * s, w, c, 255);
		sd_line(cx + .00f * s, cy + .10f * s, cx + .15f * s, cy + .10f * s, w, c, 255);
		break;
	case IC_APPS:                       /* four tiles */
		for (int k = 0; k < 4; k++)
			round_rect((int)(cx + (k % 2 ? .03f : -.25f) * s), (int)(cy + (k / 2 ? .03f : -.25f) * s), (int)(.22f * s), (int)(.22f * s), (int)(.05f * s), c, 255);
		break;
	case IC_NOTIF:                      /* a bell */
		sd_disc(cx, cy - .04f * s, .17f * s, c, 255);
		fill_tri(cx - .17f * s, cy - .04f * s, cx + .17f * s, cy - .04f * s, cx + .24f * s, cy + .16f * s, c, 255);
		fill_tri(cx - .17f * s, cy - .04f * s, cx + .24f * s, cy + .16f * s, cx - .24f * s, cy + .16f * s, c, 255);
		sd_disc(cx, cy + .23f * s, .06f * s, c, 255);
		break;
	case IC_STORAGE:                    /* a disk: three stacked bars */
		for (int k = 0; k < 3; k++) round_rect((int)(cx - .28f * s), (int)(cy + (k * .18f - .26f) * s), (int)(.56f * s), (int)(.14f * s), (int)(.04f * s), c, 255);
		break;
	case IC_LANG:                       /* a keyboard */
		sd_rbox_stroke(cx - .32f * s, cy - .20f * s, cx + .32f * s, cy + .20f * s, .05f * s, .05f * s, c, 255);
		for (int k = 0; k < 4; k++) sd_disc(cx + (k - 1.5f) * .13f * s, cy - .06f * s, .03f * s, c, 255);
		sd_line(cx - .15f * s, cy + .08f * s, cx + .15f * s, cy + .08f * s, w, c, 255);
		break;
	case IC_UPDATE:                     /* a down arrow onto a line */
		sd_line(cx, cy - .26f * s, cx, cy + .10f * s, w, c, 255);
		sd_line(cx - .13f * s, cy - .03f * s, cx, cy + .10f * s, w, c, 255);
		sd_line(cx + .13f * s, cy - .03f * s, cx, cy + .10f * s, w, c, 255);
		sd_line(cx - .24f * s, cy + .25f * s, cx + .24f * s, cy + .25f * s, w, c, 255);
		break;
	case IC_DEV:                        /* "{ }" */
		sd_line(cx - .12f * s, cy - .24f * s, cx - .26f * s, cy, w, c, 255);
		sd_line(cx - .26f * s, cy, cx - .12f * s, cy + .24f * s, w, c, 255);
		sd_line(cx + .12f * s, cy - .24f * s, cx + .26f * s, cy, w, c, 255);
		sd_line(cx + .26f * s, cy, cx + .12f * s, cy + .24f * s, w, c, 255);
		break;
	case IC_AIR:                        /* an aeroplane seen from above */
		sd_line(cx, cy - .30f * s, cx, cy + .26f * s, .05f * s, c, 255);
		fill_tri(cx, cy - .08f * s, cx - .32f * s, cy + .08f * s, cx + .32f * s, cy + .08f * s, c, 255);
		fill_tri(cx, cy + .14f * s, cx - .13f * s, cy + .26f * s, cx + .13f * s, cy + .26f * s, c, 255);
		break;
	case IC_SENS:                       /* a camera lens, struck through */
		sd_arc(cx, cy, .24f * s, w, -180, 180, c, 255);
		sd_disc(cx, cy, .09f * s, c, 255);
		sd_line(cx - .30f * s, cy - .30f * s, cx + .30f * s, cy + .30f * s, w, c, 255);
		break;
	}
}

/* ---- Papirus icons for the pages (sidebar, portrait list): rendered once by rsvg-convert into the cache at
 * PIC px, kept straight ARGB (8 x 36 KB); the drawn squircle glyphs remain only as a fallback ---- */
#define PIC 96
static const char *const ic_name[] = { NULL, "preferences-desktop-wallpaper", "preferences-desktop-display",
	"preferences-system-network", "preferences-system-bluetooth", "preferences-desktop-sound", "gnome-power-manager",
	"hardinfo", "preferences-desktop-user-password", "preferences-system-privacy", "preferences-system-time",
	"preferences-desktop-remote-desktop", "preferences-desktop-default-applications", "preferences-desktop-notification", "baobab",
	"preferences-desktop-locale", "system-software-update", "applications-development", NULL, NULL };
static uint32_t *picon[IC_N];

/* one visual size for every icon (as milux-home): the content's bounding box is fitted, aspect kept and
 * centred, into the PIC square; shapes that fill their box are shrunk a little (to sqrt(circle coverage /
 * coverage), at least 0.90) so that they weigh as much as round or thin ones. img: straight RGBA, PIC x PIC */
static uint32_t *picon_norm(const uint8_t *img)
{
	int x0 = PIC, y0 = PIC, x1 = -1, y1 = -1;
	double sum = 0;
	for (int y = 0; y < PIC; y++)
		for (int x = 0; x < PIC; x++)
			if (img[(y * PIC + x) * 4 + 3] > 10) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
	if (x1 < 0) return NULL;
	int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
	for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) sum += img[(y * PIC + x) * 4 + 3];
	float cov = (float)(sum / (255.0 * bw * bh)), f = cov > 0.785f ? sqrtf(0.785f / cov) : 1;
	if (f < 0.90f) f = 0.90f;
	int box = (int)(PIC * f + 0.5f), dw = box, dh = box;
	if (bw > bh) dh = bh * box / bw; else if (bh > bw) dw = bw * box / bh;
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	uint32_t *o = calloc(PIC * PIC, 4);
	if (!o) return NULL;
	int ox = (PIC - dw) / 2, oy = (PIC - dh) / 2;
	for (int y = 0; y < dh; y++)                      /* area average over each destination pixel's footprint */
		for (int x = 0; x < dw; x++) {
			int sx0 = x0 + x * bw / dw, sx1 = x0 + (x + 1) * bw / dw, sy0 = y0 + y * bh / dh, sy1 = y0 + (y + 1) * bh / dh;
			if (sx1 <= sx0) sx1 = sx0 + 1;
			if (sy1 <= sy0) sy1 = sy0 + 1;
			unsigned a = 0, r = 0, g = 0, b = 0, n = 0;
			for (int yy = sy0; yy < sy1 && yy < PIC; yy++)
				for (int xx = sx0; xx < sx1 && xx < PIC; xx++) {
					const uint8_t *q = img + (yy * PIC + xx) * 4;
					a += q[3]; r += q[0] * q[3]; g += q[1] * q[3]; b += q[2] * q[3]; n++;
				}
			if (!a) continue;
			o[(oy + y) * PIC + ox + x] = (uint32_t)(a / n) << 24 | (r / a) << 16 | (g / a) << 8 | b / a;
		}
	return o;
}

static void picon_load(void);
static void picon_done(int tag, int arg, int status, char *out) { (void)tag; (void)arg; (void)status; (void)out; picon_load(); dirty = 1; }

static void picon_load(void)
{
	static int passes;                              /* an icon rsvg-convert can't render would be queued forever */
	char png[PATH_MAX], svg[PATH_MAX], script[4096] = "";
	size_t len = 0;
	int full = 0;                                   /* the batch is full: picon_done renders the rest in the next one */
	for (int i = 1; i < IC_N && !full; i++) {
		if (picon[i] || !ic_name[i]) continue;          /* no Papirus icon: the drawn glyph */
		snprintf(png, sizeof png, "%s/pi-%s-%d.png", cachedir, ic_name[i], PIC);
		int w, h, n;
		uint8_t *img = stbi_load(png, &w, &h, &n, 4);
		if (img && w == PIC && h == PIC) picon[i] = picon_norm(img);
		if (img) { stbi_image_free(img); if (picon[i]) continue; }
		static const char *const dirs[] = { "apps", "devices", "preferences" };
		for (int d = 0; d < 3; d++) {
			snprintf(svg, sizeof svg, "/usr/share/icons/Papirus/64x64/%s/%s.svg", dirs[d], ic_name[i]);
			if (access(svg, R_OK)) continue;
			/* a fresh image has no cached icon at all: ~16 commands of ~280 bytes don't fit in one script, and
			 * len past the end made sizeof script - len wrap (the fortified snprintf trapped: SIGILL at start) */
			size_t room = sizeof script - len;
			int k = snprintf(script + len, room, "rsvg-convert -w %d -h %d -o '%s.tmp' '%s' && mv '%s.tmp' '%s'; ",
				PIC, PIC, png, svg, png, png);
			if (k < 0 || (size_t)k >= room) { script[len] = 0; full = 1; }
			else len += (size_t)k;
			break;
		}
	}
	if (len && !job_running(T_PICON) && passes < 8) { passes++; run_sh(picon_done, T_PICON, 0, 0, script, NULL); }
}

/* the page's Papirus icon centred at (cx, cy), s device px square; 0 if not loaded */
static int draw_picon(int ic, float cx, float cy, float s)
{
	if (ic <= 0 || ic >= IC_N || !picon[ic]) return 0;
	int sz = (int)s, x0 = (int)(cx - s / 2), y0 = (int)(cy - s / 2);
	for (int j = 0; j < sz; j++) {
		int yy = y0 + j;
		if (yy < cy0 || yy >= cy1) continue;
		int sy = j * PIC / sz, sy2 = (j * PIC + PIC / 2) / sz;
		if (sy2 >= PIC) sy2 = PIC - 1;
		for (int i = 0; i < sz; i++) {
			int xx = x0 + i;
			if (xx < cx0 || xx >= cx1) continue;
			int sx = i * PIC / sz, sx2 = (i * PIC + PIC / 2) / sz;
			if (sx2 >= PIC) sx2 = PIC - 1;
			uint32_t q[4] = { picon[ic][sy * PIC + sx], picon[ic][sy * PIC + sx2], picon[ic][sy2 * PIC + sx], picon[ic][sy2 * PIC + sx2] };
			int a = 0, r = 0, g = 0, b = 0;
			for (int k = 0; k < 4; k++) { int qa = q[k] >> 24; a += qa; r += (q[k] >> 16 & 255) * qa; g += (q[k] >> 8 & 255) * qa; b += (q[k] & 255) * qa; }
			if (!a) continue;
			px_over(&pix[yy * pstride + xx], (uint32_t)(r / a) << 16 | (g / a) << 8 | b / a, a / 4);
		}
	}
	return 1;
}

/* Material 3 Wi-Fi glyph (as signal_wifi_N_bar and the status bar's wifi-strength icons): a rounded fan
 * (quarter circle opening upwards from a bottom tip), the whole fan in a faint tone and the received
 * strength as a filled smaller fan of the same shape: 4 levels. Secured networks get a small padlock
 * badge at the bottom right, cut out of the fan with the row's colour. tip at (tx, ty), radius R */
static float fan_d(float px, float py, float R, float rr)
{
	/* px right, py up from the tip; shrink by rr, then round by rr */
	float k = 0.70710678f, sy = py - rr * 1.41421356f, sR = R - rr - rr * 1.41421356f;
	if (sR < 0.5f) sR = 0.5f;
	float d1 = sqrtf(px * px + sy * sy) - sR, d2 = (fabsf(px) - sy) * k;
	float d = (d1 > 0 && d2 > 0) ? sqrtf(d1 * d1 + d2 * d2) : fmaxf(d1, d2);
	return d - rr;
}
static void fill_fan(float tx, float ty, float R, float rr, uint32_t c, int a)
{
	for (int y = (int)floorf(ty - R - 1); y <= (int)ceilf(ty + 1); y++)
		for (int x = (int)floorf(tx - R * 0.72f - 1); x <= (int)ceilf(tx + R * 0.72f + 1); x++)
			blend(x, y, c, covf(fan_d(x + 0.5f - tx, ty - (y + 0.5f), R, rr), a));
}
static void draw_wifi_glyph(float cx, float cy, float h, int sig, int lock, uint32_t bg)
{
	int lvl = sig >= 75 ? 4 : sig >= 50 ? 3 : sig >= 25 ? 2 : sig > 0 ? 1 : 0;
	float R = h, tx = cx, ty = cy + h * 0.5f, rr = h * 0.09f;
	fill_fan(tx, ty, R, rr, C_TEXT, 60);
	if (lvl) fill_fan(tx, ty, R * (lvl == 4 ? 1.0f : 0.30f + 0.70f * (lvl - 0.25f) / 4), rr, C_TEXT, 255);
	if (lock) {
		float bw = h * 0.40f, bh = h * 0.30f, lx = cx + R * 0.50f - bw / 2, ly = ty - bh;
		float sr = bw * 0.30f, sw = h * 0.075f, cut = h * 0.08f;
		/* cut-out: the badge plus a margin, in the row's colour */
		round_rect((int)(lx - cut), (int)(ly - sr - sw - cut), (int)(bw + 2 * cut), (int)(bh + sr + sw + 2 * cut), (int)(h * 0.12f), bg, 255);
		sd_arc(lx + bw / 2, ly, sr, sw, 0, 180, C_TEXT, 255);
		sd_line(lx + bw / 2 - sr, ly, lx + bw / 2 - sr, ly + 1, sw / 2, C_TEXT, 255);
		sd_line(lx + bw / 2 + sr, ly, lx + bw / 2 + sr, ly + 1, sw / 2, C_TEXT, 255);
		round_rect((int)lx, (int)ly, (int)bw, (int)bh, (int)(h * 0.06f), C_TEXT, 255);
	}
}
/* right-aligned at x (the glyph's right edge), centred on cy */
static void draw_signal(float x, float cy, float h, int sig, int lock, uint32_t bg)
{
	draw_wifi_glyph(x - h * 0.72f, cy, h, sig, lock, bg);
}

/* keypad geometry inside a R_KEYPAD row (logical px): key centres and radius */
static void keypad_geom(int ry, int h, float *kx, float *ky, float *kr, int *top)
{
	int land = CW > H;
	float area_y0 = ry + (land ? 20 : 150), area_y1 = ry + h - 10;
	float cx = PX0 + CW / 2.0f;
	if (land) { cx = PX0 + CW * 0.70f; area_y0 = ry + 10; }
	float d = fminf((area_y1 - area_y0) / (3 * 1.18f + 1), (land ? CW * 0.5f : colw) / (2 * 1.42f + 1));
	if (d > 88) d = 88;
	float cy = (area_y0 + area_y1) / 2;
	for (int i = 0; i < 12; i++) {
		kx[i] = cx + (i % 3 - 1) * 1.42f * d;
		ky[i] = cy + (i / 3 - 1.5f) * 1.18f * d;
	}
	*kr = d / 2;
	*top = land ? (int)(ry + h * 0.30f) : ry + 40;
}

static int keypad_at(row *r, float lx, float ly)
{
	float kx[12], ky[12], kr;
	int top;
	keypad_geom(r->y - (int)scroll_y, r->h, kx, ky, &kr, &top);
	for (int i = 0; i < 12; i++) {
		float dx = lx - kx[i], dy = ly - ky[i];
		if (dx * dx + dy * dy <= kr * kr * 1.4f) return i;
	}
	return -1;
}

/* ---- pattern entry (3x3 dots inside the R_KEYPAD row) ---- */
static void pattern_geom(int ry, int h, float *px, float *py, float *hit)
{
	int land = CW > H;
	float y0 = ry + (land ? 20 : 150), y1 = ry + h - 10;
	float cx = land ? PX0 + CW * 0.70f : PX0 + CW / 2.0f;
	if (land) y0 = ry + 10;
	float side = fminf(y1 - y0, land ? CW * 0.45f : colw) * 0.82f;
	if (side > 400) side = 400;
	float cy = (y0 + y1) / 2, pitch = side / 3;
	for (int i = 0; i < 9; i++) { px[i] = cx + (i % 3 - 1) * pitch; py[i] = cy + (i / 3 - 1) * pitch; }
	*hit = pitch * 0.36f;
}

static void pat_take(int i)
{
	size_t n = strlen(pn.entry);
	if (n >= 9 || strchr(pn.entry, '1' + i)) return;
	if (n) {
		int a = pn.entry[n - 1] - '1', ax = a % 3, ay = a / 3, bx = i % 3, by = i / 3;
		if ((ax + bx) % 2 == 0 && (ay + by) % 2 == 0) {
			int m = (ay + by) / 2 * 3 + (ax + bx) / 2;
			if (m != a && m != i && !strchr(pn.entry, '1' + m)) { pn.entry[n++] = (char)('1' + m); pn.entry[n] = 0; }
		}
	}
	pn.entry[n++] = (char)('1' + i);
	pn.entry[n] = 0;
}

static float pat_fx, pat_fy;                 /* the finger, for the rubber band line */
static void pat_hit(row *r, float lx, float ly)
{
	float px[9], py[9], hit;
	pattern_geom(r->y - (int)scroll_y, r->h, px, py, &hit);
	pat_fx = lx; pat_fy = ly;
	for (int i = 0; i < 9; i++) {
		float dx = lx - px[i], dy = ly - py[i];
		if (dx * dx + dy * dy <= hit * hit) pat_take(i);
	}
}

static int pressed = -1, pressed_sub = -1, back_pressed, next_pressed;

static void note_line(const char *l, int i, void *ctx)
{
	int *xy = ctx;
	draw_text(l, xy[0], xy[1] + L(i * 22), L(15), C_DIM);
}

static void draw_thumbs(row *r, int ry)
{
	int cw, ch, cols = thumb_cols(), gap = 12, k = 0;
	thumb_cell(&cw, &ch);
	for (int i = 0; i < nwp; i++) {
		if (wps[i].user != r->arg) continue;
		int col = k % cols, rr = k / cols;
		int x = colx + col * (cw + gap), y = ry + rr * (ch + 40);
		k++;
		if (L(y + ch + 40) < cy0 || L(y) > cy1) continue;
		int cur = is_current_wall(&wps[i]);
		if (wps[i].img) blit_img(wps[i].img, wps[i].iw, wps[i].ih, L(x), L(y), L(cw), L(ch), L(ROW_R));
		else {
			round_rect(L(x), L(y), L(cw), L(ch), L(ROW_R), C_CARD, 255);
			const char *m = wps[i].state == 2 && !wp_gen_running ? "Cannot load" : "…";
			draw_text(m, L(x + cw / 2) - text_width(m, L(15)) / 2, L(y + ch / 2), L(15), C_DIM);
		}
		if (pressed == r - rows && pressed_sub == i) round_rect(L(x), L(y), L(cw), L(ch), L(ROW_R), 0x000000, 90);
		if (cur) {
			sd_rbox_stroke(L(x) - L(4), L(y) - L(4), L(x + cw) + L(4), L(y + ch) + L(4), L(ROW_R + 3), L(3), C_ACCENT, 255);
			float bx = L(x + cw - 20), by = L(y + 20);
			sd_disc(bx, by, L(13), C_ACCENT, 255);
			sd_line(bx - L(6), by, bx - L(1.5f), by + L(4.5f), L(1.4f), th.onacc, 255);
			sd_line(bx - L(1.5f), by + L(4.5f), bx + L(6), by - L(4), L(1.4f), th.onacc, 255);
		}
		draw_text_fit(wps[i].name, L(x + 2), L(y + ch + 20), L(15), cur ? C_TEXT : C_DIM, cur, L(cw - 4));
	}
}

static void draw_row(int idx, int ry)
{
	row *r = &rows[idx];
	int x = colx, w = colw, h = r->h;
	int pr = pressed == idx && pressed_sub < 0;
	uint32_t tc = r->dis ? C_DIM : C_TEXT;
	if (r->card) {
		round_rect(L(x), L(ry), L(w), L(h), L(ROW_R), pr ? C_PRESS : C_CARD, 255);
	}
	int mid = ry + h / 2;
	switch (r->type) {
	case R_SECTION:
		if (r->t[0]) draw_text_fit(r->t, L(x + 6), L(ry + h - 14), L(15), C_ACCENT, 1, L(w - 12));
		break;
	case R_NAV: {
		int tx = x + 18;
		if (r->icon) {
			if (!draw_picon(r->icon, L(x + 34), L(mid), L(40))) {
				round_rect(L(x + 14), L(mid - 20), L(40), L(40), L(11), icon_col[r->icon], 255);
				draw_icon(r->icon, L(x + 34), L(mid), L(40));
			}
			tx = x + 68;
		}
		int right = x + w - 40;
		if (r->sig >= 0) { draw_signal(L(right), L(mid), L(24), r->sig, r->lock, pr ? C_PRESS : C_CARD); right -= 48; }
		if (r->v[0]) { int vw = text_width(r->v, L(16)); draw_text(r->v, L(right) - vw, L(mid), L(16), C_DIM); right -= vw / S + 12; }
		if (r->s[0]) {
			draw_text_fit(r->t, L(tx), L(mid - 11), L(18), tc, 0, L(right - tx));
			draw_text_fit(r->s, L(tx), L(mid + 14), L(14), C_DIM, 0, L(right - tx));
		} else draw_text_fit(r->t, L(tx), L(mid), L(18), tc, 0, L(right - tx));
		draw_chevron(L(x + w - 22), L(mid), L(16), C_DIM, 0);
		break;
	}
	case R_TOGGLE: case R_RADIO: {
		int right = x + w - (r->type == R_TOGGLE ? 84 : 56), tx = x + 18;
		if (r->icon) {                                   /* a toggle among the main page's entries (airplane mode) */
			if (!draw_picon(r->icon, L(x + 34), L(mid), L(40))) {
				round_rect(L(x + 14), L(mid - 20), L(40), L(40), L(11), icon_col[r->icon], 255);
				draw_icon(r->icon, L(x + 34), L(mid), L(40));
			}
			tx = x + 68;
		}
		if (r->s[0]) {
			draw_text_fit(r->t, L(tx), L(mid - 11), L(18), tc, 0, L(right - tx));
			draw_text_fit(r->s, L(tx), L(mid + 14), L(14), C_DIM, 0, L(right - tx));
		} else draw_text_fit(r->t, L(tx), L(mid), L(18), tc, 0, L(right - tx));
		if (r->type == R_TOGGLE) {
			/* Material 3 switch: on = filled track + large handle; off = outlined track + small handle */
			int sx = x + w - 70, sy = mid - 16, on = r->on && !r->dis;
			if (on) {
				round_rect(L(sx), L(sy), L(52), L(32), L(16), C_ACCENT, 255);
				sd_disc(L(sx + 36), L(mid), L(12), th.onacc, 255);
			} else {
				round_rect(L(sx), L(sy), L(52), L(32), L(16), th.outline, r->dis ? 110 : 255);
				round_rect(L(sx + 2), L(sy + 2), L(48), L(28), L(14), th.off, 255);
				sd_disc(L(sx + 16), L(mid), L(8), th.outline, r->dis ? 110 : 255);
			}
		} else {
			float rcx = L(x + w - 34), rcy = L(mid);
			sd_arc(rcx, rcy, L(11), L(2.2f), -180, 180, r->on ? C_ACCENT : C_DIM, 255);
			if (r->on) sd_disc(rcx, rcy, L(6), C_ACCENT, 255);
		}
		break;
	}
	case R_SLIDER: {
		char v[32];
		draw_text(r->t, L(x + 18), L(ry + 28), L(18), tc);
		if (!r->dis) { snprintf(v, sizeof v, "%d %%", r->val); int vw = text_width(v, L(16)); draw_text(v, L(x + w - 20) - vw, L(ry + 28), L(16), C_DIM); }
		/* Material 3 slider: active and inactive tracks with a gap around the bar handle */
		int tx0 = x + 24, tx1 = x + w - 24, ty = ry + 66;
		float kx = tx0 + (tx1 - tx0) * r->val / 100.0f;
		if (kx + 8 < tx1) round_rect(L(kx + 6), L(ty - 8), (int)L(tx1 - kx - 6), L(16), L(8), th.scont, r->dis ? 120 : 255);
		if (kx - 6 > tx0 && !r->dis) round_rect(L(tx0), L(ty - 8), (int)L(kx - 6 - tx0), L(16), L(8), C_ACCENT, 255);
		round_rect((int)L(kx - 2.5f), L(ty - 20), L(5), L(40), (int)L(2.5f), r->dis ? th.outline : C_ACCENT, 255);
		break;
	}
	case R_INFO:
		if (r->twoline) {
			draw_text_fit(r->t, L(x + 18), L(ry + 22), L(14), C_DIM, 0, L(w - 36));
			draw_text_fit(r->v, L(x + 18), L(ry + 48), L(17), C_TEXT, 0, L(w - 36));
		} else {
			draw_text_fit(r->t, L(x + 18), L(mid), L(17), C_TEXT, 0, L(w / 2));
			int vw = text_width(r->v, L(16));
			draw_text(r->v, L(x + w - 18) - vw, L(mid), L(16), C_DIM);
		}
		break;
	case R_BUTTON: {
		uint32_t bg = r->style == 1 ? C_ACCENT : C_CARD, fg = r->style == 1 ? th.onacc : r->style == 2 ? C_RED : C_ACCENT;
		if (r->dis) { bg = r->style == 1 ? th.off : C_CARD; fg = C_DIM; }
		if (pr) bg = r->style == 1 ? th.accent : C_PRESS;
		round_rect(L(x), L(ry), L(w), L(h), L(h / 2), bg, 255);          /* a stadium */
		int tw = text_width_b(r->t, L(17), 1);
		draw_text_b(r->t, L(x + w / 2) - tw / 2, L(mid), L(17), fg, 1);
		break;
	}
	case R_NOTE: {
		int xy[2] = { L(x + 8), L(ry + 18) };
		wrap_text(r->s, 15, w - 16, note_line, xy);
		break;
	}
	case R_THUMBS: draw_thumbs(r, ry); break;
	case R_KEYPAD: {
		float kx[12], ky[12], kr;
		int top;
		keypad_geom(ry, h, kx, ky, &kr, &top);
		int land = CW > H;
		int tcx = land ? (int)(PX0 + CW * 0.25f) : PX0 + CW / 2;
		const char *title = pin_title();
		int patm = pn.etype == ET_PATTERN && pn.stage <= PS_CONFIRM;
		int tw = text_width_b(title, L(22), 1);
		draw_text_b(title, L(tcx) - tw / 2, L(top), L(22), C_TEXT, 1);
		if (pn.stage <= PS_CONFIRM && !patm) {
			const char *sub = pn.stage == PS_NEW ? "4 to 16 digits · 8 or more is much harder to guess" : "";
			if (sub[0]) { tw = text_width(sub, L(15)); draw_text(sub, L(tcx) - tw / 2, L(top + 30), L(15), C_DIM); }
			int n = strlen(pn.entry), gap = 30;
			int show = n > 0 ? n : PIN_MIN;
			for (int i = 0; i < show; i++) {
				float dx = L(tcx) + L((i - (show - 1) / 2.0f) * gap);
				if (n) sd_disc(dx, L(top + 70), L(7), C_TEXT, 255);
				else sd_arc(dx, L(top + 70), L(6), L(1.6f), -180, 180, C_DIM, 255);
			}
		}
		if (pn.msg[0]) {
			/* centred lines, red for errors */
			int mw = land ? (int)(CW * 0.42f) : colw - 40, my = top + (pn.stage <= PS_CONFIRM && !patm ? 104 : 44), ln = 0;
			char line[200] = "", word[96], cand[300];
			const char *p = pn.msg;
			uint32_t mc = pn.err ? C_RED : C_DIM;
			for (;;) {
				size_t wl = strcspn(p, " ");
				snprintf(word, sizeof word, "%.*s", (int)(wl < sizeof word - 1 ? wl : sizeof word - 1), p);
				snprintf(cand, sizeof cand, "%s%s%s", line, line[0] ? " " : "", word);
				if (line[0] && text_width(cand, L(16)) > L(mw)) {
					int lw = text_width(line, L(16));
					draw_text(line, L(tcx) - lw / 2, L(my + ln * 24), L(16), mc);
					ln++;
					snprintf(line, sizeof line, "%s", word);
				} else snprintf(line, sizeof line, "%s", cand);
				p += wl;
				while (*p == ' ') p++;
				if (!*p) break;
			}
			if (line[0]) { int lw = text_width(line, L(16)); draw_text(line, L(tcx) - lw / 2, L(my + ln * 24), L(16), mc); }
		}
		if (pn.stage == PS_WORKING) break;
		if (patm) {
			float px[9], py[9], hit;
			pattern_geom(ry, h, px, py, &hit);
			size_t n = strlen(pn.entry);
			uint32_t lc = pn.err ? C_RED : C_ACCENT;
			for (size_t i = 1; i < n; i++) {
				int a = pn.entry[i - 1] - '1', b = pn.entry[i] - '1';
				sd_line(L(px[a]), L(py[a]), L(px[b]), L(py[b]), L(4), lc, 220);
			}
			if (pat_drag && n) { int a = pn.entry[n - 1] - '1'; sd_line(L(px[a]), L(py[a]), L(pat_fx), L(pat_fy), L(4), lc, 140); }
			for (int i = 0; i < 9; i++) {
				int on = n && strchr(pn.entry, '1' + i);
				if (on) { sd_disc(L(px[i]), L(py[i]), L(26), lc, 50); sd_disc(L(px[i]), L(py[i]), L(11), lc, 255); }
				else sd_disc(L(px[i]), L(py[i]), L(8), C_TEXT, 200);
			}
			break;
		}
		int done = pn.stage == PS_DONE;
		int n = strlen(pn.entry);
		for (int i = 0; i < 12; i++) {
			if (done && i != 11) continue;
			int prk = pressed == idx && pressed_sub == i;
			float cx = L(kx[i]), cyy = L(ky[i]), rr = L(kr);
			if (i == 11) {
				int ready = done || n >= PIN_MIN;
				sd_disc(cx, cyy, rr, ready ? C_ACCENT : C_CARD, 255);
				if (prk) sd_disc(cx, cyy, rr, C_WHITE, 50);
				float k = rr * 0.30f, lw = fmaxf(1.5f, rr * 0.05f);
				sd_line(cx - k, cyy + k * 0.05f, cx - k * 0.25f, cyy + k * 0.75f, lw, C_WHITE, ready ? 255 : 120);
				sd_line(cx - k * 0.25f, cyy + k * 0.75f, cx + k * 1.05f, cyy - k * 0.7f, lw, C_WHITE, ready ? 255 : 120);
				continue;
			}
			sd_disc(cx, cyy, rr, prk ? C_PRESS : C_CARD, 255);
			if (i == 9) {
				float s2 = rr * 0.42f, lw = fmaxf(1.5f, rr * 0.045f), a = n ? 255 : 110;
				float x0 = cx - s2 * 1.05f, x1 = cx + s2 * 0.95f, xm = cx - s2 * 0.45f, hh = s2 * 0.62f;
				sd_line(x0, cyy, xm, cyy - hh, lw, C_TEXT, a); sd_line(x0, cyy, xm, cyy + hh, lw, C_TEXT, a);
				sd_line(xm, cyy - hh, x1, cyy - hh, lw, C_TEXT, a); sd_line(xm, cyy + hh, x1, cyy + hh, lw, C_TEXT, a);
				sd_line(x1, cyy - hh, x1, cyy + hh, lw, C_TEXT, a);
				float xc = (xm + x1) / 2 + s2 * 0.05f, kk = hh * 0.42f;
				sd_line(xc - kk, cyy - kk, xc + kk, cyy + kk, lw, C_TEXT, a); sd_line(xc - kk, cyy + kk, xc + kk, cyy - kk, lw, C_TEXT, a);
				continue;
			}
			char ch[2] = { "123456789<0>"[i], 0 };
			int cw = text_width(ch, L(kr * 0.8f));
			draw_text(ch, (int)cx - cw / 2, (int)cyy, (int)L(kr * 0.8f), C_TEXT);
		}
		break;
	}
	case R_LOGO: {
		float lcx = L(PX0 + CW / 2), lcy = L(ry + 92);
		sd_disc(lcx, lcy, L(76), C_WHITE, 255);
		if (logo) {
			int lw = L(112), lh = lw * logo_h / logo_w;
			blit_img(logo, logo_w, logo_h, (int)lcx - lw / 2, (int)lcy - lh / 2, lw, lh, 0);
		}
		int tw = text_width_b(r->t, L(30), 1);
		draw_text_b(r->t, L(PX0 + CW / 2) - tw / 2, L(ry + 196), L(30), C_TEXT, 1);
		tw = text_width(r->s, L(16));
		draw_text(r->s, L(PX0 + CW / 2) - tw / 2, L(ry + 232), L(16), C_DIM);
		break;
	}
	case R_FIELD: {
		char shown[256];
		size_t n = 0;
		const char *fb = r->arg == 1 ? cityq : r->arg == 2 ? pn.entry : pw;
		if (pw_show || r->arg == 1) snprintf(shown, sizeof shown, "%s", fb);
		else { const char *p = fb; while (*p && n < sizeof shown - 4) { utf8(&p); memcpy(shown + n, "•", 3); n += 3; } shown[n] = 0; }
		if (field_focus == 1) sd_rbox_stroke(L(x), L(ry), L(x + w), L(ry + h), L(ROW_R), L(2), C_ACCENT, 255);
		int tx = x + 18, maxw = w - 36;
		if (!fb[0]) draw_text(r->arg == 1 ? "City name" : "Password", L(tx), L(mid), L(18), C_DIM);
		/* show the tail of long text */
		const char *t = shown;
		while (text_width(t, L(18)) > L(maxw) && *t) utf8(&t);
		int tw = fb[0] ? draw_text(t, L(tx), L(mid), L(18), C_TEXT) : 0;
		if (field_focus == 1) fill_rect(L(tx) + tw + S, L(mid - 13), L(2), L(26), C_ACCENT, 255);
		break;
	}
	}
}

static int back_shown(void) { return split ? depth > 1 : depth > 0; }
static int wz_step(int pg);
static int wz_next_shown(void)
{
	int i = wz ? wz_step(PAGE) : -1;
	if (wz && PAGE == PG_PIN && pn.known == 1 && !pn.pinset) return 0;     /* the first PIN can't be skipped */
	if (wz && PAGE == PG_CRYPT && pn.rec[0]) return 0;
	return i > 0 && i + 1 < WZ_N;
}
static void wz_next(void);

static void draw_header(void)
{
	fill_rect(L(PX0), 0, L(CW), L(HDR), C_BG, 255);
	int bx = PX0;
	if (back_shown()) {
		if (back_pressed) sd_disc(L(bx + 30), L(HDR / 2), L(24), C_PRESS, 255);
		sd_line(L(bx + 21), L(HDR / 2), L(bx + 39), L(HDR / 2), L(1.6f), C_TEXT, 255);
		sd_line(L(bx + 21), L(HDR / 2), L(bx + 29), L(HDR / 2 - 8), L(1.6f), C_TEXT, 255);
		sd_line(L(bx + 21), L(HDR / 2), L(bx + 29), L(HDR / 2 + 8), L(1.6f), C_TEXT, 255);
	}
	if (wz_next_shown()) {                     /* first-run setup: Next, always in reach */
		int nw = text_width_b("Next", L(18), 1), nx = L(PX0 + CW - 20) - nw;
		if (next_pressed) sd_disc(nx + nw / 2, L(HDR / 2), L(26), C_PRESS, 255);
		draw_text_b("Next", nx, L(HDR / 2), L(18), C_ACCENT, 1);
	}
	int maxw = CW - 2 * 72, tw = text_width_b(page_title[PAGE], L(22), 1);       /* centred, M3 title large */
	if (tw > L(maxw)) tw = L(maxw);
	draw_text_fit(page_title[PAGE], L(PX0 + CW / 2) - tw / 2, L(HDR / 2), L(22), C_TEXT, 1, L(maxw));
	if (scroll_y > 1) fill_rect(L(PX0), L(HDR) - S, L(CW), S, C_SEP, 255);
}

/* ---- the sidebar (split view) ---- */
/* the main page's sections (a gap before each); SB_AIR, SB_SENS: airplane mode, sensors off, switches in place of pages. The list scrolls
 * (drag) when it is taller than the window. */
#define SB_AIR (-2)
#define SB_SENS (-3)
static const struct { int pg, icon, gap; const char *label, *kw; } sbe[] = {
	{ PG_WIFI, IC_WIFI, 0, "Wi‑Fi", "wifi wi-fi network internet wireless wlan connections" },
	{ PG_BT, IC_BT, 0, "Bluetooth", "bluetooth devices headphones connections" },
	{ SB_AIR, IC_AIR, 0, "Airplane mode", "airplane flight offline radio" },
	{ SB_SENS, IC_SENS, 0, "Sensors off", "sensors off privacy camera microphone mic location rotation brightness" },
	{ PG_REMOTE, IC_REMOTE, 0, "Remote access", "remote access ssh server reachable address ip screen off" },
	{ PG_DISPLAY, IC_DISPLAY, 1, "Display", "display brightness rotation screen timeout appearance dark light theme" },
	{ PG_WALL, IC_WALL, 0, "Wallpaper", "wallpaper background picture image" },
	{ PG_SOUND, IC_SOUND, 0, "Sound", "sound volume audio speaker microphone mute" },
	{ PG_DEFAPPS, IC_APPS, 1, "Default apps", "default apps browser video player image viewer music text editor open with" },
	{ PG_NOTIF, IC_NOTIF, 0, "Notifications", "notifications do not disturb dnd quiet" },
	{ PG_POWER, IC_BATT, 1, "Battery & power", "battery power charging profile energy suspend sleep" },
	{ PG_PIN, IC_LOCK, 1, "Security & lock screen", "security lock screen pin pattern password encryption passcode" },
	{ PG_CRYPT, IC_LOCK, 0, "Protect your files", "encryption encrypt files adiantum fscrypt recovery passphrase" },
	{ PG_PRIV, IC_PRIV, 0, "Privacy & location", "privacy location gps geoclue weather city beacondb camera microphone" },
	{ PG_STORAGE, IC_STORAGE, 1, "Storage", "storage disk space free used cache clear" },
	{ PG_TIME, IC_TIME, 1, "Date & time", "date time clock zone timezone ntp" },
	{ PG_LANG, IC_LANG, 0, "Language & keyboard", "language keyboard locale layout height on-screen osk wvkbd" },
	{ PG_UPDATE, IC_UPDATE, 0, "Software update", "software update upgrade apk packages" },
	{ PG_DEV, IC_DEV, 0, "Developer options", "developer options devmode log usb debug" },
	{ PG_ABOUT, IC_ABOUT, 0, "About", "about version system kernel device" },
};
#define NSBE ((int)(sizeof sbe / sizeof sbe[0]))
#define SB_SEARCH_Y 22
#define SB_ITEMS_Y 78
#define SB_ROW 48
static int sb_y[NSBE], sb_pressed = -1, sb_touch, sb_h, sb_drag;
static float sb_scroll, sb_down_scroll;

static int sb_match(int i)
{
	if (sbe[i].pg == PG_DEV && !devopts) return 0;            /* until About > Version was tapped 7 times */
	if (!srch[0]) return 1;
	return strcasestr(sbe[i].label, srch) || strcasestr(sbe[i].kw, srch);
}

static float sb_max_scroll(void) { float m = sb_h - (H - 20); return m > 0 ? m : 0; }

static void sb_layout(void)             /* y of every visible entry (scrolled), -1 if filtered out */
{
	int y = SB_ITEMS_Y, any = 0;
	if (sb_scroll > sb_max_scroll()) sb_scroll = sb_max_scroll();
	if (sb_scroll < 0) sb_scroll = 0;
	for (int i = 0; i < NSBE; i++) {
		if (!sb_match(i)) { sb_y[i] = -1; continue; }
		if (sbe[i].gap && any && !srch[0]) y += 14;
		sb_y[i] = y - (int)sb_scroll;
		y += SB_ROW;
		any = 1;
	}
	sb_h = y + 8;
}

static int sb_hit(float lx, float ly)
{
	if (lx < 10 || lx > SBW + 10 || ly < SB_ITEMS_Y - 6) return -1;
	for (int i = 0; i < NSBE; i++) if (sb_match(i) && ly >= sb_y[i] && ly < sb_y[i] + SB_ROW - 4) return i;
	return -1;
}

static void draw_sidebar(void)
{
	sb_layout();
	round_rect(L(10), L(10), L(SBW), L(H - 20), L(24), th.side, 255);              /* floating panel */
	/* the search field: a pill */
	int sx = 22, sw = SBW - 24, sy = SB_SEARCH_Y, sh = 40, focus = field_focus == 2;
	round_rect(L(sx), L(sy), L(sw), L(sh), L(sh / 2), th.off, 255);
	if (focus) sd_rbox_stroke(L(sx), L(sy), L(sx + sw), L(sy + sh), L(sh / 2), L(2), C_ACCENT, 255);
	float mx = L(sx + 22), my = L(sy + sh / 2 - 1);
	sd_arc(mx, my, L(6.5f), L(1.6f), -180, 180, C_DIM, 255);
	sd_line(mx + L(4.8f), my + L(4.8f), mx + L(9.5f), my + L(9.5f), L(1.6f), C_DIM, 255);
	int tw = 0;
	if (srch[0]) tw = draw_text(srch, L(sx + 40), L(sy + sh / 2), L(17), C_TEXT);
	else draw_text("Search", L(sx + 40), L(sy + sh / 2), L(17), C_DIM);
	if (focus) fill_rect(L(sx + 40) + tw + S, L(sy + 9), L(2), L(sh - 18), C_ACCENT, 255);
	/* the entries; the selected page: a full-width pill (M3 navigation drawer's active indicator) */
	int sel = depth >= 1 ? stack[1] : -1, shown = 0;
	clip_set(L(10), L(SB_ITEMS_Y - 8), L(SBW + 10), L(H - 14));
	for (int i = 0; i < NSBE; i++) {
		if (!sb_match(i)) continue;
		shown++;
		int y = sb_y[i], mid = y + (SB_ROW - 4) / 2, on = sbe[i].pg == sel;
		if (y + SB_ROW < SB_ITEMS_Y - 8 || y > H) continue;
		if (on) round_rect(L(18), L(y), L(SBW - 16), L(SB_ROW - 4), L((SB_ROW - 4) / 2), th.scont, 255);
		if (sb_pressed == i) round_rect(L(18), L(y), L(SBW - 16), L(SB_ROW - 4), L((SB_ROW - 4) / 2), C_TEXT, 31);   /* 12 % state layer */
		if (!draw_picon(sbe[i].icon, L(45), L(mid), L(30))) {
			round_rect(L(30), L(mid - 15), L(30), L(30), L(8), icon_col[sbe[i].icon], 255);
			draw_icon(sbe[i].icon, L(45), L(mid), L(30));
		}
		int lw = SBW - 72 - 6;
		if (sbe[i].pg == SB_AIR || sbe[i].pg == SB_SENS) {   /* a small M3 switch at the right end */
			int sw_on = sbe[i].pg == SB_AIR ? air_on : sens_on, swx = SBW - 44;
			int a = (sbe[i].pg == SB_AIR ? air_busy : sens_busy) ? 120 : 255;
			lw -= 50;
			if (sw_on) { round_rect(L(swx), L(mid - 12), L(40), L(24), L(12), C_ACCENT, a); sd_disc(L(swx + 28), L(mid), L(9), th.onacc, 255); }
			else {
				round_rect(L(swx), L(mid - 12), L(40), L(24), L(12), th.outline, a);
				round_rect(L(swx + 2), L(mid - 10), L(36), L(20), L(10), th.side, 255);
				sd_disc(L(swx + 12), L(mid), L(6), th.outline, a);
			}
		}
		draw_text_fit(sbe[i].label, L(72), L(mid), L(17), on ? C_ACCENT : C_TEXT, on, L(lw));
	}
	clip_reset();
	if (!shown) draw_text("No results", L(30), L(SB_ITEMS_Y + 20), L(16), C_DIM);
}

/* ================= layers =================
 * The window is a tree of subsurfaces, so scrolling and page slides are position / crop changes that sway composites
 * on the GPU; pixels are only drawn and uploaded where something new appears:
 *   - the root surface: a 1x1 page-colour buffer stretched over the window (wp_viewport), takes all input;
 *   - the sidebar (split view): one buffer;
 *   - a page set (two of them: the current page and, during a slide, the other page): a header buffer plus a ring of
 *     tiles of TILE logical rows. Tile k holds the page's content rows [k*TILE, (k+1)*TILE) and lives in slot k % n;
 *     scrolling moves the tiles and crops the edge ones with wp_viewport; a tile is drawn only when it scrolls in;
 *   - the slide's dim (1x1 black, alpha per frame) and the edge shadow (a 10x1 gradient), stretched.
 * Redraws of a whole layer go through a scratch buffer and only the rows that changed are copied and damaged, so a
 * pressed row or a ticking battery percentage uploads a strip, not 12.6 MB.
 * Buffers: written only after the frame callback (sway has uploaded the previous contents by then); all are freed
 * after 2 s idle (sway keeps the textures). Memory: one page set is the visible content area plus one tile. */
#define TILE 96
#define MAXT 24
typedef struct { struct wl_buffer *b; uint32_t *px; int w, h; } lbuf;      /* device px */
typedef struct {
	struct wl_surface *s;
	struct wl_subsurface *ss;
	struct wp_viewport *vp;
	struct wl_buffer *att;          /* the buffer last attached (NULL: none, or it was freed) */
	int mapped, dirty;              /* a buffer is shown; a commit is due */
	int x, y, sx, sy, sw, sh, dw, dh;   /* position, source crop and size (logical) */
} sub;
typedef struct {
	sub hs, ts[MAXT];
	lbuf hb, tb[MAXT];
	int tk[MAXT];                   /* the content tile a slot holds, -1: none */
	uint64_t th[MAXT];              /* and a hash of what it was drawn from */
	int hok, shadow;                /* header drawn, with the scrolled-separator state */
	int n, d, pg, gen;              /* slots; page (stack depth, page id) and geometry generation it holds */
	void *mem; size_t memsz;
} pset;
static pset ps[2];
static int cur_set, geo_gen = 1, lay_w, lay_h, lay_s, lay_split, lay_cw;
static sub sb_s, dim_s, shd_s;
static lbuf sbb;
static int sb_ok, sb_gen;
static uint64_t sb_hash;
static void *sb_mem; static size_t sb_memsz;
static uint32_t *scratch; static size_t scratch_sz;
static struct wp_viewport *root_vp;
static lbuf bg_b, dim_b[64], shd_b;
static uint32_t bg_col = 1;             /* (an impossible XRGB value: not created yet) */
static void *dim_mem;
static struct wl_region *no_input;
static long long dmg_px;                 /* damaged px this frame (stats) */

static struct wl_buffer *shm_buffers(void **mem, size_t *sz, size_t size, int n, const int *w, const int *h, uint32_t fmt, struct wl_buffer **out, uint32_t **px)
{
	int fd = memfd_create("milux-settings", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0) { if (fd >= 0) close(fd); return NULL; }
	void *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { close(fd); return NULL; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	size_t off = 0;
	for (int i = 0; i < n; i++) {
		out[i] = wl_shm_pool_create_buffer(pool, off, w[i], h[i], w[i] * 4, fmt);
		if (px) px[i] = (uint32_t *)((char *)m + off);
		off += (size_t)w[i] * h[i] * 4;
	}
	wl_shm_pool_destroy(pool);
	close(fd);
	*mem = m; *sz = size;
	return out[0];
}

static void sub_init(sub *u)
{
	u->s = wl_compositor_create_surface(comp);
	u->ss = wl_subcompositor_get_subsurface(subc, u->s, surf);
	u->vp = wp_viewporter_get_viewport(vporter, u->s);
	wl_surface_set_input_region(u->s, no_input);
	u->x = u->y = u->sx = u->sy = u->sw = u->sh = u->dw = u->dh = -1;
}

static void sub_hide(sub *u)
{
	if (u->s && u->mapped) { wl_surface_attach(u->s, NULL, 0, 0); u->mapped = 0; u->att = NULL; u->dirty = 1; }
}

/* show b (scale sc) at window position x,y: its logical source rect sx,sy,sw,sh stretched to dw x dh */
static void sub_show2(sub *u, lbuf *b, int sc, int x, int y, int sx, int sy, int sw, int sh, int dw, int dh)
{
	if (!b || !b->b || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) { sub_hide(u); return; }
	if (!u->s) sub_init(u);
	if (u->att != b->b || !u->mapped) {
		wl_surface_set_buffer_scale(u->s, sc);
		wl_surface_attach(u->s, b->b, 0, 0);
		wl_surface_damage_buffer(u->s, 0, 0, b->w, b->h);
		dmg_px += (long long)b->w * b->h;
		u->att = b->b; u->mapped = 1; u->dirty = 1;
	}
	if (x != u->x || y != u->y) { wl_subsurface_set_position(u->ss, x, y); u->x = x; u->y = y; u->dirty = 1; }
	if (sx != u->sx || sy != u->sy || sw != u->sw || sh != u->sh) {
		wp_viewport_set_source(u->vp, wl_fixed_from_int(sx), wl_fixed_from_int(sy), wl_fixed_from_int(sw), wl_fixed_from_int(sh));
		u->sx = sx; u->sy = sy; u->sw = sw; u->sh = sh; u->dirty = 1;
	}
	if (dw != u->dw || dh != u->dh) { wp_viewport_set_destination(u->vp, dw, dh); u->dw = dw; u->dh = dh; u->dirty = 1; }
}
static void sub_show(sub *u, lbuf *b, int x, int y, int sx, int sy, int w, int h) { sub_show2(u, b, S, x, y, sx, sy, w, h, w, h); }

/* new pixels in rows [y0,y1) of b: uploaded now if b is the shown buffer, else by its next attach */
static void sub_damage(sub *u, lbuf *b, int y0, int y1)
{
	if (y1 <= y0 || !u->s || !u->mapped || u->att != b->b) return;
	dmg_px += (long long)(y1 - y0) * b->w;
	wl_surface_attach(u->s, b->b, 0, 0);
	wl_surface_damage_buffer(u->s, 0, y0, b->w, y1 - y0);
	u->dirty = 1;
}

static int committed;                    /* this frame changed something (else no commit: sway would send no frame done) */
static void sub_commit(sub *u) { if (u->s && u->dirty) { wl_surface_commit(u->s); u->dirty = 0; committed = 1; } }

/* the drawing target: buffer b, whose (0,0) is window device px (x0,y0) */
static void target(lbuf *b, int x0, int y0)
{
	pstride = b->w;
	pix = b->px - (ptrdiff_t)y0 * b->w - x0;
	tx0 = x0; ty0 = y0; tx1 = x0 + b->w; ty1 = y0 + b->h;
	clip_reset();
}

/* draw fn into b; with keep, b already holds the previous picture: draw into the scratch buffer and copy only the
 * rows that changed. Returns the changed rows in [*r0,*r1). */
static void paint(lbuf *b, int x0, int y0, int keep, void (*fn)(void *), void *arg, int *r0, int *r1)
{
	size_t sz = (size_t)b->w * b->h * 4;
	lbuf t = *b;
	if (keep) {
		if (sz > scratch_sz) { free(scratch); scratch = malloc(sz); scratch_sz = scratch ? sz : 0; }
		if (!scratch) keep = 0;
		else t.px = scratch;
	}
	target(&t, x0, y0);
	fill_rect(tx0, ty0, b->w, b->h, C_BG, 255);
	fn(arg);
	clip_reset();
	if (!keep) { *r0 = 0; *r1 = b->h; return; }
	size_t row = (size_t)b->w * 4;
	int a = 0, z = b->h;
	while (a < z && !memcmp((char *)scratch + a * row, (char *)b->px + a * row, row)) a++;
	while (z > a && !memcmp((char *)scratch + (z - 1) * row, (char *)b->px + (z - 1) * row, row)) z--;
	if (z > a) memcpy((char *)b->px + a * row, (char *)scratch + a * row, (z - a) * row);
	*r0 = a; *r1 = z;
}

static void sub_forget(sub *u) { u->att = NULL; }     /* its buffer is freed: the next show attaches anew */
static void pset_free(pset *P)
{
	sub_forget(&P->hs);
	for (int i = 0; i < MAXT; i++) sub_forget(&P->ts[i]);
	if (!P->mem) return;
	for (int i = 0; i < P->n; i++) { wl_buffer_destroy(P->tb[i].b); P->tb[i].b = NULL; }
	wl_buffer_destroy(P->hb.b); P->hb.b = NULL;
	munmap(P->mem, P->memsz);
	P->mem = NULL; P->n = 0; P->hok = 0; P->gen = 0;
	for (int i = 0; i < MAXT; i++) P->tk[i] = -1;
}

static void pset_hide(pset *P)
{
	sub_hide(&P->hs);
	for (int i = 0; i < MAXT; i++) sub_hide(&P->ts[i]);
}

static int pset_alloc(pset *P)
{
	if (P->mem && P->gen == geo_gen) return 1;
	pset_free(P);
	int vh = H - HDR, n = (vh + TILE - 1) / TILE + 1;
	if (n > MAXT) n = MAXT;
	int w[MAXT + 1], h[MAXT + 1];
	struct wl_buffer *bb[MAXT + 1];
	uint32_t *px[MAXT + 1];
	w[0] = L(CW); h[0] = L(HDR);
	for (int i = 1; i <= n; i++) { w[i] = L(CW); h[i] = L(TILE); }
	size_t size = (size_t)L(CW) * (L(HDR) + n * L(TILE)) * 4;
	if (!shm_buffers(&P->mem, &P->memsz, size, n + 1, w, h, WL_SHM_FORMAT_XRGB8888, bb, px)) return 0;
	P->hb = (lbuf){ bb[0], px[0], w[0], h[0] };
	for (int i = 0; i < n; i++) { P->tb[i] = (lbuf){ bb[i + 1], px[i + 1], w[i + 1], h[i + 1] }; P->tk[i] = -1; }
	P->n = n; P->gen = geo_gen; P->hok = 0; P->d = -1;
	return 1;
}

static void layers_free(void)
{
	pset_free(&ps[0]); pset_free(&ps[1]);
	sub_forget(&sb_s);
	if (sb_mem) { wl_buffer_destroy(sbb.b); sbb.b = NULL; munmap(sb_mem, sb_memsz); sb_mem = NULL; sb_ok = 0; }
	free(scratch); scratch = NULL; scratch_sz = 0;
}

/* idle: the other page and the scratch buffer after 2 s; everything 2 s after losing focus (while focused the page
 * stays, so a redraw request that changes nothing costs no drawing). sway keeps showing its textures; the next
 * frame draws what it needs again. */
static void idle_free(int all)
{
	pset_free(&ps[cur_set ^ 1]);
	free(scratch); scratch = NULL; scratch_sz = 0;
	if (all) layers_free();
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); frame_pending = 0; }
static const struct wl_callback_listener frame_l = { frame_done };

static void regions(void)
{
	split = !wz && W > H && W >= 820;
	SBW = split ? (W * 30 / 100 < 280 ? 280 : W * 30 / 100) : 0;
	CX0 = split ? SBW + 20 : 0;
	CW = W - CX0 - (split ? 4 : 0);
	if (!nav.on) PX0 = CX0;
}

static float bezier(float x1, float y1, float x2, float y2, float t)   /* Material 3 easing curves */
{
	if (t <= 0) return 0;
	if (t >= 1) return 1;
	float lo = 0, hi = 1, u = t;
	for (int i = 0; i < 22; i++) {
		u = (lo + hi) / 2;
		float v = 1 - u, x = 3 * v * v * u * x1 + 3 * v * u * u * x2 + u * u * u;
		if (x < t) lo = u; else hi = u;
	}
	float v = 1 - u;
	return 3 * v * v * u * y1 + 3 * v * u * u * y2 + u * u * u;
}

/* page context: stack level d with its own scroll, rows built (as if it were the current page) */
static int pc_sd, rows_other;
static float pc_ss;
static void page_enter(int d)
{
	pc_sd = depth; pc_ss = scroll_y;
	if (d != depth) rows_other = 1;
	depth = d;
	if (d != pc_sd) scroll_y = sstk[d];
	PX0 = CX0;
	build_rows();
	float ms = max_scroll();
	if (scroll_y > ms) scroll_y = ms;
	if (scroll_y < 0) scroll_y = 0;
}
static void page_leave(int d)
{
	if (d != pc_sd) { sstk[d] = scroll_y; scroll_y = pc_ss; }
	depth = pc_sd;
}

static void draw_tile_fn(void *a)                 /* content rows of tile k, drawn as if scrolled to k * TILE */
{
	int k = (int)(intptr_t)a, sy = k * TILE;
	for (int i = 0; i < nrows; i++) {
		int ry = rows[i].y - sy;
		if (ry + rows[i].h < HDR - 16 || ry > HDR + TILE + 16) continue;
		draw_row(i, ry);
	}
}
static void draw_header_fn(void *a) { (void)a; draw_header(); }
static void draw_sidebar_fn(void *a) { (void)a; draw_sidebar(); }

/* What a tile shows is a function of its rows (plain data) plus a little global state, so a redraw request only
 * repaints the tiles whose inputs changed. Rows drawn from other state (thumbnails, logo, text field, keypad) are
 * always repainted. */
static int vol_gen;
static uint64_t lh_fnv(uint64_t h, const void *p, size_t n) { const unsigned char *c = p; while (n--) { h ^= *c++; h *= 1099511628211ULL; } return h; }
static uint64_t lh_fnv_i(uint64_t h, int v) { return lh_fnv(h, &v, sizeof v); }
static uint64_t lh_fnv_s(uint64_t h, const char *t) { return lh_fnv(h, t, strlen(t) + 1); }
static uint64_t glob_hash(void)
{
	int npic = 0;
	for (int i = 0; i < IC_N; i++) npic += picon[i] != NULL;
	uint64_t h = lh_fnv(1469598103934665603ULL, &th, sizeof th);
	int v[] = { S, W, H, CW, colx, colw, field_focus, split, wz, npic, devopts };
	return lh_fnv(h, v, sizeof v);
}
static uint64_t tile_hash(int k)
{
	uint64_t h = glob_hash();
	int y0 = HDR + k * TILE - 16, y1 = HDR + k * TILE + TILE + 16;
	for (int i = 0; i < nrows; i++) {
		row *r = &rows[i];
		if (r->y + r->h < y0 || r->y > y1) continue;
		h = lh_fnv(h, &r->type, 10 * sizeof(int));
		h = lh_fnv_s(h, r->t); h = lh_fnv_s(h, r->s); h = lh_fnv_s(h, r->v);
		h = lh_fnv(h, &r->y, 6 * sizeof(int));
		h = lh_fnv_i(h, i == pressed ? 1 + pressed_sub : 0);
		if (r->type == R_THUMBS || r->type == R_LOGO || r->type == R_FIELD || r->type == R_KEYPAD) h = lh_fnv_i(h, vol_gen);
	}
	return h;
}

static int tile_needed(int k) { return k >= 0 && HDR + k * TILE < content_h + 16; }

/* bring page set P up to date for the page in context (page_enter done); all: its contents may have changed */
static void pset_update(pset *P, int all)
{
	int r0, r1, sy = (int)scroll_y, sh = scroll_y > 1;
	if (P->d != depth || P->pg != PAGE) { P->hok = 0; for (int i = 0; i < P->n; i++) P->tk[i] = -1; P->d = depth; P->pg = PAGE; }
	if (!P->hok || all || P->shadow != sh) {
		paint(&P->hb, L(CX0), 0, P->hok, draw_header_fn, NULL, &r0, &r1);
		sub_damage(&P->hs, &P->hb, r0, r1);
		P->hok = 1; P->shadow = sh;
	}
	int k0 = sy / TILE, k1 = (sy + H - HDR - 1) / TILE;
	if (all) vol_gen++;
	for (int k = k0; k <= k1; k++) {
		int i = k % P->n, keep = P->tk[i] == k;
		if (!tile_needed(k)) { if (keep) P->tk[i] = -1; continue; }     /* below the content: the page colour */
		uint64_t h = tile_hash(k);                         /* (a tile off screen may have missed a change) */
		if (keep && h == P->th[i]) continue;
		if (dbg) fprintf(stderr, "milux-settings: tile page %d k %d %s\n", PAGE, k, keep ? "changed" : "new");
		paint(&P->tb[i], L(CX0), L(HDR), keep, draw_tile_fn, (void *)(intptr_t)k, &r0, &r1);
		sub_damage(&P->ts[i], &P->tb[i], r0, r1);
		P->tk[i] = k; P->th[i] = h;
	}
}

/* place page set P with its left edge at CX0 + off (cropped to the content column), scrolled to sy */
static void pset_place(pset *P, int off, int sy)
{
	int x0 = off < 0 ? -off : 0, x1 = off > 0 ? CW - off : CW;     /* the visible part, page-local */
	sub_show(&P->hs, &P->hb, CX0 + off + x0, 0, x0, 0, x1 - x0, HDR);
	int k0 = sy / TILE, k1 = (sy + H - HDR - 1) / TILE;
	for (int i = 0; i < P->n; i++) {
		int k = P->tk[i];
		if (k < k0 || k > k1 || k < 0) { sub_hide(&P->ts[i]); continue; }
		int y = HDR + k * TILE - sy, c0 = y < HDR ? HDR - y : 0, c1 = y + TILE > H ? H - y : TILE;
		sub_show(&P->ts[i], &P->tb[i], CX0 + off + x0, y + c0, x0, c0, x1 - x0, c1 - c0);
	}
}


static void restack(pset *under, pset *over)       /* bottom to top: sidebar, under page, dim, shadow, over page */
{
	struct wl_surface *prev = surf;
	sub *l[2 * (MAXT + 1) + 3];
	int n = 0;
	l[n++] = &sb_s;
	l[n++] = &under->hs; for (int i = 0; i < MAXT; i++) l[n++] = &under->ts[i];
	l[n++] = &dim_s; l[n++] = &shd_s;
	l[n++] = &over->hs; for (int i = 0; i < MAXT; i++) l[n++] = &over->ts[i];
	for (int i = 0; i < n; i++) {
		if (!l[i]->s) sub_init(l[i]);
		wl_subsurface_place_above(l[i]->ss, prev);
		prev = l[i]->s;
	}
}

static void deco_buffers(void)                     /* the dim levels and the shadow gradient (premultiplied ARGB) */
{
	if (dim_mem) return;
	size_t sz;
	int w[65], h[65];
	struct wl_buffer *bb[65];
	uint32_t *px[65];
	for (int i = 0; i < 64; i++) { w[i] = 1; h[i] = 1; }
	w[64] = 10; h[64] = 1;
	if (!shm_buffers(&dim_mem, &sz, 64 * 4 + 40, 65, w, h, WL_SHM_FORMAT_ARGB8888, bb, px)) return;
	for (int i = 0; i < 64; i++) { dim_b[i] = (lbuf){ bb[i], px[i], 1, 1 }; px[i][0] = (uint32_t)i << 24; }
	shd_b = (lbuf){ bb[64], px[64], 10, 1 };
	for (int i = 0; i < 10; i++) px[64][i] = (uint32_t)(4 * (i + 1)) << 24;   /* 4 at the far end .. 40 at the edge */
}

static void set_bg(void)
{
	if (bg_b.b && bg_col == (uint32_t)C_BG) return;
	void *m; size_t sz; int w = 1, h = 1; uint32_t *px;
	struct wl_buffer *b;
	if (!shm_buffers(&m, &sz, 4, 1, &w, &h, WL_SHM_FORMAT_XRGB8888, &b, &px)) return;
	px[0] = 0xff000000u | C_BG;
	munmap(m, sz);                                  /* sway copies it on commit */
	if (bg_b.b) wl_buffer_destroy(bg_b.b);
	bg_b = (lbuf){ b, NULL, 1, 1 }; bg_col = C_BG;
	wl_surface_set_buffer_scale(surf, 1);
	wl_surface_attach(surf, b, 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, 1, 1);
	committed = 1;
}

static void draw(void)
{
	long long st0 = now_us();
	dmg_px = 0; committed = 0;
	regions();
	if (split && depth == 0) { nav_quiet = 1; push_page(PG_DISPLAY); nav_quiet = 0; }   /* a page is always shown */
	if (W != lay_w || H != lay_h || S != lay_s || split != lay_split || CW != lay_cw) {   /* rotated / rescaled */
		pset_hide(&ps[cur_set ^ 1]);
		layers_free();
		lay_w = W; lay_h = H; lay_s = S; lay_split = split; lay_cw = CW;
		geo_gen++;
		wp_viewport_set_destination(root_vp, W, H);
		struct wl_region *op = wl_compositor_create_region(comp);
		wl_region_add(op, 0, 0, W, H);
		wl_surface_set_opaque_region(surf, op);
		wl_region_destroy(op);
		xdg_surface_set_window_geometry(xsurf, 0, 0, W, H);
		committed = 1;
	}
	set_bg();
	int all = dirty;

	/* the sidebar */
	if (split) {
		if (!sb_mem || sb_gen != geo_gen) {
			if (sb_mem) { wl_buffer_destroy(sbb.b); munmap(sb_mem, sb_memsz); sb_mem = NULL; }
			int w = L(CX0), h = L(H);
			uint32_t *px;
			if (shm_buffers(&sb_mem, &sb_memsz, (size_t)w * h * 4, 1, &w, &h, WL_SHM_FORMAT_XRGB8888, &sbb.b, &px)) {
				sbb.px = px; sbb.w = w; sbb.h = h; sb_gen = geo_gen; sb_ok = 0;
			}
		}
		uint64_t sh = lh_fnv_s(glob_hash(), srch);         /* what the sidebar is drawn from */
		int sv[] = { (int)sb_scroll, sb_pressed, depth >= 1 ? stack[1] : -1, air_on, air_busy, sens_on, sens_busy };
		sh = lh_fnv(sh, sv, sizeof sv);
		if (sb_mem && (!sb_ok || sbdirty || (all && sh != sb_hash))) {
			int r0, r1;
			sb_hash = sh;
			paint(&sbb, 0, 0, sb_ok, draw_sidebar_fn, NULL, &r0, &r1);
			sub_damage(&sb_s, &sbb, r0, r1);
			sb_ok = 1;
		}
		if (sb_mem) sub_show(&sb_s, &sbb, 0, 0, 0, 0, CX0, H);
	} else sub_hide(&sb_s);

	pset *C = &ps[cur_set], *O = &ps[cur_set ^ 1];
	if (nav.on) {
		long long t = now_ms();
		if (!nav.t0) {                               /* the slide starts: the page shown so far moves to the other set */
			cur_set ^= 1; C = &ps[cur_set]; O = &ps[cur_set ^ 1];
			if (pset_alloc(O)) { page_enter(nav.from); pset_update(O, 1); page_leave(nav.from); }   /* e.g. the tapped row */
			if (pset_alloc(C)) { page_enter(depth); pset_update(C, 0); page_leave(depth); }
			t = now_ms();
			nav.t0 = t - 16;                         /* (after drawing the new page) the first frame already moves */
			if (nav.push) restack(O, C); else restack(C, O);
			deco_buffers();
			nav.redo = 0;
		} else if (all) nav.redo = 1;                /* something changed meanwhile: redrawn after the slide */
		float k = (t - nav.t0) / (nav.push ? 320.0f : 230.0f);
		if (k >= 1) { k = 1; nav.on = 0; }
		float e = nav.push ? bezier(0.05f, 0.7f, 0.1f, 1.0f, k) : bezier(0.3f, 0.0f, 0.8f, 0.15f, k);
		if (nav.on) {
			pset *over = nav.push ? C : O, *under = nav.push ? O : C;
			int dover = nav.push ? depth : nav.from, dunder = nav.push ? nav.from : depth;
			float p = nav.push ? 1 - e : e;          /* how far the upper page is out (0 = in place) */
			int uoff = (int)(-CW * 0.25f * (1 - p)), ooff = (int)(CW * p), dim = (int)(60 * (1 - p));
			pset_place(under, uoff, (int)(dunder == depth ? scroll_y : sstk[dunder]));
			pset_place(over, ooff, (int)(dover == depth ? scroll_y : sstk[dover]));
			if (dim > 0 && dim_mem) sub_show2(&dim_s, &dim_b[dim], 1, CX0, 0, 0, 0, 1, 1, CW, H);
			else sub_hide(&dim_s);
			int s0 = ooff < 10 ? 10 - ooff : 0;     /* the shadow left of the sliding page, cut at the column edge */
			if (ooff > 0 && dim_mem) sub_show2(&shd_s, &shd_b, 1, CX0 + ooff - 10 + s0, 0, s0, 0, 10 - s0, 1, 10 - s0, H);
			else sub_hide(&shd_s);
		} else all = all || nav.redo;
	}
	if (!nav.on) {
		sub_hide(&dim_s); sub_hide(&shd_s);
		pset_hide(O);                /* its pixels are kept until idle: going back needs no drawing, only an upload */
		if (pset_alloc(C)) {
			page_enter(depth);
			pset_update(C, all);
			pset_place(C, 0, (int)scroll_y);
			page_leave(depth);
		}
	}
	if (rows_other || nav.on) { build_rows(); rows_other = 0; }   /* the rows of the current page, for the input */
	/* the frame callback goes on the page header: sway sends frame done only to surfaces it shows, and the root
	 * surface is completely covered by the opaque layers */
	sub *fs = ps[cur_set].hs.mapped ? &ps[cur_set].hs : NULL;
	sub_commit(&sb_s); sub_commit(&dim_s); sub_commit(&shd_s);
	for (int j = 0; j < 2; j++) {
		if (&ps[j].hs != fs) sub_commit(&ps[j].hs);
		for (int i = 0; i < MAXT; i++) sub_commit(&ps[j].ts[i]);
	}
	if (committed || (fs && fs->dirty)) {
		struct wl_callback *cb = wl_surface_frame(fs ? fs->s : surf);
		wl_callback_add_listener(cb, &frame_l, NULL);
		if (fs) { wl_surface_commit(fs->s); fs->dirty = 0; }
		frame_pending = 1;
		wl_surface_commit(surf);
		shown = 1; committed = 1;
	}
	dirty = 0; sdirty = 0; sbdirty = 0;
	if (committed) { last_draw = now_ms(); stat_frame(st0, dmg_px); }
}

/* ================= navigation & actions ================= */
static void refresh_page(int pg)
{
	switch (pg) {
	case PG_MAIN:
		read_backlight(); read_current_wall();
		if (!job_running(T_WRADIO)) run(wifi_cb, T_WRADIO, 0, 0, "nmcli", "-t", "radio", "wifi", NULL);
		if (!job_running(T_WDEV)) wifi_dev_refresh();
		bt_refresh();
		if (!job_running(T_SVOL)) {
			run(snd_cb, T_SVOL, 0, 0, "pactl", "get-sink-volume", "@DEFAULT_SINK@", NULL);
			run(snd_cb, T_SMUTE, 0, 0, "pactl", "get-sink-mute", "@DEFAULT_SINK@", NULL);
		}
		break;
	case PG_WALL: open_wallpapers(); break;
	case PG_DISPLAY: read_display(); break;
	case PG_WIFI: case PG_WIFI_NET: wifi_refresh(); break;
	case PG_BT: case PG_BT_DEV: bt_refresh(); break;
	case PG_SOUND: snd_refresh(); break;
	case PG_POWER: find_power(); read_profile(); break;
	case PG_ABOUT: load_logo(); break;
	case PG_TIME: case PG_TZREG: case PG_TZ: read_tz(); load_zones(); break;
	case PG_PIN: case PG_CRYPT: pin_refresh(); break;
	case PG_PRIV: loc_read(); priv_use_refresh(); break;
	case PG_WELCOME: case PG_DONE: load_logo(); break;
	case PG_REMOTE: ra_refresh(); break;
	case PG_DEFAPPS: case PG_DEFAPP: da_refresh(); break;
	case PG_NOTIF: nt_refresh(); break;
	case PG_STORAGE: st_refresh(); break;
	case PG_LANG: kb_read(); break;
	case PG_UPDATE: up_read(); break;
	case PG_DEV: read_display(); ra_refresh(); break;
	}
	if (pg == PG_MAIN) { pin_refresh(); loc_read(); ra_refresh(); nt_refresh(); up_read(); }
	air_read();
	sens_read();
	devopts_read();
	dirty = 1;
}

static void push_page(int pg)
{
	if (depth >= 7) return;
	sstk[depth] = scroll_y;
	if (!nav_quiet && shown) { nav.on = 1; nav.push = 1; nav.from = depth; nav.t0 = 0; }
	stack[++depth] = pg;
	scroll_y = 0;
	field_focus = pg == PG_WIFI_PASS || (pg == PG_PINPAD && pn.etype == ET_PASSWORD);
	if (pg == PG_PRIV) { cityq[0] = 0; loc.status[0] = 0; }
	if (pg == PG_STORAGE) { stg.confirm = 0; stg.status[0] = 0; }
	if (pg == PG_UPDATE) up.confirm = 0;
	if (pg == PG_DEFAPPS) { da_free(); da_status[0] = 0; }     /* apps may have been installed since */
	if (pg == PG_DEFAPP) page_title[PG_DEFAPP] = dacat[da_sel].label;
	if (pg == PG_TZ) page_title[PG_TZ] = tz_regs[tz_reg];
	if (pg == PG_ABOUT) { about_note[0] = 0; ver_taps = 0; }
	refresh_page(pg);
	ti_update();
}

static void pop_page(void)
{
	if (depth == 0 || (split && depth == 1 && !nav_quiet)) { quit = 1; return; }   /* split: the sidebar is the root */
	int was = PAGE;
	if (!nav_quiet && shown) { nav.on = 1; nav.push = 0; nav.from = depth; nav.t0 = 0; }
	sstk[depth] = scroll_y;
	depth--;
	scroll_y = sstk[depth];
	if (was == PG_WALL) free_walls();       /* thumbnails only live while the page is open */
	if (was == PG_WIFI_PASS) { memset(pw, 0, sizeof pw); field_focus = 0; }
	if (was == PG_ABOUT) { free(logo); logo = NULL; logo_tried = 0; }
	if (was == PG_PINPAD) pin_wipe();
	if (was == PG_PRIV) { cityq[0] = 0; field_focus = 0; }
	if (was == PG_DEFAPPS) da_free();
	if (was == PG_DEV) ndevlog = 0;
	field_focus = PAGE == PG_WIFI_PASS;
	if (!(nav_quiet && depth == 0)) refresh_page(PAGE);      /* a sidebar switch passes the root page silently */
	ti_update();
}

static void slider_set(row *r, float lx)
{
	int tx0 = colx + 24, tx1 = colx + colw - 24;
	int v = (int)lroundf((lx - tx0) * 100 / (tx1 - tx0));
	v = v < 0 ? 0 : v > 100 ? 100 : v;
	switch (r->act) {
	case A_BL:
		if (bl_max <= 0) return;
		{
			int raw = (v * bl_max + 50) / 100;
			if (raw < 1) raw = 1;           /* never black out the panel */
			bl_cur = raw;
			co_set(CO_BL, raw);
		}
		break;
	case A_VOL: snd.vol = v; co_set(CO_VOL, v); break;
	case A_MIC: snd.mic_vol = v; co_set(CO_MIC, v); break;
	}
	dirty = 1;
}

static void activate(row *r, float lx, float ly)
{
	(void)lx; (void)ly;
	switch (r->act) {
	case A_PAGE: push_page(r->arg); break;
	case A_WALL:
		if (pressed_sub >= 0 && pressed_sub < nwp) set_wallpaper(&wps[pressed_sub]);
		break;
	case A_ROT:
		if (rot_on > 0) run(NULL, 0, 0, 0, "sxmo_jobs.sh", "stop", "autorotate", NULL);
		else run(NULL, 0, 0, 0, "sxmo_jobs.sh", "start", "autorotate", "sxmo_autorotate.sh", NULL);
		rot_on = !(rot_on > 0);
		rot_recheck = now_ms() + 1500;
		break;
	case A_NOIDLE:
		noidle = !noidle;
		sxmo_flag("sxmo.noidle", noidle);
		run(NULL, 0, 0, 0, "sxmo_state.sh", "set", "unlock", NULL);   /* restarts the idle timer like Sxmo's menu */
		break;
	case A_NOSUSP: nosuspend = !nosuspend; sxmo_flag("sxmo.nosuspend", nosuspend); break;
	case A_AUTOBL: autobl = !(autobl > 0); write_autobl(autobl); break;
	case A_WZNEXT: wz_next(); break;
	case A_WZDONE: wz_finish(); break;
	case A_THEME:                       /* milux-theme writes the files; the inotify watch repaints us */
		th.mode = r->arg;
		run(NULL, 0, 0, 0, "milux-theme", r->arg == 1 ? "light" : r->arg == 2 ? "auto" : "dark", NULL);
		break;
	case A_WRADIO:
		snprintf(wifi.status, sizeof wifi.status, "%s", wifi.radio ? "Turning Wi‑Fi off…" : "Turning Wi‑Fi on…");
		run(wact_done, T_WACT, 0, J_ERR, "nmcli", "radio", "wifi", wifi.radio ? "off" : "on", NULL);
		wifi.radio = !wifi.radio;
		break;
	case A_WSCAN:
		wifi.scanning = 1;
		run(wscan_done, T_WSCAN, 0, 0, "nmcli", "dev", "wifi", "rescan", NULL);
		break;
	case A_WNET:
		if (r->arg < 0 || r->arg >= wifi.nnet) break;
		wsel = wifi.net[r->arg];
		wifi.status[0] = 0;
		if (!wsel.inuse && !wsel.saved && wifi_secure(&wsel)) { pw[0] = 0; pw_show = 0; push_page(PG_WIFI_PASS); }
		else if (!wsel.inuse && !wsel.saved) wifi_connect(NULL);
		else push_page(PG_WIFI_NET);
		break;
	case A_WCONNECT:
		if (!wsel.saved && wifi_secure(&wsel)) { pw[0] = 0; pw_show = 0; push_page(PG_WIFI_PASS); }
		else wifi_connect(NULL);
		break;
	case A_WDISC:
		snprintf(wifi.status, sizeof wifi.status, "Disconnecting…");
		run(wact_done, T_WACT, 2, J_ERR, "nmcli", "dev", "disconnect", wifi.dev[0] ? wifi.dev : "wlan0", NULL);
		break;
	case A_WFORGET:
		if (wsel.uuid[0]) run(wact_done, T_WACT, 3, J_ERR, "nmcli", "con", "delete", "uuid", wsel.uuid, NULL);
		else run(wact_done, T_WACT, 3, J_ERR, "nmcli", "con", "delete", "id", wsel.ssid, NULL);
		wsel.saved = 0;
		break;
	case A_PWSHOW: pw_show = !pw_show; break;
	case A_FIELD: field_focus = 1; ti_update(); break;
	case A_LOC: loc_set(!loc.on); break;
	case A_GEOFIND: field_focus = 0; ti_update(); geo_lookup(); break;
	case A_WXCLEAR: {
		char p[PATH_MAX];
		milux_cfg_path("weather", p, sizeof p);
		unlink(p);
		loc_read();
		snprintf(loc.status, sizeof loc.status, "The city was removed.");
		break;
	}
	case A_PWCONNECT: field_focus = 0; ti_update(); wifi_connect(pw); break;
	case A_BTPOWER:
		bt.busy = 1;
		snprintf(bt.status, sizeof bt.status, "%s", bt.powered ? "Turning Bluetooth off…" : "Turning Bluetooth on…");
		if (bt.powered) run(btact_done, T_BTACT, 6, J_ERR, "bluetoothctl", "power", "off", NULL);
		else run_sh(btact_done, T_BTACT, 5, J_ERR, "rfkill unblock bluetooth 2>/dev/null; bluetoothctl power on", NULL);
		break;
	case A_BTSCAN:
		bt.scanning = 1;
		bt.scan_until = now_ms() + 15000;
		bt.status[0] = 0;
		run(btscan_done, T_BTSCAN, 0, 0, "bluetoothctl", "--timeout", "15", "scan", "on", NULL);
		break;
	case A_BTDEV:
		if (r->arg < 0 || r->arg >= bt.ndev) break;
		bsel = bt.dev[r->arg];
		bt.status[0] = 0;
		push_page(PG_BT_DEV);
		break;
	case A_BTCONNECT:
		bt.busy = 1; snprintf(bt.status, sizeof bt.status, "Connecting…");
		run(btact_done, T_BTACT, 1, J_ERR, "bluetoothctl", "--timeout", "20", "connect", bsel.mac, NULL);
		break;
	case A_BTDISC:
		bt.busy = 1; snprintf(bt.status, sizeof bt.status, "Disconnecting…");
		run(btact_done, T_BTACT, 2, J_ERR, "bluetoothctl", "disconnect", bsel.mac, NULL);
		break;
	case A_BTREMOVE:
		bt.busy = 1;
		run(btact_done, T_BTACT, 3, J_ERR, "bluetoothctl", "remove", bsel.mac, NULL);
		break;
	case A_BTPAIR:
		if (r->arg < 0 || r->arg >= bt.ndev) break;
		bsel = bt.dev[r->arg];
		bt.busy = 1;
		snprintf(bt.status, sizeof bt.status, "Pairing with %s…", bsel.name);
		run_sh(btact_done, T_BTACT, 4, J_ERR,
			"bluetoothctl --timeout 25 pair \"$1\" && bluetoothctl trust \"$1\" >/dev/null && bluetoothctl --timeout 20 connect \"$1\"", bsel.mac, NULL);
		break;
	case A_MUTE:
		snd.mute = !(snd.mute > 0);
		run(smute_done, T_SSET, 0, 0, "pactl", "set-sink-mute", "@DEFAULT_SINK@", "toggle", NULL);
		break;
	case A_MICMUTE:
		snd.mic_mute = !(snd.mic_mute > 0);
		run(smute_done, T_SSET, 1, 0, "pactl", "set-source-mute", "@DEFAULT_SOURCE@", "toggle", NULL);
		break;
	case A_PROF: {
		static char *pnm[] = { "balanced", "throughput-performance", "powersave" };
		if (profile_busy || r->arg < 0 || r->arg > 2 || !strcmp(profile, pnm[r->arg])) break;
		profile_busy = 1;
		snprintf(profile, sizeof profile, "%s", pnm[r->arg]);
		run_sh(prof_done, T_PROF, r->arg, J_ERR, "tuned-adm profile \"$1\" 2>/dev/null || exec sudo -n tuned-adm profile \"$1\"", pnm[r->arg], NULL);
		break;
	}
	case A_TZREG:
		if (r->arg >= 0 && r->arg < TZ_NREG) { tz_reg = r->arg; push_page(PG_TZ); }
		break;
	case A_TZ: {
		const char *z = r->arg < 0 ? "UTC" : r->arg < tz_n ? tz_zone[r->arg] : NULL;
		if (!z || tz_busy || !strcmp(z, tz_cur)) break;
		tz_busy = 1;
		snprintf(tz_cur, sizeof tz_cur, "%s", z);
		run_sh(tz_done, T_TZ, 0, J_ERR, "timedatectl set-timezone \"$1\" 2>/dev/null || exec sudo -n timedatectl set-timezone \"$1\"", z, NULL);
		if (wz) {                       /* first-run setup: back to the Date & time step, where Next is */
			while (depth > 1 && PAGE != PG_TIME && stack[depth - 1] != PG_TIME) { int q = nav_quiet; nav_quiet = 1; pop_page(); nav_quiet = q; }
			if (PAGE != PG_TIME && depth > 0) pop_page();
		}
		break;
	}
	case A_AIR: air_set(!air_on); break;
	case A_SENS: sens_set(!sens_on); break;
	case A_SENSFULL: if (!sens_on && !sens_busy) sens_full_set(!sens_full); break;
	case A_SSH: if (ra.active >= 0 && (ra.active > 0 || pn.known != 1 || pn.pinset)) ssh_set(!(ra.active > 0)); break;
	case A_REACH: reach_set(!ra.reach); break;
	case A_DACAT: if (r->arg >= 0 && r->arg < NDACAT) { da_sel = r->arg; da_status[0] = 0; push_page(PG_DEFAPP); } break;
	case A_DAPP:
		if (r->arg >= 0 && r->arg < nda && !da_busy && strcmp(da[r->arg].id, da_cur[da_sel])) da_set(da_sel, &da[r->arg]);
		break;
	case A_DND:
		if (nt.paused < 0) break;
		nt.paused = !nt.paused;
		run(ntset_done, T_DNDSET, 0, J_ERR, "dunstctl", "set-paused", nt.paused ? "true" : "false", NULL);
		break;
	case A_NTCLEAR: run(ntset_done, T_DNDSET, 0, J_ERR, "dunstctl", "close-all", NULL); break;
	case A_STCLEAR: stg.confirm = 1; stg.status[0] = 0; break;
	case A_STNO: stg.confirm = 0; break;
	case A_STYES:
		stg.confirm = 0;
		run_sh(clear_done, T_CLEAR, 0, J_ERR, /* the folders stay (a running Smedio keeps writing into its thumbs folder) */
			"c=${XDG_CACHE_HOME:-$HOME/.cache}; for d in " CLEAR_DIRS "; do [ -d \"$c/$d\" ] && find \"$c/$d\" -mindepth 1 -delete; done; exit 0", NULL);
		break;
	case A_KBH: if (r->arg >= 0 && r->arg < 3 && r->arg != kb.height) { kb.height = r->arg; kb_write(); } break;
	case A_KBLAY: if (r->arg >= 0 && r->arg < KB_NLAY) { kb.extra ^= 1 << r->arg; kb_write(); } break;
	case A_UPCHECK: up.confirm = 0; up_start(0); break;
	case A_BUGREP:
		if (!bugrep.busy) {
			bugrep.busy = 1; bugrep.status[0] = 0;
			run_sh(bugrep_done, T_BUGREP, 0, J_ERR, "systemctl start milux-bugreport@\"$(id -un)\".service && "
				"ls -t \"$HOME\"/milux-bugreport-*.tar.gz | head -n 1", NULL);
		}
		break;
	case A_UPAPPLY: if (!up_running()) up.confirm = 1; break;
	case A_UPYES: up.confirm = 0; up_start(1); break;
	case A_UPNO: up.confirm = 0; break;
	case A_VERTAP: {
		long long t = now_ms();
		if (t - ver_t > 3000) ver_taps = 0;                 /* the taps have to follow each other */
		ver_t = t;
		if (devopts) { snprintf(about_note, sizeof about_note, "Developer options are already on (Settings › System)."); break; }
		if (++ver_taps >= 7) { devopts_set(1); ver_taps = 0; snprintf(about_note, sizeof about_note, "Developer options are on: Settings › System › Developer options."); }
		else if (ver_taps >= 3) snprintf(about_note, sizeof about_note, "%d more tap%s to turn on developer options.", 7 - ver_taps, 7 - ver_taps == 1 ? "" : "s");
		break;
	}
	case A_DEVOPTS:
		devopts_set(!devopts);
		if (!devopts && usbnet_on()) usbnet_set(0);          /* USB networking belongs to developer mode */
		if (!devopts && PAGE == PG_DEV) { if (split) go_page(PG_ABOUT); else pop_page(); }
		break;
	case A_DEVMODE:
		run_sh(devmode_done, T_DEVMODE, 0, J_ERR, "for f in \"$HOME/.local/bin/milux-devmode\" /usr/libexec/milux-shell/milux-devmode; do "
			"[ -x \"$f\" ] && exec \"$f\" \"$1\"; done; exit 127", devmode_on() ? "off" : "on", NULL);
		break;
	case A_DEVLOG:
		devlog_busy = 1;
		run(devlog_cb, T_LOG, 0, J_ERR, "journalctl", "-b", "-p", "warning", "-n", "30", "--no-pager", "-q", "-o", "short", NULL);
		break;
	case A_PINCHANGE: pin_start(PM_CHANGE, r->arg >= 0 && r->arg < 3 ? r->arg : pn.type); break;
	case A_PINSETUP: pin_start(PM_SETUP, ET_PIN); break;
	case A_PININIT: pin_start(PM_INIT, r->arg >= 0 && r->arg < 3 ? r->arg : ET_PIN); break;
	case A_FILESON: pin_start(PM_FILES, pn.type); break;
	case A_RECDONE: explicit_bzero(pn.rec, sizeof pn.rec); pin_refresh(); break;
	case A_PINOK: pin_submit(); if (pn.etype == ET_PASSWORD && pn.stage <= PS_CONFIRM) { field_focus = 1; ti_update(); } break;
	case A_SSHPW: sshpw_set(!ra.pw); break;
	case A_SSHKEY: sshkey_add(); break;
	case A_USBNET: usbnet_set(!usbnet_on()); break;
	case A_PINKEY: if (pressed_sub >= 0) pin_key(pressed_sub); break;
	case A_LOCKAFTER: lock_after_set(r->arg); break;
	case A_LOCK:
		if (!pn.lock_on && pn.known == 1 && !pn.pinset) break;     /* no lock before the first PIN: nobody knows it */
		if (pn.lock_on) run(lockset_done, T_LOCKSET, 0, J_ERR, "milux-lockctl", "disable", NULL);
		else run_sh(lockset_done, T_LOCKSET, 0, J_ERR, "milux-lockctl enable && milux-lockctl install-hooks", NULL);
		pn.lock_on = !pn.lock_on;
		break;
	}
	dirty = 1;
}

/* ================= input ================= */
static int down, dragging, slider_row = -1, fling;
static float down_x, down_y, last_y, vel, down_scroll;
static long long last_t, fling_t;

static int row_at(float ly)
{
	float cy = ly + scroll_y;
	for (int i = 0; i < nrows; i++) if (cy >= rows[i].y && cy < rows[i].y + rows[i].h) return i;
	return -1;
}

static int thumb_at(row *r, float lx, float ly)
{
	int cw, ch, cols = thumb_cols(), gap = 12, k = 0;
	thumb_cell(&cw, &ch);
	float cy = ly + scroll_y;
	for (int i = 0; i < nwp; i++) {
		if (wps[i].user != r->arg) continue;
		int x = colx + (k % cols) * (cw + gap), y = r->y + (k / cols) * (ch + 40);
		k++;
		if (lx >= x && lx < x + cw && cy >= y && cy < y + ch + 30) return i;
	}
	return -1;
}

static void press(float lx, float ly)
{
	if (dbg) fprintf(stderr, "milux-settings: press %.0f,%.0f page %d\n", lx, ly, PAGE);
	down = 1; dragging = 0; slider_row = -1; fling = 0;
	down_x = lx; down_y = last_y = ly; down_scroll = scroll_y; vel = 0; last_t = now_ms();
	pressed = -1; pressed_sub = -1; back_pressed = 0; next_pressed = 0; sb_pressed = -1;
	regions();
	sb_touch = split && lx < SBW + 14;
	if (sb_touch) {                                  /* the sidebar: the search field or an entry */
		if (ly >= SB_SEARCH_Y && ly < SB_SEARCH_Y + 40) { field_focus = 2; ti_update(); dirty = 1; return; }
		if (field_focus == 2) { field_focus = 0; ti_update(); }
		sb_layout();
		sb_pressed = sb_hit(lx, ly);
		sb_drag = 0; sb_down_scroll = sb_scroll;
		dirty = 1;
		return;
	}
	if (field_focus == 2) { field_focus = 0; ti_update(); dirty = 1; }
	if (ly < HDR) {
		if (back_shown() && lx >= CX0 && lx < CX0 + 72) back_pressed = 1;
		else if (wz_next_shown() && lx >= CX0 + CW - 120) next_pressed = 1;
		dirty = 1; return;
	}
	int i = row_at(ly);
	if (i < 0) return;
	row *r = &rows[i];
	if (r->type == R_SLIDER && !r->dis && ly + scroll_y >= r->y + 40) { slider_row = i; slider_set(r, lx); return; }
	if (r->type == R_THUMBS) { int t = thumb_at(r, lx, ly); if (t >= 0) { pressed = i; pressed_sub = t; dirty = 1; } return; }
	if (r->type == R_KEYPAD && pn.etype == ET_PATTERN && pn.stage <= PS_CONFIRM) {
		explicit_bzero(pn.entry, sizeof pn.entry);
		if (!pn.err || pn.stage != PS_CUR) pn.msg[0] = 0;
		pn.err = 0;
		pat_drag = 1; pressed = i;
		pat_hit(r, lx, ly);
		dirty = 1;
		return;
	}
	if (r->type == R_KEYPAD) { int k = keypad_at(r, lx, ly); if (k >= 0) { pressed = i; pressed_sub = k; dirty = 1; } return; }
	if (r->type == R_BUTTON && (lx < colx || lx > colx + colw)) return;
	if (tappable(r)) { pressed = i; dirty = 1; }
}

static void motion(float lx, float ly)
{
	if (!down) return;
	if (sb_touch) {
		if (!sb_drag && fabsf(ly - down_y) > 12 && sb_max_scroll() > 0) { sb_drag = 1; sb_pressed = -1; }
		if (sb_drag) { sb_scroll = sb_down_scroll - (ly - down_y); sb_layout(); sbdirty = 1; return; }
		if (sb_pressed >= 0 && sb_hit(lx, ly) != sb_pressed) { sb_pressed = -1; dirty = 1; }
		return;
	}
	if (slider_row >= 0) { slider_set(&rows[slider_row], lx); return; }
	if (pat_drag) { if (pressed >= 0 && pressed < nrows) pat_hit(&rows[pressed], lx, ly); dirty = 1; return; }
	if (!dragging && PAGE != PG_PINPAD && fabsf(ly - down_y) > 12) { dragging = 1; pressed = -1; pressed_sub = -1; back_pressed = 0; next_pressed = 0; dirty = 1; }
	if (dragging) {
		long long t = now_ms();
		float dt = t - last_t;
		if (dt > 0) vel = 0.6f * vel + 0.4f * ((last_y - ly) / dt);
		last_y = ly; last_t = t;
		scroll_y = down_scroll - (ly - down_y);
		float ms = max_scroll();
		if (scroll_y < 0) scroll_y = 0;
		if (scroll_y > ms) scroll_y = ms;
		sdirty = 1;
	}
}

static void release(float lx, float ly)
{
	if (!down) return;
	down = 0;
	if (sb_touch) {
		sb_touch = 0;
		int i = sb_pressed;
		sb_pressed = -1;
		if (i >= 0 && sbe[i].pg == SB_AIR) { if (sb_hit(lx, ly) == i) air_set(!air_on); }
		else if (i >= 0 && sbe[i].pg == SB_SENS) { if (sb_hit(lx, ly) == i) sens_set(!sens_on); }
		else if (i >= 0 && sb_hit(lx, ly) == i && !(depth == 1 && stack[1] == sbe[i].pg)) go_page(sbe[i].pg);
		dirty = 1;
		return;
	}
	if (slider_row >= 0) { slider_row = -1; dirty = 1; return; }
	if (pat_drag) { pat_drag = 0; pressed = -1; pin_submit(); dirty = 1; return; }
	if (back_pressed) { back_pressed = 0; if (ly < HDR && lx >= CX0 && lx < CX0 + 72) pop_page(); dirty = 1; return; }
	if (next_pressed) { next_pressed = 0; if (ly < HDR && lx >= CX0 + CW - 120) wz_next(); dirty = 1; return; }
	if (dragging) {
		dragging = 0;
		if (now_ms() - last_t < 80 && fabsf(vel) > 0.3f) { fling = 1; fling_t = now_ms(); }
		return;
	}
	if (pressed >= 0) {
		int i = row_at(ly);
		if (i == pressed) {
			row r = rows[i];
			if (r.type == R_THUMBS) { if (thumb_at(&rows[i], lx, ly) == pressed_sub) activate(&r, lx, ly); }
			else if (r.type == R_KEYPAD) { if (keypad_at(&rows[i], lx, ly) == pressed_sub) activate(&r, lx, ly); }
			else activate(&r, lx, ly);
		}
		pressed = -1; pressed_sub = -1;
		dirty = 1;
	}
}

static void cancel_input(void) { if (pat_drag) { pat_drag = 0; explicit_bzero(pn.entry, sizeof pn.entry); } down = dragging = 0; slider_row = -1; pressed = pressed_sub = -1; back_pressed = next_pressed = 0; sb_pressed = -1; sb_touch = 0; dirty = 1; }

static void fling_step(void)
{
	long long t = now_ms();
	float dt = t - fling_t;
	fling_t = t;
	scroll_y += vel * dt;
	vel *= powf(0.996f, dt);
	float ms = max_scroll();
	if (scroll_y < 0) { scroll_y = 0; vel = 0; }
	if (scroll_y > ms) { scroll_y = ms; vel = 0; }
	if (fabsf(vel) < 0.02f) fling = 0;
	sdirty = 1;
}

/* touch */
static int touch_id = -1;
static float tx_, ty_;
static void t_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)serial; (void)time; (void)s;
	if (touch_id >= 0) return;
	touch_id = id;
	tx_ = wl_fixed_to_double(x); ty_ = wl_fixed_to_double(y);
	press(tx_, ty_);
}
static void t_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
	(void)d; (void)t; (void)serial; (void)time;
	if (id != touch_id) return;
	touch_id = -1;
	release(tx_, ty_);
}
static void t_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)time;
	if (id != touch_id) return;
	tx_ = wl_fixed_to_double(x); ty_ = wl_fixed_to_double(y);
	motion(tx_, ty_);
}
static void t_frame(void *d, struct wl_touch *t) { (void)d; (void)t; }
static void t_cancel(void *d, struct wl_touch *t) { (void)d; (void)t; touch_id = -1; cancel_input(); }
static void t_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) { (void)d; (void)t; (void)id; (void)a; (void)b; }
static void t_orient(void *d, struct wl_touch *t, int32_t id, wl_fixed_t o) { (void)d; (void)t; (void)id; (void)o; }
static const struct wl_touch_listener touch_l = { t_down, t_up, t_motion, t_frame, t_cancel, t_shape, t_orient };

/* pointer */
static float px_, py_;
static int p_btn;
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y)
{ (void)d; (void)p; (void)s; (void)sf; px_ = wl_fixed_to_double(x); py_ = wl_fixed_to_double(y); }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d; (void)p; (void)s; (void)sf; if (p_btn) { p_btn = 0; cancel_input(); } }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{ (void)d; (void)p; (void)t; px_ = wl_fixed_to_double(x); py_ = wl_fixed_to_double(y); if (p_btn) motion(px_, py_); }
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t state)
{
	(void)d; (void)p; (void)s; (void)t;
	if (b != 0x110) return;      /* BTN_LEFT */
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) { p_btn = 1; press(px_, py_); }
	else if (p_btn) { p_btn = 0; release(px_, py_); }
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v)
{
	(void)d; (void)p; (void)t;
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
	scroll_y += wl_fixed_to_double(v) * 3;
	float ms = max_scroll();
	if (scroll_y < 0) scroll_y = 0;
	if (scroll_y > ms) scroll_y = ms;
	sdirty = 1;
}
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_asrc(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_astop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_adisc(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_l = { .enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button,
	.axis = p_axis, .frame = p_frame, .axis_source = p_asrc, .axis_stop = p_astop, .axis_discrete = p_adisc };

/* keyboard (hardware keys, Back, and the on-screen keyboard's virtual keys) */
static void field_insert(const char *s)
{
	if (field_focus == 2) {                         /* the sidebar's search */
		size_t l = strlen(srch), n = strlen(s);
		if (l + n < sizeof srch - 1) { memcpy(srch + l, s, n + 1); dirty = 1; }
		return;
	}
	if (PAGE == PG_PRIV) {
		size_t l = strlen(cityq), n = strlen(s);
		if (l + n < sizeof cityq - 1) { memcpy(cityq + l, s, n + 1); dirty = 1; }
		return;
	}
	if (PAGE == PG_PINPAD) {
		if (pn.etype != ET_PASSWORD || pn.stage > PS_CONFIRM) return;
		size_t l = strlen(pn.entry), n = strlen(s);
		if (l + n < sizeof pn.entry) { memcpy(pn.entry + l, s, n + 1); dirty = 1; }
		if (!pn.err) pn.msg[0] = 0;
		return;
	}
	if (PAGE != PG_WIFI_PASS) return;
	size_t l = strlen(pw), n = strlen(s);
	if (l + n < sizeof pw - 1) { memcpy(pw + l, s, n + 1); dirty = 1; }
}
static void field_backspace(void)
{
	char *b = field_focus == 2 ? srch : PAGE == PG_PRIV ? cityq : PAGE == PG_PINPAD ? pn.entry : pw;
	size_t l = strlen(b);
	if (!l) return;
	l--;
	while (l > 0 && ((unsigned char)b[l] & 0xc0) == 0x80) l--;
	b[l] = 0;
	dirty = 1;
}

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t size)
{
	(void)d; (void)k;
	if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char *m = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED) return;
	if (!xctx) xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *km = xctx ? xkb_keymap_new_from_string(xctx, m, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
	munmap(m, size);
	if (!km) return;
	if (xstate) xkb_state_unref(xstate);
	if (xkeymap) xkb_keymap_unref(xkeymap);
	xkeymap = km;
	xstate = xkb_state_new(km);
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) { (void)d; (void)k; (void)s; (void)sf; (void)keys; }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)d; (void)k; (void)s; (void)sf; }
static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
	(void)d; (void)k; (void)serial; (void)time;
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !xstate) return;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(xstate, key + 8);
	if (sym == XKB_KEY_XF86Back || (sym == XKB_KEY_Escape && !field_focus)) { pop_page(); dirty = 1; return; }
	if (sym == XKB_KEY_Escape) { field_focus = 0; ti_update(); dirty = 1; return; }
	if (field_focus == 2) {                         /* typing into the sidebar's search */
		if (sym == XKB_KEY_BackSpace) field_backspace();
		else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { field_focus = 0; ti_update(); dirty = 1; }
		else { char u[16]; int n = xkb_state_key_get_utf8(xstate, key + 8, u, sizeof u); if (n > 0 && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) field_insert(u); }
		return;
	}
	if (PAGE == PG_PINPAD && pn.etype == ET_PASSWORD && pn.stage <= PS_CONFIRM) {
		if (sym == XKB_KEY_BackSpace) field_backspace();
		else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { pin_submit(); field_focus = pn.etype == ET_PASSWORD && pn.stage <= PS_CONFIRM; ti_update(); }
		else { char u[16]; int n = xkb_state_key_get_utf8(xstate, key + 8, u, sizeof u); if (n > 0 && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) { field_focus = 1; field_insert(u); } }
		dirty = 1;
		return;
	}
	if (PAGE == PG_PINPAD && pn.etype == ET_PATTERN && pn.stage <= PS_CONFIRM) return;
	if (PAGE == PG_PINPAD) {
		if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9) pin_key(sym == XKB_KEY_0 ? 10 : (int)(sym - XKB_KEY_1));
		else if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9) pin_key(sym == XKB_KEY_KP_0 ? 10 : (int)(sym - XKB_KEY_KP_1));
		else if (sym == XKB_KEY_BackSpace) pin_key(9);
		else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) pin_key(11);
		dirty = 1;
		return;
	}
	if (PAGE == PG_PRIV && field_focus == 1) {
		if (sym == XKB_KEY_BackSpace) field_backspace();
		else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { field_focus = 0; ti_update(); geo_lookup(); dirty = 1; }
		else { char u[16]; int n = xkb_state_key_get_utf8(xstate, key + 8, u, sizeof u); if (n > 0 && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) field_insert(u); }
		return;
	}
	if (PAGE != PG_WIFI_PASS) return;
	if (sym == XKB_KEY_BackSpace) { field_backspace(); return; }
	if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
		if (!wifi_secure(&wsel) || strlen(pw) >= 8) { field_focus = 0; ti_update(); wifi_connect(pw); dirty = 1; }
		return;
	}
	char u[16];
	int n = xkb_state_key_get_utf8(xstate, key + 8, u, sizeof u);
	if (n > 0 && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) { field_focus = 1; field_insert(u); }
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp)
{ (void)d; (void)k; (void)s; if (xstate) xkb_state_update_mask(xstate, dep, lat, lock, 0, 0, grp); }
static void k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) { (void)d; (void)k; (void)rate; (void)delay; }
static const struct wl_keyboard_listener kbd_l = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

/* text-input-v3: makes wvkbd (--auto) show itself while the password field has focus */
static int ti_entered, ti_enabled, osk_shown;
static void ti_enter(void *d, struct zwp_text_input_v3 *t, struct wl_surface *s) { (void)d; (void)t; (void)s; ti_entered = 1; ti_enabled = 0; ti_update(); }
static void ti_leave(void *d, struct zwp_text_input_v3 *t, struct wl_surface *s) { (void)d; (void)t; (void)s; ti_entered = 0; ti_enabled = 0; }
static void ti_preedit(void *d, struct zwp_text_input_v3 *t, const char *txt, int32_t b, int32_t e) { (void)d; (void)t; (void)txt; (void)b; (void)e; }
static void ti_commit(void *d, struct zwp_text_input_v3 *t, const char *txt) { (void)d; (void)t; if (txt) field_insert(txt); }
static void ti_delete(void *d, struct zwp_text_input_v3 *t, uint32_t before, uint32_t after) { (void)d; (void)t; (void)after; while (before--) field_backspace(); }
static void ti_done(void *d, struct zwp_text_input_v3 *t, uint32_t serial) { (void)d; (void)t; (void)serial; }
static const struct zwp_text_input_v3_listener ti_l = { .enter = ti_enter, .leave = ti_leave, .preedit_string = ti_preedit,
	.commit_string = ti_commit, .delete_surrounding_text = ti_delete, .done = ti_done };

static void ti_update(void)
{
	int want = (field_focus == 1 && (PAGE == PG_WIFI_PASS || PAGE == PG_PRIV || PAGE == PG_PINPAD)) || field_focus == 2;
	if (ti && ti_entered) {
		if (want) {
			zwp_text_input_v3_enable(ti);
			if (field_focus == 2) {
				zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
				zwp_text_input_v3_set_cursor_rectangle(ti, 22, 22, SBW - 24, 40);
			} else if (PAGE == PG_PRIV) {
				int fy = HDR + 60;
				for (int i = 0; i < nrows; i++) if (rows[i].type == R_FIELD) fy = rows[i].y - (int)scroll_y;
				zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
				zwp_text_input_v3_set_cursor_rectangle(ti, colx, fy, colw, 64);
			} else {
				zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD);
				zwp_text_input_v3_set_cursor_rectangle(ti, colx, HDR + 60, colw, 64);
			}
			zwp_text_input_v3_commit(ti);
			ti_enabled = 1;
		} else if (ti_enabled) {
			zwp_text_input_v3_disable(ti);
			zwp_text_input_v3_commit(ti);
			ti_enabled = 0;
		}
		return;
	}
	/* no text-input: poke the keyboard directly (SIGUSR2 = show, SIGUSR1 = hide) */
	if (want != osk_shown) {
		run(NULL, 0, 0, 0, "pkill", want ? "-USR2" : "-USR1", "-x", "wvkbd-mobintl", NULL);
		osk_shown = want;
	}
}

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) { touch = wl_seat_get_touch(s); wl_touch_add_listener(touch, &touch_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch) { wl_touch_release(touch); touch = NULL; touch_id = -1; cancel_input(); }
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) { wl_pointer_release(pointer); pointer = NULL; }
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) { keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard, &kbd_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) { wl_keyboard_release(keyboard); keyboard = NULL; }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

/* ================= output / xdg / registry ================= */
static void set_scale(void)
{
	int ns = forced_scale ? forced_scale : out_scale;
	if (ns < 1) ns = 1;
	if (ns != S) { S = ns; for (int i = 0; i < GC_N; i++) { free(gcache[i].bm); gcache[i].bm = NULL; gcache[i].used = 0; } gc_count = 0; dirty = 1; }
}
static void o_geom(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw_, int32_t ph, int32_t sp, const char *mk, const char *md, int32_t tr)
{ (void)d; (void)o; (void)x; (void)y; (void)pw_; (void)ph; (void)sp; (void)mk; (void)md; (void)tr; }
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r)
{ (void)d; (void)o; (void)r; if (f & WL_OUTPUT_MODE_CURRENT) { mode_w = w; mode_h = h; } }
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void o_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; out_scale = f < 1 ? 1 : f; set_scale(); }
static const struct wl_output_listener out_l = { .geometry = o_geom, .mode = o_mode, .done = o_done, .scale = o_scale };

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t s) { (void)d; xdg_wm_base_pong(w, s); }
static const struct xdg_wm_base_listener wm_l = { wm_ping };

static int pend_w, pend_h;
static void xs_configure(void *d, struct xdg_surface *x, uint32_t s)
{
	(void)d;
	xdg_surface_ack_configure(x, s);
	if (pend_w > 0 && pend_h > 0 && (pend_w != W || pend_h != H)) { W = pend_w; H = pend_h; }
	configured = 1;
	dirty = 1;
}
static const struct xdg_surface_listener xs_l = { xs_configure };

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st)
{
	(void)d; (void)t;
	pend_w = w; pend_h = h;
	int act = 0;
	uint32_t *s;
	wl_array_for_each(s, st) if (*s == XDG_TOPLEVEL_STATE_ACTIVATED) act = 1;
	if (act && !activated && configured) refresh_page(PAGE);    /* back in focus: re-read the state */
	activated = act;
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; quit = 1; }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) { (void)d; (void)t; (void)w; (void)h; }
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_l = { top_configure, top_close, top_bounds, top_caps };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d;
	if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, wl_subcompositor_interface.name)) subc = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
	else if (!strcmp(iface, wp_viewporter_interface.name)) vporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) { wm = wl_registry_bind(r, name, &xdg_wm_base_interface, ver < 4 ? ver : 4); xdg_wm_base_add_listener(wm, &wm_l, NULL); }
	else if (!strcmp(iface, wl_seat_interface.name) && !seat) { seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5); wl_seat_add_listener(seat, &seat_l, NULL); }
	else if (!strcmp(iface, wl_output_interface.name) && !output && ver >= 2) { output = wl_registry_bind(r, name, &wl_output_interface, 2); wl_output_add_listener(output, &out_l, NULL); }
	else if (!strcmp(iface, zwp_text_input_manager_v3_interface.name)) tim = wl_registry_bind(r, name, &zwp_text_input_manager_v3_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

/* ================= main ================= */
static int load_font(stbtt_fontinfo *fi, const char *const *paths)
{
	for (; *paths; paths++) {
		int fd = open(*paths, O_RDONLY | O_CLOEXEC);
		if (fd < 0) continue;
		struct stat sb;
		if (fstat(fd, &sb) < 0) { close(fd); continue; }
		void *m = mmap(NULL, sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
		close(fd);
		if (m == MAP_FAILED) continue;
		if (stbtt_InitFont(fi, m, stbtt_GetFontOffsetForIndex(m, 0))) return 1;
		munmap(m, sb.st_size);
	}
	return 0;
}

static int page_by_name(const char *n)
{
	static const struct { const char *n; int p; } map[] = {
		{ "wallpaper", PG_WALL }, { "display", PG_DISPLAY }, { "wifi", PG_WIFI }, { "wi-fi", PG_WIFI }, { "bluetooth", PG_BT },
		{ "bt", PG_BT }, { "sound", PG_SOUND }, { "audio", PG_SOUND }, { "power", PG_POWER }, { "battery", PG_POWER }, { "about", PG_ABOUT },
		{ "pin", PG_PIN }, { "security", PG_PIN }, { "privacy", PG_PRIV }, { "location", PG_PRIV }, { "time", PG_TIME }, { "date", PG_TIME },
		{ "timezone", PG_TZREG }, { "pin-change", 100 + PM_CHANGE }, { "pin-setup", 100 + PM_SETUP }, { "lock", PG_PIN },
		{ "lockscreen", PG_PIN }, { "files", PG_CRYPT }, { "encryption", PG_CRYPT }, { "remote", PG_REMOTE }, { "ssh", PG_REMOTE }, { "apps", PG_DEFAPPS }, { "default-apps", PG_DEFAPPS },
		{ "notifications", PG_NOTIF }, { "dnd", PG_NOTIF }, { "storage", PG_STORAGE }, { "language", PG_LANG },
		{ "keyboard", PG_LANG }, { "update", PG_UPDATE }, { "updates", PG_UPDATE }, { "developer", PG_DEV }, { "dev", PG_DEV } };
	devopts_read();
	for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
		if (!strcasecmp(n, map[i].n)) return map[i].p == PG_DEV && !devopts ? PG_ABOUT : map[i].p;
	return -1;
}

static void go_page(int pg)
{
	nav_quiet = 1;
	while (depth > 0) pop_page();
	quit = 0;
	if (pg >= 100) { push_page(PG_PIN); pin_start(pg - 100, pn.type); }     /* pin-change / pin-setup: straight to the keypad */
	else if (pg > 0) push_page(pg);
	nav_quiet = 0;
	nav.on = 0;
	scroll_y = 0;
}

/* single instance: a second start hands its page to the running one and focuses it */
static int other_instance(const char *page)
{
	char p[PATH_MAX], b[32], comm[64], cp[64];
	snprintf(p, sizeof p, "%s/milux-settings.pid", rundir);
	if (read_small(p, b, sizeof b) <= 0) return 0;
	pid_t pid = atoi(b);
	if (pid <= 0 || pid == getpid() || kill(pid, 0) < 0) return 0;
	snprintf(cp, sizeof cp, "/proc/%d/comm", pid);
	read_line(cp, comm, sizeof comm);
	if (strcmp(comm, "milux-settings")) return 0;
	snprintf(p, sizeof p, "%s/milux-settings.page", rundir);
	FILE *f = fopen(p, "we");
	if (f) { fprintf(f, "%s\n", page ? page : ""); fclose(f); }
	kill(pid, SIGUSR1);
	execlp("swaymsg", "swaymsg", "[app_id=\"milux-settings\"] focus", NULL);
	return 1;
}

int main(int argc, char **argv)
{
	const char *home = getenv("HOME"), *xc = getenv("XDG_CACHE_HOME"), *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(homedir, sizeof homedir, "%s", home && *home ? home : "/tmp");
	if (xc && *xc) snprintf(cachedir, sizeof cachedir, "%s/milux-settings", xc);
	else snprintf(cachedir, sizeof cachedir, "%s/.cache/milux-settings", homedir);
	snprintf(rundir, sizeof rundir, "%s", rd && *rd ? rd : "/tmp");
	const char *start_page = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--version")) { puts("milux-settings " VERSION); return 0; }
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			puts("usage: milux-settings [wallpaper|display|wifi|bluetooth|remote|sound|apps|notifications|power|security|privacy|\n"
			     "                       storage|time|timezone|keyboard|update|developer|about|pin-change|pin-setup|welcome]");
			return 0;
		}
		if (!strcmp(argv[i], "welcome")) { wz = 1; continue; }
		start_page = argv[i];
	}
	if (!wz && other_instance(start_page)) return 0;

	static const char *const main_fonts[] = {
		"/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
		"/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
		"/usr/share/fonts/dejavu/DejaVuSans.ttf",
		"/usr/share/fonts/TTF/DejaVuSans.ttf",
		"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
		NULL };
	static const char *const fb_fonts[] = {
		"/usr/share/fonts/dejavu/DejaVuSans.ttf",
		"/usr/share/fonts/TTF/DejaVuSans.ttf",
		"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
		NULL };
	if (!load_font(&font, main_fonts)) { fprintf(stderr, "milux-settings: no usable TTF font found\n"); return 1; }
	have_fallback = load_font(&fallback, fb_fonts);
	const char *fs = getenv("MILUX_SETTINGS_SCALE");
	if (fs && atoi(fs) > 0 && atoi(fs) <= 3) forced_scale = atoi(fs);
	dbg = getenv("MILUX_SETTINGS_DEBUG") != NULL;
	stats_on = getenv("MILUX_SETTINGS_STATS") != NULL;
	theme_load();
	char thd[PATH_MAX];
	theme_path("", thd, sizeof thd);
	mkdir(thd, 0755);
	int thfd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (thfd >= 0) inotify_add_watch(thfd, thd, IN_CLOSE_WRITE | IN_MOVED_TO);
	mkdirs(cachedir);
	picon_load();                            /* the pages' Papirus icons (rendered in the background once) */

	signal(SIGPIPE, SIG_IGN);
	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGCHLD); sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGUSR1);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);

	dpy = wl_display_connect(NULL);
	if (!dpy) { fprintf(stderr, "milux-settings: cannot connect to Wayland\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !wm || !subc || !vporter) { fprintf(stderr, "milux-settings: compositor lacks wl_shm/xdg-shell/subsurfaces/viewporter\n"); return 1; }
	wl_display_roundtrip(dpy);             /* output scale, seat caps */
	set_scale();
	if (tim && seat) { ti = zwp_text_input_manager_v3_get_text_input(tim, seat); zwp_text_input_v3_add_listener(ti, &ti_l, NULL); }

	{
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/milux-settings.pid", rundir);
		FILE *f = fopen(p, "we");
		if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
	}

	surf = wl_compositor_create_surface(comp);
	root_vp = wp_viewporter_get_viewport(vporter, surf);
	no_input = wl_compositor_create_region(comp);
	xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
	xdg_surface_add_listener(xsurf, &xs_l, NULL);
	top = xdg_surface_get_toplevel(xsurf);
	xdg_toplevel_add_listener(top, &top_l, NULL);
	xdg_toplevel_set_title(top, wz ? "Welcome to MiLux" : "Settings");
	xdg_toplevel_set_app_id(top, "milux-settings");
	wl_surface_commit(surf);

	find_power();
	if (wz) stack[0] = PG_WELCOME;
	refresh_page(PAGE);
	if (start_page && !wz) { int pg = page_by_name(start_page); if (pg > 0) go_page(pg); }

	int wfd = wl_display_get_fd(dpy);
	long long bat_tick = now_ms() + 2000;
	while (!quit) {
		long long t = now_ms();
		if (fling && !frame_pending) fling_step();
		if (configured && (dirty || sdirty || sbdirty || nav.on) && !frame_pending) draw();
		while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
		if (wl_display_flush(dpy) < 0 && errno != EAGAIN) { wl_display_cancel_read(dpy); break; }

		/* deadlines */
		long long dl = -1;
#define DL(v) do { long long _v = (v); if (_v > 0 && (dl < 0 || _v < dl)) dl = _v; } while (0)
		if (fling || nav.on) DL(t + 16);
		int want = dirty || sdirty || sbdirty || nav.on;
		if (!want && !down && !fling) {
			if (ps[cur_set ^ 1].mem || scratch) DL(last_draw + 2000);
			else if (!activated && (ps[cur_set].mem || sb_mem)) DL(last_draw + 2000);
		}
		if (want && frame_pending) DL(last_draw + 500);   /* a frame done that never comes (hidden window): retry slowly */
		if (activated && (PAGE == PG_POWER || PAGE == PG_MAIN)) DL(bat_tick);
		if (bt.scanning && PAGE == PG_BT) DL(t + 1000);
		if ((PAGE == PG_UPDATE && up_running()) || (0)) DL(t + 1000);
		if ((PAGE == PG_CRYPT || PAGE == PG_PIN) && !strcmp(pn.files, "running")) DL(t + 2000);
		if (rot_recheck) DL(rot_recheck);
		int timeout = dl < 0 ? -1 : dl > t ? (int)(dl - t) : 0;

		struct pollfd pf[3 + NJOB];
		int np = 0;
		pf[np++] = (struct pollfd){ wfd, POLLIN, 0 };
		pf[np++] = (struct pollfd){ sfd, POLLIN, 0 };
		int jix[NJOB];
		for (int i = 0; i < NJOB; i++) if (jobs[i].pid > 0 && jobs[i].fd >= 0) { jix[np - 2] = i; pf[np++] = (struct pollfd){ jobs[i].fd, POLLIN, 0 }; }
		int thk = np;
		pf[np++] = (struct pollfd){ thfd, POLLIN, 0 };
		int n = poll(pf, np, timeout);
		if (n > 0 && (pf[thk].revents & POLLIN)) { char tb[1024]; while (read(thfd, tb, sizeof tb) > 0) {} theme_load(); dirty = 1; }
		np = thk;                           /* the job loop below only looks at the job fds */
		if (n > 0 && (pf[0].revents & POLLIN)) { if (wl_display_read_events(dpy) < 0) break; }
		else wl_display_cancel_read(dpy);
		if (n > 0 && (pf[0].revents & (POLLERR | POLLHUP))) break;
		if (wl_display_dispatch_pending(dpy) < 0) break;
		if (n > 0)
			for (int k = 2; k < np; k++)
				if (pf[k].revents & (POLLIN | POLLHUP | POLLERR)) { job *j = &jobs[jix[k - 2]]; if (j->pid > 0 && j->fd >= 0) job_read(j); }
		if (n > 0 && (pf[1].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGCHLD) reap();
				else if (si.ssi_signo == SIGUSR1) {
					char p[PATH_MAX], b[64];
					snprintf(p, sizeof p, "%s/milux-settings.page", rundir);
					read_line(p, b, sizeof b);
					unlink(p);
					int pg = b[0] ? page_by_name(b) : -1;
					if (pg > 0) go_page(pg);
					dirty = 1;
				} else quit = 1;
			}
		}
		reap();
		t = now_ms();
		if (rot_recheck && t >= rot_recheck) { rot_recheck = 0; if (!job_running(T_ROT)) run(rot_done, T_ROT, 0, 0, "sxmo_jobs.sh", "running", "autorotate", "-q", NULL); }
		if (t >= bat_tick) { bat_tick = t + 2000; if (activated && (PAGE == PG_POWER || PAGE == PG_MAIN)) { if (PAGE == PG_POWER) read_profile(); dirty = 1; } }
		if (bt.scanning && PAGE == PG_BT) {
			static long long bst;  /* devices and their names appear while scanning, not only at the end */
			if (t - bst >= 3000) { bst = t; bt_refresh(); }
			dirty = 1;
		}
		if ((PAGE == PG_CRYPT || PAGE == PG_PIN) && !strcmp(pn.files, "running")) { static long long ft; if (t - ft >= 2000) { ft = t; pin_refresh(); dirty = 1; } }
		if (PAGE == PG_UPDATE && up_running()) { static long long ut; if (t - ut >= 900) { ut = t; up_read(); dirty = 1; } }
		/* idle: give the buffers back (sway keeps the textures) */
		if ((dirty || sdirty || sbdirty || nav.on) && frame_pending && t - last_draw >= 500) frame_pending = 0;
		if (!dirty && !sdirty && !sbdirty && !down && !fling && !nav.on) {
			if (t - last_draw >= 2000 && (ps[cur_set ^ 1].mem || scratch)) idle_free(0);
			if (!activated && t - last_draw >= 2000 && (ps[cur_set].mem || sb_mem)) idle_free(1);
		}
	}
	{
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/milux-settings.pid", rundir);
		unlink(p);
	}
	if (ti_enabled && ti) { zwp_text_input_v3_disable(ti); zwp_text_input_v3_commit(ti); wl_display_flush(dpy); }
	if (osk_shown) run(NULL, 0, 0, 0, "pkill", "-USR1", "-x", "wvkbd-mobintl", NULL);
	stat_dump();
	return 0;
}
