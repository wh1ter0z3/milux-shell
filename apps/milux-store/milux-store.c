// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-store: the MiLux Store (Sxmo on sway, Xiaomi Mi Pad 1). Browse, search, install, open, remove and update
 * apps from Alpine edge, postmarketOS and the MiLux repository.
 *
 * Plain Wayland client like milux-settings: wl_shm + xdg-shell, no toolkit, no GL; text by stb_truetype, icons by
 * stb_image (Papirus SVGs are rendered once by rsvg-convert into ~/.cache/milux-store/). The buffer is dropped 2 s
 * after the last redraw, so the idle RSS stays a few MB.
 *
 * Packages: apk-polkit-rs (dev.Cogitri.apkPolkit2 on the system bus, started on demand by D-Bus activation;
 * its polkit rule lets wheel users of the local active session install, remove and upgrade without a password).
 * All calls are asynchronous (sd-bus, its fd in the poll loop): the UI never blocks. Installed packages are read
 * from apk's database directly (/lib/apk/db/installed).
 *
 * Apps: the curated list /usr/share/milux-store/apps.tsv (Featured, "Works on Mi Pad 1", the MiLux apps) and the
 * AppStream catalogue Alpine publishes (downloaded by apk-polkit-rs on every repository refresh into
 * /var/lib/swcatalog), condensed by milux-store-catalog into ~/.cache/milux-store/catalog.tsv in the background.
 *
 * Usage: milux-store [featured|categories|search|updates|app <pkgname>]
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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <systemd/sd-bus.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include <stb_image.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

#define VERSION "0.1"
#define APPS_TSV "/usr/share/milux-store/apps.tsv"
#define CATALOG_TOOL "/usr/libexec/milux-store-catalog"
#define APK_DB "/lib/apk/db/installed"
#define AP_DEST "dev.Cogitri.apkPolkit2"
#define AP_PATH "/dev/Cogitri/apkPolkit2"
#define AP_IFACE "dev.Cogitri.apkPolkit2"
static const char *sw_roots[] = { NULL /* ~/.cache/milux-store/swcatalog */, "/var/lib/swcatalog", "/usr/share/swcatalog", "/var/cache/swcatalog", NULL };
static char user_sw[PATH_MAX];

/* ---------- theme: the MiLux dark / light scheme and the Material 3 palette (as milux-settings) ---------- */
static struct { uint32_t bg, card, press, sep, text, dim, off, accent, onacc, scont, outline, side; int light; } th;
#define C_BG     th.bg
#define C_CARD   th.card
#define C_PRESS  th.press
#define C_ACCENT th.accent
#define C_TEXT   th.text
#define C_DIM    th.dim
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
		uint32_t o = 0;                      /* pressed: on-surface at 12 % over the card (M3 state layer) */
		for (int sh = 0; sh < 24; sh += 8) o |= (((th.card >> sh & 255) * 225 + (th.text >> sh & 255) * 30) / 255) << sh;
		th.press = o;
	}
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* ================= small helpers ================= */
static char cachedir[PATH_MAX], rundir[PATH_MAX];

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

static void human_bytes(unsigned long long b, char *out, size_t n)
{
	if (b >= 1000ULL * 1000 * 1000) snprintf(out, n, "%.1f GB", b / 1e9);
	else if (b >= 10ULL * 1000 * 1000) snprintf(out, n, "%.0f MB", b / 1e6);
	else if (b >= 1000ULL * 1000) snprintf(out, n, "%.1f MB", b / 1e6);
	else snprintf(out, n, "%llu kB", (b + 999) / 1000);
}

static time_t mtime_of(const char *p)
{
	struct stat sb;
	return stat(p, &sb) ? 0 : sb.st_mtime;
}

/* reads a whole file into a NUL-terminated malloc'd buffer */
static char *slurp(const char *p, size_t *len)
{
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return NULL;
	struct stat sb;
	if (fstat(fd, &sb) < 0 || sb.st_size > 64 << 20) { close(fd); return NULL; }
	char *b = malloc(sb.st_size + 1);
	size_t n = 0;
	while (b && n < (size_t)sb.st_size) {
		ssize_t r = read(fd, b + n, sb.st_size - n);
		if (r <= 0) break;
		n += r;
	}
	close(fd);
	if (!b) return NULL;
	b[n] = 0;
	if (len) *len = n;
	return b;
}

/* in place: \t \n \\ escapes of the catalogue */
static void unescape(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (*s == '\\' && s[1]) { s++; *o++ = *s == 't' ? '\t' : *s == 'n' ? '\n' : *s; }
		else *o++ = *s;
	}
	*o = 0;
}

static int split_tabs(char *line, char **f, int max)
{
	int n = 0;
	f[n++] = line;
	for (char *p = line; *p && n < max; p++) if (*p == '\t') { *p = 0; f[n++] = p + 1; }
	for (int i = n; i < max; i++) f[i] = "";
	return n;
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
static int configured, quit, activated;
static struct wl_buffer *buf;
static uint32_t *pix;
static size_t pixsize;
static int bufw, bufh, busy, frame_pending, dirty = 1;
static long long last_draw;
static unsigned frame_no;

/* ================= drawing primitives (device px, XRGB target) ================= */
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

static void round_rect(int x, int y, int w, int h, int r, uint32_t c, int a)
{
	if (r * 2 > h) r = h / 2;
	if (r * 2 > w) r = w / 2;
	if (r <= 0) { fill_rect(x, y, w, h, c, a); return; }
	fill_rect(x, y + r, w, h - 2 * r, c, a);
	fill_rect(x + r, y, w - 2 * r, r, c, a);
	fill_rect(x + r, y + h - r, w - 2 * r, r, c, a);
	for (int j = 0; j < r; j++)
		for (int i = 0; i < r; i++) {
			float dx = r - i - 0.5f, dy = r - j - 0.5f;
			float cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
			if (cov <= 0) continue;
			int aa = cov >= 1 ? a : (int)(cov * a);
			blend(x + i, y + j, c, aa);
			blend(x + w - 1 - i, y + j, c, aa);
			blend(x + i, y + h - 1 - j, c, aa);
			blend(x + w - 1 - i, y + h - 1 - j, c, aa);
		}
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
	float R = r + w;
	for (int y = (int)floorf(cy - R - 1); y <= (int)ceilf(cy + R + 1); y++)
		for (int x = (int)floorf(cx - R - 1); x <= (int)ceilf(cx + R + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			blend(x, y, c, covf(fabsf(sqrtf(dx * dx + dy * dy) - r) - w / 2, a));
		}
}

static float sd_rbox_d(float px, float py, float cx, float cy, float hw, float hh, float r)
{
	float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
	float ox = fmaxf(qx, 0), oy = fmaxf(qy, 0);
	return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
}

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

static void gc_clear(void)
{
	for (int i = 0; i < GC_N; i++) { free(gcache[i].bm); gcache[i].bm = NULL; gcache[i].used = 0; }
	gc_count = 0;
}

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
	if (gc_count > GC_N * 3 / 4) { gc_clear(); h = (key * 2654435761u) >> 21; }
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

/* text with its left edge at x and the middle of the cap height at cy; returns the width */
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
					uint32_t *d = &pix[yy * bufw];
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

/* word wrap (logical px): fn per line; returns the number of lines; at most maxl lines (the last one ellipsized) */
typedef void (*line_fn)(const char *, int, void *);
static int wrap_text(const char *s, int px, int maxw, int maxl, line_fn fn, void *ctx)
{
	char line[600], word[256];
	int n = 0;
	line[0] = 0;
	const char *p = s;
	while (*p) {
		if (*p == '\n') { if (fn && (!maxl || n < maxl)) fn(line, n, ctx); n++; line[0] = 0; p++; continue; }
		size_t wl = strcspn(p, " \n");
		snprintf(word, sizeof word, "%.*s", (int)(wl < sizeof word - 1 ? wl : sizeof word - 1), p);
		char cand[900];
		snprintf(cand, sizeof cand, "%s%s%s", line, line[0] ? " " : "", word);
		if (line[0] && text_width(cand, px) > maxw) {
			if (maxl && n == maxl - 1) {                /* the last allowed line: ellipsize the rest */
				char t[600];
				fit_text(cand, px, 0, maxw, t, sizeof t);
				if (fn) fn(t, n, ctx);
				return maxl;
			}
			if (fn && (!maxl || n < maxl)) fn(line, n, ctx);
			n++;
			snprintf(line, sizeof line, "%s", word);
		} else snprintf(line, sizeof line, "%s", cand);
		p += wl;
		while (*p == ' ') p++;
	}
	if (line[0]) { if (fn && (!maxl || n < maxl)) fn(line, n, ctx); n++; }
	return maxl && n > maxl ? maxl : n;
}

/* ================= jobs (async child processes) ================= */
typedef void (*job_cb)(int tag, int arg, int status, char *out);
typedef struct { pid_t pid; int fd, tag, arg; job_cb cb; char *out; size_t len, cap; } job;
#define NJOB 8
static job jobs[NJOB];
enum { T_NONE, T_RENDER, T_CATALOG };

static int job_running(int tag)
{
	for (int i = 0; i < NJOB; i++) if (jobs[i].pid > 0 && jobs[i].tag == tag) return 1;
	return 0;
}

static int spawn(job_cb cb, int tag, int arg, char *const argv[])
{
	int slot = -1;
	if (cb) {
		for (int i = 0; i < NJOB; i++) if (jobs[i].pid <= 0) { slot = i; break; }
		if (slot < 0) return 0;
	}
	int p[2] = { -1, -1 };
	if (cb && pipe2(p, O_CLOEXEC) < 0) return 0;
	pid_t pid = fork();
	if (pid < 0) { if (cb) { close(p[0]); close(p[1]); } return 0; }
	if (pid == 0) {
		sigset_t s;
		sigemptyset(&s);
		sigprocmask(SIG_SETMASK, &s, NULL);
		signal(SIGPIPE, SIG_DFL);
		setsid();
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0);
		dup2(cb ? p[1] : nul, 1);
		dup2(cb ? p[1] : nul, 2);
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

static int run_sh(job_cb cb, int tag, int arg, const char *script)
{
	char *argv[] = { "sh", "-c", (char *)script, NULL };
	return spawn(cb, tag, arg, argv);
}

static void job_read(job *j)
{
	for (;;) {
		if (j->cap - j->len < 1024 && j->cap < (1 << 18)) {
			char *n = realloc(j->out, j->cap * 2);
			if (n) { j->out = n; j->cap *= 2; }
		}
		size_t room = j->out ? j->cap - j->len - 1 : 0;
		char tmp[1024];
		ssize_t r = room ? read(j->fd, j->out + j->len, room) : read(j->fd, tmp, sizeof tmp);
		if (r > 0) { if (room) { j->len += r; j->out[j->len] = 0; } continue; }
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
			int status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
			char empty[1] = "";
			if (j.cb) j.cb(j.tag, j.arg, status, j.out ? j.out : empty);
			free(j.out);
			dirty = 1;
			break;
		}
	}
}

/* ================= icons ================= */
/* One cache for every icon (apps, categories), keyed by a theme icon name or an absolute PNG path. Theme names
 * resolve to Papirus first (the MiLux icon theme; its SVGs are rendered once by rsvg-convert into the cache dir),
 * then hicolor PNGs/SVGs and /usr/share/pixmaps. Pixels: straight ARGB, IC x IC, the content fitted into the square
 * at one visual size (as milux-home / milux-settings). Icons not drawn for a while are freed. */
#define IC 96
typedef struct { char key[176]; uint32_t *px; int st; unsigned used; } icent;   /* st: 0 unresolved, 1 ok, 2 rendering, 3 rendered, -1 none */
#define NIC 1024
static icent icache[NIC];
static int nic_used, nic_px;
static char rq_svg[16][PATH_MAX], rq_png[16][PATH_MAX];
static icent *rq_ent[16];
static int nrq, nrq_sub;                          /* queued; of them submitted to the running render job */

static uint32_t fnv32(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }

static uint32_t *icon_norm(const uint8_t *img, int w, int h)
{
	/* straight RGBA w x h -> IC x IC: bounding box of the content, fitted and centred, area-averaged */
	int x0 = w, y0 = h, x1 = -1, y1 = -1;
	double sum = 0;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
			if (img[(y * w + x) * 4 + 3] > 10) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
	if (x1 < 0) return NULL;
	int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
	for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) sum += img[(y * w + x) * 4 + 3];
	float cov = (float)(sum / (255.0 * bw * bh)), f = cov > 0.785f ? sqrtf(0.785f / cov) : 1;
	if (f < 0.90f) f = 0.90f;
	int box = (int)(IC * f + 0.5f), dw = box, dh = box;
	if (bw > bh) dh = bh * box / bw; else if (bh > bw) dw = bw * box / bh;
	if (dw < 1) dw = 1;
	if (dh < 1) dh = 1;
	uint32_t *o = calloc(IC * IC, 4);
	if (!o) return NULL;
	int ox = (IC - dw) / 2, oy = (IC - dh) / 2;
	for (int y = 0; y < dh; y++)
		for (int x = 0; x < dw; x++) {
			/* source footprint (fractional when upscaling a 64 px icon: nearest of the bilinear 4) */
			float fx0 = x0 + (float)x * bw / dw, fx1 = x0 + (float)(x + 1) * bw / dw;
			float fy0 = y0 + (float)y * bh / dh, fy1 = y0 + (float)(y + 1) * bh / dh;
			int sx0 = (int)fx0, sx1 = (int)ceilf(fx1), sy0 = (int)fy0, sy1 = (int)ceilf(fy1);
			if (sx1 <= sx0) sx1 = sx0 + 1;
			if (sy1 <= sy0) sy1 = sy0 + 1;
			unsigned a = 0, r = 0, g = 0, b = 0, n = 0;
			for (int yy = sy0; yy < sy1 && yy < h; yy++)
				for (int xx = sx0; xx < sx1 && xx < w; xx++) {
					const uint8_t *q = img + (yy * w + xx) * 4;
					a += q[3]; r += q[0] * q[3]; g += q[1] * q[3]; b += q[2] * q[3]; n++;
				}
			if (!a || !n) continue;
			o[(oy + y) * IC + ox + x] = (uint32_t)(a / n) << 24 | (r / a) << 16 | (g / a) << 8 | b / a;
		}
	return o;
}

static int icon_load_png(icent *e, const char *path)
{
	int w, h, n;
	uint8_t *img = stbi_load(path, &w, &h, &n, 4);
	if (!img) return 0;
	if (w > 0 && h > 0 && w <= 1024 && h <= 1024) e->px = icon_norm(img, w, h);
	stbi_image_free(img);
	if (!e->px) return 0;
	e->st = 1;
	nic_px++;
	return 1;
}

static void render_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)arg; (void)status; (void)out;
	for (int i = 0; i < nrq_sub && i < nrq; i++) if (rq_ent[i] && rq_ent[i]->st == 2) rq_ent[i]->st = 3;
	int k = 0;                                         /* the ones queued while it ran: next job */
	for (int i = nrq_sub; i < nrq; i++, k++) {
		memmove(rq_svg[k], rq_svg[i], PATH_MAX); memmove(rq_png[k], rq_png[i], PATH_MAX); rq_ent[k] = rq_ent[i];
	}
	nrq = k; nrq_sub = 0;
	dirty = 1;
}

static void render_kick(void)
{
	if (!nrq || job_running(T_RENDER)) return;
	static char script[16 * (3 * PATH_MAX + 80)];
	size_t len = 0;
	int i;
	for (i = 0; i < nrq && len < sizeof script - 3 * PATH_MAX - 100; i++)
		len += snprintf(script + len, sizeof script - len, "rsvg-convert -w %d -h %d -o '%s.tmp' '%s' && mv '%s.tmp' '%s'; ",
			IC, IC, rq_png[i], rq_svg[i], rq_png[i], rq_png[i]);
	nrq_sub = i;
	if (!run_sh(render_done, T_RENDER, 0, script)) render_done(0, 0, 1, NULL);
}

static void icon_resolve(icent *e)
{
	char p[PATH_MAX], cpng[PATH_MAX];
	const char *k = e->key;
	if (k[0] == '/') { if (!icon_load_png(e, k)) e->st = -1; return; }
	if (strchr(k, '/') || strchr(k, '\'')) { e->st = -1; return; }
	snprintf(cpng, sizeof cpng, "%s/ic-%s-%d.png", cachedir, k, IC);
	if (icon_load_png(e, cpng)) return;
	if (e->st == 3) { e->st = -1; return; }              /* rendered, still nothing */
	static const char *const pap[] = { "apps", "categories", "devices", "places", "mimetypes", NULL };
	for (int i = 0; pap[i]; i++) {
		snprintf(p, sizeof p, "/usr/share/icons/Papirus/64x64/%s/%s.svg", pap[i], k);
		if (access(p, R_OK)) continue;
		if (nrq >= 16) return;                            /* queue full: retried on a later frame */
		snprintf(rq_svg[nrq], PATH_MAX, "%s", p);
		snprintf(rq_png[nrq], PATH_MAX, "%s", cpng);
		rq_ent[nrq++] = e;
		e->st = 2;
		return;
	}
	static const char *const sizes[] = { "128x128", "96x96", "64x64", "256x256", "48x48", NULL };
	for (int i = 0; sizes[i]; i++) {
		snprintf(p, sizeof p, "/usr/share/icons/hicolor/%s/apps/%s.png", sizes[i], k);
		if (icon_load_png(e, p)) return;
	}
	snprintf(p, sizeof p, "/usr/share/pixmaps/%s.png", k);
	if (icon_load_png(e, p)) return;
	snprintf(p, sizeof p, "/usr/share/icons/hicolor/scalable/apps/%s.svg", k);
	if (!access(p, R_OK) && nrq < 16) {
		snprintf(rq_svg[nrq], PATH_MAX, "%s", p);
		snprintf(rq_png[nrq], PATH_MAX, "%s", cpng);
		rq_ent[nrq++] = e;
		e->st = 2;
		return;
	}
	e->st = -1;
}

static void icon_wipe(void)
{
	for (int i = 0; i < NIC; i++) { free(icache[i].px); icache[i].px = NULL; icache[i].key[0] = 0; icache[i].st = 0; }
	nic_used = nic_px = 0;
	nrq = nrq_sub = 0;
}

static icent *icon_get(const char *key)
{
	if (!key || !key[0]) return NULL;
	if (nic_used > NIC * 3 / 4 && !job_running(T_RENDER)) icon_wipe();
	uint32_t h = fnv32(key) & (NIC - 1);
	for (int n = 0; n < NIC; n++, h = (h + 1) & (NIC - 1)) {
		icent *e = &icache[h];
		if (!e->key[0]) {
			snprintf(e->key, sizeof e->key, "%s", key);
			e->st = 0; e->px = NULL;
			nic_used++;
			break;
		}
		if (!strcmp(e->key, key)) break;
	}
	icent *e = &icache[h];
	if (strcmp(e->key, key)) return NULL;
	if (e->st == 0 || e->st == 3) icon_resolve(e);
	e->used = frame_no;
	return e;
}

/* frees the pixels of icons not drawn in the last frames once many are loaded */
static void icon_trim(void)
{
	if (nic_px <= 80) return;
	for (int i = 0; i < NIC; i++)
		if (icache[i].px && frame_no - icache[i].used > 4) { free(icache[i].px); icache[i].px = NULL; icache[i].st = 0; nic_px--; }
}

static void draw_icon_px(const uint32_t *px, float cx, float cy, float s)
{
	int sz = (int)s, x0 = (int)(cx - s / 2), y0 = (int)(cy - s / 2);
	for (int j = 0; j < sz; j++) {
		int yy = y0 + j;
		if (yy < cy0 || yy >= cy1) continue;
		int sy = j * IC / sz, sy2 = (j * IC + IC / 2) / sz;
		if (sy2 >= IC) sy2 = IC - 1;
		for (int i = 0; i < sz; i++) {
			int xx = x0 + i;
			if (xx < cx0 || xx >= cx1) continue;
			int sx = i * IC / sz, sx2 = (i * IC + IC / 2) / sz;
			if (sx2 >= IC) sx2 = IC - 1;
			uint32_t q[4] = { px[sy * IC + sx], px[sy * IC + sx2], px[sy2 * IC + sx], px[sy2 * IC + sx2] };
			int a = 0, r = 0, g = 0, b = 0;
			for (int k = 0; k < 4; k++) { int qa = q[k] >> 24; a += qa; r += (q[k] >> 16 & 255) * qa; g += (q[k] >> 8 & 255) * qa; b += (q[k] & 255) * qa; }
			if (!a) continue;
			px_over(&pix[yy * bufw + xx], (uint32_t)(r / a) << 16 | (g / a) << 8 | b / a, a / 4);
		}
	}
}

/* ================= apps ================= */
enum { F_FEAT = 1, F_MIPAD = 2, F_MILUX = 4, F_UNAVAIL = 8, F_CATALOG = 16, F_BUILD = 32, F_TOUCH = 64 };
/* touch friendly: the catalogue's touch flag (declared in AppStream, or built on libadwaita / Kirigami), or tested on the tablet */
#define TOUCH(a) (((a)->flags & (F_TOUCH | F_MIPAD)) != 0)
#define CAT_HEADER "#milux-store-catalog 2\n"
typedef struct {
	char *pkg, *name, *summary, *cats, *icon, *stock, *origin, *home, *desc, *desk, *id;
	int flags;
	const char *ver;               /* installed version, NULL if not installed */
} app;
static app *apps;
static int napps, capps;
static char *cur_buf, *cat_buf;
static char catalog_path[PATH_MAX];
static time_t catalog_mtime;
static int cat_stale;              /* the cache is in an older format (no touch flags): rebuilt on the next check */

/* installed packages: name -> version, from apk's database */
#define NINST 8192
static char *inst_name[NINST], *inst_ver[NINST];
static int ninst;
static time_t db_mtime;

static const char *inst_lookup(const char *name)
{
	uint32_t h = fnv32(name) & (NINST - 1);
	for (int n = 0; n < NINST && inst_name[h]; n++, h = (h + 1) & (NINST - 1))
		if (!strcmp(inst_name[h], name)) return inst_ver[h];
	return NULL;
}

static void db_read(void)
{
	FILE *f = fopen(APK_DB, "re");
	if (!f) return;
	for (int i = 0; i < NINST; i++) { free(inst_name[i]); inst_name[i] = NULL; inst_ver[i] = NULL; }
	ninst = 0;
	char line[1024], name[256] = "";
	while (fgets(line, sizeof line, f)) {
		if (line[0] == 'P' && line[1] == ':') { line[strcspn(line, "\n")] = 0; snprintf(name, sizeof name, "%s", line + 2); }
		else if (line[0] == 'V' && line[1] == ':' && name[0] && ninst < NINST * 3 / 4) {
			line[strcspn(line, "\n")] = 0;
			size_t nl = strlen(name), vl = strlen(line + 2);
			char *s = malloc(nl + vl + 2);
			if (!s) break;
			memcpy(s, name, nl + 1);
			memcpy(s + nl + 1, line + 2, vl + 1);
			uint32_t h = fnv32(name) & (NINST - 1);
			while (inst_name[h]) h = (h + 1) & (NINST - 1);
			inst_name[h] = s; inst_ver[h] = s + nl + 1;
			ninst++;
			name[0] = 0;
		}
	}
	fclose(f);
	db_mtime = mtime_of(APK_DB);
	for (int i = 0; i < napps; i++) apps[i].ver = inst_lookup(apps[i].pkg);
}

static app *find_app(const char *pkg)
{
	for (int i = 0; i < napps; i++) if (!strcmp(apps[i].pkg, pkg)) return &apps[i];
	return NULL;
}

static app *add_app(void)
{
	if (napps == capps) {
		int nc = capps ? capps * 2 : 256;
		app *n = realloc(apps, nc * sizeof *apps);
		if (!n) return NULL;
		apps = n; capps = nc;
	}
	app *a = &apps[napps++];
	memset(a, 0, sizeof *a);
	return a;
}

static char empty_str[1];

static void apps_load(void)
{
	napps = 0;
	free(cur_buf); free(cat_buf);
	cur_buf = slurp(APPS_TSV, NULL);
	cat_buf = slurp(catalog_path, NULL);
	catalog_mtime = mtime_of(catalog_path);
	cat_stale = cat_buf && strncmp(cat_buf, CAT_HEADER, strlen(CAT_HEADER));
	char *f[11];
	for (char *l = cur_buf; l && *l; ) {                     /* curated: pkg name summary cats icon flags desktop desc */
		char *e = strchr(l, '\n');
		if (e) *e = 0;
		if (l[0] && l[0] != '#' && split_tabs(l, f, 8) >= 6) {
			app *a = add_app();
			if (!a) break;
			a->pkg = f[0]; a->name = f[1]; a->summary = f[2]; a->cats = f[3]; a->icon = empty_str; a->stock = f[4];
			a->desk = f[6]; a->desc = f[7]; a->origin = a->home = a->id = empty_str;
			for (char *c = f[5]; *c; c++)
				a->flags |= *c == 'F' ? F_FEAT : *c == 'M' ? F_MIPAD : *c == 'X' ? F_MILUX : *c == 'U' ? F_UNAVAIL : *c == 'B' ? F_BUILD : 0;
		}
		l = e ? e + 1 : NULL;
	}
	for (char *l = cat_buf; l && *l; ) {                     /* catalogue: id pkg name summary cats icon stock origin home desc touch */
		char *e = strchr(l, '\n');
		if (e) *e = 0;
		if (l[0] && l[0] != '#' && split_tabs(l, f, 11) >= 8) {
			for (int i = 0; i < 10; i++) unescape(f[i]);
			int touch = f[10][0] == '1' ? F_TOUCH : 0;
			app *a = find_app(f[1]);
			if (a) {                                         /* curated: fill what the list leaves out */
				a->flags |= F_CATALOG | touch;
				if (!a->desc[0]) a->desc = f[9];
				if (!a->home[0]) a->home = f[8];
				if (!a->icon[0]) a->icon = f[5];
				if (!a->origin[0]) a->origin = f[7];
				if (!a->id[0]) a->id = f[0];
				if (!a->stock[0]) a->stock = f[6];
			} else if ((a = add_app())) {
				a->id = f[0]; a->pkg = f[1]; a->name = f[2]; a->summary = f[3]; a->cats = f[4]; a->icon = f[5];
				a->stock = f[6]; a->origin = f[7]; a->home = f[8]; a->desc = f[9]; a->desk = empty_str; a->flags = F_CATALOG | touch;
			}
		}
		l = e ? e + 1 : NULL;
	}
	for (int i = 0; i < napps; i++) apps[i].ver = inst_lookup(apps[i].pkg);
}

static icent *app_icon(const app *a)
{
	icent *e = a->stock[0] ? icon_get(a->stock) : NULL;
	if ((!e || e->st == -1) && a->icon[0]) e = icon_get(a->icon);
	return e;
}

/* the .desktop file Open starts, NULL if there is none */
static const char *app_desktop(const app *a)
{
	static char p[PATH_MAX];
	const char *ids[3] = { a->desk, a->id, a->pkg };
	for (int i = 0; i < 3; i++) {
		if (!ids[i] || !ids[i][0]) continue;
		size_t l = strlen(ids[i]);
		snprintf(p, sizeof p, "/usr/share/applications/%s%s", ids[i], l > 8 && !strcmp(ids[i] + l - 8, ".desktop") ? "" : ".desktop");
		if (!access(p, R_OK)) return p;
	}
	return NULL;
}

static const char *repo_name(const app *a)
{
	if (a->flags & F_MILUX) return "MiLux";
	if (a->flags & F_BUILD) return "MiLux (a build with Mi Pad 1 changes)";
	if (!strncmp(a->origin, "alpinelinux-edge-", 17)) {
		static char b[64];
		snprintf(b, sizeof b, "Alpine Linux edge (%s)", a->origin + 17);
		return b;
	}
	return "Alpine Linux / postmarketOS";
}

/* categories (AppStream main categories) */
static const struct { const char *key, *label, *icon; } cats[] = {
	{ "AudioVideo", "Audio & video", "applications-multimedia" }, { "Graphics", "Graphics & photos", "applications-graphics" },
	{ "Network", "Internet", "applications-internet" }, { "Office", "Office & reading", "applications-office" },
	{ "Education", "Education", "applications-education" }, { "Game", "Games", "applications-games" },
	{ "Science", "Science", "applications-science" }, { "Development", "Development", "applications-development" },
	{ "Utility", "Utilities", "applications-utilities" }, { "System", "System", "applications-system" },
};
#define NCATS ((int)(sizeof cats / sizeof cats[0]))

static int in_cat(const app *a, int c)
{
	char k[48];
	snprintf(k, sizeof k, ";%s;", cats[c].key);
	if (strstr(a->cats, k)) return 1;
	/* "Audio" / "Video" alone count as Audio & video */
	return c == 0 && (strstr(a->cats, ";Audio;") || strstr(a->cats, ";Video;"));
}

/* ================= package backend: apk-polkit-rs over D-Bus ================= */
static sd_bus *bus;
enum { OP_NONE, OP_INSTALL, OP_REMOVE, OP_UPGRADE, OP_REFRESH };
static struct { int kind; char pkg[96], label[128]; long long t0; } op;
static char op_err[320], op_err_pkg[96], op_msg[200];
static struct { char pkg[96]; int busy, have, state; char ver[64], lic[120], url[200], desc[400], err[200]; unsigned long long size, isize; } det;
typedef struct { char name[80], old[48], neu[48]; int state; unsigned long long size; } upd;
static struct { upd *u; int n, have, busy; time_t when; char err[240]; } ups;
static int upd_confirm, rm_confirm;
static void catalog_check(void);
static void catalog_fetch(void);

static int bus_ok(void)
{
	if (bus) return 1;
	if (sd_bus_open_system(&bus) < 0) { bus = NULL; return 0; }
	return 1;
}

static void err_text(const sd_bus_error *e, char *out, size_t n)
{
	const char *m = e && e->message ? e->message : "";
	const char *nm = e && e->name ? e->name : "";
	if (strcasestr(nm, "ServiceUnknown") || strcasestr(nm, "NameHasNoOwner"))
		snprintf(out, n, "The package service (apk-polkit-rs) is not available.");
	else if (strcasestr(nm, "Auth") || strcasestr(m, "authoriz") || strcasestr(m, "polkit") || strcasestr(nm, "AccessDenied"))
		snprintf(out, n, "Not allowed: only the tablet's owner (wheel group), in the session on the screen, can change apps.");
	else if (strcasestr(nm, "NoReply") || strcasestr(nm, "Timeout"))
		snprintf(out, n, "The package service did not answer in time.");
	else snprintf(out, n, "%s", m[0] ? m : nm[0] ? nm : "Failed");
	out[strcspn(out, "\n")] = 0;
}

/* calls a method; strv (NULL-terminated) and/or a u32 argument; async, cb(reply) */
static int ap_call(const char *method, sd_bus_message_handler_t cb, char **strv, int with_u, uint32_t u, uint64_t timeout_us)
{
	if (!bus_ok()) return -1;
	sd_bus_message *m = NULL;
	int r = sd_bus_message_new_method_call(bus, &m, AP_DEST, AP_PATH, AP_IFACE, method);
	if (r >= 0 && strv) r = sd_bus_message_append_strv(m, strv);
	if (r >= 0 && with_u) r = sd_bus_message_append(m, "u", u);
	if (r >= 0) r = sd_bus_call_async(bus, NULL, m, cb, NULL, timeout_us);
	sd_bus_message_unref(m);
	return r;
}

/* walks an aa{sv} reply: fn(key, type, string value, integer value) per entry, end(…) after each dict */
typedef void (*kv_fn)(const char *k, char t, const char *s, unsigned long long v, void *ctx);
static int read_dicts(sd_bus_message *m, kv_fn fn, void (*end)(void *), void *ctx)
{
	int r = sd_bus_message_enter_container(m, 'a', "a{sv}");
	if (r < 0) return r;
	while ((r = sd_bus_message_enter_container(m, 'a', "{sv}")) > 0) {
		while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
			const char *k = NULL, *contents = NULL;
			char type;
			if (sd_bus_message_read(m, "s", &k) < 0) return -1;
			if (sd_bus_message_peek_type(m, &type, &contents) < 0 || !contents) return -1;
			if (sd_bus_message_enter_container(m, 'v', contents) < 0) return -1;
			if (contents[0] == 's') { const char *s; sd_bus_message_read(m, "s", &s); fn(k, 's', s, 0, ctx); }
			else if (contents[0] == 't') { uint64_t v; sd_bus_message_read(m, "t", &v); fn(k, 't', NULL, v, ctx); }
			else if (contents[0] == 'u') { uint32_t v; sd_bus_message_read(m, "u", &v); fn(k, 'u', NULL, v, ctx); }
			else sd_bus_message_skip(m, contents);
			sd_bus_message_exit_container(m);
			sd_bus_message_exit_container(m);
		}
		sd_bus_message_exit_container(m);
		if (end) end(ctx);
	}
	sd_bus_message_exit_container(m);
	return 0;
}

/* --- package details (app page) --- */
static void det_kv(const char *k, char t, const char *s, unsigned long long v, void *ctx)
{
	(void)ctx; (void)t;
	if (!strcmp(k, "version")) snprintf(det.ver, sizeof det.ver, "%s", s);
	else if (!strcmp(k, "license")) snprintf(det.lic, sizeof det.lic, "%s", s);
	else if (!strcmp(k, "url")) snprintf(det.url, sizeof det.url, "%s", s);
	else if (!strcmp(k, "description")) snprintf(det.desc, sizeof det.desc, "%s", s);
	else if (!strcmp(k, "error")) snprintf(det.err, sizeof det.err, "%s", s);
	else if (!strcmp(k, "size")) det.size = v;
	else if (!strcmp(k, "installed_size")) det.isize = v;
	else if (!strcmp(k, "package_state")) det.state = (int)v;
}

static int det_reply(sd_bus_message *m, void *ud, sd_bus_error *e)
{
	(void)ud; (void)e;
	det.busy = 0;
	if (sd_bus_message_is_method_error(m, NULL)) err_text(sd_bus_message_get_error(m), det.err, sizeof det.err);
	else { read_dicts(m, det_kv, NULL, NULL); det.have = 1; }
	dirty = 1;
	return 0;
}

static void det_fetch(const char *pkg)
{
	memset(&det, 0, sizeof det);
	snprintf(det.pkg, sizeof det.pkg, "%s", pkg);
	char *v[] = { det.pkg, NULL };
	det.busy = ap_call("GetPackagesDetails", det_reply, v, 1, 0xff, 30 * 1000000ULL) >= 0;
	if (!det.busy) snprintf(det.err, sizeof det.err, "No system bus");
}

/* --- upgradable packages --- */
static upd cur_u;
static void upd_kv(const char *k, char t, const char *s, unsigned long long v, void *ctx)
{
	(void)ctx; (void)t;
	if (!strcmp(k, "name")) snprintf(cur_u.name, sizeof cur_u.name, "%s", s);
	else if (!strcmp(k, "version")) snprintf(cur_u.old, sizeof cur_u.old, "%s", s);
	else if (!strcmp(k, "staging_version")) snprintf(cur_u.neu, sizeof cur_u.neu, "%s", s);
	else if (!strcmp(k, "package_state")) cur_u.state = (int)v;
	else if (!strcmp(k, "size")) cur_u.size = v;
}
static void upd_end(void *ctx)
{
	(void)ctx;
	upd *n = realloc(ups.u, (ups.n + 1) * sizeof *ups.u);
	if (n) { ups.u = n; ups.u[ups.n++] = cur_u; }
	memset(&cur_u, 0, sizeof cur_u);
}

static int list_reply(sd_bus_message *m, void *ud, sd_bus_error *e)
{
	(void)ud; (void)e;
	ups.busy = 0;
	free(ups.u); ups.u = NULL; ups.n = 0;
	if (sd_bus_message_is_method_error(m, NULL)) err_text(sd_bus_message_get_error(m), ups.err, sizeof ups.err);
	else { memset(&cur_u, 0, sizeof cur_u); read_dicts(m, upd_kv, upd_end, NULL); ups.have = 1; ups.when = time(NULL); ups.err[0] = 0; }
	dirty = 1;
	return 0;
}

/* Version | PackageState | Size | StagingVersion */
static void list_upgrades(void)
{
	if (ups.busy) return;
	ups.busy = ap_call("ListUpgradablePackages", list_reply, NULL, 1, 4 | 16 | 32 | 64, 120 * 1000000ULL) >= 0;
	if (!ups.busy) snprintf(ups.err, sizeof ups.err, "No system bus");
}

static int n_upgradable(void)
{
	int n = 0;
	for (int i = 0; i < ups.n; i++) if (ups.u[i].state == 4 || ups.u[i].state == 6) n++;
	return n;
}

/* --- operations that change the system (one at a time) --- */
static int op_reply(sd_bus_message *m, void *ud, sd_bus_error *e)
{
	(void)ud; (void)e;
	int kind = op.kind;
	char pkg[96];
	snprintf(pkg, sizeof pkg, "%s", op.pkg);
	op.kind = OP_NONE;
	const sd_bus_error *be = sd_bus_message_is_method_error(m, NULL) ? sd_bus_message_get_error(m) : NULL;
	/* apk-polkit-rs 3.0.2 reports an index that did not change since the last refresh as an error */
	if (be && kind == OP_REFRESH && be->message && strstr(be->message, "unchanged")) be = NULL;
	if (be) {
		err_text(be, op_err, sizeof op_err);
		snprintf(op_err_pkg, sizeof op_err_pkg, "%s", kind == OP_INSTALL || kind == OP_REMOVE ? pkg : kind == OP_UPGRADE ? "@upgrade" : "@refresh");
	} else {
		op_err[0] = 0;
		app *a = find_app(pkg);
		if (kind == OP_INSTALL) snprintf(op_msg, sizeof op_msg, "%s is installed.", a ? a->name : pkg);
		else if (kind == OP_REMOVE) snprintf(op_msg, sizeof op_msg, "%s was removed.", a ? a->name : pkg);
		else if (kind == OP_UPGRADE) snprintf(op_msg, sizeof op_msg, "Updates installed. Some changes (kernel, graphics, the desktop) take effect after a restart.");
		else op_msg[0] = 0;
	}
	db_read();
	if (kind == OP_REFRESH) { if (time(NULL) - catalog_mtime > 12 * 3600) catalog_fetch(); else catalog_check(); }
	if (kind == OP_REFRESH || kind == OP_UPGRADE) list_upgrades();
	if ((kind == OP_INSTALL || kind == OP_REMOVE) && !strcmp(det.pkg, pkg)) det_fetch(pkg);
	if (kind == OP_INSTALL || kind == OP_REMOVE) ups.have = 0;      /* stale */
	dirty = 1;
	return 0;
}

static void op_start(int kind, const char *pkg, const char *label)
{
	if (op.kind) return;
	op_err[0] = 0; op_msg[0] = 0;
	char *one[] = { (char *)pkg, NULL };
	char **list = NULL;
	const char *method = kind == OP_INSTALL ? "AddPackages" : kind == OP_REMOVE ? "DeletePackages" : kind == OP_UPGRADE ? "UpgradePackages" : "UpdateRepositories";
	if (kind == OP_UPGRADE) {
		list = calloc(ups.n + 1, sizeof *list);
		int k = 0;
		for (int i = 0; list && i < ups.n; i++) if (ups.u[i].state == 4 || ups.u[i].state == 6) list[k++] = ups.u[i].name;
		if (!list || !k) { free(list); return; }
	}
	int r = ap_call(method, op_reply, kind == OP_REFRESH ? NULL : kind == OP_UPGRADE ? list : one, 0, 0, 7200 * 1000000ULL);
	free(list);
	if (r < 0) {
		snprintf(op_err, sizeof op_err, "Could not reach the package service (%s).", strerror(-r));
		snprintf(op_err_pkg, sizeof op_err_pkg, "%s", kind == OP_INSTALL || kind == OP_REMOVE ? pkg : kind == OP_UPGRADE ? "@upgrade" : "@refresh");
		return;
	}
	op.kind = kind;
	snprintf(op.pkg, sizeof op.pkg, "%s", pkg ? pkg : "");
	snprintf(op.label, sizeof op.label, "%s", label);
	op.t0 = now_ms();
	dirty = 1;
}

/* --- the catalogue cache --- */
static int cat_fetching;
static char cat_err[160];
static void catalog_done(int tag, int arg, int status, char *out)
{
	(void)tag; (void)out;
	if (status == 0) { apps_load(); cat_err[0] = 0; }
	else if (arg) snprintf(cat_err, sizeof cat_err, "The catalogue could not be downloaded; check the network and try again.");
	cat_fetching = 0;
	dirty = 1;
}

/* downloads Alpine's AppStream data as the user (into ~/.cache/milux-store/swcatalog), then condenses it */
static void catalog_fetch(void)
{
	if (job_running(T_CATALOG)) return;
	char script[3 * PATH_MAX + 200];
	snprintf(script, sizeof script, "nice -n 10 alpine-appstream-downloader '%s' >/dev/null 2>&1; "
		"ls '%s'/xml/*.xml.gz >/dev/null 2>&1 || exit 1; exec nice -n 10 " CATALOG_TOOL " '%s' '%s'", user_sw, user_sw, catalog_path, user_sw);
	cat_err[0] = 0;
	cat_fetching = run_sh(catalog_done, T_CATALOG, 1, script);
	dirty = 1;
}

static time_t sw_newest(void)
{
	time_t t = 0;
	for (int i = 0; sw_roots[i]; i++) {
		char d[PATH_MAX];
		snprintf(d, sizeof d, "%s/xml", sw_roots[i]);
		DIR *dir = opendir(d);
		struct dirent *de;
		while (dir && (de = readdir(dir))) {
			if (de->d_name[0] == '.') continue;
			char p[PATH_MAX];
			snprintf(p, sizeof p, "%s/%s", d, de->d_name);
			time_t m = mtime_of(p);
			if (m > t) t = m;
		}
		if (dir) closedir(dir);
	}
	/* the touch flags also come from the repository indexes: a refresh that changed them rebuilds the cache */
	DIR *dir = t ? opendir("/var/cache/apk") : NULL;
	struct dirent *de;
	while (dir && (de = readdir(dir))) {
		if (strncmp(de->d_name, "APKINDEX.", 9)) continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "/var/cache/apk/%s", de->d_name);
		time_t m = mtime_of(p);
		if (m > t) t = m;
	}
	if (dir) closedir(dir);
	return t;
}

static void catalog_check(void)
{
	time_t sw = sw_newest();
	if (!sw || job_running(T_CATALOG)) return;
	if (catalog_mtime && sw <= catalog_mtime && !cat_stale) return;
	char *argv[] = { CATALOG_TOOL, catalog_path, user_sw, NULL };
	spawn(catalog_done, T_CATALOG, 0, argv);
}

/* --- launching --- */
static void open_app(const app *a)
{
	const char *d = app_desktop(a);
	if (!d) return;
	char cmd[PATH_MAX + 64];
	if (in_path("milux-home")) snprintf(cmd, sizeof cmd, "exec milux-home --launch '%s'", d);
	else snprintf(cmd, sizeof cmd, "exec gtk-launch '%s'", strrchr(d, '/') + 1);
	char *argv[] = { "swaymsg", "-q", "--", cmd, NULL };
	spawn(NULL, 0, 0, argv);
}

/* ================= pages & rows ================= */
enum { PG_FEAT, PG_CATS, PG_SEARCH, PG_UPD, PG_CAT, PG_APP, PG_N };
static const char *const tab_label[4] = { "Featured", "Categories", "Search", "Updates" };
static int stack[8], depth;
static float sstk[8], scroll_y;
#define PAGE (stack[depth])
static int cur_cat;
static char cur_pkg[96];
static char q[96];
static int field_focus;
static int rail, CX0, CW, VH, PX0;
#define HDR 64
#define NAVH 80
#define RAILW 96
static struct { int on, push, from; long long t0; } nav;

enum { R_SECTION, R_NOTE, R_BUTTON, R_INFO, R_APP, R_CARDS, R_HERO, R_PROG, R_FIELD, R_CAT, R_UPD, R_DESC, R_MSG, R_CHIP };
enum { A_NONE, A_APP, A_CAT, A_INSTALL, A_REMOVE, A_RMYES, A_RMNO, A_OPEN, A_REFRESH, A_UPALL, A_UPYES, A_UPNO, A_FIELD, A_CLEAR, A_TAB, A_CATALOG, A_TOUCH };
static int touch_only;             /* the "Touch friendly" filter chip of Featured, Categories, a category and Search */
#define TOUCH_LABEL "Touch friendly"
#define shown(a) (!touch_only || TOUCH(a))
typedef struct {
	int type, act, arg, style, dis, on;
	app *a;
	const char *p;                 /* R_DESC: the text (app data, longer than s) */
	char t[128], s[320], v[128];
	int y, h, card, twoline;
} row;
#define MAXROWS 1000
static row rows[MAXROWS];
static int nrows, content_h, colx, colw;
#define ROW_R 18
#define ROW_GAP 4

/* card groups of the Featured page */
static app *grp[3][48];
static int ngrp[3];

static row *add(int type, int act, int arg, const char *t)
{
	if (nrows >= MAXROWS) return &rows[MAXROWS - 1];
	row *r = &rows[nrows++];
	memset(r, 0, sizeof *r);
	r->type = type; r->act = act; r->arg = arg;
	snprintf(r->t, sizeof r->t, "%s", t ? t : "");
	return r;
}
static void add_section(const char *t) { add(R_SECTION, 0, 0, t); }
static void add_note(const char *t) { if (t && t[0]) snprintf(add(R_NOTE, 0, 0, NULL)->s, sizeof rows[0].s, "%s", t); }
static void add_msg(const char *t, int err) { if (t && t[0]) { row *r = add(R_MSG, 0, 0, NULL); snprintf(r->s, sizeof r->s, "%s", t); r->style = err; } }
static void add_button(int act, int arg, const char *t, int style, int dis) { row *r = add(R_BUTTON, act, arg, t); r->style = style; r->dis = dis; }
static void add_info(const char *t, const char *v) { if (v && v[0]) snprintf(add(R_INFO, 0, 0, t)->v, sizeof rows[0].v, "%s", v); }
static void add_app_row(app *a) { row *r = add(R_APP, A_APP, 0, a->name); r->a = a; }
static void add_touch_chip(void) { add(R_CHIP, A_TOUCH, 0, TOUCH_LABEL)->on = touch_only; }
/* the filter chip's width (logical px): label, padding, and the check of the selected state */
static int chip_w(const char *t) { return text_width_b(t, 15, 1) + 2 * 16 + 22; }

static int is_card(int type) { return type == R_INFO || type == R_APP || type == R_CAT || type == R_UPD || type == R_FIELD || type == R_PROG; }
static int tappable(const row *r) { return !r->dis && (r->type == R_BUTTON || r->type == R_APP || r->type == R_CAT || r->type == R_FIELD || r->type == R_CARDS || r->type == R_CHIP); }

static int app_cmp(const void *x, const void *y)
{
	const app *a = *(app *const *)x, *b = *(app *const *)y;
	int fa = (a->flags & F_MIPAD) ? 2 : TOUCH(a), fb = (b->flags & F_MIPAD) ? 2 : TOUCH(b);    /* Mi Pad 1, then touch friendly */
	if (fa != fb) return fb - fa;
	return strcasecmp(a->name, b->name);
}

static void add_op_rows(int mine)
{
	if (op.kind && mine) {
		row *r = add(R_PROG, 0, 0, op.label);
		long long s = (now_ms() - op.t0) / 1000;
		snprintf(r->s, sizeof r->s, "%lld:%02lld", s / 60, s % 60);
	}
}

static void build_feat(void)
{
	ngrp[0] = ngrp[1] = ngrp[2] = 0;
	for (int i = 0; i < napps; i++) {
		app *a = &apps[i];
		int g = (a->flags & F_MILUX) ? 1 : (a->flags & F_FEAT) && (a->flags & F_MIPAD) ? 0 : (a->flags & F_FEAT) ? 2 : -1;
		if (g >= 0 && ngrp[g] < 48 && shown(a)) grp[g][ngrp[g]++] = a;
	}
	add_section(NULL);
	add_touch_chip();
	if (ngrp[0]) { add_section("Works well on the Mi Pad 1"); add(R_CARDS, A_APP, 0, NULL); }
	if (ngrp[2]) { add_section("More to try"); add(R_CARDS, A_APP, 2, NULL); }
	if (ngrp[1]) { add_section("MiLux apps"); add(R_CARDS, A_APP, 1, NULL); }
	add_section(NULL);
	if (!catalog_mtime) {
		add_note("The full catalogue of Alpine Linux apps (about 7 MB) is downloaded once and then with every check for updates.");
		add_button(A_CATALOG, 0, cat_fetching ? "Downloading the catalogue…" : "Download the catalogue", 1, cat_fetching);
		add_msg(cat_err, 1);
	} else {
		char t[240];
		int nt = 0;
		for (int i = 0; i < napps; i++) nt += TOUCH(&apps[i]);
		snprintf(t, sizeof t, "%d apps in the catalogue, %d of them touch friendly. \"Works on Mi Pad 1\": tested on the tablet with MiLux. "
			"\"Touch friendly\": made for touch screens by their developers.", napps, nt);
		add_note(t);
	}
}

static void build_cats(void)
{
	add_section(NULL);
	add_touch_chip();
	add_section(NULL);
	for (int c = 0; c < NCATS; c++) {
		int n = 0;
		for (int i = 0; i < napps; i++) if (in_cat(&apps[i], c) && !(apps[i].flags & F_UNAVAIL) && shown(&apps[i])) n++;
		row *r = add(R_CAT, A_CAT, c, cats[c].label);
		snprintf(r->v, sizeof r->v, "%d", n);
	}
	if (!catalog_mtime) add_note(cat_fetching ? "Downloading the catalogue…" : "Only the curated apps are listed until the catalogue is downloaded (on Featured).");
}

static void build_cat(void)
{
	static app *lst[2048];
	int n = 0;
	for (int i = 0; i < napps && n < 2048; i++) if (in_cat(&apps[i], cur_cat) && shown(&apps[i])) lst[n++] = &apps[i];
	qsort(lst, n, sizeof *lst, app_cmp);
	add_section(NULL);
	add_touch_chip();
	add_section(NULL);
	for (int i = 0; i < n && nrows < MAXROWS - 4; i++) add_app_row(lst[i]);
	if (!n) add_note(touch_only ? "No touch-friendly apps in this category yet." : "No apps in this category yet.");
}

static int score(const app *a, const char *s)
{
	if (!strncasecmp(a->name, s, strlen(s))) return 100;
	if (strcasestr(a->name, s)) return 80;
	if (strcasestr(a->pkg, s)) return 60;
	if (strcasestr(a->summary, s)) return 40;
	if (strcasestr(a->cats, s)) return 20;
	return 0;
}

static void build_search(void)
{
	add_section(NULL);
	add(R_FIELD, A_FIELD, 0, NULL);
	add_touch_chip();
	if (!q[0]) {
		add_note("Search by name or what an app does: browser, music, pdf, e-book, camera…");
		return;
	}
	static app *lst[2048];
	static int sc[2048];
	int n = 0;
	for (int i = 0; i < napps && n < 2048; i++) {
		if (!shown(&apps[i])) continue;
		int s = score(&apps[i], q);
		if (!s) continue;
		if (apps[i].flags & F_MIPAD) s += 10;
		else if (apps[i].flags & F_TOUCH) s += 5;
		int k = n++;
		while (k > 0 && sc[k - 1] < s) { lst[k] = lst[k - 1]; sc[k] = sc[k - 1]; k--; }   /* insertion by score */
		lst[k] = &apps[i]; sc[k] = s;
	}
	if (!n) { add_note(touch_only ? "No touch-friendly app found. Turn off \"" TOUCH_LABEL "\" to see all apps." : "Nothing found."); return; }
	add_section(NULL);
	for (int i = 0; i < n && i < 120; i++) add_app_row(lst[i]);
	if (n > 120) add_note("More results: type more of the name.");
}

static void build_app(void)
{
	app *a = find_app(cur_pkg);
	if (!a) { add_note("This app is not in the catalogue."); return; }
	row *h = add(R_HERO, 0, 0, a->name);
	h->a = a;
	int mine = !strcmp(op.pkg, a->pkg) && (op.kind == OP_INSTALL || op.kind == OP_REMOVE);
	add_section(NULL);
	add_op_rows(mine);
	if (!strcmp(op_err_pkg, a->pkg) && op_err[0]) add_msg(op_err, 1);
	else if (!op.kind && op_msg[0] && !strcmp(det.pkg, a->pkg)) add_msg(op_msg, 0);
	int busy_ = op.kind != OP_NONE;
	if (a->flags & F_UNAVAIL) add_button(A_NONE, 0, "Not available yet", 1, 1);
	else if (a->ver) {
		if (rm_confirm) {
			char t[200];
			snprintf(t, sizeof t, "Remove %s? Your files and its settings in your home folder stay.", a->name);
			add_note(t);
			add_button(A_RMYES, 0, "Remove", 2, busy_);
			add_button(A_RMNO, 0, "Cancel", 0, 0);
		} else {
			if (app_desktop(a)) add_button(A_OPEN, 0, "Open", 1, mine);
			add_button(A_REMOVE, 0, mine && op.kind == OP_REMOVE ? "Removing…" : "Remove", 2, busy_ || (a->flags & F_MILUX && !strcmp(a->pkg, "milux-store")));
		}
	} else add_button(A_INSTALL, 0, mine ? "Installing…" : "Install", 1, busy_ || det.busy || (det.have && det.err[0]));
	if (busy_ && !mine) add_note("Another installation is running; wait for it to finish.");
	const char *d = a->desc[0] ? a->desc : det.desc;
	if (d[0]) { add_section("About"); add(R_DESC, 0, 0, NULL)->p = d; }
	add_section("Details");
	char b[64];
	if (a->ver) add_info("Installed version", a->ver);
	if (det.have && det.ver[0] && (!a->ver || strcmp(det.ver, a->ver))) add_info(a->ver ? "Available version" : "Version", det.ver);
	if (det.have && det.size) { human_bytes(det.size, b, sizeof b); add_info("Download size", b); }
	if (det.have && det.isize) { human_bytes(det.isize, b, sizeof b); add_info(a->ver ? "Size on disk" : "Size when installed", b); }
	add_info("Package", a->pkg);
	if (det.have && det.lic[0]) add_info("Licence", det.lic);
	add_info("Source", repo_name(a));
	add_info("Website", a->home[0] ? a->home : det.url);
	if (det.busy) add_note("Reading the package details…");
	else if (det.err[0] && !(a->flags & F_UNAVAIL)) add_msg(det.err[0] == 'C' ? "This package is not in the package lists. Refresh them on the Updates page." : det.err, 1);
}

static void build_upd(void)
{
	char s[200];
	int n = n_upgradable(), refreshing = op.kind == OP_REFRESH, upg = op.kind == OP_UPGRADE;
	add_section(NULL);
	if (refreshing) snprintf(s, sizeof s, "Checking for updates…");
	else if (upg) snprintf(s, sizeof s, "Installing updates…");
	else if (ups.busy) snprintf(s, sizeof s, "Looking for updates…");
	else if (!ups.have) snprintf(s, sizeof s, "Not checked yet");
	else if (n) snprintf(s, sizeof s, "%d update%s available", n, n == 1 ? "" : "s");
	else snprintf(s, sizeof s, "Everything is up to date");
	add_info("Status", s);
	if (ups.have && ups.when) {
		struct tm tm;
		char d[64];
		localtime_r(&ups.when, &tm);
		strftime(d, sizeof d, "%e %b, %H:%M", &tm);
		add_info("Checked", d);
	}
	add_op_rows(refreshing || upg);
	if ((!strcmp(op_err_pkg, "@refresh") || !strcmp(op_err_pkg, "@upgrade")) && op_err[0]) add_msg(op_err, 1);
	else if (ups.err[0]) add_msg(ups.err, 1);
	else if (!op.kind && op_msg[0] && !strncmp(op_msg, "Updates", 7)) add_msg(op_msg, 0);
	add_section(NULL);
	if (upd_confirm && n && !upg) {
		unsigned long long tot = 0;
		for (int i = 0; i < ups.n; i++) if (ups.u[i].state == 4 || ups.u[i].state == 6) tot += ups.u[i].size;
		char b[48];
		human_bytes(tot, b, sizeof b);
		snprintf(s, sizeof s, "Install %d update%s (%s to download)? Keep the tablet charging until it is done; some changes take effect after a restart.",
			n, n == 1 ? "" : "s", b);
		add_note(s);
		add_button(A_UPYES, 0, "Install updates", 1, op.kind != OP_NONE);
		add_button(A_UPNO, 0, "Cancel", 0, 0);
	} else {
		add_button(A_REFRESH, 0, refreshing ? "Checking…" : "Check for updates", n ? 0 : 1, op.kind != OP_NONE);
		if (n) add_button(A_UPALL, 0, upg ? "Installing…" : "Update all", 1, op.kind != OP_NONE);
	}
	int nd = 0;
	for (int i = 0; i < ups.n; i++) if (ups.u[i].state == 4 || ups.u[i].state == 6) {
		if (!nd++) add_section("Updates");
		if (nrows >= MAXROWS - 8) break;
		row *r = add(R_UPD, 0, 0, ups.u[i].name);
		snprintf(r->s, sizeof r->s, "%s  →  %s", ups.u[i].old, ups.u[i].neu);
	}
	nd = 0;
	for (int i = 0; i < ups.n; i++) if (ups.u[i].state == 5) {
		if (!nd++) { add_section("Older in the package lists"); add_note("Installed by hand in a newer version than the repositories have; left as they are."); }
		if (nrows >= MAXROWS - 8) break;
		row *r = add(R_UPD, 0, 0, ups.u[i].name);
		snprintf(r->s, sizeof r->s, "%s  (repository: %s)", ups.u[i].old, ups.u[i].neu);
		r->dis = 1;
	}
	add_note("Packages come from Alpine Linux, postmarketOS and the MiLux repository, all signed. The list is refreshed over the network only when you check.");
}

static int note_lines;
static void count_line(const char *l, int i, void *c) { (void)l; (void)i; (void)c; note_lines++; }

static void regions(void)
{
	rail = W > H && W >= 820;
	CX0 = rail ? RAILW : 0;
	CW = W - CX0;
	VH = rail ? H : H - NAVH;
	if (!nav.on) PX0 = CX0;
}

static int card_cols(void) { return colw >= 900 ? 4 : colw >= 560 ? 3 : 2; }
#define CARD_H 176
#define CARD_GAP 12

static void build_rows(void)
{
	nrows = 0;
	switch (PAGE) {
	case PG_FEAT: build_feat(); break;
	case PG_CATS: build_cats(); break;
	case PG_SEARCH: build_search(); break;
	case PG_UPD: build_upd(); break;
	case PG_CAT: build_cat(); break;
	case PG_APP: build_app(); break;
	}
	regions();
	int maxw = PAGE == PG_FEAT ? 1000 : 720;
	colw = CW - 32 > maxw ? maxw : CW - 32;
	colx = PX0 + (CW - colw) / 2;
	int y = HDR + 8;
	for (int i = 0; i < nrows; i++) {
		row *r = &rows[i];
		r->card = is_card(r->type);
		int gfirst = r->card && (i == 0 || !rows[i - 1].card);
		if (gfirst && i > 0 && rows[i - 1].type != R_SECTION) y += 12;
		if (r->card && !gfirst) y += ROW_GAP;
		r->y = y;
		switch (r->type) {
		case R_SECTION: r->h = r->t[0] ? (i == 0 ? 36 : 48) : 12; break;
		case R_INFO: {
			int tw = text_width(r->t, 17), vw = text_width(r->v, 16);
			r->twoline = tw + vw + 56 > colw;
			r->h = r->twoline ? 72 : 56;
			break;
		}
		case R_BUTTON: if (i > 0 && rows[i - 1].type == R_BUTTON) y += 10, r->y = y; r->h = 56; break;
		case R_NOTE: note_lines = 0; wrap_text(r->s, 15, colw - 16, 0, count_line, NULL); r->h = note_lines * 22 + 20; break;
		case R_MSG: note_lines = 0; wrap_text(r->s, 15, colw - 56, 0, count_line, NULL); r->h = note_lines * 22 + 28; break;
		case R_DESC: note_lines = 0; wrap_text(r->p, 16, colw - 16, 0, count_line, NULL); r->h = note_lines * 25 + 12; break;
		case R_APP: r->h = 80; break;
		case R_CAT: r->h = 68; break;
		case R_UPD: r->h = 68; break;
		case R_PROG: r->h = 72; break;
		case R_FIELD: r->h = 60; break;
		case R_CHIP: if (i > 0 && rows[i - 1].type == R_FIELD) y += 8, r->y = y; r->h = 40; break;
		case R_HERO: {
			app *a = r->a;
			note_lines = 0;
			wrap_text(a->summary, 16, colw - 140, 3, count_line, NULL);
			int chips = (a->flags & (F_MIPAD | F_MILUX)) || TOUCH(a) || a->ver;
			r->h = 24 + 40 + note_lines * 23 + (chips ? 44 : 8);
			if (r->h < 136) r->h = 136;
			break;
		}
		case R_CARDS: {
			int cols = card_cols(), n = ngrp[r->arg];
			r->h = ((n + cols - 1) / cols) * (CARD_H + CARD_GAP) - CARD_GAP;
			break;
		}
		}
		y += r->h;
	}
	content_h = y + 24;
}

static float max_scroll(void) { float m = content_h - VH; return m > 0 ? m : 0; }

/* ================= drawing ================= */
#define L(v) ((v) * S)
static int pressed = -1, pressed_sub = -1, back_pressed, nav_pressed = -1;

static void draw_chevron(float cx, float cy, float sz, uint32_t c)
{
	float w = sz * 0.12f;
	sd_line(cx - sz * 0.2f, cy - sz * 0.4f, cx + sz * 0.2f, cy, w, c, 255);
	sd_line(cx + sz * 0.2f, cy, cx - sz * 0.2f, cy + sz * 0.4f, w, c, 255);
}

static void letter_tile(const char *name, float cx, float cy, float s)
{
	static const uint32_t pal[] = { 0x4f7cff, 0x2fb457, 0xf09a1f, 0xf0507f, 0x8f62f0, 0x1f9d8f, 0x3d7bff, 0xd65c3a };
	uint32_t c = pal[fnv32(name) % 8];
	round_rect((int)(cx - s * 0.42f), (int)(cy - s * 0.42f), (int)(s * 0.84f), (int)(s * 0.84f), (int)(s * 0.22f), c, 255);
	char l[8] = "";
	const char *p = name;
	uint32_t cp = utf8(&p);
	if (cp < 128) { l[0] = (char)toupper((int)cp); l[1] = 0; }
	else snprintf(l, sizeof l, "%.*s", (int)(p - name), name);
	int px = (int)(s * 0.42f), tw = text_width_b(l, px, 1);
	draw_text_b(l, (int)cx - tw / 2, (int)cy, px, C_WHITE, 1);
}

static void draw_app_icon(app *a, float cx, float cy, float s)
{
	icent *e = app_icon(a);
	if (e && e->st == 1 && e->px) draw_icon_px(e->px, cx, cy, s);
	else if (e && e->st == 2) round_rect((int)(cx - s * 0.42f), (int)(cy - s * 0.42f), (int)(s * 0.84f), (int)(s * 0.84f), (int)(s * 0.22f), th.off, 255);
	else letter_tile(a->name, cx, cy, s);
}

/* a small chip: tonal (style 0), green "installed" (1), outlined (2); returns its width (device px) */
static int draw_chip(const char *t, int x, int cy, int style, int check)
{
	int px = L(13), tw = text_width_b(t, px, 1), pad = L(10), cw = check ? L(16) : 0, w = tw + 2 * pad + cw, h = L(26);
	uint32_t bg = style == 1 ? (th.light ? 0xd7f5e3 : 0x1f3a2b) : th.scont, fg = style == 1 ? (th.light ? 0x13703f : C_GREEN) : C_TEXT;
	if (style == 2) sd_rbox_stroke(x, cy - h / 2, x + w, cy + h / 2, h / 2, S, th.outline, 255);
	else round_rect(x, cy - h / 2, w, h, h / 2, bg, 255);
	int tx = x + pad;
	if (check) {
		float k = L(4.5f);
		sd_line(tx + k * 0.2f, cy, tx + k * 0.9f, cy + k * 0.7f, L(1.1f), fg, 255);
		sd_line(tx + k * 0.9f, cy + k * 0.7f, tx + k * 2.3f, cy - k * 0.8f, L(1.1f), fg, 255);
		tx += cw;
	}
	draw_text_b(t, tx, cy, px, fg, 1);
	return w;
}

static void card_geom(int k, int ry, int *x, int *y, int *w)
{
	int cols = card_cols();
	*w = (colw - (cols - 1) * CARD_GAP) / cols;
	*x = colx + (k % cols) * (*w + CARD_GAP);
	*y = ry + (k / cols) * (CARD_H + CARD_GAP);
}

static void desc_line(const char *l, int i, void *ctx) { int *xy = ctx; draw_text(l, xy[0], xy[1] + L(i * 25), L(16), C_TEXT); }
static void note_line(const char *l, int i, void *ctx) { int *xy = ctx; draw_text(l, xy[0], xy[1] + L(i * 22), L(15), (uint32_t)xy[2]); }
static void sum_line(const char *l, int i, void *ctx) { int *xy = ctx; draw_text(l, xy[0], xy[1] + L(i * xy[3]), xy[4], (uint32_t)xy[2]); }

static void draw_row(int idx, int ry)
{
	row *r = &rows[idx];
	int x = colx, w = colw, h = r->h, mid = ry + h / 2;
	int pr = pressed == idx && pressed_sub < 0;
	if (r->card) round_rect(L(x), L(ry), L(w), L(h), L(ROW_R), pr ? C_PRESS : C_CARD, 255);
	switch (r->type) {
	case R_SECTION:
		if (r->t[0]) draw_text_fit(r->t, L(x + 6), L(ry + h - 14), L(15), C_ACCENT, 1, L(w - 12));
		break;
	case R_NOTE: { int xy[3] = { L(x + 8), L(ry + 18), (int)C_DIM }; wrap_text(r->s, 15, w - 16, 0, note_line, xy); break; }
	case R_MSG: {
		uint32_t bg = r->style ? (th.light ? 0xfde2e0 : 0x3b2224) : th.scont, fg = r->style ? (th.light ? 0xa8231d : 0xffb4ab) : C_TEXT;
		round_rect(L(x), L(ry), L(w), L(h), L(ROW_R), bg, 255);
		sd_disc(L(x + 24), L(ry + 25), L(9), fg, 255);
		if (r->style) { fill_rect(L(x + 23), L(ry + 19), L(2), L(8), bg, 255); fill_rect(L(x + 23), L(ry + 29), L(2), L(2), bg, 255); }
		else { sd_line(L(x + 20), L(ry + 25), L(x + 23), L(ry + 28), L(1.1f), bg, 255); sd_line(L(x + 23), L(ry + 28), L(x + 28), L(ry + 22), L(1.1f), bg, 255); }
		int xy[3] = { L(x + 44), L(ry + 25), (int)fg };
		wrap_text(r->s, 15, w - 56, 0, note_line, xy);
		break;
	}
	case R_DESC: { int xy[2] = { L(x + 8), L(ry + 14) }; wrap_text(r->p, 16, w - 16, 0, desc_line, xy); break; }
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
		round_rect(L(x), L(ry), L(w), L(h), L(h / 2), bg, 255);
		if (pr && r->style == 1) round_rect(L(x), L(ry), L(w), L(h), L(h / 2), 0xffffff, 40);
		int tw = text_width_b(r->t, L(17), 1);
		draw_text_b(r->t, L(x + w / 2) - tw / 2, L(mid), L(17), fg, 1);
		break;
	}
	case R_APP: {
		app *a = r->a;
		draw_app_icon(a, L(x + 44), L(mid), L(52));
		int tx = x + 84, right = x + w - 18;
		char chip[32] = "";
		int style = 0, check = 0;
		if (a->ver) { snprintf(chip, sizeof chip, "Installed"); style = 1; check = 1; }
		else if (a->flags & F_UNAVAIL) snprintf(chip, sizeof chip, "Soon");
		if (chip[0]) {
			int cw = text_width_b(chip, L(13), 1) + L(20) + (check ? L(16) : 0);
			draw_chip(chip, L(right) - cw, L(mid), style, check);
			right -= cw / S + 12;
		}
		draw_text_fit(a->name, L(tx), L(mid - 12), L(18), C_TEXT, 0, L(right - tx));
		char sum[200];
		snprintf(sum, sizeof sum, "%s%s", (a->flags & F_MIPAD) ? "Works on Mi Pad 1 · " : TOUCH(a) ? TOUCH_LABEL " · " : "",
			a->summary[0] ? a->summary : a->pkg);
		draw_text_fit(sum, L(tx), L(mid + 14), L(14), C_DIM, 0, L(right - tx));
		break;
	}
	case R_CAT: {
		icent *e = icon_get(cats[r->arg].icon);
		if (e && e->st == 1) draw_icon_px(e->px, L(x + 36), L(mid), L(40));
		else round_rect(L(x + 16), L(mid - 20), L(40), L(40), L(11), th.scont, 255);
		int vw = text_width(r->v, L(16));
		draw_text(r->v, L(x + w - 40) - vw, L(mid), L(16), C_DIM);
		draw_text_fit(r->t, L(x + 70), L(mid), L(18), C_TEXT, 0, L(w - 120) - vw / S);
		draw_chevron(L(x + w - 22), L(mid), L(16), C_DIM);
		break;
	}
	case R_UPD:
		draw_text_fit(r->t, L(x + 18), L(mid - 11), L(17), r->dis ? C_DIM : C_TEXT, 0, L(w - 36));
		draw_text_fit(r->s, L(x + 18), L(mid + 14), L(14), C_DIM, 0, L(w - 36));
		break;
	case R_PROG: {
		draw_text_fit(r->t, L(x + 18), L(ry + 24), L(17), C_TEXT, 0, L(w - 100));
		int ew = text_width(r->s, L(14));
		draw_text(r->s, L(x + w - 18) - ew, L(ry + 24), L(14), C_DIM);
		/* indeterminate linear progress (M3): apk-polkit-rs reports no percentage; a segment steps along */
		int bx = x + 18, bw = w - 36, by = ry + 50;
		round_rect(L(bx), L(by), L(bw), L(6), L(3), th.scont, 255);
		float t = (float)((now_ms() - op.t0) % 2400) / 2400.0f;
		int s0 = bx + (int)(bw * fmaxf(0, t * 1.4f - 0.4f)), s1 = bx + (int)(bw * fminf(1, t * 1.4f));
		if (s1 - s0 > 4) round_rect(L(s0), L(by), L(s1 - s0), L(6), L(3), C_ACCENT, 255);
		break;
	}
	case R_FIELD: {
		if (field_focus) sd_rbox_stroke(L(x), L(ry), L(x + w), L(ry + h), L(ROW_R), L(2), C_ACCENT, 255);
		sd_ring(L(x + 30), L(mid - 2), L(7), L(2), C_DIM, 255);
		sd_line(L(x + 35), L(mid + 3), L(x + 40), L(mid + 8), L(1.2f), C_DIM, 255);
		int tx = x + 54, maxw = w - 54 - (q[0] ? 52 : 18);
		if (!q[0]) draw_text("Search apps", L(tx), L(mid), L(18), C_DIM);
		const char *t = q;
		while (text_width(t, L(18)) > L(maxw) && *t) utf8(&t);
		int tw = q[0] ? draw_text(t, L(tx), L(mid), L(18), C_TEXT) : 0;
		if (field_focus) fill_rect(L(tx) + tw + S, L(mid - 13), L(2), L(26), C_ACCENT, 255);
		if (q[0]) {                                              /* clear */
			float cx = L(x + w - 28), cy = L(mid), k = L(6);
			sd_line(cx - k, cy - k, cx + k, cy + k, L(1.2f), C_DIM, 255);
			sd_line(cx - k, cy + k, cx + k, cy - k, L(1.2f), C_DIM, 255);
		}
		break;
	}
	case R_HERO: {
		app *a = r->a;
		draw_app_icon(a, L(x + 56), L(ry + 64), L(96));
		int tx = x + 128;
		draw_text_fit(a->name, L(tx), L(ry + 36), L(26), C_TEXT, 1, L(w - 140));
		int xy[5] = { L(tx), L(ry + 70), (int)C_DIM, 23, L(16) };
		int nl = wrap_text(a->summary, 16, w - 140, 3, sum_line, xy);
		int cy = ry + 70 + nl * 23 + 14, cx = L(tx);
		if (a->flags & F_MIPAD) cx += draw_chip("Works on Mi Pad 1", cx, L(cy), 0, 1) + L(8);
		if (TOUCH(a)) cx += draw_chip(TOUCH_LABEL, cx, L(cy), 0, 0) + L(8);
		if (a->flags & F_MILUX) cx += draw_chip("MiLux", cx, L(cy), 2, 0) + L(8);
		if (a->ver) cx += draw_chip("Installed", cx, L(cy), 1, 1) + L(8);
		break;
	}
	case R_CHIP: {                                               /* M3 filter chip: outlined, or tonal with a check when selected */
		int cw = chip_w(r->t), ch = 34, cy = mid;
		uint32_t fg = r->on ? C_TEXT : C_DIM;
		if (pr || r->on) round_rect(L(x), L(cy - ch / 2), L(cw), L(ch), L(8), pr ? C_PRESS : th.scont, 255);
		if (!r->on) sd_rbox_stroke(L(x), L(cy - ch / 2), L(x + cw), L(cy + ch / 2), L(8), S, th.outline, 255);
		int tx = x + 16;
		if (r->on) {
			sd_line(L(tx + 1), L(cy), L(tx + 5), L(cy + 4), L(1.2f), fg, 255);
			sd_line(L(tx + 5), L(cy + 4), L(tx + 12), L(cy - 4), L(1.2f), fg, 255);
		}
		draw_text_b(r->t, L(r->on ? tx + 22 : tx + 11), L(cy), L(15), fg, 1);
		break;
	}
	case R_CARDS: {
		for (int k = 0; k < ngrp[r->arg]; k++) {
			app *a = grp[r->arg][k];
			int cxp, cyp, cw;
			card_geom(k, ry, &cxp, &cyp, &cw);
			if (cyp > VH || cyp + CARD_H < HDR) continue;
			int prk = pressed == idx && pressed_sub == k;
			round_rect(L(cxp), L(cyp), L(cw), L(CARD_H), L(24), prk ? C_PRESS : C_CARD, 255);
			draw_app_icon(a, L(cxp + 46), L(cyp + 46), L(60));
			if (a->ver) {                                    /* installed: a small check badge on the icon */
				sd_disc(L(cxp + 70), L(cyp + 70), L(11), prk ? C_PRESS : C_CARD, 255);
				sd_disc(L(cxp + 70), L(cyp + 70), L(8.5f), C_GREEN, 255);
				sd_line(L(cxp + 66), L(cyp + 70), L(cxp + 69), L(cyp + 73), L(1.1f), C_WHITE, 255);
				sd_line(L(cxp + 69), L(cyp + 73), L(cxp + 74.5f), L(cyp + 66.5f), L(1.1f), C_WHITE, 255);
			}
			draw_text_fit(a->name, L(cxp + 16), L(cyp + 100), L(17), C_TEXT, 1, L(cw - 32));
			int xy[5] = { L(cxp + 16), L(cyp + 126), (int)C_DIM, 20, L(14) };
			wrap_text(a->summary, 14, cw - 32, 2, sum_line, xy);
			if (a->flags & F_UNAVAIL) draw_chip("Coming soon", L(cxp + cw - 16) - text_width_b("Coming soon", L(13), 1) - L(20), L(cyp + 30), 2, 0);
		}
		break;
	}
	}
}

static int back_shown(void) { return depth > 0; }

static void draw_header(void)
{
	fill_rect(L(PX0), 0, L(CW), L(HDR), C_BG, 255);
	if (back_shown()) {
		int bx = PX0;
		if (back_pressed) sd_disc(L(bx + 30), L(HDR / 2), L(24), C_PRESS, 255);
		sd_line(L(bx + 21), L(HDR / 2), L(bx + 39), L(HDR / 2), L(1.6f), C_TEXT, 255);
		sd_line(L(bx + 21), L(HDR / 2), L(bx + 29), L(HDR / 2 - 8), L(1.6f), C_TEXT, 255);
		sd_line(L(bx + 21), L(HDR / 2), L(bx + 29), L(HDR / 2 + 8), L(1.6f), C_TEXT, 255);
	}
	const char *title = PAGE == PG_FEAT ? "MiLux Store" : PAGE == PG_CAT ? cats[cur_cat].label : PAGE == PG_APP ? "" : tab_label[PAGE];
	int maxw = CW - 2 * 72, tw = text_width_b(title, L(22), 1);
	if (tw > L(maxw)) tw = L(maxw);
	draw_text_fit(title, L(PX0 + CW / 2) - tw / 2, L(HDR / 2), L(22), C_TEXT, 1, L(maxw));
	if (scroll_y > 1) fill_rect(L(PX0), L(HDR) - S, L(CW), S, th.sep, 255);
}

/* navigation glyphs (Material Symbols-like, drawn) */
static void nav_glyph(int i, float cx, float cy, float s, uint32_t c, int on)
{
	switch (i) {
	case 0: {                                                    /* star */
		float R = s * 0.46f, r = R * 0.45f, px[10], py[10];
		for (int k = 0; k < 10; k++) {
			float ang = (float)M_PI / 2 + k * (float)M_PI / 5, rr = k & 1 ? r : R;
			px[k] = cx + rr * cosf(ang); py[k] = cy - rr * sinf(ang) + s * 0.04f;
		}
		if (on) for (int k = 0; k < 10; k++) fill_tri(cx, cy + s * 0.04f, px[k], py[k], px[(k + 1) % 10], py[(k + 1) % 10], c, 255);
		else for (int k = 0; k < 10; k++) sd_line(px[k], py[k], px[(k + 1) % 10], py[(k + 1) % 10], s * 0.05f, c, 255);
		break;
	}
	case 1: {                                                    /* 2x2 tiles */
		float g = s * 0.08f, t = s * 0.36f;
		for (int k = 0; k < 4; k++) {
			float x0 = cx - g / 2 - t + (k & 1) * (t + g), y0 = cy - g / 2 - t + (k >> 1) * (t + g);
			if (on) round_rect((int)x0, (int)y0, (int)t, (int)t, (int)(t * 0.3f), c, 255);
			else sd_rbox_stroke(x0, y0, x0 + t, y0 + t, t * 0.3f, s * 0.07f, c, 255);
		}
		break;
	}
	case 2:                                                      /* magnifier */
		sd_ring(cx - s * 0.08f, cy - s * 0.08f, s * 0.26f, s * (on ? 0.12f : 0.08f), c, 255);
		sd_line(cx + s * 0.13f, cy + s * 0.13f, cx + s * 0.36f, cy + s * 0.36f, s * (on ? 0.07f : 0.05f), c, 255);
		break;
	case 3:                                                      /* download into a tray */
		sd_line(cx, cy - s * 0.38f, cx, cy + s * 0.08f, s * 0.05f, c, 255);
		sd_line(cx, cy + s * 0.12f, cx - s * 0.2f, cy - s * 0.08f, s * 0.05f, c, 255);
		sd_line(cx, cy + s * 0.12f, cx + s * 0.2f, cy - s * 0.08f, s * 0.05f, c, 255);
		sd_line(cx - s * 0.36f, cy + s * 0.1f, cx - s * 0.36f, cy + s * 0.36f, s * 0.05f, c, 255);
		sd_line(cx - s * 0.36f, cy + s * 0.36f, cx + s * 0.36f, cy + s * 0.36f, s * 0.05f, c, 255);
		sd_line(cx + s * 0.36f, cy + s * 0.36f, cx + s * 0.36f, cy + s * 0.1f, s * 0.05f, c, 255);
		break;
	}
}

static int tab_of(int pg) { return pg <= PG_UPD ? pg : -1; }

static void nav_item(int i, int cx, int cy)
{
	int on = tab_of(stack[0]) == i;
	if (on || nav_pressed == i) round_rect(L(cx - 32), L(cy - 16), L(64), L(32), L(16), on ? th.scont : C_PRESS, 255);
	nav_glyph(i, L(cx), L(cy), L(24), on ? C_TEXT : C_DIM, on);
	int n = i == 3 ? n_upgradable() : 0;
	if (n) {                                                     /* badge */
		char b[8];
		snprintf(b, sizeof b, "%d", n > 99 ? 99 : n);
		int bw = text_width_b(b, L(11), 1) + L(10);
		if (bw < L(18)) bw = L(18);
		round_rect(L(cx + 8), L(cy - 18), bw, L(18), L(9), 0xba1a1a, 255);
		draw_text_b(b, L(cx + 8) + bw / 2 - text_width_b(b, L(11), 1) / 2, L(cy - 9), L(11), C_WHITE, 1);
	}
	int tw = text_width_b(tab_label[i], L(13), on);
	draw_text_b(tab_label[i], L(cx) - tw / 2, L(cy + 30), L(13), on ? C_TEXT : C_DIM, on);
}

static void draw_nav(void)
{
	clip_reset();
	if (rail) {
		fill_rect(0, 0, L(RAILW), bufh, th.side, 255);
		int y0 = H / 2 - 2 * 76;
		for (int i = 0; i < 4; i++) nav_item(i, RAILW / 2, y0 + i * 76 + 24);
	} else {
		fill_rect(0, L(H - NAVH), bufw, L(NAVH), th.side, 255);
		for (int i = 0; i < 4; i++) nav_item(i, W * (2 * i + 1) / 8, H - NAVH + 26);
	}
}

/* ================= buffer & frame ================= */
static void buf_release(void *d, struct wl_buffer *b) { (void)d; if (b == buf) busy = 0; else wl_buffer_destroy(b); }
static const struct wl_buffer_listener buf_l = { buf_release };

static void drop_buffer(void)
{
	if (!buf) return;
	if (busy) busy = 0;
	else wl_buffer_destroy(buf);
	buf = NULL;
	munmap(pix, pixsize);
	pix = NULL;
}

static int make_buffer(void)
{
	int bw = W * S, bh = H * S;
	if (buf && bw == bufw && bh == bufh) return 1;
	drop_buffer();
	bufw = bw; bufh = bh;
	pixsize = (size_t)bw * bh * 4;
	int fd = memfd_create("milux-store", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, pixsize) < 0) { if (fd >= 0) close(fd); return 0; }
	pix = mmap(NULL, pixsize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (pix == MAP_FAILED) { pix = NULL; close(fd); return 0; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, pixsize);
	buf = wl_shm_pool_create_buffer(pool, 0, bw, bh, bw * 4, WL_SHM_FORMAT_XRGB8888);
	wl_buffer_add_listener(buf, &buf_l, NULL);
	wl_shm_pool_destroy(pool);
	close(fd);
	return 1;
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); frame_pending = 0; }
static const struct wl_callback_listener frame_l = { frame_done };

static float bezier(float x1, float y1, float x2, float y2, float t)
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

static void draw_page(int d, float off, int dim)
{
	int sd = depth;
	float ss = scroll_y;
	depth = d;
	if (d != sd) scroll_y = sstk[d];
	PX0 = CX0 + (int)off;
	build_rows();
	float ms = max_scroll();
	if (scroll_y > ms) scroll_y = ms;
	if (scroll_y < 0) scroll_y = 0;
	clip_set(L(CX0), 0, L(CX0 + CW), L(VH));
	fill_rect(L(PX0), 0, L(CW), L(VH), C_BG, 255);
	clip_set(L(CX0 > PX0 ? CX0 : PX0), L(HDR), L(CX0 + CW), L(VH));
	int sy = (int)scroll_y;
	for (int i = 0; i < nrows; i++) {
		int ry = rows[i].y - sy;
		if (ry + rows[i].h < HDR || ry > VH) continue;
		draw_row(i, ry);
	}
	clip_set(L(CX0), 0, L(CX0 + CW), L(VH));
	draw_header();
	if (dim) fill_rect(L(CX0), 0, L(CW), L(VH), 0x000000, dim);
	if (off > 0) for (int k = 0; k < 10; k++) fill_rect(L(PX0) - L(k + 1), 0, L(1), L(VH), 0x000000, 40 - k * 4);
	clip_reset();
	if (d != sd) { sstk[d] = scroll_y; scroll_y = ss; }
	depth = sd;
	PX0 = CX0;
}

static void draw(void)
{
	regions();
	if (busy) drop_buffer();
	if (!make_buffer()) return;
	frame_no++;
	clip_reset();
	fill_rect(0, 0, bufw, bufh, C_BG, 255);
	if (nav.on) {
		long long t = now_ms();
		if (!nav.t0) nav.t0 = t - 16;
		float k = (t - nav.t0) / (nav.push ? 320.0f : 230.0f);
		if (k >= 1) { k = 1; nav.on = 0; }
		float e = nav.push ? bezier(0.05f, 0.7f, 0.1f, 1.0f, k) : bezier(0.3f, 0.0f, 0.8f, 0.15f, k);
		if (nav.on) {
			int over = nav.push ? depth : nav.from, under = nav.push ? nav.from : depth;
			float p = nav.push ? 1 - e : e;
			draw_page(under, -CW * 0.25f * (1 - p), (int)(60 * (1 - p)));
			draw_page(over, CW * p, 0);
		} else draw_page(depth, 0, 0);
	} else draw_page(depth, 0, 0);
	draw_nav();
	build_rows();                                 /* the rows of the current page, for the input */
	icon_trim();
	render_kick();
	wl_surface_set_buffer_scale(surf, S);
	wl_surface_attach(surf, buf, 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, bufw, bufh);
	struct wl_callback *cb = wl_surface_frame(surf);
	wl_callback_add_listener(cb, &frame_l, NULL);
	frame_pending = 1;
	wl_surface_commit(surf);
	busy = 1;
	dirty = nav.on;
	last_draw = now_ms();
}

/* ================= navigation & actions ================= */
static void ti_update(void);

static void refresh_page(int pg)
{
	if (mtime_of(APK_DB) != db_mtime) db_read();
	if (pg == PG_UPD && !ups.have && !ups.busy && !op.kind) list_upgrades();
	if (pg == PG_APP && strcmp(det.pkg, cur_pkg) && !op.kind) det_fetch(cur_pkg);
	dirty = 1;
}

static void push_page(int pg)
{
	if (depth >= 7) return;
	sstk[depth] = scroll_y;
	if (buf) { nav.on = 1; nav.push = 1; nav.from = depth; nav.t0 = 0; }
	stack[++depth] = pg;
	scroll_y = 0;
	rm_confirm = 0;
	if (pg == PG_APP) { op_msg[0] = 0; if (strcmp(op_err_pkg, cur_pkg)) op_err[0] = 0; }
	field_focus = 0;
	refresh_page(pg);
	ti_update();
}

static void pop_page(void)
{
	if (depth == 0) { if (stack[0] != PG_FEAT) { stack[0] = PG_FEAT; scroll_y = 0; dirty = 1; return; } quit = 1; return; }
	if (buf) { nav.on = 1; nav.push = 0; nav.from = depth; nav.t0 = 0; }
	sstk[depth] = scroll_y;
	depth--;
	scroll_y = sstk[depth];
	rm_confirm = 0;
	field_focus = 0;
	refresh_page(PAGE);
	ti_update();
}

static void go_tab(int t)
{
	if (depth == 0 && stack[0] == t) { scroll_y = 0; dirty = 1; return; }
	depth = 0;
	stack[0] = t;
	scroll_y = 0;
	nav.on = 0;
	upd_confirm = 0;
	field_focus = t == PG_SEARCH && !q[0];
	refresh_page(t);
	ti_update();
}

static void open_app_page(app *a)
{
	snprintf(cur_pkg, sizeof cur_pkg, "%s", a->pkg);
	push_page(PG_APP);
}

static void activate(row *r, float lx, float ly)
{
	(void)ly;
	app *a = find_app(cur_pkg);
	switch (r->act) {
	case A_APP:
		if (r->type == R_CARDS) { if (pressed_sub >= 0 && pressed_sub < ngrp[r->arg]) open_app_page(grp[r->arg][pressed_sub]); }
		else if (r->a) open_app_page(r->a);
		break;
	case A_CAT: cur_cat = r->arg; push_page(PG_CAT); break;
	case A_INSTALL: if (a) { char l[160]; snprintf(l, sizeof l, "Installing %s", a->name); op_start(OP_INSTALL, a->pkg, l); } break;
	case A_REMOVE: rm_confirm = 1; op_msg[0] = 0; op_err[0] = 0; break;
	case A_RMNO: rm_confirm = 0; break;
	case A_RMYES: if (a) { char l[160]; snprintf(l, sizeof l, "Removing %s", a->name); rm_confirm = 0; op_start(OP_REMOVE, a->pkg, l); } break;
	case A_OPEN: if (a) open_app(a); break;
	case A_REFRESH: op_start(OP_REFRESH, NULL, PAGE == PG_UPD ? "Refreshing the package lists" : "Downloading the package lists and the catalogue"); break;
	case A_CATALOG: catalog_fetch(); break;
	case A_TOUCH: touch_only = !touch_only; scroll_y = 0; break;
	case A_UPALL: upd_confirm = 1; break;
	case A_UPNO: upd_confirm = 0; break;
	case A_UPYES: upd_confirm = 0; op_start(OP_UPGRADE, NULL, "Installing updates"); break;
	case A_FIELD:
		if (q[0] && lx > colx + colw - 56) { q[0] = 0; scroll_y = 0; }
		field_focus = 1;
		ti_update();
		break;
	}
	dirty = 1;
}

/* ================= input ================= */
static int down, dragging, fling;
static float down_x, down_y, last_y, vel, down_scroll;
static long long last_t, fling_t;

static int row_at(float ly)
{
	float cy = ly + scroll_y;
	for (int i = 0; i < nrows; i++) if (cy >= rows[i].y && cy < rows[i].y + rows[i].h) return i;
	return -1;
}

static int card_at(row *r, float lx, float ly)
{
	int ry = r->y - (int)scroll_y;
	for (int k = 0; k < ngrp[r->arg]; k++) {
		int x, y, w;
		card_geom(k, ry, &x, &y, &w);
		if (lx >= x && lx < x + w && ly >= y && ly < y + CARD_H) return k;
	}
	return -1;
}

static int nav_hit(float lx, float ly)
{
	if (rail) {
		if (lx >= RAILW) return -2;
		int y0 = H / 2 - 2 * 76;
		for (int i = 0; i < 4; i++) if (ly >= y0 + i * 76 - 14 && ly < y0 + i * 76 + 62) return i;
		return -1;
	}
	if (ly < H - NAVH) return -2;
	int i = (int)(lx * 4 / W);
	return i < 0 ? 0 : i > 3 ? 3 : i;
}

static void press(float lx, float ly)
{
	down = 1; dragging = 0; fling = 0;
	down_x = lx; down_y = last_y = ly; down_scroll = scroll_y; vel = 0; last_t = now_ms();
	pressed = -1; pressed_sub = -1; back_pressed = 0; nav_pressed = -1;
	regions();
	int nh = nav_hit(lx, ly);
	if (nh != -2) { nav_pressed = nh; dirty = 1; return; }
	if (ly < HDR) { if (back_shown() && lx >= CX0 && lx < CX0 + 72) back_pressed = 1; dirty = 1; return; }
	int i = row_at(ly);
	if (i < 0) { if (field_focus) { field_focus = 0; ti_update(); dirty = 1; } return; }
	row *r = &rows[i];
	if (field_focus && r->type != R_FIELD) { field_focus = 0; ti_update(); }
	if (r->type == R_CARDS) { int k = card_at(r, lx, ly); if (k >= 0) { pressed = i; pressed_sub = k; dirty = 1; } return; }
	if (r->type == R_BUTTON && (lx < colx || lx > colx + colw)) return;
	if (r->type == R_CHIP && (lx < colx - 8 || lx > colx + chip_w(r->t) + 8)) return;
	if (tappable(r)) { pressed = i; dirty = 1; }
}

static void motion(float lx, float ly)
{
	(void)lx;
	if (!down || nav_pressed >= 0) return;
	if (!dragging && fabsf(ly - down_y) > 12) { dragging = 1; pressed = -1; pressed_sub = -1; back_pressed = 0; dirty = 1; }
	if (dragging) {
		long long t = now_ms();
		float dt = t - last_t;
		if (dt > 0) vel = 0.6f * vel + 0.4f * ((last_y - ly) / dt);
		last_y = ly; last_t = t;
		scroll_y = down_scroll - (ly - down_y);
		float ms = max_scroll();
		if (scroll_y < 0) scroll_y = 0;
		if (scroll_y > ms) scroll_y = ms;
		dirty = 1;
	}
}

static void release(float lx, float ly)
{
	if (!down) return;
	down = 0;
	if (nav_pressed != -1) {
		int i = nav_pressed;
		nav_pressed = -1;
		if (i >= 0 && nav_hit(lx, ly) == i) go_tab(i);
		dirty = 1;
		return;
	}
	if (back_pressed) { back_pressed = 0; if (ly < HDR && lx >= CX0 && lx < CX0 + 72) pop_page(); dirty = 1; return; }
	if (dragging) {
		dragging = 0;
		if (now_ms() - last_t < 80 && fabsf(vel) > 0.3f) { fling = 1; fling_t = now_ms(); }
		return;
	}
	if (pressed >= 0) {
		int i = row_at(ly);
		if (i == pressed) {
			row r = rows[i];
			if (r.type != R_CARDS || card_at(&rows[i], lx, ly) == pressed_sub) activate(&r, lx, ly);
		}
		pressed = -1; pressed_sub = -1;
		dirty = 1;
	}
}

static void cancel_input(void) { down = dragging = 0; pressed = pressed_sub = -1; back_pressed = 0; nav_pressed = -1; dirty = 1; }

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
	dirty = 1;
}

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
	if (b != 0x110) return;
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
	dirty = 1;
}
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_asrc(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_astop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_adisc(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_l = { .enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button,
	.axis = p_axis, .frame = p_frame, .axis_source = p_asrc, .axis_stop = p_astop, .axis_discrete = p_adisc };

/* the search text */
static void field_insert(const char *s)
{
	if (PAGE != PG_SEARCH) return;
	size_t l = strlen(q), n = strlen(s);
	if (l + n < sizeof q - 1) { memcpy(q + l, s, n + 1); scroll_y = 0; dirty = 1; }
}
static void field_backspace(void)
{
	size_t l = strlen(q);
	if (!l) return;
	l--;
	while (l > 0 && ((unsigned char)q[l] & 0xc0) == 0x80) l--;
	q[l] = 0;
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
	if (PAGE != PG_SEARCH) return;
	if (sym == XKB_KEY_BackSpace) { field_backspace(); return; }
	if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { field_focus = 0; ti_update(); dirty = 1; return; }
	char u[16];
	int n = xkb_state_key_get_utf8(xstate, key + 8, u, sizeof u);
	if (n > 0 && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f) { field_focus = 1; field_insert(u); }
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp_)
{ (void)d; (void)k; (void)s; if (xstate) xkb_state_update_mask(xstate, dep, lat, lock, 0, 0, grp_); }
static void k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) { (void)d; (void)k; (void)rate; (void)delay; }
static const struct wl_keyboard_listener kbd_l = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

/* text-input-v3: the on-screen keyboard (wvkbd --auto) shows itself while the search field has focus */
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
	int want = field_focus && PAGE == PG_SEARCH;
	if (ti && ti_entered) {
		if (want) {
			zwp_text_input_v3_enable(ti);
			zwp_text_input_v3_set_content_type(ti, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
			zwp_text_input_v3_set_cursor_rectangle(ti, colx, HDR + 12, colw, 60);
			zwp_text_input_v3_commit(ti);
			ti_enabled = 1;
		} else if (ti_enabled) {
			zwp_text_input_v3_disable(ti);
			zwp_text_input_v3_commit(ti);
			ti_enabled = 0;
		}
		return;
	}
	if (want != osk_shown) {                       /* no text-input: poke the keyboard (SIGUSR2 show, SIGUSR1 hide) */
		char *argv[] = { "pkill", want ? "-USR2" : "-USR1", "-x", "wvkbd-mobintl", NULL };
		spawn(NULL, 0, 0, argv);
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
	if (ns != S) { S = ns; gc_clear(); dirty = 1; }
}
static void o_geom(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw_, int32_t ph, int32_t sp, const char *mk, const char *md, int32_t tr)
{ (void)d; (void)o; (void)x; (void)y; (void)pw_; (void)ph; (void)sp; (void)mk; (void)md; (void)tr; }
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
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
	if (act && !activated && configured) refresh_page(PAGE);    /* back in focus: apps may have changed */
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

/* "featured" / "categories" / "search" / "updates" / "app:<pkg>" */
static void go_named(const char *n)
{
	if (!n || !n[0]) return;
	if (!strncmp(n, "app:", 4)) {
		app *a = find_app(n + 4);
		if (!a) return;
		go_tab(PG_FEAT);
		nav.on = 0;
		snprintf(cur_pkg, sizeof cur_pkg, "%s", a->pkg);
		stack[++depth] = PG_APP;
		scroll_y = 0;
		refresh_page(PG_APP);
		return;
	}
	static const struct { const char *n; int p; } map[] = { { "featured", PG_FEAT }, { "categories", PG_CATS }, { "search", PG_SEARCH },
		{ "updates", PG_UPD }, { "update", PG_UPD } };
	for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) if (!strcasecmp(n, map[i].n)) { go_tab(map[i].p); return; }
}

static int other_instance(const char *page)
{
	char p[PATH_MAX], b[32], comm[64], cp[64];
	snprintf(p, sizeof p, "%s/milux-store.pid", rundir);
	if (read_small(p, b, sizeof b) <= 0) return 0;
	pid_t pid = atoi(b);
	if (pid <= 0 || pid == getpid() || kill(pid, 0) < 0) return 0;
	snprintf(cp, sizeof cp, "/proc/%d/comm", pid);
	read_line(cp, comm, sizeof comm);
	if (strcmp(comm, "milux-store")) return 0;
	snprintf(p, sizeof p, "%s/milux-store.page", rundir);
	FILE *f = fopen(p, "we");
	if (f) { fprintf(f, "%s\n", page ? page : ""); fclose(f); }
	kill(pid, SIGUSR1);
	execlp("swaymsg", "swaymsg", "-q", "[app_id=\"milux-store\"] focus", NULL);
	return 1;
}

int main(int argc, char **argv)
{
	const char *home = getenv("HOME"), *xc = getenv("XDG_CACHE_HOME"), *rd = getenv("XDG_RUNTIME_DIR");
	if (xc && *xc) snprintf(cachedir, sizeof cachedir, "%s/milux-store", xc);
	else snprintf(cachedir, sizeof cachedir, "%s/.cache/milux-store", home && *home ? home : "/tmp");
	snprintf(rundir, sizeof rundir, "%s", rd && *rd ? rd : "/tmp");
	snprintf(catalog_path, sizeof catalog_path, "%s/catalog.tsv", cachedir);
	snprintf(user_sw, sizeof user_sw, "%s/swcatalog", cachedir);
	sw_roots[0] = user_sw;
	char start[128] = "";
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--version")) { puts("milux-store " VERSION); return 0; }
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { puts("usage: milux-store [featured|categories|search|updates|app <pkgname>]"); return 0; }
		if (!strcmp(argv[i], "app") && i + 1 < argc) { snprintf(start, sizeof start, "app:%s", argv[++i]); continue; }
		snprintf(start, sizeof start, "%s", argv[i]);
	}
	if (other_instance(start)) return 0;

	static const char *const main_fonts[] = {
		"/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf", "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
		"/usr/share/fonts/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", NULL };
	static const char *const fb_fonts[] = {
		"/usr/share/fonts/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", NULL };
	if (!load_font(&font, main_fonts)) { fprintf(stderr, "milux-store: no usable TTF font found\n"); return 1; }
	have_fallback = load_font(&fallback, fb_fonts);
	const char *fs = getenv("MILUX_STORE_SCALE");
	if (fs && atoi(fs) > 0 && atoi(fs) <= 3) forced_scale = atoi(fs);
	theme_load();
	char thd[PATH_MAX];
	theme_path("", thd, sizeof thd);
	mkdirs(thd);
	int thfd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (thfd >= 0) inotify_add_watch(thfd, thd, IN_CLOSE_WRITE | IN_MOVED_TO);
	mkdirs(cachedir);

	signal(SIGPIPE, SIG_IGN);
	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGCHLD); sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGUSR1);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);

	dpy = wl_display_connect(NULL);
	if (!dpy) { fprintf(stderr, "milux-store: cannot connect to Wayland\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !wm) { fprintf(stderr, "milux-store: compositor lacks wl_shm/xdg-shell\n"); return 1; }
	wl_display_roundtrip(dpy);
	set_scale();
	if (tim && seat) { ti = zwp_text_input_manager_v3_get_text_input(tim, seat); zwp_text_input_v3_add_listener(ti, &ti_l, NULL); }
	{
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/milux-store.pid", rundir);
		FILE *f = fopen(p, "we");
		if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
	}
	surf = wl_compositor_create_surface(comp);
	xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
	xdg_surface_add_listener(xsurf, &xs_l, NULL);
	top = xdg_surface_get_toplevel(xsurf);
	xdg_toplevel_add_listener(top, &top_l, NULL);
	xdg_toplevel_set_title(top, "MiLux Store");
	xdg_toplevel_set_app_id(top, "milux-store");
	wl_surface_commit(surf);

	/* the window is mapped first; the lists are read while sway configures it */
	apps_load();
	db_read();
	catalog_check();
	stack[0] = PG_FEAT;
	if (start[0]) go_named(start);

	int wfd = wl_display_get_fd(dpy);
	while (!quit) {
		long long t = now_ms();
		if (fling && !frame_pending) fling_step();
		if (configured && dirty && !frame_pending) draw();
		while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
		if (wl_display_flush(dpy) < 0 && errno != EAGAIN) { wl_display_cancel_read(dpy); break; }

		long long dl = -1;
#define DL(v) do { long long _v = (v); if (_v > 0 && (dl < 0 || _v < dl)) dl = _v; } while (0)
		if (fling || nav.on) DL(t + 16);
		if (buf && !dirty && !down && !fling) DL(last_draw + (busy ? 4000 : 2000));
		int prog_shown = 0;
		for (int i = 0; i < nrows; i++) if (rows[i].type == R_PROG) prog_shown = 1;
		if (op.kind && prog_shown && activated) DL(t + 250);       /* the progress segment and the elapsed time */
		int bfd = -1;
		short bev = 0;
		if (bus) {
			bfd = sd_bus_get_fd(bus);
			int e = sd_bus_get_events(bus);
			bev = e > 0 ? (short)e : POLLIN;
			uint64_t u;
			if (sd_bus_get_timeout(bus, &u) >= 0 && u != UINT64_MAX) { long long ms = (long long)(u / 1000); DL(ms > t ? ms : t + 1); }
		}
		int timeout = dl < 0 ? -1 : dl > t ? (int)(dl - t) : 0;

		struct pollfd pf[4 + NJOB];
		int np = 0;
		pf[np++] = (struct pollfd){ wfd, POLLIN, 0 };
		pf[np++] = (struct pollfd){ sfd, POLLIN, 0 };
		pf[np++] = (struct pollfd){ thfd, POLLIN, 0 };
		pf[np++] = (struct pollfd){ bfd, bev, 0 };
		int jix[NJOB];
		for (int i = 0; i < NJOB; i++) if (jobs[i].pid > 0 && jobs[i].fd >= 0) { jix[np - 4] = i; pf[np++] = (struct pollfd){ jobs[i].fd, POLLIN, 0 }; }
		int n = poll(pf, np, timeout);
		if (n > 0 && (pf[0].revents & POLLIN)) { if (wl_display_read_events(dpy) < 0) break; }
		else wl_display_cancel_read(dpy);
		if (n > 0 && (pf[0].revents & (POLLERR | POLLHUP))) break;
		if (wl_display_dispatch_pending(dpy) < 0) break;
		if (n > 0 && (pf[2].revents & POLLIN)) { char tb[1024]; while (read(thfd, tb, sizeof tb) > 0) {} theme_load(); dirty = 1; }
		if (bus) { while (sd_bus_process(bus, NULL) > 0) {} }
		if (n > 0)
			for (int k = 4; k < np; k++)
				if (pf[k].revents & (POLLIN | POLLHUP | POLLERR)) { job *j = &jobs[jix[k - 4]]; if (j->pid > 0 && j->fd >= 0) job_read(j); }
		if (n > 0 && (pf[1].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGCHLD) reap();
				else if (si.ssi_signo == SIGUSR1) {
					char p[PATH_MAX], b[128];
					snprintf(p, sizeof p, "%s/milux-store.page", rundir);
					read_line(p, b, sizeof b);
					unlink(p);
					go_named(b);
					dirty = 1;
				} else quit = 1;
			}
		}
		reap();
		t = now_ms();
		if (op.kind && prog_shown && activated) dirty = 1;
		if (buf && !busy && !dirty && !down && !fling && t - last_draw >= 2000) drop_buffer();
		if (buf && busy && !dirty && !down && !fling && t - last_draw >= 4000) drop_buffer();
	}
	{
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/milux-store.pid", rundir);
		unlink(p);
	}
	if (ti_enabled && ti) { zwp_text_input_v3_disable(ti); zwp_text_input_v3_commit(ti); wl_display_flush(dpy); }
	if (osk_shown) { char *a2[] = { "pkill", "-USR1", "-x", "wvkbd-mobintl", NULL }; spawn(NULL, 0, 0, a2); }
	if (bus) sd_bus_flush_close_unref(bus);
	return 0;
}
