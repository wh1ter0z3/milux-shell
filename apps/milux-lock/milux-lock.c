// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-lock: MiLux PIN lock screen and greetd greeter (Sxmo on sway, Xiaomi Mi Pad 1).
 *
 * One small Wayland client for two jobs:
 *   milux-lock [-f]       lock the running session (ext-session-lock-v1) until the user's PIN is entered;
 *                         checked with PAM (service "milux-lock", pam_unix through unix_chkpwd).
 *                         -f: return once the session is locked (the lock keeps running in the background).
 *   milux-lock --greeter  the login screen, run by greetd inside a bare sway: asks the PIN of a user, logs in
 *                         through greetd's IPC (PAM service "greetd" unlocks the fscrypt home there), starts
 *                         the session command and exits.
 *
 * Three kinds of secret, Android-like, per user in /etc/milux/lock-type/<user> (written by milux-pinctl; missing =
 * pin): PIN (big touch keypad, 4-16 digits), pattern (3x3 dots, at least 4, drawn with one finger; passing over an
 * unused dot between two others takes it too; sent as the dot numbers 1-9 in order) and password (a built-in
 * on-screen keyboard: no other client can show above a session lock, so wvkbd can't be used here). Clock and date
 * on top, portrait and landscape (the lock surface is reconfigured when sway rotates the output). A physical
 * keyboard works too. Wrong secrets are rate limited: after 5 failures 30 s, then doubling up to 15 min.
 * File encryption (milux-encrypt-files): once PAM accepted the secret, the auth child hands it to milux-pinctl
 * (UNLOCK), which unlocks the encrypted folders, before the session is unlocked.
 *
 * No toolkit, no GL: wl_shm + stb_truetype, same drawing code and colours as milux-settings / milux-home.
 * The full-resolution buffer (12.6 MB at 1536x2048) only exists while something changes on screen: it is
 * dropped 1.5 s after sway has released it (sway keeps its own copy), so the idle RSS stays small.
 * PAM / greetd talk happens in a forked child: the UI never blocks.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/inotify.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <security/pam_appl.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "ext-session-lock-v1-client-protocol.h"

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
#define PIN_MIN 4
#define PIN_MAX 16
#define SEC_MAX 64
#define GREETER_CONF "/etc/milux/greeter.conf"

/* ---------- theme (milux-settings) ---------- */
/* built-in dark palette (the greeter, or no ~/.config/milux/palette); the lock follows the MiLux Material 3
 * colours milux-home derives from the wallpaper (~/.config/milux/palette for ~/.config/milux/scheme) */
static struct { uint32_t surface, key, on_surface, on_variant, primary, on_primary, error; } pal = {
	0x15161a, 0x2c2e36, 0xf2f2f5, 0xb4b7c4, 0x4f7cff, 0xffffff, 0xff6b6b };
#define C_BG     pal.surface
#define C_BG2    0x1d2030
#define C_TEXT   pal.on_surface
#define C_DIM    pal.on_variant
#define C_RED    pal.error

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static int dbg;                     /* MILUX_LOCK_DEBUG */
#define DBG(...) do { if (dbg) fprintf(stderr, "milux-lock: " __VA_ARGS__); } while (0)
static int greeter;                 /* --greeter */
static int daemonize;               /* -f */
static int preview;                 /* --preview SECONDS: look only, unlocks by itself, never checks a PIN */
static long long preview_until;
static int notify_fd = -1;          /* -f: tells the parent "locked" */
static char user[64];               /* whose PIN we ask */
static char session_cmd[512] = "/usr/bin/tinydm-run-session";
static char rundir[PATH_MAX] = "/tmp";
static int clock12;
static char wallpaper[PATH_MAX];
static char confdir[PATH_MAX];     /* ~/.config/milux (lock mode) */

/* ================= Wayland state ================= */
static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_touch *touch;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct ext_session_lock_manager_v1 *lockmgr;
static struct ext_session_lock_v1 *lock;
static int locked, lock_finished, quit;

typedef struct out {
	struct wl_output *wo;
	uint32_t name;
	int scale;
	struct wl_surface *surf;
	struct ext_session_lock_surface_v1 *ls;
	int w, h, configured;             /* logical size from the lock surface configure */
	struct wl_buffer *buf;
	uint32_t *pix;
	size_t pixsize;
	int bufw, bufh, busy, dirty, frame_pending, drawn;
	long long released_at, busy_since;
	struct out *next;
} out;
static out *outs;

/* drawing target (set per output) */
static uint32_t *pix;
static int bufw, bufh, S = 1, W = 768, H = 1024;

/* ================= drawing primitives (from milux-settings) ================= */
static int cx0, cy0, cx1, cy1;
static void clip_set(int x0, int y0, int x1, int y1)
{
	cx0 = x0 < 0 ? 0 : x0; cy0 = y0 < 0 ? 0 : y0;
	cx1 = x1 > bufw ? bufw : x1; cy1 = y1 > bufh ? bufh : y1;
}
static void clip_reset(void) { clip_set(0, 0, bufw, bufh); }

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
	px_over(&pix[y * bufw + x], rgb, a);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb, int a)
{
	int x0 = x < cx0 ? cx0 : x, x1 = x + w > cx1 ? cx1 : x + w;
	int y0 = y < cy0 ? cy0 : y, y1 = y + h > cy1 ? cy1 : y + h;
	if (x1 <= x0 || y1 <= y0) return;
	if (a >= 255) {
		uint32_t v = 0xff000000u | rgb;
		for (int j = y0; j < y1; j++) { uint32_t *p = &pix[j * bufw + x0]; for (int i = x0; i < x1; i++) *p++ = v; }
		return;
	}
	for (int j = y0; j < y1; j++)
		for (int i = x0; i < x1; i++) px_over(&pix[j * bufw + i], rgb, a);
}

static inline int covf(float d, int a)
{
	float c = 0.5f - d;
	if (c <= 0) return 0;
	if (c >= 1) return a;
	return (int)(c * a);
}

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

static void sd_ring(float cx, float cy, float r, float w, uint32_t c, int a)
{
	for (int y = (int)floorf(cy - r - w - 1); y <= (int)ceilf(cy + r + w + 1); y++)
		for (int x = (int)floorf(cx - r - w - 1); x <= (int)ceilf(cx + r + w + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			blend(x, y, c, covf(fabsf(sqrtf(dx * dx + dy * dy) - r) - w / 2, a));
		}
}

/* ================= text (glyph cache) ================= */
static stbtt_fontinfo font, thin;
static int have_thin;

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

typedef struct { uint32_t key; int used; short x0, y0, w, h; uint8_t *bm; const stbtt_fontinfo *f; } gent;
#define GC_N 512
static gent gcache[GC_N];
static int gc_count;

static void glyph_flush(void)
{
	for (int i = 0; i < GC_N; i++) { free(gcache[i].bm); gcache[i].bm = NULL; gcache[i].used = 0; }
	gc_count = 0;
}

static int bold_px(int px) { int b = px / 30; return b < 1 ? 1 : b; }

static gent *glyph_get(const stbtt_fontinfo *f, int g, int px, int sub, int bold)
{
	uint32_t key = (uint32_t)g | (uint32_t)(f == &thin) << 16 | (uint32_t)bold << 17 | (uint32_t)sub << 18 | (uint32_t)px << 20;
	uint32_t h = (key * 2654435761u) >> 23;
	for (;;) {
		gent *e = &gcache[h];
		if (!e->used) break;
		if (e->key == key) return e;
		h = (h + 1) & (GC_N - 1);
	}
	if (gc_count > GC_N * 3 / 4) { glyph_flush(); h = (key * 2654435761u) >> 23; }
	gent *e = &gcache[h];
	float sc = stbtt_ScaleForPixelHeight(f, px), sx = sub / 4.0f;
	int x0, y0, x1, y1;
	stbtt_GetGlyphBitmapBoxSubpixel(f, g, sc, sc, sx, 0, &x0, &y0, &x1, &y1);
	int gw = x1 - x0, gh = y1 - y0, b = bold ? bold_px(px) : 0;
	e->key = key; e->used = 1; e->x0 = x0; e->y0 = y0; e->w = 0; e->h = 0; e->bm = NULL; e->f = f;
	gc_count++;
	if (gw <= 0 || gh <= 0 || gw > 1200 || gh > 1200) return e;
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

static int text_width_f(const stbtt_fontinfo *f, const char *s, int px, int bold)
{
	float w = 0, sc = stbtt_ScaleForPixelHeight(f, px);
	int prev = 0;
	while (*s) {
		int g = stbtt_FindGlyphIndex(f, utf8(&s)), adv, lsb;
		if (prev) w += sc * stbtt_GetGlyphKernAdvance(f, prev, g);
		stbtt_GetGlyphHMetrics(f, g, &adv, &lsb);
		w += sc * adv + (bold ? bold_px(px) * 0.5f : 0);
		prev = g;
	}
	return (int)(w + 0.5f);
}

static int cap_height(const stbtt_fontinfo *f, int px)
{
	int x0, y0, x1, ch;
	stbtt_GetCodepointBox(f, 'H', &x0, &y0, &x1, &ch);
	if (ch <= 0) ch = 1;
	return (int)(ch * stbtt_ScaleForPixelHeight(f, px) + 0.5f);
}

/* text with its left edge at x and the middle of the cap height at cy */
static void draw_text_f(const stbtt_fontinfo *f, const char *s, int x, int cy, int px, uint32_t c, int a, int bold)
{
	int base = cy + cap_height(f, px) / 2;
	float pen = x, sc = stbtt_ScaleForPixelHeight(f, px);
	int prev = 0;
	while (*s) {
		int g = stbtt_FindGlyphIndex(f, utf8(&s)), adv, lsb;
		if (prev) pen += sc * stbtt_GetGlyphKernAdvance(f, prev, g);
		stbtt_GetGlyphHMetrics(f, g, &adv, &lsb);
		int ip = (int)floorf(pen), sub = (int)((pen - ip) * 4) & 3;
		gent *e = glyph_get(f, g, px, sub, bold);
		if (e->bm) {
			int ox = ip + e->x0, oy = base + e->y0;
			for (int j = 0; j < e->h; j++) {
				int yy = oy + j;
				if (yy < cy0 || yy >= cy1) continue;
				const uint8_t *r = e->bm + j * e->w;
				uint32_t *d = &pix[yy * bufw];
				for (int i = 0; i < e->w; i++) {
					int xx = ox + i;
					if (r[i] && xx >= cx0 && xx < cx1) px_over(&d[xx], c, a >= 255 ? r[i] : (int)mul8(r[i], a));
				}
			}
		}
		pen += sc * adv + (bold ? bold_px(px) * 0.5f : 0);
		prev = g;
	}
}

static void text_center(const stbtt_fontinfo *f, const char *s, int cx, int cy, int px, uint32_t c, int a, int bold)
{
	draw_text_f(f, s, cx - text_width_f(f, s, px, bold) / 2, cy, px, c, a, bold);
}

/* ================= background: the wallpaper, small, blurred and darkened ================= */
static uint32_t *bg;               /* bgw x bgh XRGB, upscaled bilinearly when drawn */
static int bgw, bgh, bg_land = -1;


static void box_blur(uint32_t *p, int w, int h, int r)
{
	uint32_t *tmp = malloc((size_t)w * h * 4);
	if (!tmp) return;
	for (int y = 0; y < h; y++)                       /* horizontal */
		for (int x = 0; x < w; x++) {
			unsigned a0 = 0, a1 = 0, a2 = 0, n = 0;
			for (int k = -r; k <= r; k++) {
				int xx = x + k < 0 ? 0 : x + k >= w ? w - 1 : x + k;
				uint32_t v = p[y * w + xx];
				a0 += v >> 16 & 255; a1 += v >> 8 & 255; a2 += v & 255; n++;
			}
			tmp[y * w + x] = 0xff000000u | (a0 / n) << 16 | (a1 / n) << 8 | (a2 / n);
		}
	for (int y = 0; y < h; y++)                       /* vertical */
		for (int x = 0; x < w; x++) {
			unsigned a0 = 0, a1 = 0, a2 = 0, n = 0;
			for (int k = -r; k <= r; k++) {
				int yy = y + k < 0 ? 0 : y + k >= h ? h - 1 : y + k;
				uint32_t v = tmp[yy * w + x];
				a0 += v >> 16 & 255; a1 += v >> 8 & 255; a2 += v & 255; n++;
			}
			p[y * w + x] = 0xff000000u | (a0 / n) << 16 | (a1 / n) << 8 | (a2 / n);
		}
	free(tmp);
}

static void scale_cover(const uint8_t *src, int sw, int sh, uint32_t *dst, int dw, int dh)
{
	double s = fmax((double)dw / sw, (double)dh / sh);
	double cw = dw / s, ch = dh / s, ox = (sw - cw) / 2, oy = (sh - ch) / 2;
	for (int y = 0; y < dh; y++) {
		int ya = (int)(oy + y * ch / dh), yb = (int)(oy + (y + 1) * ch / dh);
		if (yb <= ya) yb = ya + 1;
		if (yb > sh) yb = sh;
		if (ya >= yb) ya = yb - 1;
		for (int x = 0; x < dw; x++) {
			int xa = (int)(ox + x * cw / dw), xb = (int)(ox + (x + 1) * cw / dw);
			if (xb <= xa) xb = xa + 1;
			if (xb > sw) xb = sw;
			if (xa >= xb) xa = xb - 1;
			unsigned a0 = 0, a1 = 0, a2 = 0, n = 0;
			for (int j = ya; j < yb; j++) {
				const uint8_t *q = src + ((size_t)j * sw + xa) * 3;
				for (int i = xa; i < xb; i++, q += 3) { a0 += q[0]; a1 += q[1]; a2 += q[2]; n++; }
			}
			dst[(size_t)y * dw + x] = 0xff000000u | (a0 / n) << 16 | (a1 / n) << 8 | (a2 / n);
		}
	}
}

/* wallpaper path for this orientation: a name with -portrait / -landscape switches to its sibling */
static int wall_for(int land, char *out, size_t n)
{
	if (!wallpaper[0]) return 0;
	snprintf(out, n, "%s", wallpaper);
	const char *from = land ? "-portrait" : "-landscape", *to = land ? "-landscape" : "-portrait";
	char *p = strstr(out, from);
	if (p) {
		char tmp[PATH_MAX];
		snprintf(tmp, sizeof tmp, "%.*s%s%s", (int)(p - out), out, to, p + strlen(from));
		if (access(tmp, R_OK) == 0) snprintf(out, n, "%s", tmp);
	}
	return access(out, R_OK) == 0;
}

/* the blurred background is cached in $XDG_RUNTIME_DIR, so locking is instant after the first time */
static void load_bg(int land)
{
	if (bg_land == land) return;
	free(bg); bg = NULL; bg_land = land;
	char path[PATH_MAX], cache[PATH_MAX + 64];
	if (!wall_for(land, path, sizeof path)) return;
	struct stat st;
	if (stat(path, &st) < 0) return;
	int w = land ? 192 : 144, h = land ? 144 : 192;
	snprintf(cache, sizeof cache, "%s/milux-lock-bg-%c.raw", rundir, land ? 'l' : 'p');
	char key[PATH_MAX + 64];
	snprintf(key, sizeof key, "%s %lld %lld %06x", path, (long long)st.st_mtime, (long long)st.st_size, pal.surface);
	uint32_t *img = malloc((size_t)w * h * 4);
	if (!img) return;
	FILE *f = fopen(cache, "rbe");
	if (f) {
		char k2[sizeof key];
		if (fgets(k2, sizeof k2, f) && !strncmp(k2, key, strlen(key)) && k2[strlen(key)] == '\n' &&
		    fread(img, 4, (size_t)w * h, f) == (size_t)w * h) {
			fclose(f);
			bg = img; bgw = w; bgh = h;
			return;
		}
		fclose(f);
	}
	int iw, ih, nc;
	uint8_t *src = stbi_load(path, &iw, &ih, &nc, 3);
	if (!src) { free(img); return; }
	scale_cover(src, iw, ih, img, w, h);
	stbi_image_free(src);
	box_blur(img, w, h, 3);
	box_blur(img, w, h, 3);
	for (int i = 0; i < w * h; i++) {          /* 45 % wallpaper, 55 % surface colour: the text colours read on it */
		uint32_t v = img[i], sf = pal.surface;
		uint32_t r = ((v >> 16 & 255) * 115 + (sf >> 16 & 255) * 140) / 255;
		uint32_t g = ((v >> 8 & 255) * 115 + (sf >> 8 & 255) * 140) / 255;
		uint32_t b = ((v & 255) * 115 + (sf & 255) * 140) / 255;
		img[i] = 0xff000000u | r << 16 | g << 8 | b;
	}
	bg = img; bgw = w; bgh = h;
	char tmpc[sizeof cache + 8];
	snprintf(tmpc, sizeof tmpc, "%s.tmp", cache);
	f = fopen(tmpc, "wbe");
	if (f) {
		fprintf(f, "%s\n", key);
		fwrite(img, 4, (size_t)w * h, f);
		if (fclose(f) == 0) rename(tmpc, cache); else unlink(tmpc);
	}
}

/* background inside the clip rectangle: bilinear upscale of the blurred wallpaper, else a dark gradient */
static void draw_bg(void)
{
	if (!bg) {
		for (int y = cy0; y < cy1; y++) {
			int t = y * 255 / (bufh ? bufh : 1);
			uint32_t r = ((C_BG2 >> 16 & 255) * (255 - t) + (C_BG >> 16 & 255) * t) / 255;
			uint32_t g = ((C_BG2 >> 8 & 255) * (255 - t) + (C_BG >> 8 & 255) * t) / 255;
			uint32_t b = ((C_BG2 & 255) * (255 - t) + (C_BG & 255) * t) / 255;
			uint32_t v = 0xff000000u | r << 16 | g << 8 | b, *p = &pix[y * bufw + cx0];
			for (int x = cx0; x < cx1; x++) *p++ = v;
		}
		return;
	}
	/* 16.16 fixed point; sample centres */
	int sx = (int)(((long long)bgw << 16) / bufw), sy = (int)(((long long)bgh << 16) / bufh);
	for (int y = cy0; y < cy1; y++) {
		int fy = y * sy + sy / 2 - 32768;
		if (fy < 0) fy = 0;
		int y0 = fy >> 16, y1 = y0 + 1 < bgh ? y0 + 1 : y0, wy = fy >> 8 & 255;
		const uint32_t *r0 = bg + y0 * bgw, *r1 = bg + y1 * bgw;
		uint32_t *d = &pix[y * bufw];
		for (int x = cx0; x < cx1; x++) {
			int fx = x * sx + sx / 2 - 32768;
			if (fx < 0) fx = 0;
			int x0 = fx >> 16, x1 = x0 + 1 < bgw ? x0 + 1 : x0, wx = fx >> 8 & 255;
			uint32_t a = r0[x0], b = r0[x1], c = r1[x0], e = r1[x1];
			/* two channels at a time */
			uint32_t rb_t = ((a & 0xff00ff) * (256 - wx) + (b & 0xff00ff) * wx) >> 8 & 0xff00ff;
			uint32_t g_t = ((a & 0xff00) * (256 - wx) + (b & 0xff00) * wx) >> 8 & 0xff00;
			uint32_t rb_b = ((c & 0xff00ff) * (256 - wx) + (e & 0xff00ff) * wx) >> 8 & 0xff00ff;
			uint32_t g_b = ((c & 0xff00) * (256 - wx) + (e & 0xff00) * wx) >> 8 & 0xff00;
			uint32_t rb = (rb_t * (256 - wy) + rb_b * wy) >> 8 & 0xff00ff;
			uint32_t g = (g_t * (256 - wy) + g_b * wy) >> 8 & 0xff00;
			d[x] = 0xff000000u | rb | g;
		}
	}
}

/* ================= PIN state ================= */
static char pin[SEC_MAX + 1];      /* the secret being entered: digits, pattern dots '1'-'9' or password bytes */
static int npin;
enum { M_PIN, M_PATTERN, M_PASSWORD };
static int method;
static int pat_drag, pat_x, pat_y;   /* pattern: finger down, finger position (buffer px of pat_out) */
static int kb_page, kb_shift, show_pw; /* password keyboard: 0 letters, 1 digits/symbols, 2 more symbols; shift 0/1/2 (caps) */
enum { ST_ENTER, ST_CHECKING, ST_WRONG, ST_SHORT, ST_LOCKOUT, ST_MSG, ST_OK };
static int status = ST_ENTER;
static char status_msg[200];
static int fails;
static time_t lockout_until;       /* CLOCK_REALTIME seconds */
static long long shake_start;      /* monotonic ms, 0 = none */
static long long last_input;
static int pressed_key = -1;       /* keypad index under the finger */
static int touch_id = -1, ptr_down;
static out *ptr_out;
static double ptr_x, ptr_y;

/* greeter: users to choose from */
static char users[8][64];
static int nusers, cur_user;

static pid_t auth_pid;
static int auth_fd = -1;

/* ================= layout (buffer px) ================= */
typedef struct {
	int land;
	int tcx;                         /* centre x of the text column */
	int clock_cy, clock_px, date_cy, date_px;
	int user_cy, user_px, status_cy, status_px, dots_cy, dot_r, dot_gap;
	int kcx[12], kcy[12], kr, kpx;
	int rx0, ry0, rx1, ry1;          /* the input region (keypad, pattern or keyboard), buffer px */
	int pcx[9], pcy[9], pr, phit;    /* pattern dots: centres, drawn radius, hit radius */
	int fx0, fy0, fx1, fy1;          /* password field */
} layout;

/* on-screen keyboard (password): codes > 0 are characters */
enum { K_SHIFT = -1, K_BKSP = -2, K_PAGE = -3, K_PAGE2 = -4, K_OK = -5 };
typedef struct { int x0, y0, x1, y1, code; char label[8]; } kbkey;
#define KB_MAX 44

static void compute_layout(layout *L, int w, int h, int s)
{
	int land = w > h;
	L->land = land;
	float wl = w, hl = h;                       /* logical */
	float rx0, rx1, ry0, ry1;                   /* keypad region (logical) */
	if (land) {
		L->tcx = (int)(wl * 0.28f * s);
		L->clock_cy = (int)(hl * 0.25f * s);
		L->user_cy = (int)(hl * 0.47f * s);
		L->status_cy = (int)(hl * 0.57f * s);
		L->dots_cy = (int)(hl * 0.66f * s);
		rx0 = wl * 0.52f; rx1 = wl * 0.96f; ry0 = hl * 0.06f; ry1 = hl * 0.95f;
	} else {
		L->tcx = (int)(wl * 0.5f * s);
		L->clock_cy = (int)(hl * 0.12f * s);
		L->user_cy = (int)(hl * 0.265f * s);
		L->status_cy = (int)(hl * 0.315f * s);
		L->dots_cy = (int)(hl * 0.37f * s);
		rx0 = wl * 0.06f; rx1 = wl * 0.94f; ry0 = hl * 0.43f; ry1 = hl * 0.96f;
	}
	L->clock_px = (int)(fminf(wl, hl) * (land ? 0.15f : 0.135f)) * s;
	L->date_px = 22 * s;
	L->date_cy = L->clock_cy + L->clock_px * 62 / 100;
	L->user_px = 25 * s;
	L->status_px = 21 * s;
	L->dot_r = 8 * s;
	L->dot_gap = 34 * s;
	/* keys: diameter d, column pitch 1.42 d, row pitch 1.18 d */
	float d = fminf((ry1 - ry0) / (3 * 1.18f + 1), (rx1 - rx0) / (2 * 1.42f + 1));
	if (d > 100) d = 100;
	float cx = (rx0 + rx1) / 2, cy = (ry0 + ry1) / 2;
	for (int i = 0; i < 12; i++) {
		int col = i % 3, row = i / 3;
		L->kcx[i] = (int)((cx + (col - 1) * 1.42f * d) * s);
		L->kcy[i] = (int)((cy + (row - 1.5f) * 1.18f * d) * s);
	}
	L->kr = (int)(d / 2 * s);
	L->kpx = (int)(d * 0.40f) * s;
	L->rx0 = L->kcx[0] - L->kr - 2; L->ry0 = L->kcy[0] - L->kr - 2;
	L->rx1 = L->kcx[11] + L->kr + 2; L->ry1 = L->kcy[11] + L->kr + 2;
	if (method == M_PATTERN) {
		/* a square grid in the keypad's region */
		float side = fminf(rx1 - rx0, ry1 - ry0) * 0.86f;
		if (side > 520) side = 520;
		float pitch = side / 3;
		for (int i = 0; i < 9; i++) {
			L->pcx[i] = (int)((cx + (i % 3 - 1) * pitch) * s);
			L->pcy[i] = (int)((cy + (i / 3 - 1) * pitch) * s);
		}
		L->pr = (int)(9 * s);
		L->phit = (int)(pitch * 0.36f * s);
		L->rx0 = (int)((cx - side / 2 - 20) * s); L->rx1 = (int)((cx + side / 2 + 20) * s);
		L->ry0 = (int)((cy - side / 2 - 20) * s); L->ry1 = (int)((cy + side / 2 + 20) * s);
	} else if (method == M_PASSWORD) {
		/* keyboard along the bottom, full width; landscape moves the text column up and centres it */
		if (land) {
			L->tcx = (int)(wl * 0.5f * s);
			L->clock_cy = (int)(hl * 0.11f * s);
			L->clock_px = (int)(hl * 0.10f) * s;
			L->date_cy = L->clock_cy + L->clock_px * 62 / 100;
			L->user_cy = (int)(hl * 0.27f * s);
			L->status_cy = (int)(hl * 0.335f * s);
			L->dots_cy = (int)(hl * 0.415f * s);
			L->rx0 = (int)(wl * 0.06f * s); L->rx1 = (int)(wl * 0.94f * s);
			L->ry0 = (int)(hl * 0.50f * s); L->ry1 = (int)(hl * 0.975f * s);
		} else {
			L->rx0 = (int)(wl * 0.025f * s); L->rx1 = (int)(wl * 0.975f * s);
			L->ry0 = (int)(hl * 0.62f * s); L->ry1 = (int)(hl * 0.975f * s);
			L->dots_cy = (int)(hl * 0.40f * s);
		}
		int fw = (int)(fminf(wl * 0.8f, 520) * s), fh = 26 * s;
		L->fx0 = L->tcx - fw / 2; L->fx1 = L->tcx + fw / 2;
		L->fy0 = L->dots_cy - fh; L->fy1 = L->dots_cy + fh;
	}
}

/* the keyboard's keys for the current page (10 units per row, 4 rows) */
static int kb_keys(const layout *L, kbkey *k)
{
	static const char *pages[3][3] = {
		{ "qwertyuiop", "asdfghjkl", "zxcvbnm" },
		{ "1234567890", "@#$%&-+()", "*\"':;!?" },
		{ "~`|^_=[]{}", "<>\\/,.:;?", "\"'!?*+-" } };
	int n = 0;
	float uw = (L->rx1 - L->rx0) / 10.0f, rh = (L->ry1 - L->ry0) / 4.0f;
	int gap = (int)(uw * 0.08f);
	#define KEY(u0, u1, row, c, lab) do { if (n < KB_MAX) { kbkey *q = &k[n++]; \
		q->x0 = L->rx0 + (int)((u0) * uw) + gap / 2; q->x1 = L->rx0 + (int)((u1) * uw) - gap / 2; \
		q->y0 = L->ry0 + (int)((row) * rh) + gap / 2; q->y1 = L->ry0 + (int)(((row) + 1) * rh) - gap / 2; \
		q->code = (c); snprintf(q->label, sizeof q->label, "%s", lab); } } while (0)
	const char *const *pg = pages[kb_page < 0 || kb_page > 2 ? 0 : kb_page];
	for (int r = 0; r < 3; r++) {
		const char *t = pg[r];
		int len = (int)strlen(t);
		float off = r == 0 ? 0 : r == 1 ? (10 - len) / 2.0f : 1.5f;
		for (int i = 0; i < len; i++) {
			char lab[2] = { t[i], 0 };
			int c = (unsigned char)t[i];
			if (kb_page == 0 && kb_shift) { c = toupper(c); lab[0] = (char)c; }
			KEY(off + i, off + i + 1, r, c, lab);
		}
	}
	if (kb_page == 0) KEY(0, 1.5f, 2, K_SHIFT, "");
	else KEY(0, 1.5f, 2, K_PAGE2, kb_page == 1 ? "=\\<" : "123");
	KEY(8.5f, 10, 2, K_BKSP, "");
	KEY(0, 2, 3, K_PAGE, kb_page == 0 ? "?123" : "ABC");
	KEY(2, 8, 3, ' ', "");
	KEY(8, 10, 3, K_OK, "");
	#undef KEY
	return n;
}

static int kb_at(const layout *L, int x, int y)
{
	kbkey k[KB_MAX];
	int n = kb_keys(L, k);
	for (int i = 0; i < n; i++)
		if (x >= k[i].x0 - 3 && x < k[i].x1 + 3 && y >= k[i].y0 - 3 && y < k[i].y1 + 3) return i;
	return -1;
}

/* key index -> character: 0..8 = '1'..'9', 9 = delete, 10 = '0', 11 = OK */
static const char key_chr[12] = { '1', '2', '3', '4', '5', '6', '7', '8', '9', '<', '0', '>' };

static int key_at(const layout *L, int x, int y)
{
	for (int i = 0; i < 12; i++) {
		int dx = x - L->kcx[i], dy = y - L->kcy[i], r = L->kr * 118 / 100;
		if (dx * dx + dy * dy <= r * r) return i;
	}
	return -1;
}

/* ================= painting ================= */
static const char *wd[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *mon[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
	"October", "November", "December" };

static void status_text(char *b, size_t n, uint32_t *col)
{
	*col = C_DIM;
	switch (status) {
	case ST_CHECKING: snprintf(b, n, "Checking…"); break;
	case ST_WRONG: snprintf(b, n, method == M_PATTERN ? "Wrong pattern" : method == M_PASSWORD ? "Wrong password" : "Wrong PIN");
		*col = C_RED; break;
	case ST_SHORT:
		if (method == M_PATTERN) snprintf(b, n, "Connect at least 4 dots");
		else if (method == M_PASSWORD) snprintf(b, n, "The password has at least 4 characters");
		else snprintf(b, n, "The PIN has %d to %d digits", PIN_MIN, PIN_MAX);
		*col = C_RED; break;
	case ST_LOCKOUT: {
		long left = (long)(lockout_until - time(NULL));
		if (left < 1) left = 1;
		if (left >= 90) snprintf(b, n, "Too many attempts. Try again in %ld min", (left + 59) / 60);
		else snprintf(b, n, "Too many attempts. Try again in %ld s", left);
		*col = C_RED;
		break;
	}
	case ST_MSG: snprintf(b, n, "%s", status_msg); *col = C_RED; break;
	case ST_OK: snprintf(b, n, greeter ? "Welcome" : "Unlocked"); break;
	default: snprintf(b, n, method == M_PATTERN ? "Draw your pattern" : method == M_PASSWORD ? "Enter your password" : "Enter PIN"); break;
	}
}

static void draw_backspace(int cx, int cy, int r, uint32_t c, int a)
{
	float s = r * 0.42f, lw = fmaxf(1.5f, r * 0.045f);
	float x0 = cx - s * 1.05f, x1 = cx + s * 0.95f, xm = cx - s * 0.45f, h = s * 0.62f;
	sd_line(x0, cy, xm, cy - h, lw, c, a);
	sd_line(x0, cy, xm, cy + h, lw, c, a);
	sd_line(xm, cy - h, x1, cy - h, lw, c, a);
	sd_line(xm, cy + h, x1, cy + h, lw, c, a);
	sd_line(x1, cy - h, x1, cy + h, lw, c, a);
	float xc = (xm + x1) / 2 + s * 0.05f, k = h * 0.42f;
	sd_line(xc - k, cy - k, xc + k, cy + k, lw, c, a);
	sd_line(xc - k, cy + k, xc + k, cy - k, lw, c, a);
}

static int draw_text_w(const char *t, int x, int cy, int px)
{
	if (!*t) return 0;
	draw_text_f(&font, t, x, cy, px, C_TEXT, 255, 0);
	return text_width_f(&font, t, px, 0);
}

/* password field: bullets (or the text with Show), a "Show"/"Hide" label at its right end */
static void paint_field(const layout *L, float off)
{
	int s = S;
	fill_rect(L->fx0 + (int)off, L->fy0, L->fx1 - L->fx0, L->fy1 - L->fy0, pal.key, 200);
	fill_rect(L->fx0 + (int)off, L->fy1 - 2 * s, L->fx1 - L->fx0, 2 * s, status == ST_WRONG ? C_RED : pal.primary, 255);
	const char *lab = show_pw ? "Hide" : "Show";
	int lpx = 17 * s, lw = text_width_f(&font, lab, lpx, 0);
	draw_text_f(&font, lab, L->fx1 - lw - 14 * s + (int)off, L->dots_cy, lpx, C_DIM, 255, 0);
	char t[SEC_MAX * 3 + 1];
	size_t k = 0;
	if (show_pw) snprintf(t, sizeof t, "%s", pin);
	else { for (int i = 0; i < npin && k + 3 < sizeof t; i++) if (((unsigned char)pin[i] & 0xc0) != 0x80) { memcpy(t + k, "\xe2\x80\xa2", 3); k += 3; } t[k] = 0; }
	int px = 22 * s, maxw = L->fx1 - L->fx0 - lw - 40 * s;
	const char *v = t;
	while (*v && text_width_f(&font, v, px, 0) > maxw) { v++; while ((*v & 0xc0) == 0x80) v++; }
	int tw = draw_text_w(v, L->fx0 + 14 * s + (int)off, L->dots_cy, px);
	if (status != ST_CHECKING && status != ST_OK) fill_rect(L->fx0 + 14 * s + tw + s + (int)off, L->dots_cy - 12 * s, 2 * s, 24 * s, pal.primary, 255);
	explicit_bzero(t, sizeof t);
}

static void paint_keyboard(const layout *L)
{
	kbkey k[KB_MAX];
	int n = kb_keys(L, k), s = S;
	int busy = status == ST_CHECKING || status == ST_LOCKOUT || status == ST_OK;
	for (int i = 0; i < n; i++) {
		kbkey *q = &k[i];
		if (q->x1 < cx0 || q->x0 > cx1 || q->y1 < cy0 || q->y0 > cy1) continue;
		int special = q->code <= 0;
		uint32_t bg = q->code == K_OK && npin >= 4 && !busy ? pal.primary : special ? C_BG2 : pal.key;
		uint32_t fg = q->code == K_OK && npin >= 4 && !busy ? pal.on_primary : C_TEXT;
		if (q->code == K_SHIFT && kb_shift) { bg = pal.primary; fg = pal.on_primary; }
		fill_rect(q->x0, q->y0, q->x1 - q->x0, q->y1 - q->y0, bg, 215);
		if (i == pressed_key) fill_rect(q->x0, q->y0, q->x1 - q->x0, q->y1 - q->y0, C_TEXT, 40);
		int cx = (q->x0 + q->x1) / 2, cy = (q->y0 + q->y1) / 2, h = q->y1 - q->y0;
		int a = busy ? 110 : 255;
		if (q->code == K_BKSP) draw_backspace(cx, cy, h * 6 / 10, fg, a);
		else if (q->code == K_OK) {
			float kk = h * 0.16f, lw = fmaxf(1.5f, h * 0.035f);
			sd_line(cx - kk, cy + kk * 0.05f, cx - kk * 0.25f, cy + kk * 0.75f, lw, fg, a);
			sd_line(cx - kk * 0.25f, cy + kk * 0.75f, cx + kk * 1.05f, cy - kk * 0.7f, lw, fg, a);
		} else if (q->code == K_SHIFT) {     /* an up arrow, underlined for caps lock */
			float kk = h * 0.18f, lw = fmaxf(1.5f, h * 0.03f);
			sd_line(cx - kk, cy, cx, cy - kk, lw, fg, a); sd_line(cx, cy - kk, cx + kk, cy, lw, fg, a);
			sd_line(cx, cy - kk, cx, cy + kk, lw, fg, a);
			if (kb_shift == 2) sd_line(cx - kk, cy + kk * 1.5f, cx + kk, cy + kk * 1.5f, lw, fg, a);
		} else if (q->label[0]) text_center(&font, q->label, cx, cy, special ? h * 30 / 100 : h * 40 / 100, fg, a, 0);
	}
	(void)s;
}

static void paint_pattern(const layout *L)
{
	int s = S;
	uint32_t lc = status == ST_WRONG ? C_RED : pal.primary;
	float lw = 4.5f * s;
	for (int i = 1; i < npin; i++) {
		int a = pin[i - 1] - '1', b = pin[i] - '1';
		sd_line(L->pcx[a], L->pcy[a], L->pcx[b], L->pcy[b], lw, lc, 210);
	}
	if (pat_drag && npin > 0) {
		int a = pin[npin - 1] - '1';
		sd_line(L->pcx[a], L->pcy[a], pat_x, pat_y, lw, lc, 150);
	}
	for (int i = 0; i < 9; i++) {
		int on = npin && memchr(pin, '1' + i, npin) != NULL;
		if (on) {
			sd_disc(L->pcx[i], L->pcy[i], L->pr * 3.2f, lc, 50);
			sd_disc(L->pcx[i], L->pcy[i], L->pr * 1.35f, lc, 255);
		} else sd_disc(L->pcx[i], L->pcy[i], L->pr, C_TEXT, status == ST_CHECKING || status == ST_LOCKOUT ? 90 : 200);
	}
}

static void paint(const layout *L)
{
	draw_bg();
	int s = S;
	/* clock + date */
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char tb[16], db[64];
	int hr = tm.tm_hour;
	if (clock12) { hr %= 12; if (!hr) hr = 12; }
	snprintf(tb, sizeof tb, clock12 ? "%d:%02d" : "%02d:%02d", hr, tm.tm_min);
	snprintf(db, sizeof db, "%s, %d %s", wd[tm.tm_wday], tm.tm_mday, mon[tm.tm_mon]);
	text_center(have_thin ? &thin : &font, tb, L->tcx, L->clock_cy, L->clock_px, C_TEXT, 255, 0);
	text_center(&font, db, L->tcx, L->date_cy, L->date_px, C_TEXT, 230, 0);
	/* greeter: who logs in (tap to switch when there are several) */
	if (greeter) {
		int uw = text_width_f(&font, user, L->user_px, 1), cw = nusers > 1 ? 22 * s : 0;
		int ux = L->tcx - (uw + cw) / 2;
		draw_text_f(&font, user, ux, L->user_cy, L->user_px, C_TEXT, 255, 1);
		if (cw) {                                  /* chevron: tap the name to switch user */
			float cx = ux + uw + cw - 7 * s, cy = L->user_cy, k = 4.5f * s;
			sd_line(cx - k, cy - k / 2, cx, cy + k / 2, 1.3f * s, C_TEXT, 220);
			sd_line(cx, cy + k / 2, cx + k, cy - k / 2, 1.3f * s, C_TEXT, 220);
		}
	} else {
		/* a small padlock above the status line: shackle ring, body over its lower half */
		int lx = L->tcx, ly = L->user_cy + 6 * s, lw = 11 * s, lh = 9 * s;
		sd_ring(lx, ly - lh / 2 - 2 * s, 6.5f * s, 2.4f * s, C_TEXT, 230);
		fill_rect(lx - lw, ly - lh / 2, 2 * lw, lh + 4 * s, C_TEXT, 230);
	}
	/* status + dots */
	char sb[200];
	uint32_t sc;
	status_text(sb, sizeof sb, &sc);
	int spx = L->status_px;
	while (spx > 12 * s && text_width_f(&font, sb, spx, 0) > (L->land ? bufw * 46 / 100 : bufw * 9 / 10)) spx -= s;
	text_center(&font, sb, L->tcx, L->status_cy, spx, sc, 255, 0);
	float off = 0;
	if (shake_start) {
		float tt = (now_ms() - shake_start) / 450.0f;
		if (tt < 1) off = sinf(tt * 6 * (float)M_PI) * (1 - tt) * 18 * s;
	}
	int n = npin;
	if (method == M_PASSWORD) {
		paint_field(L, off);
		paint_keyboard(L);
		return;
	}
	if (method == M_PATTERN) {
		paint_pattern(L);
		return;
	}
	if (n > 0) {
		float x0 = L->tcx - (n - 1) * L->dot_gap / 2.0f + off;
		for (int i = 0; i < n; i++) sd_disc(x0 + i * L->dot_gap, L->dots_cy, L->dot_r, status == ST_WRONG ? C_RED : C_TEXT, 255);
	} else if (status == ST_WRONG && shake_start) {
		for (int i = 0; i < 4; i++) sd_disc(L->tcx - 1.5f * L->dot_gap + i * L->dot_gap + off, L->dots_cy, L->dot_r, C_RED, 200);
	} else {
		for (int i = 0; i < PIN_MIN; i++)
			sd_ring(L->tcx - (PIN_MIN - 1) * L->dot_gap / 2.0f + i * L->dot_gap, L->dots_cy, L->dot_r - s, 1.6f * s, C_TEXT, 120);
	}
	/* keypad */
	int busy = status == ST_CHECKING || status == ST_LOCKOUT || status == ST_OK;
	for (int i = 0; i < 12; i++) {
		int cx = L->kcx[i], cy = L->kcy[i], r = L->kr;
		if (cx + r < cx0 || cx - r > cx1 || cy + r < cy0 || cy - r > cy1) continue;
		int pr = i == pressed_key;
		int dim = busy || (i == 9 && !npin);
		/* M3: filled tonal circles, 12 % state layer while pressed */
		if (i == 11) {
			int ready = npin >= PIN_MIN && !busy;
			uint32_t fg = ready ? pal.on_primary : C_TEXT;
			sd_disc(cx, cy, r, ready ? pal.primary : pal.key, ready ? 255 : 200);
			if (pr) sd_disc(cx, cy, r, fg, 31);
			float k = r * 0.30f, lw = fmaxf(1.5f, r * 0.05f);
			sd_line(cx - k, cy + k * 0.05f, cx - k * 0.25f, cy + k * 0.75f, lw, fg, dim ? 110 : 255);
			sd_line(cx - k * 0.25f, cy + k * 0.75f, cx + k * 1.05f, cy - k * 0.7f, lw, fg, dim ? 110 : 255);
			continue;
		}
		sd_disc(cx, cy, r, pal.key, 200);
		if (pr) sd_disc(cx, cy, r, C_TEXT, 31);
		if (i == 9) { draw_backspace(cx, cy, r, C_TEXT, dim ? 90 : 255); continue; }
		char ch[2] = { key_chr[i], 0 };
		text_center(&font, ch, cx, cy, L->kpx, C_TEXT, dim ? 110 : 255, 0);
	}
}

/* ================= buffers / outputs ================= */
static void buf_release(void *d, struct wl_buffer *b)
{
	(void)b;
	out *o = d;
	o->busy = 0;
	o->released_at = now_ms();
}
static const struct wl_buffer_listener buf_l = { buf_release };

static void drop_buffer(out *o)
{
	if (o->buf) wl_buffer_destroy(o->buf);
	o->buf = NULL;
	if (o->pix) munmap(o->pix, o->pixsize);
	o->pix = NULL;
	o->busy = 0;
}

/* returns 2 when a new buffer was made (needs a full paint), 1 when reused, 0 on failure */
static int make_buffer(out *o)
{
	int s = o->scale < 1 ? 1 : o->scale;
	int bw = o->w * s, bh = o->h * s;
	if (o->buf && bw == o->bufw && bh == o->bufh) return 1;
	drop_buffer(o);
	o->bufw = bw; o->bufh = bh;
	o->pixsize = (size_t)bw * bh * 4;
	int fd = memfd_create("milux-lock", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, o->pixsize) < 0) { if (fd >= 0) close(fd); return 0; }
	o->pix = mmap(NULL, o->pixsize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (o->pix == MAP_FAILED) { o->pix = NULL; close(fd); return 0; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, o->pixsize);
	o->buf = wl_shm_pool_create_buffer(pool, 0, bw, bh, bw * 4, WL_SHM_FORMAT_XRGB8888);
	wl_buffer_add_listener(o->buf, &buf_l, o);
	wl_shm_pool_destroy(pool);
	close(fd);
	return 2;
}

/* dirty rectangles (buffer px), one bounding box per output */
typedef struct { int x0, y0, x1, y1; } rect;
static rect dirty_r[8];
static out *dirty_o[8];
static int ndirty;

static rect *dirty_of(out *o)
{
	for (int i = 0; i < ndirty; i++) if (dirty_o[i] == o) return &dirty_r[i];
	if (ndirty == 8) return NULL;
	dirty_o[ndirty] = o;
	dirty_r[ndirty] = (rect){ INT_MAX, INT_MAX, INT_MIN, INT_MIN };
	return &dirty_r[ndirty++];
}

static void mark(out *o, int x0, int y0, int x1, int y1)
{
	rect *r = dirty_of(o);
	if (!r) { o->dirty = 2; return; }
	if (x0 < r->x0) r->x0 = x0;
	if (y0 < r->y0) r->y0 = y0;
	if (x1 > r->x1) r->x1 = x1;
	if (y1 > r->y1) r->y1 = y1;
	if (!o->dirty) o->dirty = 1;
}
static void mark_all_out(out *o) { o->dirty = 2; }
static void mark_all(void) { for (out *o = outs; o; o = o->next) mark_all_out(o); }

static void mark_status(void)
{
	for (out *o = outs; o; o = o->next) {
		if (!o->configured) continue;
		layout L;
		int s = o->scale < 1 ? 1 : o->scale;
		compute_layout(&L, o->w, o->h, s);
		int half = L.land ? o->w * s * 48 / 100 : o->w * s / 2;
		mark(o, L.tcx - half, L.status_cy - L.status_px, L.tcx + half, L.dots_cy + L.dot_r + 30 * s);
	}
}

static void mark_keys(void)
{
	for (out *o = outs; o; o = o->next) {
		if (!o->configured) continue;
		layout L;
		int s = o->scale < 1 ? 1 : o->scale;
		compute_layout(&L, o->w, o->h, s);
		mark(o, L.rx0, L.ry0, L.rx1, L.ry1);
	}
}

static void mark_key(int i)
{
	if (i < 0) return;
	if (method != M_PIN) { mark_keys(); return; }
	for (out *o = outs; o; o = o->next) {
		if (!o->configured) continue;
		layout L;
		int s = o->scale < 1 ? 1 : o->scale;
		compute_layout(&L, o->w, o->h, s);
		mark(o, L.kcx[i] - L.kr - 2, L.kcy[i] - L.kr - 2, L.kcx[i] + L.kr + 2, L.kcy[i] + L.kr + 2);
	}
}

static void draw_out(out *o)
{
	if (!o->configured || !o->dirty || !o->w || !o->h) return;
	if (o->busy) {
		/* GLES sway releases shm buffers right after the upload; a compositor that holds them until the next
		 * commit (pixman) gets a fresh buffer and a full paint instead */
		if (now_ms() - o->busy_since < 100) return;
		drop_buffer(o);
	}
	int s = o->scale < 1 ? 1 : o->scale;
	int mb = make_buffer(o);
	if (!mb) return;
	pix = o->pix; bufw = o->bufw; bufh = o->bufh; S = s; W = o->w; H = o->h;
	layout L;
	compute_layout(&L, o->w, o->h, s);
	load_bg(L.land);
	rect *r = NULL;
	for (int i = 0; i < ndirty; i++) if (dirty_o[i] == o) r = &dirty_r[i];
	int full = mb == 2 || o->dirty == 2 || !r;
	if (full) clip_reset();
	else clip_set(r->x0, r->y0, r->x1, r->y1);
	if (cx1 > cx0 && cy1 > cy0) paint(&L);
	wl_surface_set_buffer_scale(o->surf, s);
	wl_surface_attach(o->surf, o->buf, 0, 0);
	if (full) wl_surface_damage_buffer(o->surf, 0, 0, bufw, bufh);
	else wl_surface_damage_buffer(o->surf, cx0, cy0, cx1 - cx0, cy1 - cy0);
	wl_surface_commit(o->surf);
	o->busy = 1;
	o->busy_since = now_ms();
	o->drawn = 1;
	o->dirty = 0;
	if (r) *r = (rect){ INT_MAX, INT_MAX, INT_MIN, INT_MIN };
}

static void draw_all(void)
{
	for (out *o = outs; o; o = o->next) draw_out(o);
}

/* ================= lockout bookkeeping ================= */
static void fails_path(char *p, size_t n) { snprintf(p, n, "%s/milux-lock.%s.fails", rundir, user); }

static void load_fails(void)
{
	char p[PATH_MAX + 80];
	fails_path(p, sizeof p);
	FILE *f = fopen(p, "re");
	if (!f) return;
	long long u = 0;
	if (fscanf(f, "%d %lld", &fails, &u) != 2) fails = 0, u = 0;
	fclose(f);
	lockout_until = (time_t)u;
	if (lockout_until > time(NULL)) status = ST_LOCKOUT;
}

static void save_fails(void)
{
	char p[PATH_MAX + 80];
	fails_path(p, sizeof p);
	if (!fails) { unlink(p); return; }
	FILE *f = fopen(p, "we");
	if (!f) return;
	fprintf(f, "%d %lld\n", fails, (long long)lockout_until);
	fclose(f);
}

static void register_fail(void)
{
	fails++;
	if (fails >= 5) {
		long secs = 30L << (fails - 5 < 5 ? fails - 5 : 5);       /* 30 s, 60, 120 ... 15 min max */
		if (secs > 900) secs = 900;
		lockout_until = time(NULL) + secs;
	}
	save_fails();
}

/* ================= authentication (child process) ================= */
static int conv_fn(int n, const struct pam_message **msg, struct pam_response **resp, void *data)
{
	struct pam_response *r = calloc(n, sizeof *r);
	if (!r) return PAM_BUF_ERR;
	for (int i = 0; i < n; i++)
		if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF || msg[i]->msg_style == PAM_PROMPT_ECHO_ON)
			r[i].resp = strdup((const char *)data);
	*resp = r;
	return PAM_SUCCESS;
}

static int pam_check(const char *pw, char *msg, size_t n)
{
	struct pam_conv c = { conv_fn, (void *)pw };
	pam_handle_t *h = NULL;
	int rc = pam_start("milux-lock", user, &c, &h);
	if (rc != PAM_SUCCESS) { snprintf(msg, n, "PAM error"); return 2; }
	rc = pam_authenticate(h, 0);
	if (rc == PAM_SUCCESS) pam_setcred(h, PAM_REFRESH_CRED);
	pam_end(h, rc);
	if (rc == PAM_SUCCESS) return 0;
	if (rc == PAM_AUTH_ERR || rc == PAM_USER_UNKNOWN || rc == PAM_MAXTRIES) return 1;
	snprintf(msg, n, "%s", pam_strerror(NULL, rc));
	return 2;
}

/* --- greetd IPC: native-endian u32 length + JSON --- */
static int gd_fd = -1;

static int write_all(int fd, const void *b, size_t n)
{
	const char *p = b;
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w < 0) { if (errno == EINTR) continue; return -1; }
		p += w; n -= w;
	}
	return 0;
}

static int read_all(int fd, void *b, size_t n)
{
	char *p = b;
	while (n) {
		ssize_t r = read(fd, p, n);
		if (r < 0) { if (errno == EINTR) continue; return -1; }
		if (r == 0) return -1;
		p += r; n -= r;
	}
	return 0;
}

static void json_esc(char *o, size_t n, const char *s)
{
	size_t k = 0;
	for (; *s && k + 7 < n; s++) {
		unsigned char c = *s;
		if (c == '"' || c == '\\') { o[k++] = '\\'; o[k++] = c; }
		else if (c < 0x20) k += snprintf(o + k, n - k, "\\u%04x", c);
		else o[k++] = c;
	}
	o[k] = 0;
}

static int gd_send(const char *json)
{
	uint32_t len = strlen(json);
	if (write_all(gd_fd, &len, 4) || write_all(gd_fd, json, len)) return -1;
	return 0;
}

static char *gd_recv(void)
{
	uint32_t len;
	if (read_all(gd_fd, &len, 4) || len > 65536) return NULL;
	char *b = malloc(len + 1);
	if (!b) return NULL;
	if (read_all(gd_fd, b, len)) { free(b); return NULL; }
	b[len] = 0;
	return b;
}

/* value of a top-level string member (good enough for greetd's flat replies) */
static int json_get(const char *js, const char *key, char *out, size_t n)
{
	char k[80];
	snprintf(k, sizeof k, "\"%s\"", key);
	const char *p = strstr(js, k);
	out[0] = 0;
	if (!p) return 0;
	p += strlen(k);
	while (*p == ' ' || *p == ':') p++;
	if (*p != '"') return 0;
	p++;
	size_t i = 0;
	while (*p && *p != '"' && i + 1 < n) {
		if (*p == '\\' && p[1]) {
			p++;
			char c = *p == 'n' ? ' ' : *p == 't' ? ' ' : *p;
			if (*p == 'u') { p += 4; c = '?'; }
			out[i++] = c; p++;
			continue;
		}
		out[i++] = *p++;
	}
	out[i] = 0;
	return 1;
}

static int greetd_login(const char *pw, char *msg, size_t n)
{
	const char *sock = getenv("GREETD_SOCK");
	if (!sock) { snprintf(msg, n, "GREETD_SOCK is not set"); return 2; }
	gd_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock);
	if (gd_fd < 0 || connect(gd_fd, (struct sockaddr *)&sa, sizeof sa) < 0) { snprintf(msg, n, "Cannot reach greetd"); return 2; }
	char j[1024], e[512], type[32], amt[32], am[256], info[256] = "";
	json_esc(e, sizeof e, user);
	snprintf(j, sizeof j, "{\"type\":\"create_session\",\"username\":\"%s\"}", e);
	if (gd_send(j)) { snprintf(msg, n, "greetd: send failed"); return 2; }
	for (int round = 0; round < 12; round++) {
		char *r = gd_recv();
		if (!r) { snprintf(msg, n, "greetd: no reply"); return 2; }
		json_get(r, "type", type, sizeof type);
		if (!strcmp(type, "success")) { free(r); goto authed; }
		if (!strcmp(type, "error")) {
			char et[32], desc[256];
			json_get(r, "error_type", et, sizeof et);
			json_get(r, "description", desc, sizeof desc);
			free(r);
			gd_send("{\"type\":\"cancel_session\"}");
			char *x = gd_recv();
			free(x);
			if (info[0]) { snprintf(msg, n, "%s", info); return 2; }
			if (!strcmp(et, "auth_error")) return 1;
			snprintf(msg, n, "%s", desc[0] ? desc : "Login failed");
			return 2;
		}
		if (!strcmp(type, "auth_message")) {
			json_get(r, "auth_message_type", amt, sizeof amt);
			json_get(r, "auth_message", am, sizeof am);
			free(r);
			if (!strcmp(amt, "secret") || !strcmp(amt, "visible")) {
				json_esc(e, sizeof e, pw);
				snprintf(j, sizeof j, "{\"type\":\"post_auth_message_response\",\"response\":\"%s\"}", e);
				explicit_bzero(e, sizeof e);
			} else {
				if (am[0]) snprintf(info, sizeof info, "%s", am);
				snprintf(j, sizeof j, "{\"type\":\"post_auth_message_response\"}");
			}
			int rc = gd_send(j);
			explicit_bzero(j, sizeof j);
			if (rc) { snprintf(msg, n, "greetd: send failed"); return 2; }
			continue;
		}
		free(r);
		snprintf(msg, n, "greetd: unexpected reply");
		return 2;
	}
	snprintf(msg, n, "greetd: too many questions");
	return 2;
authed:;
	/* start_session: the command split at spaces */
	char cmd[1024] = "", word[256], *sp = session_cmd;
	size_t k = 0;
	while (*sp) {
		while (*sp == ' ') sp++;
		if (!*sp) break;
		size_t wl = strcspn(sp, " ");
		snprintf(word, sizeof word, "%.*s", (int)wl, sp);
		json_esc(e, sizeof e, word);
		k += snprintf(cmd + k, sizeof cmd - k, "%s\"%s\"", k ? "," : "", e);
		sp += wl;
	}
	snprintf(j, sizeof j, "{\"type\":\"start_session\",\"cmd\":[%s],\"env\":[\"XDG_SESSION_TYPE=wayland\"]}", cmd);
	if (gd_send(j)) { snprintf(msg, n, "greetd: send failed"); return 2; }
	char *r = gd_recv();
	if (!r) { snprintf(msg, n, "greetd: no reply"); return 2; }
	json_get(r, "type", type, sizeof type);
	if (strcmp(type, "success")) {
		json_get(r, "description", am, sizeof am);
		free(r);
		snprintf(msg, n, "Could not start the session: %s", am);
		return 2;
	}
	free(r);
	return 0;
}

/* the lock type of `user`: /etc/milux/lock-type/<user> (milux-pinctl), else PIN */
static void read_method(void)
{
	char p[128], b[32] = "";
	snprintf(p, sizeof p, "/etc/milux/lock-type/%s", user);
	method = M_PIN;
	FILE *f = fopen(p, "re");
	if (f) {
		if (fgets(b, sizeof b, f)) {
			b[strcspn(b, " \t\r\n")] = 0;
			if (!strcmp(b, "pattern")) method = M_PATTERN;
			else if (!strcmp(b, "password")) method = M_PASSWORD;
		}
		fclose(f);
	}
	const char *e = getenv("MILUX_LOCK_METHOD");          /* --preview only: look at the other screens */
	if (preview && e) method = !strcmp(e, "pattern") ? M_PATTERN : !strcmp(e, "password") ? M_PASSWORD : M_PIN;
	kb_page = 0; kb_shift = 0; show_pw = 0;
}

static void notify_user(const char *title, const char *body)
{
	pid_t p = fork();
	if (p == 0) {
		if (fork() == 0) {
			setsid();
			execlp("notify-send", "notify-send", "-u", "critical", "-a", "MiLux", title, body, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if (p > 0) waitpid(p, NULL, 0);
}

/* auth child, after PAM accepted the secret: unlock the encrypted folders through milux-pinctl (root), once per
 * login (a marker in XDG_RUNTIME_DIR). Only when ~/.config/milux/files-encrypted says file encryption is on. */
static void files_unlock(const char *secret)
{
	char p[PATH_MAX], mk[PATH_MAX];
	if (!confdir[0]) return;
	snprintf(p, sizeof p, "%s/files-encrypted", confdir);
	if (access(p, F_OK)) return;
	snprintf(mk, sizeof mk, "%s/milux-files.unlocked", rundir);
	if (!access(mk, F_OK)) return;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "/run/milux-pinctl.sock");
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
		syslog(LOG_WARNING, "files: milux-pinctl is not reachable");
		notify_user("Your files are still locked", "The unlock service (milux-pinctl.socket) is not running.");
		if (fd >= 0) close(fd);
		return;
	}
	static const char hx[] = "0123456789abcdef";
	char req[8 + 2 * SEC_MAX + 2];
	size_t k = 0;
	memcpy(req, "UNLOCK ", 7); k = 7;
	for (const unsigned char *c = (const unsigned char *)secret; *c && k + 3 < sizeof req; c++) { req[k++] = hx[*c >> 4]; req[k++] = hx[*c & 15]; }
	req[k++] = '\n';
	int ok = write_all(fd, req, k) == 0;
	explicit_bzero(req, sizeof req);
	shutdown(fd, SHUT_WR);
	char r[256] = "";
	size_t got = 0;
	struct pollfd pf = { fd, POLLIN, 0 };
	while (ok && got < sizeof r - 1 && poll(&pf, 1, 90000) > 0) {
		ssize_t n = read(fd, r + got, sizeof r - 1 - got);
		if (n <= 0) break;
		got += (size_t)n;
	}
	r[got] = 0;
	close(fd);
	r[strcspn(r, "\n")] = 0;
	if (!strncmp(r, "OK", 2)) {
		int m = open(mk, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
		if (m >= 0) close(m);
		if (strstr(r, "unlocked")) syslog(LOG_INFO, "files: unlocked");
		return;
	}
	syslog(LOG_WARNING, "files: not unlocked: %s", r[0] ? r : "no reply");
	char body[300];
	snprintf(body, sizeof body, "%s. Lock the screen and unlock it again to retry.", r[0] ? (strncmp(r, "ERR ", 4) ? r : r + 4) : "No reply");
	notify_user("Your files are still locked", body);
}

static void start_auth(void)
{
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0) return;
	pid_t pid = fork();
	if (pid < 0) { close(p[0]); close(p[1]); return; }
	if (pid == 0) {
		close(p[0]);
		char msg[256] = "";
		int r = greeter ? greetd_login(pin, msg, sizeof msg) : pam_check(pin, msg, sizeof msg);
		if (!greeter && r == 0) files_unlock(pin);
		explicit_bzero(pin, sizeof pin);
		dprintf(p[1], "%d %s\n", r, msg);
		_exit(0);
	}
	close(p[1]);
	DBG("auth started (pid %d)\n", (int)pid);
	auth_pid = pid;
	auth_fd = p[0];
	explicit_bzero(pin, sizeof pin);
	npin = 0;
	status = ST_CHECKING;
	mark_status();
	mark_keys();
}

static void unlock_and_quit(void)
{
	if (lock && locked) {
		ext_session_lock_v1_unlock_and_destroy(lock);
		lock = NULL;
		wl_display_roundtrip(dpy);
	}
	quit = 1;
}

static void auth_done(void)
{
	char b[300] = "";
	ssize_t r = read(auth_fd, b, sizeof b - 1);
	close(auth_fd);
	auth_fd = -1;
	if (auth_pid > 0) waitpid(auth_pid, NULL, 0);
	auth_pid = 0;
	b[r > 0 ? r : 0] = 0;
	int code = r > 0 ? atoi(b) : 2;
	DBG("auth result: %s", b);
	char *m = strchr(b, ' ');
	m = m ? m + 1 : b;
	m[strcspn(m, "\n")] = 0;
	if (code == 0) {
		fails = 0; lockout_until = 0;
		save_fails();
		status = ST_OK;
		mark_status();
		draw_all();
		wl_display_flush(dpy);
		unlock_and_quit();
		return;
	}
	register_fail();
	if (code == 1) status = ST_WRONG;
	else { status = ST_MSG; snprintf(status_msg, sizeof status_msg, "%s", *m ? m : "Login failed"); }
	if (lockout_until > time(NULL)) status = code == 1 ? ST_LOCKOUT : status;
	shake_start = now_ms();
	mark_status();
	mark_keys();
}

/* ================= input watchdog (sway IPC) =================
 * Sxmo disables the touchscreen in its screen-off state. If the screen comes on while the lock is up and the
 * Sxmo state machine did not follow (it happened: the user saw the keypad and could not touch it), the PIN can't
 * be entered. Seen on the tablet: Sxmo's "display off" sometimes fails ("Setting power mode for output 'DSI-1'
 * failed"), and the power-key press that wakes the tablet from suspend never reaches Sxmo, so Sxmo stays in
 * "screenoff" with the screen lit. Once a second while locked: an output powered on and a touch device with
 * events disabled -> enable it (sway IPC "input type:touch events enabled"). If the screen came on behind
 * Sxmo's back (after a resume, or off -> on), also put Sxmo back in its "unlock" state, so it doesn't suspend
 * again under the user's fingers. */
static int ipc_fd = -1, was_off;
static long long ipc_next, susp_gap = -1;

/* time spent suspended so far (CLOCK_BOOTTIME runs during suspend, CLOCK_MONOTONIC doesn't) */
static long long suspended_ms(void)
{
	struct timespec b, m;
	clock_gettime(CLOCK_BOOTTIME, &b);
	clock_gettime(CLOCK_MONOTONIC, &m);
	return (b.tv_sec - m.tv_sec) * 1000LL + (b.tv_nsec - m.tv_nsec) / 1000000;
}

static int ipc_req(uint32_t type, const char *payload, char **reply)
{
	*reply = NULL;
	if (ipc_fd < 0) {
		const char *sock = getenv("SWAYSOCK");
		if (!sock || !*sock) return -1;
		ipc_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		struct sockaddr_un sa = { .sun_family = AF_UNIX };
		snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock);
		if (ipc_fd < 0 || connect(ipc_fd, (struct sockaddr *)&sa, sizeof sa) < 0) { if (ipc_fd >= 0) close(ipc_fd); ipc_fd = -1; return -1; }
	}
	uint32_t len = strlen(payload);
	char hdr[14];
	memcpy(hdr, "i3-ipc", 6); memcpy(hdr + 6, &len, 4); memcpy(hdr + 10, &type, 4);
	if (write_all(ipc_fd, hdr, 14) || write_all(ipc_fd, payload, len) || read_all(ipc_fd, hdr, 14)) goto fail;
	memcpy(&len, hdr + 6, 4);
	if (len > (1 << 20)) goto fail;
	char *b = malloc(len + 1);
	if (!b) goto fail;
	if (read_all(ipc_fd, b, len)) { free(b); goto fail; }
	b[len] = 0;
	*reply = b;
	return 0;
fail:
	close(ipc_fd);
	ipc_fd = -1;
	return -1;
}

/* top-level JSON objects of an array, one call per object (strings respected) */
static int json_objects(char *js, int (*fn)(const char *obj, size_t n))
{
	int depth = 0, instr = 0, hit = 0;
	char *start = NULL;
	for (char *p = js; *p; p++) {
		if (instr) { if (*p == '\\' && p[1]) p++; else if (*p == '"') instr = 0; continue; }
		if (*p == '"') instr = 1;
		else if (*p == '{') { if (depth++ == 0) start = p; }
		else if (*p == '}') { if (--depth == 0 && start) hit |= fn(start, p + 1 - start); }
	}
	return hit;
}
static int has(const char *o, size_t n, const char *needle)
{
	size_t k = strlen(needle);
	for (size_t i = 0; i + k <= n; i++) if (!memcmp(o + i, needle, k)) return 1;
	return 0;
}
static int output_on(const char *o, size_t n) { return has(o, n, "\"power\": true") || has(o, n, "\"dpms\": true"); }
static int touch_off(const char *o, size_t n) { return has(o, n, "\"type\": \"touch\"") && has(o, n, "\"send_events\": \"disabled\""); }

static void input_watchdog(void)
{
	if (greeter || !locked) return;
	long long now = now_ms();
	if (now < ipc_next) return;
	ipc_next = now + 1000;
	char *r;
	if (ipc_req(3, "", &r) || !r) return;             /* GET_OUTPUTS */
	int on = json_objects(r, output_on);
	free(r);
	long long sg = suspended_ms();
	int resumed = susp_gap >= 0 && sg > susp_gap + 500;
	if (susp_gap < 0 || resumed) susp_gap = sg;
	if (!on) { was_off = 1; return; }
	int came_on = was_off || resumed;
	if (came_on) mark_all();          /* repaint after the screen came back, whatever sway did meanwhile */
	was_off = 0;
	if (ipc_req(100, "", &r) || !r) return;           /* GET_INPUTS */
	int off = json_objects(r, touch_off);
	free(r);
	if (!off) return;
	syslog(LOG_WARNING, "screen on with the touchscreen disabled%s: enabling it for the lock",
		came_on ? " after a resume / screen-on outside Sxmo" : "");
	if (ipc_req(0, "input type:touch events enabled", &r) == 0) free(r);   /* RUN_COMMAND */
	/* and bring Sxmo's state machine back in line (its unlock hook turns the touchscreen on too) */
	if (came_on && getenv("SXMO_WM")) {
		pid_t p = fork();
		if (p == 0) {
			setsid();
			sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
			if (fork() == 0) { execlp("sxmo_state.sh", "sxmo_state.sh", "set", "unlock", (char *)NULL); _exit(127); }
			_exit(0);
		}
		if (p > 0) waitpid(p, NULL, 0);
	}
}

/* ================= input ================= */
static void press_key(int k)
{
	last_input = now_ms();
	if (status == ST_CHECKING || status == ST_OK) return;
	if (status == ST_LOCKOUT) {
		if (lockout_until > time(NULL)) return;
		status = ST_ENTER;
	}
	if (status == ST_WRONG || status == ST_SHORT || status == ST_MSG) status = ST_ENTER;
	char c = key_chr[k];
	if (c >= '0' && c <= '9') {
		if (npin < PIN_MAX) pin[npin++] = c, pin[npin] = 0;
	} else if (c == '<') {
		if (npin) pin[--npin] = 0;
	} else if (c == '>') {
		if (preview) { status = ST_MSG; snprintf(status_msg, sizeof status_msg, "Preview: no PIN is checked"); }
		else if (npin >= PIN_MIN) start_auth();
		else if (npin) status = ST_SHORT;
	}
	shake_start = 0;
	mark_status();
	mark_key(9);
	mark_key(11);
}

static void clear_pin(void)
{
	explicit_bzero(pin, sizeof pin);
	npin = 0;
	pat_drag = 0;
	if (status != ST_LOCKOUT && status != ST_CHECKING) status = ST_ENTER;
	mark_status();
	mark_keys();
}

/* 0 = input is taken now (status reset from an old error), -1 = busy / locked out */
static int input_ok(void)
{
	last_input = now_ms();
	if (status == ST_CHECKING || status == ST_OK) return -1;
	if (status == ST_LOCKOUT) {
		if (lockout_until > time(NULL)) return -1;
		status = ST_ENTER;
	}
	if (status == ST_WRONG || status == ST_SHORT || status == ST_MSG) status = ST_ENTER;
	shake_start = 0;
	return 0;
}

static void submit(int min)
{
	if (preview) { status = ST_MSG; snprintf(status_msg, sizeof status_msg, "Preview: nothing is checked"); }
	else if (npin >= min) start_auth();
	else if (npin) status = ST_SHORT;
}

/* password: one key of the built-in keyboard, or text from a physical keyboard (code 0, utf8 in t) */
static void kb_input(int code, const char *t)
{
	if (input_ok()) return;
	if (code == K_SHIFT) kb_shift = (kb_shift + 1) % 3;
	else if (code == K_PAGE) { kb_page = kb_page ? 0 : 1; kb_shift = 0; }
	else if (code == K_PAGE2) kb_page = kb_page == 1 ? 2 : 1;
	else if (code == K_BKSP) { while (npin > 0) { char c = pin[--npin]; pin[npin] = 0; if (((unsigned char)c & 0xc0) != 0x80) break; } }
	else if (code == K_OK) submit(4);
	else {
		char one[2] = { (char)code, 0 };
		const char *u = code > 0 ? one : t;
		size_t l = u ? strlen(u) : 0;
		if (l && npin + l <= SEC_MAX) { memcpy(pin + npin, u, l); npin += (int)l; pin[npin] = 0; }
		if (code > 0 && kb_shift == 1) kb_shift = 0;
	}
	mark_status();
	mark_keys();
}

/* pattern: take dot i (and an unused dot halfway between the last one and i, like Android) */
static void pat_take(int i)
{
	if (npin >= 9 || memchr(pin, '1' + i, npin)) return;
	if (npin) {
		int a = pin[npin - 1] - '1';
		int ax = a % 3, ay = a / 3, bx = i % 3, by = i / 3;
		if ((ax + bx) % 2 == 0 && (ay + by) % 2 == 0) {
			int m = (ay + by) / 2 * 3 + (ax + bx) / 2;
			if (m != a && m != i && !memchr(pin, '1' + m, npin)) { pin[npin++] = (char)('1' + m); pin[npin] = 0; }
		}
	}
	pin[npin++] = (char)('1' + i);
	pin[npin] = 0;
}

static void pat_hit(const layout *L, int x, int y)
{
	pat_x = x; pat_y = y;
	for (int i = 0; i < 9; i++) {
		int dx = x - L->pcx[i], dy = y - L->pcy[i];
		if (dx * dx + dy * dy <= L->phit * L->phit) pat_take(i);
	}
}

/* password field: tapping its right end toggles Show */
static int field_show_at(const layout *L, int x, int y)
{
	return y >= L->fy0 - 10 * S && y <= L->fy1 + 10 * S && x >= L->fx1 - 90 * S && x <= L->fx1 + 10 * S;
}

static void cycle_user(void)
{
	if (nusers < 2 || status == ST_CHECKING) return;
	cur_user = (cur_user + 1) % nusers;
	snprintf(user, sizeof user, "%s", users[cur_user]);
	read_method();
	fails = 0; lockout_until = 0;
	load_fails();
	clear_pin();
	mark_all();
}

static out *out_of(struct wl_surface *s)
{
	for (out *o = outs; o; o = o->next) if (o->surf == s) return o;
	return NULL;
}

static out *ptr_last;
static void pointer_down(out *o, double x, double y)
{
	if (!o) return;
	ptr_last = o;
	last_input = now_ms();
	layout L;
	int s = o->scale < 1 ? 1 : o->scale;
	compute_layout(&L, o->w, o->h, s);
	int bx = (int)(x * s), by = (int)(y * s);
	if (method == M_PATTERN) {
		if (bx >= L.rx0 && bx < L.rx1 && by >= L.ry0 && by < L.ry1 && !input_ok()) {
			explicit_bzero(pin, sizeof pin);
			npin = 0;
			pat_drag = 1;
			pat_hit(&L, bx, by);
			mark_status();
			mark_keys();
			return;
		}
	} else if (method == M_PASSWORD) {
		if (field_show_at(&L, bx, by)) { show_pw = !show_pw; mark_status(); return; }
		int kk = kb_at(&L, bx, by);
		if (kk >= 0) { pressed_key = kk; mark_keys(); return; }
	}
	int k = method == M_PIN ? key_at(&L, bx, by) : -1;
	if (k < 0 && greeter && nusers > 1 && fabs(y * s - L.user_cy) < L.user_px * 1.4 &&
	    fabs(x * s - L.tcx) < (L.land ? o->w * s * 0.25 : o->w * s * 0.4)) { cycle_user(); return; }
	pressed_key = k;
	mark_key(k);
}

static void pointer_move(out *o, double x, double y)
{
	if (!o) return;
	layout L;
	int s = o->scale < 1 ? 1 : o->scale;
	compute_layout(&L, o->w, o->h, s);
	int bx = (int)(x * s), by = (int)(y * s);
	if (method == M_PATTERN) {
		if (!pat_drag) return;
		pat_hit(&L, bx, by);
		mark_keys();
		return;
	}
	if (pressed_key < 0) return;
	int k = method == M_PASSWORD ? kb_at(&L, bx, by) : key_at(&L, bx, by);
	if (k != pressed_key) { mark_key(pressed_key); pressed_key = -1; }
}

static void pointer_up(void)
{
	if (method == M_PATTERN) {
		if (!pat_drag) return;
		pat_drag = 0;
		submit(4);
		if (status == ST_SHORT) { explicit_bzero(pin, sizeof pin); npin = 0; }
		mark_status();
		mark_keys();
		return;
	}
	int k = pressed_key;
	pressed_key = -1;
	if (k < 0) return;
	if (method == M_PASSWORD) {
		out *o = ptr_last ? ptr_last : outs;
		if (!o) return;
		layout L;
		int s = o->scale < 1 ? 1 : o->scale;
		compute_layout(&L, o->w, o->h, s);
		kbkey kk[KB_MAX];
		int n = kb_keys(&L, kk);
		mark_keys();
		if (k < n) kb_input(kk[k].code, NULL);
		return;
	}
	mark_key(k); press_key(k);
}

static out *touch_out;
static void t_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)serial; (void)time;
	if (touch_id >= 0) return;            /* one finger at a time */
	touch_id = id;
	touch_out = out_of(s);
	pointer_down(touch_out, wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void t_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
	(void)d; (void)t; (void)serial; (void)time;
	if (id != touch_id) return;
	touch_id = -1;
	pointer_up();
}
static void t_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)time;
	if (id == touch_id) pointer_move(touch_out, wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void t_frame(void *d, struct wl_touch *t) { (void)d; (void)t; }
static void t_cancel(void *d, struct wl_touch *t)
{
	(void)d; (void)t;
	touch_id = -1;
	if (pressed_key >= 0) mark_key(pressed_key);
	pressed_key = -1;
	if (pat_drag) { pat_drag = 0; explicit_bzero(pin, sizeof pin); npin = 0; mark_keys(); }
}
static void t_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) { (void)d; (void)t; (void)id; (void)a; (void)b; }
static void t_orient(void *d, struct wl_touch *t, int32_t id, wl_fixed_t o) { (void)d; (void)t; (void)id; (void)o; }
static const struct wl_touch_listener touch_l = { t_down, t_up, t_motion, t_frame, t_cancel, t_shape, t_orient };

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{
	(void)d;
	wl_pointer_set_cursor(p, serial, NULL, 0, 0);
	ptr_out = out_of(s);
	ptr_x = wl_fixed_to_double(x); ptr_y = wl_fixed_to_double(y);
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
	(void)d; (void)p; (void)serial; (void)s;
	if (ptr_down && pressed_key >= 0) { mark_key(pressed_key); pressed_key = -1; }
	ptr_down = 0;
}
static void p_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)p; (void)time;
	ptr_x = wl_fixed_to_double(x); ptr_y = wl_fixed_to_double(y);
	if (ptr_down) pointer_move(ptr_out, ptr_x, ptr_y);
}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
	(void)d; (void)p; (void)serial; (void)time;
	if (button != 0x110) return;           /* BTN_LEFT */
	if (state == WL_POINTER_BUTTON_STATE_PRESSED) { ptr_down = 1; pointer_down(ptr_out, ptr_x, ptr_y); }
	else if (ptr_down) { ptr_down = 0; pointer_up(); }
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_l = { .enter = p_enter, .leave = p_leave, .motion = p_motion,
	.button = p_button, .axis = p_axis, .frame = p_frame, .axis_source = p_axis_source, .axis_stop = p_axis_stop,
	.axis_discrete = p_axis_discrete };

static struct xkb_context *xctx;
static struct xkb_keymap *xkeymap;
static struct xkb_state *xstate;

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t size)
{
	(void)d; (void)k;
	if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char *m = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED) return;
	if (!xctx) xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *km = xctx ? xkb_keymap_new_from_buffer(xctx, m, strnlen(m, size), XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
	munmap(m, size);
	DBG("keymap %u bytes: %s\n", size, km ? "ok" : "FAILED");
	if (!km) return;
	if (xstate) xkb_state_unref(xstate);
	if (xkeymap) xkb_keymap_unref(xkeymap);
	xkeymap = km;
	xstate = xkb_state_new(km);
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *su, struct wl_array *keys) { (void)d; (void)k; (void)s; (void)su; (void)keys; DBG("keyboard enter\n"); }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *su) { (void)d; (void)k; (void)s; (void)su; }
static void k_key(void *d, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
	(void)d; (void)kb; (void)serial; (void)time;
	DBG("key %u state %u%s\n", key, state, xstate ? "" : " (no keymap)");
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !xstate) return;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(xstate, key + 8);
	DBG("key %u sym %#x\n", key, sym);
	static const int digit_key[10] = { 10, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
	if (method == M_PASSWORD) {
		if (sym == XKB_KEY_BackSpace) kb_input(K_BKSP, NULL);
		else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) kb_input(K_OK, NULL);
		else if (sym == XKB_KEY_Escape) { last_input = now_ms(); clear_pin(); }
		else {
			char u[16];
			int n = xkb_state_key_get_utf8(xstate, key + 8, u, sizeof u);
			if (n > 0 && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) kb_input(0, u);
			explicit_bzero(u, sizeof u);
		}
		return;
	}
	if (method == M_PATTERN) {
		if (sym == XKB_KEY_Escape) { last_input = now_ms(); clear_pin(); }
		return;
	}
	if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9) press_key(digit_key[sym - XKB_KEY_0]);
	else if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9) press_key(digit_key[sym - XKB_KEY_KP_0]);
	else if (sym == XKB_KEY_BackSpace || sym == XKB_KEY_Delete || sym == XKB_KEY_KP_Delete) press_key(9);
	else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) press_key(11);
	else if (sym == XKB_KEY_Escape) { last_input = now_ms(); clear_pin(); }
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t g)
{
	(void)d; (void)k; (void)s;
	if (xstate) xkb_state_update_mask(xstate, dep, lat, lck, 0, 0, g);
}
static void k_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t de) { (void)d; (void)k; (void)r; (void)de; }
static const struct wl_keyboard_listener kb_l = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
	(void)d;
	DBG("seat caps %#x\n", caps);
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) { touch = wl_seat_get_touch(s); wl_touch_add_listener(touch, &touch_l, NULL); }
	else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch) { wl_touch_release(touch); touch = NULL; touch_id = -1; }
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_l, NULL); }
	else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) { wl_pointer_release(pointer); pointer = NULL; ptr_down = 0; }
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) { keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard, &kb_l, NULL); }
	else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) { wl_keyboard_release(keyboard); keyboard = NULL; }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

/* ================= outputs and the lock ================= */
static void o_geom(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp, const char *mk, const char *md, int32_t tr)
{ (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)mk; (void)md; (void)tr; }
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void o_scale(void *d, struct wl_output *wo, int32_t f)
{
	(void)wo;
	out *o = d;
	if (f < 1) f = 1;
	if (f != o->scale) { o->scale = f; glyph_flush(); mark_all_out(o); }
}
static const struct wl_output_listener out_l = { .geometry = o_geom, .mode = o_mode, .done = o_done, .scale = o_scale };

static void ls_configure(void *d, struct ext_session_lock_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	out *o = d;
	ext_session_lock_surface_v1_ack_configure(ls, serial);
	/* every configure gets a fresh commit, also with the same size: sway re-configures the lock surface when a
	 * powered-off output comes back and shows black until the surface commits again */
	o->w = w; o->h = h;
	mark_all_out(o);
	o->configured = 1;
	if (o->busy) {
		/* the old buffer has the wrong size: a new one is needed now */
		drop_buffer(o);
	}
	draw_out(o);
}
static const struct ext_session_lock_surface_v1_listener ls_l = { ls_configure };

static void make_lock_surface(out *o)
{
	if (!lock || o->ls) return;
	o->surf = wl_compositor_create_surface(comp);
	o->ls = ext_session_lock_v1_get_lock_surface(lock, o->surf, o->wo);
	ext_session_lock_surface_v1_add_listener(o->ls, &ls_l, o);
}

static void destroy_out(out *o)
{
	if (o->ls) ext_session_lock_surface_v1_destroy(o->ls);
	if (o->surf) wl_surface_destroy(o->surf);
	drop_buffer(o);
	if (o->wo) wl_output_release(o->wo);
	free(o);
}

static void lk_locked(void *d, struct ext_session_lock_v1 *l)
{
	(void)d; (void)l;
	locked = 1;
}

/* -f: tell the parent once the session is locked AND every output has the lock's first frame committed,
 * so a screen turned on (or a resume) right after can only show the lock */
static void maybe_notify(void)
{
	if (notify_fd < 0 || !locked) return;
	for (out *o = outs; o; o = o->next) if (o->ls && !o->drawn) return;
	wl_display_roundtrip(dpy);
	(void)!write(notify_fd, "L", 1);
	close(notify_fd);
	notify_fd = -1;
}
static void lk_finished(void *d, struct ext_session_lock_v1 *l)
{
	(void)d; (void)l;
	lock_finished = 1;
}
static const struct ext_session_lock_v1_listener lock_l = { lk_locked, lk_finished };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d;
	if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name) && !seat) {
		seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5);
		wl_seat_add_listener(seat, &seat_l, NULL);
	} else if (!strcmp(iface, ext_session_lock_manager_v1_interface.name))
		lockmgr = wl_registry_bind(r, name, &ext_session_lock_manager_v1_interface, 1);
	else if (!strcmp(iface, wl_output_interface.name) && ver >= 3) {
		out *o = calloc(1, sizeof *o);
		if (!o) return;
		o->name = name;
		o->scale = 1;
		o->wo = wl_registry_bind(r, name, &wl_output_interface, 3);
		wl_output_add_listener(o->wo, &out_l, o);
		o->next = outs;
		outs = o;
		make_lock_surface(o);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
	(void)d; (void)r;
	for (out **pp = &outs; *pp; pp = &(*pp)->next)
		if ((*pp)->name == name) {
			out *o = *pp;
			*pp = o->next;
			for (int i = 0; i < ndirty; i++) if (dirty_o[i] == o) { dirty_o[i] = dirty_o[--ndirty]; dirty_r[i] = dirty_r[ndirty]; }
			if (touch_out == o) touch_out = NULL;
			if (ptr_out == o) ptr_out = NULL;
			destroy_out(o);
			return;
		}
}
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

/* ================= configuration ================= */
static void trim(char *s)
{
	char *p = s;
	while (*p && isspace((unsigned char)*p)) p++;
	if (p != s) memmove(s, p, strlen(p) + 1);
	size_t n = strlen(s);
	while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

/* key=value files: ~/.config/milux/home.conf (wallpaper, clock) and /etc/milux/greeter.conf */
static void read_conf(const char *path, void (*fn)(const char *, const char *))
{
	FILE *f = fopen(path, "re");
	if (!f) return;
	char line[1024];
	while (fgets(line, sizeof line, f)) {
		trim(line);
		if (!line[0] || line[0] == '#') continue;
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = line, *v = eq + 1;
		trim(k); trim(v);
		fn(k, v);
	}
	fclose(f);
}

static void theme_load(void)
{
	char p[PATH_MAX + 16], sch[16] = "dark", l[128], k[64];
	if (!confdir[0]) return;
	snprintf(p, sizeof p, "%s/scheme", confdir);
	FILE *f = fopen(p, "re");
	if (f) { if (!fgets(sch, sizeof sch, f)) snprintf(sch, sizeof sch, "dark"); fclose(f); }
	int light = !strncmp(sch, "light", 5), ok = 0;
	snprintf(p, sizeof p, "%s/palette", confdir);
	if (!(f = fopen(p, "re"))) return;
	while (fgets(l, sizeof l, f)) {
		unsigned v;
		if (!strncmp(l, "scheme=", 7)) ok = !strncmp(l + 7, "light", 5) == light;
		if (!ok || sscanf(l, "%63[a-z_]=%x", k, &v) != 2) continue;
		if (!strcmp(k, "surface")) pal.surface = v;
		else if (!strcmp(k, "surface_container_high")) pal.key = v;
		else if (!strcmp(k, "on_surface")) pal.on_surface = v;
		else if (!strcmp(k, "on_surface_variant")) pal.on_variant = v;
		else if (!strcmp(k, "primary")) pal.primary = v;
		else if (!strcmp(k, "on_primary")) pal.on_primary = v;
		else if (!strcmp(k, "error")) pal.error = v;
	}
	fclose(f);
}

static void home_kv(const char *k, const char *v)
{
	if (!strcmp(k, "wallpaper")) snprintf(wallpaper, sizeof wallpaper, "%s", v);
	else if (!strcmp(k, "clock")) clock12 = atoi(v) == 12;
}

static void greeter_kv(const char *k, const char *v)
{
	if (!strcmp(k, "user") && *v) {
		snprintf(user, sizeof user, "%s", v);
	} else if (!strcmp(k, "session") && *v) snprintf(session_cmd, sizeof session_cmd, "%s", v);
	else if (!strcmp(k, "wallpaper")) snprintf(wallpaper, sizeof wallpaper, "%s", v);
	else if (!strcmp(k, "clock")) clock12 = atoi(v) == 12;
}

/* human users: uid 1000..59999 with a login shell; the configured one first */
static void find_users(void)
{
	struct passwd *pw;
	setpwent();
	while ((pw = getpwent()) && nusers < 8) {
		if (pw->pw_uid < 1000 || pw->pw_uid >= 60000) continue;
		if (!pw->pw_shell || strstr(pw->pw_shell, "nologin") || strstr(pw->pw_shell, "false")) continue;
		snprintf(users[nusers++], sizeof users[0], "%s", pw->pw_name);
	}
	endpwent();
	cur_user = 0;
	if (user[0]) {
		for (int i = 0; i < nusers; i++) if (!strcmp(users[i], user)) cur_user = i;
		int found = 0;
		for (int i = 0; i < nusers; i++) if (!strcmp(users[i], user)) found = 1;
		if (!found && nusers < 8) { snprintf(users[nusers], sizeof users[0], "%s", user); cur_user = nusers++; }
	} else if (nusers) snprintf(user, sizeof user, "%s", users[0]);
}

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

static void idle_action(void)
{
	const char *cmd = getenv("MILUX_LOCK_IDLE_CMD");
	if (!cmd || !*cmd) return;
	pid_t p = fork();
	if (p == 0) {                     /* double fork: no zombie, no waiting */
		setsid();
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		if (fork() == 0) {
			execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if (p > 0) waitpid(p, NULL, 0);
}

static void usage(void)
{
	puts("usage: milux-lock [-f]      lock the session until the PIN is entered (-f: return once locked)\n"
	     "       milux-lock --greeter greetd greeter (" GREETER_CONF ": user=, session=, wallpaper=, clock=)\n"
	     "       milux-lock --preview N  show the lock screen for N s (1-60) and unlock by itself (layout tests)\n"
	     "SIGTERM/SIGINT/SIGUSR2 unlock and exit (milux-lockctl unlock-remote). SIGUSR1 clears the PIN field (sent on every screen-on). MILUX_LOCK_IDLE_CMD runs after 30 s untouched.");
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--greeter")) greeter = 1;
		else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--daemonize")) daemonize = 1;
		else if (!strcmp(argv[i], "--preview") && i + 1 < argc) { preview = atoi(argv[++i]); if (preview < 1 || preview > 60) preview = 5; }
		else if (!strcmp(argv[i], "--version")) { puts("milux-lock " VERSION); return 0; }
		else { usage(); return !strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ? 0 : 2; }
	}
	dbg = getenv("MILUX_LOCK_DEBUG") != NULL;
	openlog("milux-lock", LOG_PID, LOG_USER);
	const char *rd = getenv("XDG_RUNTIME_DIR");
	if (rd && *rd) snprintf(rundir, sizeof rundir, "%s", rd);

	if (greeter) {
		read_conf(GREETER_CONF, greeter_kv);
		find_users();
		if (!user[0]) { fprintf(stderr, "milux-lock: no user to log in\n"); return 1; }
	} else {
		struct passwd *pw = getpwuid(getuid());
		if (!pw) { fprintf(stderr, "milux-lock: who am I?\n"); return 1; }
		snprintf(user, sizeof user, "%s", pw->pw_name);
		char p[PATH_MAX];
		const char *xc = getenv("XDG_CONFIG_HOME");
		if (xc && *xc) snprintf(confdir, sizeof confdir, "%s/milux", xc);
		else snprintf(confdir, sizeof confdir, "%s/.config/milux", pw->pw_dir);
		snprintf(p, sizeof p, "%s/home.conf", confdir);
		read_conf(p, home_kv);
		theme_load();
	}
	if (!wallpaper[0] && access("/usr/share/milux/wallpapers/aurora-portrait.jpg", R_OK) == 0)
		snprintf(wallpaper, sizeof wallpaper, "/usr/share/milux/wallpapers/aurora-portrait.jpg");

	static const char *const fonts[] = {
		"/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
		"/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
		"/usr/share/fonts/dejavu/DejaVuSans.ttf",
		"/usr/share/fonts/TTF/DejaVuSans.ttf",
		NULL };
	static const char *const thin_fonts[] = {
		"/usr/share/fonts/Adwaita/AdwaitaSans-Light.ttf",
		"/usr/share/fonts/dejavu/DejaVuSans-ExtraLight.ttf",
		NULL };
	if (!load_font(&font, fonts)) { fprintf(stderr, "milux-lock: no usable TTF font\n"); return 1; }
	have_thin = load_font(&thin, thin_fonts);

	if (daemonize) {
		int p[2];
		if (pipe2(p, O_CLOEXEC) < 0) return 1;
		pid_t pid = fork();
		if (pid < 0) return 1;
		if (pid > 0) {
			close(p[1]);
			struct pollfd pf = { p[0], POLLIN, 0 };
			char c = 0;
			if (poll(&pf, 1, 4000) > 0 && read(p[0], &c, 1) == 1 && c == 'L') return 0;
			return 1;
		}
		close(p[0]);
		notify_fd = p[1];
		setsid();
		int nul = open("/dev/null", O_RDWR | O_CLOEXEC);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); if (nul > 2) close(nul); }
	}

	read_method();
	load_fails();
	last_input = now_ms();

	signal(SIGPIPE, SIG_IGN);
	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGUSR1); sigaddset(&ss, SIGUSR2); sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGHUP);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);

	dpy = wl_display_connect(NULL);
	if (!dpy) { fprintf(stderr, "milux-lock: cannot connect to Wayland\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !lockmgr) { fprintf(stderr, "milux-lock: compositor lacks ext-session-lock-v1\n"); return 1; }
	wl_display_roundtrip(dpy);                 /* output scales */
	lock = ext_session_lock_manager_v1_lock(lockmgr);
	ext_session_lock_v1_add_listener(lock, &lock_l, NULL);
	for (out *o = outs; o; o = o->next) make_lock_surface(o);
	wl_display_roundtrip(dpy);

	int ifd = confdir[0] ? inotify_init1(IN_CLOEXEC | IN_NONBLOCK) : -1;
	if (ifd >= 0) inotify_add_watch(ifd, confdir, IN_CLOSE_WRITE | IN_MOVED_TO);
	int clock_min = -1;
	if (preview) preview_until = now_ms() + preview * 1000LL;
	while (!quit) {
		if (preview && locked && now_ms() >= preview_until) { unlock_and_quit(); break; }
		if (lock_finished) {
			/* another locker, or the compositor refused: never leave a half-made lock behind */
			if (!locked) fprintf(stderr, "milux-lock: the session could not be locked (already locked?)\n");
			else fprintf(stderr, "milux-lock: the compositor ended the lock\n");
			return locked ? 0 : 1;
		}
		long long now = now_ms();
		time_t tnow = time(NULL);
		struct tm tm;
		localtime_r(&tnow, &tm);
		if (tm.tm_min != clock_min) {
			if (clock_min >= 0) mark_all();
			clock_min = tm.tm_min;
		}
		if (status == ST_LOCKOUT && lockout_until <= tnow) { status = ST_ENTER; mark_status(); mark_keys(); }
		int timeout = (60 - tm.tm_sec) * 1000;
		if (preview && timeout > 200) timeout = 200;
		if (status == ST_LOCKOUT) { timeout = 1000; mark_status(); }
		if (shake_start) {
			if (now - shake_start < 470) { timeout = 16; mark_status(); }
			else { shake_start = 0; mark_status(); }
		}
		if (getenv("MILUX_LOCK_IDLE_CMD") && last_input) {
			long long left = last_input + 30000 - now;
			if (left <= 0) { last_input = 0; idle_action(); }
			else if (left < timeout) timeout = (int)left;
		}
		draw_all();
		maybe_notify();
		input_watchdog();
		if (!greeter && locked && timeout > 1000) timeout = 1000;
		/* drop idle buffers (sway keeps its own copy of the last frame) */
		for (out *o = outs; o; o = o->next) {
			if (!o->buf || o->busy || o->dirty) continue;
			long long left = o->released_at + 1500 - now;
			if (left <= 0) drop_buffer(o);
			else if (left < timeout) timeout = (int)left;
		}
		for (out *o = outs; o; o = o->next) if (o->dirty && o->busy && timeout > 50) timeout = 50;

		while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		struct pollfd pf[4] = { { wl_display_get_fd(dpy), POLLIN, 0 }, { sfd, POLLIN, 0 }, { ifd, POLLIN, 0 }, { auth_fd, POLLIN, 0 } };
		int n = poll(pf, auth_fd >= 0 ? 4 : 3, timeout < 0 ? 0 : timeout);
		if (n > 0 && ifd >= 0 && (pf[2].revents & POLLIN)) {
			char eb[4096];
			while (read(ifd, eb, sizeof eb) > 0) ;
			theme_load(); bg_land = -1; mark_all();              /* scheme / palette changed */
		}
		if (n > 0 && (pf[0].revents & POLLIN)) wl_display_read_events(dpy);
		else wl_display_cancel_read(dpy);
		if (pf[0].revents & (POLLERR | POLLHUP)) { fprintf(stderr, "milux-lock: compositor connection lost\n"); return 1; }
		wl_display_dispatch_pending(dpy);
		if (n > 0 && (pf[1].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGUSR1) { last_input = now_ms(); clear_pin(); mark_all(); }
				else if (si.ssi_signo == SIGHUP) { glyph_flush(); bg_land = -1; mark_all(); }
				else if (greeter) quit = 1;             /* SIGTERM/SIGINT: the greeter just exits */
				else {
					/* SIGTERM/SIGINT/SIGUSR2 (milux-lockctl unlock-remote): unlock and exit cleanly. Only the
					 * user's own processes or root can signal us; physical access alone can't. */
					syslog(LOG_NOTICE, "unlocked by signal %d from pid %d uid %d", (int)si.ssi_signo, (int)si.ssi_pid, (int)si.ssi_uid);
					unlock_and_quit();
				}
			}
		}
		if (auth_fd >= 0 && n > 0 && (pf[3].revents & (POLLIN | POLLHUP))) auth_done();
	}
	wl_display_flush(dpy);
	return 0;
}
