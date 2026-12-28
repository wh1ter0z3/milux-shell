// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-videos: the MiLux video player (Sxmo on sway, Xiaomi Mi Pad 1).
 *
 * Plain Wayland client like milux-settings / milux-home (wl_shm + xdg-shell, stb_truetype text, no
 * toolkit) with GStreamer's playbin for playback.
 *
 * Library: videos in ~/Videos, ~/Downloads, ~/Movies and on removable media (/run/media/<user>/<x>,
 * /media/<x>), each scanned with one level of sub-folders, newest first. Durations and thumbnails
 * come from a nice'd child (`milux-videos --scan`, software decoding of one frame) and are cached in
 * ~/.cache/milux-videos (index + one small JPEG per file), so the UI process never decodes.
 *
 * Player: the toplevel gets a 1x1 black buffer stretched by wp_viewporter; GStreamer's glimagesink
 * renders into a sub-surface of ours (GstVideoOverlay, sharing our wl_display through a
 * GstGLDisplayWayland), and the controls are three small ARGB sub-surfaces above it (top bar,
 * bottom bar, centre bubble) that only exist while shown. H.264 goes to the Tegra VDE
 * (v4l2slh264dec), decided per stream from the caps; its NB12 dmabufs go to a sub-surface of ours,
 * scanned out by the display controller when the compositor offers it, else drawn with our own
 * GLES shader (see "zero copy" below). Anything else is decoded in software and uploaded by glimagesink.
 * Resume positions: ~/.cache/milux-videos/resume. Screen kept on with zwp_idle_inhibitor_v1.
 * Each video plays in its own process (`milux-videos <file>`, started by the library or a file
 * manager), so GStreamer and Mesa leave memory again when you go back.
 *
 * Usage: milux-videos [file]     (no file: the library, single instance)
 * Env: MILUX_VIDEOS_SW=1 software decoding only; MILUX_VIDEOS_NOSCANOUT=1 no direct scan-out;
 *      MILUX_VIDEOS_NOZC=1 the old nb12glconvert ! glimagesink path; MILUX_VIDEOS_STATS=1 frame counts;
 *      MILUX_VIDEOS_DEBUG=1 zero-copy mode/fps every 2 s; MILUX_VIDEOS_NOSYNC=1 frames as fast as decoded (benchmark);
 *      MILUX_VIDEOS_NO_AFILTER=1 leave resampling to the sound server.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/videooverlay.h>
#include <gst/app/gstappsink.h>
#include <gst/allocators/gstdmabuf.h>
#include <gst/gl/gl.h>
#include <gst/gl/wayland/gstgldisplay_wayland.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include <stb_image_write.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

/* ---------- theme: the library follows the MiLux dark / light scheme (~/.config/milux/scheme from
 * milux-theme, watched with inotify); the player stays dark ---------- */
static struct { uint32_t bg, card, press, thumb, text, dim, sep, faint, accent; } pal;
#define C_BG     pal.bg
#define C_CARD   pal.card
#define C_PRESS  pal.press
#define C_THUMB  pal.thumb
#define C_ACCENT pal.accent
#define C_TEXT   pal.text
#define C_DIM    pal.dim
#define C_WHITE  0xffffff
#define C_BLACK  0x000000

static void theme_dir(char *out, size_t n)
{
	const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
	if (x && *x) snprintf(out, n, "%s/milux", x);
	else snprintf(out, n, "%s/.config/milux", h ? h : "/tmp");
}

static void theme_load(void)
{
	char p[4200], b[16] = "";
	theme_dir(p, 4096);
	strcat(p, "/scheme");
	FILE *f = fopen(p, "re");
	if (f) { if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f); }
	if (!strncmp(b, "light", 5)) { pal.bg = 0xf2f2f7; pal.card = 0xffffff; pal.press = 0xe3e4ea; pal.thumb = 0xe6e7ec; pal.text = 0x17181d; pal.dim = 0x6e7180; pal.sep = 0xdcdde3; pal.faint = 0xc4c6ce; }
	else { pal.bg = 0x15161a; pal.card = 0x24262e; pal.press = 0x353845; pal.thumb = 0x30323c; pal.text = 0xf2f2f5; pal.dim = 0x9a9caa; pal.sep = 0x30323c; pal.faint = 0x3a3d48; }
	pal.accent = 0x4f7cff;
	/* Material 3 roles from the wallpaper (milux-home writes them for the scheme in effect) */
	theme_dir(p, 4096);
	strcat(p, "/palette");
	int light = !strncmp(b, "light", 5), ok = 0;
	if ((f = fopen(p, "re"))) {
		char l[128], k[64];
		unsigned v;
		while (fgets(l, sizeof l, f)) {
			if (!strncmp(l, "scheme=", 7)) ok = !strncmp(l + 7, "light", 5) == light;
			if (!ok || sscanf(l, "%63[a-z_]=%x", k, &v) != 2) continue;
			if (!strcmp(k, "surface")) pal.bg = v;
			else if (!strcmp(k, "surface_container")) pal.card = v;
			else if (!strcmp(k, "surface_container_highest")) { pal.thumb = v; pal.press = v; }
			else if (!strcmp(k, "on_surface")) pal.text = v;
			else if (!strcmp(k, "on_surface_variant")) pal.dim = v;
			else if (!strcmp(k, "outline_variant")) { pal.sep = v; pal.faint = v; }
			else if (!strcmp(k, "primary")) pal.accent = v;
		}
		fclose(f);
	}
}

#define THUMB_W 384            /* JPEG width made by the scanner (device px) */

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* ================= helpers ================= */
static char homedir[PATH_MAX], cachedir[PATH_MAX], rundir[PATH_MAX];

static void mkdirs(const char *path)
{
	char t[PATH_MAX];
	snprintf(t, sizeof t, "%s", path);
	for (char *p = t + 1; *p; p++)
		if (*p == '/') { *p = 0; mkdir(t, 0755); *p = '/'; }
	mkdir(t, 0755);
}

static const char *const video_ext[] = { "mp4", "m4v", "mkv", "webm", "avi", "mov", "3gp", "ts", "m2ts", "mts",
	"mpg", "mpeg", "ogv", "wmv", "flv", "h264", "264", "vob", NULL };

static int is_video(const char *name)
{
	const char *dot = strrchr(name, '.');
	if (!dot || dot == name) return 0;
	for (int i = 0; video_ext[i]; i++) if (!strcasecmp(dot + 1, video_ext[i])) return 1;
	return 0;
}

static uint64_t fnv(const void *p, size_t n, uint64_t h)
{
	const unsigned char *s = p;
	for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 0x100000001b3ULL; }
	return h;
}

static void fmt_time(char *b, size_t n, long long ms)
{
	if (ms < 0) ms = 0;
	long long s = ms / 1000;
	if (s >= 3600) snprintf(b, n, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
	else snprintf(b, n, "%lld:%02lld", s / 60, s % 60);
}

/* ================= library data ================= */
typedef struct {
	char *path, *name, *where;
	time_t mtime;
	off_t size;
	char key[17];
	int meta;                    /* 0 unknown, 1 known, -1 scanner failed on it */
	int dur_ms, has_thumb;
	uint32_t *thumb;             /* cover-scaled to the row's thumbnail box, device px */
	int tw, th, tfail;
} item;
static item *items;
static int nitems;

typedef struct { char key[17]; int dur_ms, thumb; } meta_ent;
static meta_ent *metas;
static int nmetas, capmetas;

typedef struct { char *path; int pos_ms; } resume_ent;
static resume_ent *resumes;
static int nresumes;

static meta_ent *meta_find(const char *key)
{
	for (int i = 0; i < nmetas; i++) if (!strcmp(metas[i].key, key)) return &metas[i];
	return NULL;
}

static void meta_add(const char *key, int dur, int thumb, int save)
{
	meta_ent *m = meta_find(key);
	if (!m) {
		if (nmetas == capmetas) { capmetas = capmetas ? capmetas * 2 : 64; metas = realloc(metas, capmetas * sizeof *metas); }
		m = &metas[nmetas++];
		snprintf(m->key, sizeof m->key, "%s", key);
	}
	m->dur_ms = dur; m->thumb = thumb;
	if (save) {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/index", cachedir);
		FILE *f = fopen(p, "ae");
		if (f) { fprintf(f, "%s %d %d\n", key, dur, thumb); fclose(f); }
	}
}

static void load_meta(void)
{
	char p[PATH_MAX], line[256], key[64];
	snprintf(p, sizeof p, "%s/index", cachedir);
	FILE *f = fopen(p, "re");
	if (!f) return;
	int d, t;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "%63s %d %d", key, &d, &t) == 3 && strlen(key) == 16) meta_add(key, d, t, 0);
	fclose(f);
}

static int resume_get(const char *path)
{
	for (int i = 0; i < nresumes; i++) if (!strcmp(resumes[i].path, path)) return resumes[i].pos_ms;
	return 0;
}

static void resume_save_file(void)
{
	char p[PATH_MAX], t[PATH_MAX + 8];
	snprintf(p, sizeof p, "%s/resume", cachedir);
	snprintf(t, sizeof t, "%s.tmp", p);
	FILE *f = fopen(t, "we");
	if (!f) return;
	for (int i = 0; i < nresumes && i < 300; i++) fprintf(f, "%d\t%s\n", resumes[i].pos_ms, resumes[i].path);
	fclose(f);
	rename(t, p);
}

/* pos_ms 0 = forget; the most recent entry goes first */
static void resume_set(const char *path, int pos_ms)
{
	int i;
	for (i = 0; i < nresumes; i++) if (!strcmp(resumes[i].path, path)) break;
	if (i < nresumes) {
		if (resumes[i].pos_ms == pos_ms && (i == 0 || !pos_ms)) return;
		char *pp = resumes[i].path;
		memmove(resumes + i, resumes + i + 1, (nresumes - i - 1) * sizeof *resumes);
		nresumes--;
		if (!pos_ms) { free(pp); resume_save_file(); return; }
		memmove(resumes + 1, resumes, nresumes * sizeof *resumes);
		resumes[0].path = pp; resumes[0].pos_ms = pos_ms; nresumes++;
	} else {
		if (!pos_ms) return;
		resumes = realloc(resumes, (nresumes + 1) * sizeof *resumes);
		memmove(resumes + 1, resumes, nresumes * sizeof *resumes);
		resumes[0].path = strdup(path); resumes[0].pos_ms = pos_ms; nresumes++;
	}
	resume_save_file();
}

static void load_resumes(void)
{
	char p[PATH_MAX], line[PATH_MAX + 32];
	snprintf(p, sizeof p, "%s/resume", cachedir);
	FILE *f = fopen(p, "re");
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		char *tab = strchr(line, '\t'), *nl = strchr(line, '\n');
		if (!tab) continue;
		if (nl) *nl = 0;
		resumes = realloc(resumes, (nresumes + 1) * sizeof *resumes);
		resumes[nresumes].pos_ms = atoi(line);
		resumes[nresumes].path = strdup(tab + 1);
		nresumes++;
	}
	fclose(f);
}

static void free_items(void)
{
	for (int i = 0; i < nitems; i++) { free(items[i].path); free(items[i].name); free(items[i].where); free(items[i].thumb); }
	free(items);
	items = NULL; nitems = 0;
}

static int capitems;
static item *scan_list;          /* the scan builds a new list, then it replaces `items` if different */
static int scan_n, scan_cap;

static void scan_add(const char *dir, const char *name, const char *where)
{
	char p[PATH_MAX];
	struct stat sb;
	snprintf(p, sizeof p, "%s/%s", dir, name);
	if (stat(p, &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_size < 1024) return;
	for (int i = 0; i < scan_n; i++) if (!strcmp(scan_list[i].path, p)) return;
	if (scan_n == scan_cap) { scan_cap = scan_cap ? scan_cap * 2 : 64; scan_list = realloc(scan_list, scan_cap * sizeof *scan_list); }
	item *it = &scan_list[scan_n++];
	memset(it, 0, sizeof *it);
	it->path = strdup(p);
	char nm[256];
	snprintf(nm, sizeof nm, "%s", name);
	char *dot = strrchr(nm, '.');
	if (dot && dot != nm) *dot = 0;
	it->name = strdup(nm);
	it->where = strdup(where);
	it->mtime = sb.st_mtime;
	it->size = sb.st_size;
	uint64_t h = fnv(p, strlen(p), 0xcbf29ce484222325ULL);
	h = fnv(&sb.st_size, sizeof sb.st_size, h);
	h = fnv(&sb.st_mtime, sizeof sb.st_mtime, h);
	snprintf(it->key, sizeof it->key, "%016llx", (unsigned long long)h);
}

/* root and one level of sub-folders */
static void scan_root(const char *root, const char *label)
{
	DIR *d = opendir(root);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", root, e->d_name);
		struct stat sb;
		if (stat(p, &sb) < 0) continue;
		if (S_ISREG(sb.st_mode) && is_video(e->d_name)) scan_add(root, e->d_name, label);
		else if (S_ISDIR(sb.st_mode)) {
			DIR *d2 = opendir(p);
			if (!d2) continue;
			char lab[300];
			snprintf(lab, sizeof lab, "%s/%s", label, e->d_name);
			struct dirent *e2;
			while ((e2 = readdir(d2)))
				if (e2->d_name[0] != '.' && is_video(e2->d_name)) scan_add(p, e2->d_name, lab);
			closedir(d2);
		}
	}
	closedir(d);
}

static void scan_mounts(const char *base, int depth)
{
	DIR *d = opendir(base);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", base, e->d_name);
		struct stat sb;
		if (stat(p, &sb) < 0 || !S_ISDIR(sb.st_mode)) continue;
		if (depth > 1) scan_mounts(p, depth - 1);
		else scan_root(p, e->d_name);
	}
	closedir(d);
}

static int item_cmp(const void *a, const void *b)
{
	const item *x = a, *y = b;
	if (x->mtime != y->mtime) return x->mtime < y->mtime ? 1 : -1;
	return strcasecmp(x->name, y->name);
}

static void apply_meta(item *it)
{
	meta_ent *m = meta_find(it->key);
	if (m) { it->meta = 1; it->dur_ms = m->dur_ms; it->has_thumb = m->thumb; }
}

/* returns 1 when the list changed */
static int rescan(void)
{
	scan_n = 0;
	const char *sub[] = { "Videos", "Downloads", "Movies", NULL };
	for (int i = 0; sub[i]; i++) {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", homedir, sub[i]);
		scan_root(p, sub[i]);
	}
	scan_mounts("/run/media", 2);
	scan_mounts("/media", 1);
	qsort(scan_list, scan_n, sizeof *scan_list, item_cmp);
	int same = scan_n == nitems;
	for (int i = 0; same && i < scan_n; i++) if (strcmp(scan_list[i].key, items[i].key)) same = 0;
	if (same) {
		for (int i = 0; i < scan_n; i++) { free(scan_list[i].path); free(scan_list[i].name); free(scan_list[i].where); }
		return 0;
	}
	/* keep loaded thumbnails of files that stay */
	for (int i = 0; i < scan_n; i++) {
		apply_meta(&scan_list[i]);
		for (int j = 0; j < nitems; j++)
			if (items[j].thumb && !strcmp(items[j].key, scan_list[i].key)) {
				scan_list[i].thumb = items[j].thumb; scan_list[i].tw = items[j].tw; scan_list[i].th = items[j].th;
				items[j].thumb = NULL;
				break;
			}
	}
	free_items();
	items = malloc((scan_n ? scan_n : 1) * sizeof *items);
	memcpy(items, scan_list, scan_n * sizeof *items);
	nitems = scan_n; capitems = scan_n;
	return 1;
}

/* ================= wayland state ================= */
static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_subcompositor *subcomp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct wl_touch *touch;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct wl_output *output;
static struct wp_viewporter *vporter;
static struct zwp_idle_inhibit_manager_v1 *inhib_mgr;
static struct zwp_idle_inhibitor_v1 *inhibitor;
static struct wl_surface *surf;
static struct xdg_surface *xsurf;
static struct xdg_toplevel *top;
static struct wp_viewport *viewport;
static struct zwp_linux_dmabuf_v1 *dmabuf_mgr;
static struct wp_single_pixel_buffer_manager_v1 *spb_mgr;

static int W = 768, H = 1024, S = 1, out_scale = 1;
static int configured, quit, activated, suspended;
static int dirty = 1, frame_pending;
static long long last_draw;

/* the drawing target (library buffer or a panel buffer) */
static uint32_t *pix;
static int bufw, bufh;

/* library buffer */
static struct wl_buffer *lbuf;
static uint32_t *lpix;
static size_t lsize;
static int lbw, lbh, lbusy;

/* 1x1 black buffer: the toplevel in player mode, stretched by wp_viewporter */
static struct wl_buffer *blackbuf;

enum { M_LIBRARY, M_PLAYER };
static int mode = M_LIBRARY;
static int fullscreen;

/* ================= drawing primitives (device px, premultiplied ARGB / XRGB) ================= */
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
	uint32_t a = A + mul8(o >> 24, ia);
	uint32_t r = mul8(rgb >> 16 & 255, A) + mul8(o >> 16 & 255, ia);
	uint32_t g = mul8(rgb >> 8 & 255, A) + mul8(o >> 8 & 255, ia);
	uint32_t b = mul8(rgb & 255, A) + mul8(o & 255, ia);
	*d = a << 24 | r << 16 | g << 8 | b;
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
	if (r < 0) r = 0;
	fill_rect(x, y + r, w, h - 2 * r, c, a);
	fill_rect(x + r, y, w - 2 * r, r, c, a);
	fill_rect(x + r, y + h - r, w - 2 * r, r, c, a);
	for (int j = 0; j < r; j++)
		for (int i = 0; i < r; i++) {
			float dx = r - i - 0.5f, dy = r - j - 0.5f;
			float cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
			if (cov <= 0) continue;
			int A = cov >= 1 ? a : (int)(cov * a);
			blend(x + i, y + j, c, A);
			blend(x + w - 1 - i, y + j, c, A);
			blend(x + i, y + h - 1 - j, c, A);
			blend(x + w - 1 - i, y + h - 1 - j, c, A);
		}
}

static void disk(float cx, float cy, float R, uint32_t c, int a)
{
	for (int y = (int)(cy - R - 1); y <= (int)(cy + R + 1); y++)
		for (int x = (int)(cx - R - 1); x <= (int)(cx + R + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			float cov = R - sqrtf(dx * dx + dy * dy) + 0.5f;
			if (cov > 0) blend(x, y, c, cov >= 1 ? a : (int)(cov * a));
		}
}

static void triangle(float ax, float ay, float bx, float by, float qx, float qy, uint32_t c, int a)
{
	if ((bx - ax) * (qy - ay) - (by - ay) * (qx - ax) < 0) { float t = bx; bx = qx; qx = t; t = by; by = qy; qy = t; }
	float vx[3] = { ax, bx, qx }, vy[3] = { ay, by, qy }, nx[3], ny[3], off[3];
	for (int k = 0; k < 3; k++) {
		int m = (k + 1) % 3;
		float ex = vx[m] - vx[k], ey = vy[m] - vy[k], l = sqrtf(ex * ex + ey * ey);
		nx[k] = -ey / l; ny[k] = ex / l;
		off[k] = nx[k] * vx[k] + ny[k] * vy[k];
	}
	int x0 = (int)fminf(ax, fminf(bx, qx)) - 1, x1 = (int)fmaxf(ax, fmaxf(bx, qx)) + 2;
	int y0 = (int)fminf(ay, fminf(by, qy)) - 1, y1 = (int)fmaxf(ay, fmaxf(by, qy)) + 2;
	for (int y = y0; y < y1; y++)
		for (int x = x0; x < x1; x++) {
			float px = x + 0.5f, py = y + 0.5f, d = 1e9f;
			for (int k = 0; k < 3; k++) d = fminf(d, nx[k] * px + ny[k] * py - off[k]);
			float cov = d + 0.5f;
			if (cov > 0) blend(x, y, c, cov >= 1 ? a : (int)(cov * a));
		}
}

/* thick anti-aliased line with round caps */
static void seg(float x0, float y0, float x1, float y1, float w, uint32_t c, int a)
{
	float r = w / 2, dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
	int bx0 = (int)(fminf(x0, x1) - r - 1), bx1 = (int)(fmaxf(x0, x1) + r + 2);
	int by0 = (int)(fminf(y0, y1) - r - 1), by1 = (int)(fmaxf(y0, y1) + r + 2);
	for (int y = by0; y < by1; y++)
		for (int x = bx0; x < bx1; x++) {
			float px = x + 0.5f - x0, py = y + 0.5f - y0;
			float t = l2 > 0 ? (px * dx + py * dy) / l2 : 0;
			if (t < 0) t = 0;
			if (t > 1) t = 1;
			float ex = px - t * dx, ey = py - t * dy;
			float cov = r - sqrtf(ex * ex + ey * ey) + 0.5f;
			if (cov > 0) blend(x, y, c, cov >= 1 ? a : (int)(cov * a));
		}
}

/* ring arc from angle a0 to a1 (radians, clockwise on screen, 0 = right) */
static void arc(float cx, float cy, float R, float t, float a0, float a1, uint32_t c, int a)
{
	for (int y = (int)(cy - R - t); y <= (int)(cy + R + t); y++)
		for (int x = (int)(cx - R - t); x <= (int)(cx + R + t); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = sqrtf(dx * dx + dy * dy);
			float cov = t / 2 - fabsf(d - R) + 0.5f;
			if (cov <= 0) continue;
			float an = atan2f(dy, dx);
			while (an < a0) an += 2 * (float)M_PI;
			if (an > a1) continue;
			blend(x, y, c, cov >= 1 ? a : (int)(cov * a));
		}
}

/* ================= text (glyph cache, from milux-settings) ================= */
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

static void gc_clear(void)
{
	for (int i = 0; i < GC_N; i++) { free(gcache[i].bm); gcache[i].bm = NULL; gcache[i].used = 0; }
	gc_count = 0;
}

static gent *glyph_get(stbtt_fontinfo *f, int g, int px, int sub)
{
	uint32_t key = (uint32_t)g | (uint32_t)(f == &fallback) << 16 | (uint32_t)sub << 18 | (uint32_t)px << 20;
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
	int gw = x1 - x0, gh = y1 - y0;
	e->key = key; e->used = 1; e->x0 = x0; e->y0 = y0; e->w = 0; e->h = 0; e->bm = NULL;
	gc_count++;
	if (gw <= 0 || gh <= 0 || gw > 1000 || gh > 1000) return e;
	uint8_t *bm = calloc((size_t)gw * gh, 1);
	if (!bm) return e;
	stbtt_MakeGlyphBitmapSubpixel(f, bm, gw, gh, gw, sc, sc, sx, 0, g);
	e->w = gw; e->h = gh; e->bm = bm;
	return e;
}

static int text_width(const char *s, int px)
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
		w += sc * adv;
		prev = g; pf = f;
	}
	return (int)(w + 0.5f);
}

static int cap_height(int px)
{
	static int caph;
	if (!caph) { int x0, y0, x1; stbtt_GetCodepointBox(&font, 'H', &x0, &y0, &x1, &caph); if (caph <= 0) caph = 1; }
	return (int)(caph * stbtt_ScaleForPixelHeight(&font, px) + 0.5f);
}

/* left edge at x, middle of the cap height at cy; returns the width */
static int draw_text(const char *s, int x, int cy, int px, uint32_t c, int a)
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
		int sub = (int)((pen - floorf(pen)) * 4) & 3;
		gent *e = glyph_get(f, g, px, sub);
		if (e->bm) {
			int ox = (int)floorf(pen) + e->x0, oy = base + e->y0;
			for (int j = 0; j < e->h; j++) {
				int yy = oy + j;
				if (yy < cy0 || yy >= cy1) continue;
				const uint8_t *r = e->bm + j * e->w;
				for (int i = 0; i < e->w; i++) if (r[i]) blend(ox + i, yy, c, a >= 255 ? r[i] : mul8(r[i], a));
			}
		}
		pen += sc * adv;
		prev = g; pf = f;
	}
	return (int)(pen - x + 0.5f);
}

static void text_centered(const char *s, int cx, int cy, int px, uint32_t c, int a)
{
	draw_text(s, cx - text_width(s, px) / 2, cy, px, c, a);
}

/* cut s (in place, buffer n) so it fits w, with an ellipsis */
static void ellipsize(char *s, size_t n, int px, int w)
{
	if (text_width(s, px) <= w) return;
	size_t len = strlen(s);
	while (len > 0) {
		len--;
		while (len > 0 && ((unsigned char)s[len] & 0xc0) == 0x80) len--;
		char t[600];
		snprintf(t, sizeof t, "%.*s…", (int)len, s);
		if (text_width(t, px) <= w || len == 0) { snprintf(s, n, "%s", t); return; }
	}
}

/* split a name over two lines at a break character (space _ - .) that fits; line 2 ellipsized */
static int wrap2(const char *s, int px, int w, char *l1, char *l2, size_t n)
{
	snprintf(l1, n, "%s", s);
	l2[0] = 0;
	if (text_width(s, px) <= w) return 1;
	int best = -1;
	for (int i = 1; s[i]; i++) {
		if (s[i] != ' ' && s[i] != '_' && s[i] != '-' && s[i] != '.') continue;
		char t[600];
		snprintf(t, sizeof t, "%.*s", i + (s[i] != ' '), s);
		if (text_width(t, px) <= w) best = i; else break;
	}
	int cut;
	if (best > 0) cut = best + (s[best] != ' ');
	else {           /* no break char: hard cut at the last fitting UTF-8 boundary */
		cut = 0;
		for (int i = 1; s[i - 1]; i++) {
			if (((unsigned char)s[i] & 0xc0) == 0x80) continue;
			char t[600];
			snprintf(t, sizeof t, "%.*s", i, s);
			if (text_width(t, px) > w) break;
			cut = i;
		}
	}
	snprintf(l1, n, "%.*s", cut, s);
	const char *r = s + cut;
	while (*r == ' ') r++;
	snprintf(l2, n, "%s", r);
	ellipsize(l2, n, px, w);
	return 2;
}

/* ================= icons ================= */
static void icon_play(float cx, float cy, float s, uint32_t c, int a)
{
	triangle(cx - s * 0.38f, cy - s * 0.5f, cx - s * 0.38f, cy + s * 0.5f, cx + s * 0.5f, cy, c, a);
}

static void icon_pause(float cx, float cy, float s, uint32_t c, int a)
{
	int bw = (int)(s * 0.28f), bh = (int)(s * 0.9f), gap = (int)(s * 0.22f);
	round_rect((int)(cx - gap / 2 - bw), (int)(cy - bh / 2), bw, bh, bw / 4, c, a);
	round_rect((int)(cx + gap / 2), (int)(cy - bh / 2), bw, bh, bw / 4, c, a);
}

/* circular arrow; dir -1 = back (counter-clockwise), +1 = forward; with a label inside */
static void icon_skip(float cx, float cy, float R, int dir, const char *label, uint32_t c, int a)
{
	float t = R * 0.14f, pi = (float)M_PI;
	/* gap at the top; the arrow head sits at the gap end on the side we turn towards */
	if (dir < 0) {
		arc(cx, cy, R, t, -pi / 2 + 0.55f, 3 * pi / 2 - 0.05f, c, a);
		float ex = cx + R * cosf(-pi / 2 + 0.55f), ey = cy + R * sinf(-pi / 2 + 0.55f);
		(void)ex; (void)ey;
		float hx = cx, hy = cy - R;
		triangle(hx - R * 0.42f, hy, hx + R * 0.05f, hy - R * 0.32f, hx + R * 0.05f, hy + R * 0.32f, c, a);
	} else {
		arc(cx, cy, R, t, -pi / 2 + 0.05f, 3 * pi / 2 - 0.55f, c, a);
		float hx = cx, hy = cy - R;
		triangle(hx + R * 0.42f, hy, hx - R * 0.05f, hy - R * 0.32f, hx - R * 0.05f, hy + R * 0.32f, c, a);
	}
	if (label) text_centered(label, (int)cx, (int)cy, (int)(R * 0.78f), c, a);
}

static void icon_back(float cx, float cy, float s, uint32_t c, int a)
{
	float w = s * 0.13f;
	seg(cx + s * 0.18f, cy - s * 0.36f, cx - s * 0.2f, cy, w, c, a);
	seg(cx - s * 0.2f, cy, cx + s * 0.18f, cy + s * 0.36f, w, c, a);
}

/* a film/play glyph for the empty library */
static void icon_film(float cx, float cy, float s, uint32_t c, int a)
{
	round_rect((int)(cx - s / 2), (int)(cy - s * 0.36f), (int)s, (int)(s * 0.72f), (int)(s * 0.12f), c, a);
	icon_play(cx + s * 0.04f, cy, s * 0.34f, C_BG, 255);
}

/* ================= buffers ================= */
static void lbuf_release(void *d, struct wl_buffer *b)
{
	(void)d;
	if (b == lbuf) lbusy = 0;
	else wl_buffer_destroy(b);
}
static const struct wl_buffer_listener lbuf_l = { lbuf_release };

static struct wl_buffer *shm_buffer(int w, int h, uint32_t fmt, uint32_t **px, size_t *size)
{
	size_t sz = (size_t)w * h * 4;
	int fd = memfd_create("milux-videos", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, sz) < 0) { if (fd >= 0) close(fd); return NULL; }
	void *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { close(fd); return NULL; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, sz);
	struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, fmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	if (px) *px = m; else munmap(m, sz);
	if (size) *size = sz;
	return b;
}

static void make_1x1(void)
{
	uint32_t *p;
	size_t sz;
	/* a single-pixel buffer: the compositor knows it is black and leaves it out (direct scan-out of the video) */
	if (!blackbuf && spb_mgr) blackbuf = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(spb_mgr, 0, 0, 0, UINT32_MAX);
	if (!blackbuf) { blackbuf = shm_buffer(1, 1, WL_SHM_FORMAT_XRGB8888, &p, &sz); if (blackbuf) { p[0] = 0xff000000u; munmap(p, sz); } }
}

static void drop_lbuf(void)
{
	if (!lbuf) return;
	if (lbusy) lbusy = 0;          /* sway still holds it: destroyed on release */
	else wl_buffer_destroy(lbuf);
	lbuf = NULL;
	munmap(lpix, lsize);
	lpix = NULL;
}

static int make_lbuf(void)
{
	int bw = W * S, bh = H * S;
	if (lbuf && bw == lbw && bh == lbh) return 1;
	drop_lbuf();
	lbuf = shm_buffer(bw, bh, WL_SHM_FORMAT_XRGB8888, &lpix, &lsize);
	if (!lbuf) return 0;
	wl_buffer_add_listener(lbuf, &lbuf_l, NULL);
	lbw = bw; lbh = bh;
	return 1;
}

/* ================= panels (player controls: small ARGB sub-surfaces) ================= */
typedef struct {
	struct wl_surface *s;
	struct wl_subsurface *ss;
	struct wl_buffer *b;
	uint32_t *px;
	size_t sz;
	int bw, bh, busy, shown;
	int x, y, w, h;              /* logical */
} panel;
enum { P_TOP, P_BOT, P_BUB, NPANEL };
static panel panels[NPANEL];
/* The panels must be created after glimagesink's sub-surface (a new sub-surface goes on top of its
 * siblings): created once the first frame is up, destroyed with the pipeline. glimagesink renders
 * into a sub-surface of the toplevel itself (a sub-surface of a sub-surface did not show on sway). */
static int panels_ok;

static void pbuf_release(void *d, struct wl_buffer *b)
{
	panel *p = d;
	if (p && b == p->b) p->busy = 0;
	else wl_buffer_destroy(b);
}
static const struct wl_buffer_listener pbuf_l = { pbuf_release };

static void panel_drop_buffer(panel *p)
{
	if (!p->b) return;
	if (p->busy) wl_buffer_set_user_data(p->b, NULL);   /* destroyed on release */
	else wl_buffer_destroy(p->b);
	p->b = NULL; p->busy = 0;
	munmap(p->px, p->sz);
	p->px = NULL;
}

static void empty_input(struct wl_surface *s)
{
	struct wl_region *r = wl_compositor_create_region(comp);
	wl_surface_set_input_region(s, r);
	wl_region_destroy(r);
}

static void create_panels(void)
{
	if (panels_ok) return;
	for (int i = 0; i < NPANEL; i++) {
		panel *p = &panels[i];
		p->s = wl_compositor_create_surface(comp);
		p->ss = wl_subcompositor_get_subsurface(subcomp, p->s, surf);
		wl_subsurface_set_desync(p->ss);
		empty_input(p->s);
		p->shown = 0;
	}
	panels_ok = 1;
}

static void panel_drop_buffer(panel *p);
static void destroy_panels(void)
{
	if (!panels_ok) return;
	for (int i = 0; i < NPANEL; i++) {
		panel *p = &panels[i];
		panel_drop_buffer(p);
		wl_subsurface_destroy(p->ss);
		wl_surface_destroy(p->s);
		p->s = NULL; p->ss = NULL; p->shown = 0;
	}
	panels_ok = 0;
	wl_surface_commit(surf);
}

/* begins drawing into a panel: (re)allocates its buffer, clears it, makes it the target */
static int panel_begin(panel *p)
{
	int bw = p->w * S, bh = p->h * S;
	if (bw <= 0 || bh <= 0) return 0;
	if (p->b && (p->busy || p->bw != bw || p->bh != bh)) panel_drop_buffer(p);
	if (!p->b) {
		p->b = shm_buffer(bw, bh, WL_SHM_FORMAT_ARGB8888, &p->px, &p->sz);
		if (!p->b) return 0;
		wl_buffer_add_listener(p->b, &pbuf_l, p);
		p->bw = bw; p->bh = bh;
	}
	pix = p->px; bufw = bw; bufh = bh;
	memset(pix, 0, p->sz);
	clip_reset();
	return 1;
}

static void panel_end(panel *p)
{
	wl_subsurface_set_position(p->ss, p->x, p->y);
	wl_surface_set_buffer_scale(p->s, S);
	wl_surface_attach(p->s, p->b, 0, 0);
	wl_surface_damage_buffer(p->s, 0, 0, p->bw, p->bh);
	wl_surface_commit(p->s);
	p->busy = 1;
	p->shown = 1;
}

static void panel_hide(panel *p)
{
	if (!p->s || !p->shown) return;
	wl_surface_attach(p->s, NULL, 0, 0);
	wl_surface_commit(p->s);
	p->shown = 0;
	panel_drop_buffer(p);
}

/* ================= player state ================= */
static int gst_ready;
static GstGLDisplay *gldisp;
static GstElement *pipe_, *vbin, *ident, *vsink, *nbinq, *nbconv, *nbqueue;
static GstBus *bus;
static GPollFD busfd = { -1, 0, 0 };
static GstCaps *nb12_caps;           /* nb12glconvert's sink caps; NULL = no hardware path */
static int hw_off, pipe_hw, branch_hw, used_hw, sw_retry;   /* hw_off: no plugin / MILUX_VIDEOS_SW */
static char cur_path[PATH_MAX], cur_name[256];
static int want_play, started, eos, buffering_pct = 100;
static long long dur_ms, pos_ms, start_resume_ms;
static long long seek_target = -1;   /* shown while a seek is in flight */
static char errmsg[256];

static int ctl_visible;
static long long ctl_hide_at;        /* 0 = stay */
static char bubble[64];
static int bubble_side;              /* -1 left, 0 centre, 1 right */
static long long bubble_until;
static int dragging_seek;
static long long drag_ms;
static long long last_seek_sent, pos_tick, resume_tick;
static int ctl_dirty;

/* control geometry (logical, window coords) */
typedef struct { int x, y, w, h; } rect;
static rect r_back, r_play, r_rew, r_fwd, r_bar;
static int bar_y_abs;

static void set_inhibit(int on)
{
	if (!inhib_mgr) return;
	if (on && !inhibitor) { inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(inhib_mgr, surf); wl_surface_commit(surf); }
	else if (!on && inhibitor) { zwp_idle_inhibitor_v1_destroy(inhibitor); inhibitor = NULL; wl_surface_commit(surf); }
}

static void show_bubble(const char *s, int side, int ms)
{
	snprintf(bubble, sizeof bubble, "%s", s);
	bubble_side = side;
	bubble_until = now_ms() + ms;
	ctl_dirty = 1;
}

static void show_controls(int autohide)
{
	ctl_visible = 1;
	ctl_hide_at = (autohide && want_play && !eos) ? now_ms() + 3000 : 0;
	ctl_dirty = 1;
}

static void hide_controls(void)
{
	ctl_visible = 0;
	ctl_hide_at = 0;
	ctl_dirty = 1;
}

/* ---------- zero copy: VDE NB12 frames on our own sub-surface ----------
 * The hardware branch ends in an appsink. Each decoded frame (Tegra VDE, YUV420 block-linear, three planes
 * in dmabufs) goes to a sub-surface of ours ("vsurf", below the control panels) in one of two ways:
 *  - scan-out: the decoder's own buffer is attached as a linux-dmabuf wl_buffer (YU12, modifier
 *    16BX2_BLOCK(0)) and the display controller shows it on a plane, scaled and rotated: no GPU, no copy.
 *    MiLux's wlroots accepts such scan-out-only buffers; it offers them in a SCANOUT tranche of the
 *    surface's dmabuf feedback while the surface is the only thing on screen (fullscreen, no panels), and
 *    would draw them black if it had to composite them (then it sends composition feedback at once).
 *  - GL: when no scan-out is offered (controls or a keyboard/notification on top, a size the plane cannot
 *    take), we detile and convert the frame ourselves with GLES 3 into an EGL window on the same surface,
 *    at most at the size it is shown at (a 4K frame is sampled down to the panel, not converted at 4K).
 * Before showing our own panels we switch to GL first (re-rendering the frame on screen), so the video does
 * not go black under them. The appsink syncs to the clock (A/V sync) and drops frames that come too late.
 * MILUX_VIDEOS_NOSCANOUT=1: GL only. MILUX_VIDEOS_NOZC=1: the old nb12glconvert ! glimagesink branch. */
#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define FMT_YU12 FOURCC('Y', 'U', '1', '2')
#define FMT_R8 FOURCC('R', '8', ' ', ' ')
#define MOD_16BX2_0 0x0300000000000010ULL
#define NB12_CAPS "video/x-raw(memory:DMABuf),format=DMA_DRM,drm-format=(string){YU12:0x03000000004fe010,YU12:0x03000000000fe010}"

static struct wl_surface *vsurf;
static struct wl_subsurface *vss;
static struct wp_viewport *vvp;
static struct zwp_linux_dmabuf_feedback_v1 *vfb;
static GstElement *zq, *zsink;              /* hardware branch: queue ! appsink */
static int zc_off, zc_noscan;               /* MILUX_VIDEOS_NOZC, MILUX_VIDEOS_NOSCANOUT */
static int zdebug;                          /* MILUX_VIDEOS_DEBUG */
static int vw, vh, vpar_n = 1, vpar_d = 1;  /* video size from the caps */
static int vx, vy, vdw, vdh;                /* where it is shown (logical, window coordinates) */
static int vgeom_dirty = 1;
static int scan_offered, scan_failed, overlay_up;
enum { VM_NONE, VM_GL, VM_SCAN };
static int vmode;
static GstBuffer *last_buf;                 /* the frame on screen (re-rendered on a mode switch) */
static GMutex zlock;
static GstBuffer *zpend;                    /* handed over by the streaming thread */
static int zfd = -1;                        /* eventfd: a frame is waiting */
static unsigned long long zshown, zskipped, zglfail;
static int zcaps_gen, zcaps_seen;           /* new caps: the decoder's buffers (and our wl_buffers/textures) are new */

/* --- dmabuf feedback: is YU12 + 16BX2_BLOCK(0) in a scan-out tranche? --- */
static uint8_t *fb_table;
static size_t fb_table_size;
static uint32_t fb_tr_flags;
static int fb_tr_has, fb_pend_scan;
static void fb_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f);
static void fb_format_table(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, int32_t fd, uint32_t size)
{
	if (fb_table) munmap(fb_table, fb_table_size);
	fb_table = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (fb_table == MAP_FAILED) fb_table = NULL;
	fb_table_size = size;
	close(fd);
}
static void fb_main_device(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a) { }
static void fb_tranche_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f)
{
	if ((fb_tr_flags & ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT) && fb_tr_has) fb_pend_scan = 1;
	fb_tr_flags = 0; fb_tr_has = 0;
}
static void fb_tranche_target_device(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a) { }
static void fb_tranche_formats(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a)
{
	uint16_t *i;
	if (!fb_table) return;
	wl_array_for_each(i, a) {
		if ((size_t)*i * 16 + 16 > fb_table_size) continue;
		uint32_t fmt; uint64_t mod;
		memcpy(&fmt, fb_table + *i * 16, 4);
		memcpy(&mod, fb_table + *i * 16 + 8, 8);
		if (fmt == FMT_YU12 && mod == MOD_16BX2_0) fb_tr_has = 1;
	}
}
static void fb_tranche_flags(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, uint32_t flags) { fb_tr_flags = flags; }
static const struct zwp_linux_dmabuf_feedback_v1_listener fb_l = {
	fb_done, fb_format_table, fb_main_device, fb_tranche_done, fb_tranche_target_device, fb_tranche_formats, fb_tranche_flags
};

/* --- scan-out wl_buffers, one per decoder buffer, kept while the pool lives --- */
/* identified by the dmabuf itself (inode of plane 0's fd) and the offset: the decoder's allocator may wrap
 * the same buffer in new GstMemory objects / fds */
typedef struct {
	ino_t ino;
	gsize off;
	struct wl_buffer *b;
	GstBuffer *held;      /* the frame the compositor may be reading */
} zbuf;
#define NZBUF 40
static zbuf zbufs[NZBUF];
static int nzbuf;

static void zbuf_release(void *d, struct wl_buffer *b)
{
	zbuf *z = d;
	if (z && z->held) { gst_buffer_unref(z->held); z->held = NULL; }
}
static const struct wl_buffer_listener zbuf_l = { zbuf_release };

static ino_t fd_ino(int fd)
{
	struct stat st;
	return fstat(fd, &st) ? 0 : st.st_ino;
}

static int plane_of(GstBuffer *buf, GstVideoMeta *m, int i, int *fd, gsize *off, GstMemory **memp)
{
	guint idx, len;
	gsize skip, moff;
	GstMemory *mem;
	if (!gst_buffer_find_memory(buf, m->offset[i], 1, &idx, &len, &skip)) return 0;
	mem = gst_buffer_peek_memory(buf, idx);
	if (!gst_is_dmabuf_memory(mem)) return 0;
	gst_memory_get_sizes(mem, &moff, NULL);
	*fd = gst_dmabuf_memory_get_fd(mem);
	*off = moff + skip;
	if (memp) *memp = mem;
	return 1;
}

static int zbuf_created, zbuf_failed;
static void params_created(void *d, struct zwp_linux_buffer_params_v1 *p, struct wl_buffer *b) { *(struct wl_buffer **)d = b; zbuf_created = 1; }
static void params_failed(void *d, struct zwp_linux_buffer_params_v1 *p) { zbuf_failed = 1; }
static const struct zwp_linux_buffer_params_v1_listener params_l = { params_created, params_failed };

static zbuf *zbuf_get(GstBuffer *buf)
{
	GstVideoMeta *m = gst_buffer_get_video_meta(buf);
	int fd[3];
	gsize off[3];
	if (!m || m->n_planes != 3) return NULL;
	for (int i = 0; i < 3; i++) if (!plane_of(buf, m, i, &fd[i], &off[i], NULL)) return NULL;
	ino_t ino = fd_ino(fd[0]);
	for (int i = 0; i < nzbuf; i++)
		if (zbufs[i].ino == ino && zbufs[i].off == off[0]) return &zbufs[i];
	if (nzbuf == NZBUF || !dmabuf_mgr) return NULL;
	/* created asynchronously on a private queue, so a buffer the compositor refuses is a 'failed' event
	 * (GL from then on), not a protocol error */
	struct wl_event_queue *q = wl_display_create_queue(dpy);
	struct zwp_linux_dmabuf_v1 *mgr = wl_proxy_create_wrapper(dmabuf_mgr);
	wl_proxy_set_queue((struct wl_proxy *)mgr, q);
	struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(mgr);
	struct wl_buffer *wb = NULL;
	zwp_linux_buffer_params_v1_add_listener(p, &params_l, &wb);
	for (int i = 0; i < 3; i++)
		zwp_linux_buffer_params_v1_add(p, fd[i], i, off[i], m->stride[i], MOD_16BX2_0 >> 32, MOD_16BX2_0 & 0xffffffff);
	zbuf_created = zbuf_failed = 0;
	zwp_linux_buffer_params_v1_create(p, vw, vh, FMT_YU12, 0);
	while (!zbuf_created && !zbuf_failed)
		if (wl_display_roundtrip_queue(dpy, q) < 0) break;
	zwp_linux_buffer_params_v1_destroy(p);
	wl_proxy_wrapper_destroy(mgr);
	if (wb) wl_proxy_set_queue((struct wl_proxy *)wb, NULL);   /* release events on the main queue */
	wl_event_queue_destroy(q);
	if (!wb) { fprintf(stderr, "milux-videos: the compositor refused a scan-out buffer: GL from now on\n"); return NULL; }
	zbuf *z = &zbufs[nzbuf++];
	*z = (zbuf){ ino, off[0], wb, NULL };
	wl_buffer_add_listener(wb, &zbuf_l, z);
	return z;
}

static void zbufs_drop(void)
{
	for (int i = 0; i < nzbuf; i++) {
		if (zbufs[i].b) wl_buffer_destroy(zbufs[i].b);
		if (zbufs[i].held) gst_buffer_unref(zbufs[i].held);
	}
	memset(zbufs, 0, sizeof zbufs);
	nzbuf = 0;
}

/* --- GL --- */
static EGLDisplay edpy = EGL_NO_DISPLAY;
static EGLContext ectx = EGL_NO_CONTEXT;
static EGLConfig ecfg;
static EGLSurface esurf = EGL_NO_SURFACE;
static struct wl_egl_window *ewin;
static int ew, eh;                          /* EGL window size (device px) */
static int gl_ok = -1;                      /* -1 not tried, 0 failed, 1 ready */
static GLuint gprog, gvao;
static GLint u_ty, u_tu, u_tv, u_py, u_pc, u_scale, u_vmax, u_rh, u_m, u_off, u_box;
static PFNEGLCREATEIMAGEKHRPROC p_create_image;
static PFNEGLDESTROYIMAGEKHRPROC p_destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_image_target;
typedef struct { ino_t ino; gsize off; int stride, rows; EGLImageKHR img; GLuint tex; } gtex;
#define NGTEX 120
static gtex gtexs[NGTEX];
static int ngtex;

static const char *zvs =
	"#version 300 es\n"
	"void main () {\n"
	"  vec2 p = vec2 (float (gl_VertexID & 1), float (gl_VertexID >> 1));\n"
	"  gl_Position = vec4 (p * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n";
/* byte (x, y) of a plane in the desktop 16Bx2 GOB order, blocks one GOB high (see nb12glconvert); output
 * pixel -> source pixel by `scale`; when sampling down by more than 1.5 the luma is a 2x2 average */
static const char *zfs =
	"#version 300 es\n"
	"precision highp float;\n"
	"precision highp int;\n"
	"uniform highp sampler2D ty, tu, tv;\n"
	"uniform int py, pc, rh, box;\n"
	"uniform vec2 scale;\n"
	"uniform ivec2 vmax;\n"
	"uniform mat3 m;\n"
	"uniform vec3 off;\n"
	"out vec4 frag;\n"
	"float bl (highp sampler2D t, int pitch, ivec2 p) {\n"
	"  int a = (p.x >> 6) * 512 + ((p.x >> 5) & 1) * 256 + ((p.y >> 1) & 3) * 64 +\n"
	"      ((p.x >> 4) & 1) * 32 + (p.y & 1) * 16 + (p.x & 15);\n"
	"  return texelFetch (t, ivec2 (a % pitch, (p.y & ~7) + a / pitch), 0).r;\n"
	"}\n"
	"void main () {\n"
	"  vec2 o = vec2 (gl_FragCoord.x, float (rh) - gl_FragCoord.y);\n"
	"  ivec2 s = min (ivec2 (o * scale), vmax);\n"
	"  float y = bl (ty, py, s);\n"
	"  if (box != 0) {\n"
	"    ivec2 s1 = min (s + 1, vmax);\n"
	"    y = 0.25 * (y + bl (ty, py, ivec2 (s1.x, s.y)) + bl (ty, py, ivec2 (s.x, s1.y)) + bl (ty, py, s1));\n"
	"  }\n"
	"  ivec2 c = s >> 1;\n"
	"  vec3 rgb = m * (vec3 (y, bl (tu, pc, c), bl (tv, pc, c)) - off);\n"
	"  frag = vec4 (clamp (rgb, 0.0, 1.0), 1.0);\n"
	"}\n";

static GLuint gl_shader(GLenum t, const char *src)
{
	GLuint s = glCreateShader(t);
	GLint ok = 0;
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char l[512]; glGetShaderInfoLog(s, sizeof l, NULL, l); fprintf(stderr, "milux-videos: shader: %s\n", l); return 0; }
	return s;
}

static int gl_init(void)
{
	if (gl_ok >= 0) return gl_ok;
	gl_ok = 0;
	edpy = eglGetDisplay((EGLNativeDisplayType)dpy);
	EGLint maj, min, n = 0;
	if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, &maj, &min)) return 0;
	eglBindAPI(EGL_OPENGL_ES_API);
	static const EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 0, EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL_NONE };
	if (!eglChooseConfig(edpy, ca, &ecfg, 1, &n) || n < 1) return 0;
	static const EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
	ectx = eglCreateContext(edpy, ecfg, EGL_NO_CONTEXT, xa);
	if (ectx == EGL_NO_CONTEXT) return 0;
	p_create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	p_destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	p_image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	if (!p_create_image || !p_destroy_image || !p_image_target) return 0;
	if (!eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ectx)) return 0;
	GLuint v = gl_shader(GL_VERTEX_SHADER, zvs), f = gl_shader(GL_FRAGMENT_SHADER, zfs);
	if (!v || !f) return 0;
	gprog = glCreateProgram();
	glAttachShader(gprog, v); glAttachShader(gprog, f);
	glLinkProgram(gprog);
	GLint ok = 0;
	glGetProgramiv(gprog, GL_LINK_STATUS, &ok);
	if (!ok) return 0;
	u_ty = glGetUniformLocation(gprog, "ty"); u_tu = glGetUniformLocation(gprog, "tu"); u_tv = glGetUniformLocation(gprog, "tv");
	u_py = glGetUniformLocation(gprog, "py"); u_pc = glGetUniformLocation(gprog, "pc"); u_rh = glGetUniformLocation(gprog, "rh");
	u_box = glGetUniformLocation(gprog, "box"); u_scale = glGetUniformLocation(gprog, "scale"); u_vmax = glGetUniformLocation(gprog, "vmax");
	u_m = glGetUniformLocation(gprog, "m"); u_off = glGetUniformLocation(gprog, "off");
	glGenVertexArrays(1, &gvao);
	gl_ok = 1;
	return 1;
}

static GLuint gtex_get(int fd, gsize off, int stride, int rows)
{
	ino_t ino = fd_ino(fd);
	for (int i = 0; i < ngtex; i++)
		if (gtexs[i].ino == ino && gtexs[i].off == off && gtexs[i].stride == stride && gtexs[i].rows == rows)
			return gtexs[i].tex;
	if (ngtex == NGTEX) {     /* full (should not happen with one pool): start over */
		for (int i = 0; i < ngtex; i++) { glDeleteTextures(1, &gtexs[i].tex); p_destroy_image(edpy, gtexs[i].img); }
		ngtex = 0;
	}
	EGLint a[] = { EGL_WIDTH, stride, EGL_HEIGHT, rows, EGL_LINUX_DRM_FOURCC_EXT, FMT_R8,
		EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)off, EGL_DMA_BUF_PLANE0_PITCH_EXT, stride, EGL_NONE };
	EGLImageKHR img = p_create_image(edpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
	if (img == EGL_NO_IMAGE_KHR) return 0;
	GLuint t;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	p_image_target(GL_TEXTURE_2D, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	gtexs[ngtex++] = (gtex){ ino, off, stride, rows, img, t };
	return t;
}

static void gtex_drop(void)
{
	if (gl_ok != 1) return;
	eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ectx);
	for (int i = 0; i < ngtex; i++) { glDeleteTextures(1, &gtexs[i].tex); p_destroy_image(edpy, gtexs[i].img); }
	ngtex = 0;
}

static void esurf_drop(void)
{
	if (esurf != EGL_NO_SURFACE) { eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ectx); eglDestroySurface(edpy, esurf); }
	esurf = EGL_NO_SURFACE;
	if (ewin) wl_egl_window_destroy(ewin);
	ewin = NULL;
	ew = eh = 0;
}

static int gl_draw(GstBuffer *buf)
{
	GstVideoMeta *m = gst_buffer_get_video_meta(buf);
	if (!m || m->n_planes != 3 || vdw <= 0 || vdh <= 0 || !gl_init()) return 0;
	/* render size: the video's own, or the shown size in device px when that is smaller */
	int rw = vw, rh = vh;
	if (vw > vdw * S || vh > vdh * S) { rw = vdw * S; rh = vdh * S; }
	if (!ewin) {
		ewin = wl_egl_window_create(vsurf, rw, rh);
		esurf = eglCreateWindowSurface(edpy, ecfg, (EGLNativeWindowType)ewin, NULL);
		if (esurf == EGL_NO_SURFACE) { gl_ok = 0; return 0; }
		ew = rw; eh = rh;
		eglMakeCurrent(edpy, esurf, esurf, ectx);
		eglSwapInterval(edpy, 0);
	} else if (rw != ew || rh != eh) { wl_egl_window_resize(ewin, rw, rh, 0, 0); ew = rw; eh = rh; }
	if (!eglMakeCurrent(edpy, esurf, esurf, ectx)) return 0;
	GLuint t[3];
	for (int i = 0; i < 3; i++) {
		int fd;
		gsize off;
		int rows = i ? ((vh + 1) / 2 + 7) & ~7 : (vh + 7) & ~7;
		if (!plane_of(buf, m, i, &fd, &off, NULL) || !(t[i] = gtex_get(fd, off, m->stride[i], rows))) return 0;
	}
	static const GLfloat m709[9] = { 1.164f, 1.164f, 1.164f, 0.0f, -0.213f, 2.112f, 1.793f, -0.533f, 0.0f };
	static const GLfloat m601[9] = { 1.164f, 1.164f, 1.164f, 0.0f, -0.392f, 2.017f, 1.596f, -0.813f, 0.0f };
	glViewport(0, 0, rw, rh);
	glUseProgram(gprog);
	for (int i = 0; i < 3; i++) { glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_2D, t[i]); }
	glUniform1i(u_ty, 0); glUniform1i(u_tu, 1); glUniform1i(u_tv, 2);
	glUniform1i(u_py, m->stride[0]); glUniform1i(u_pc, m->stride[1]); glUniform1i(u_rh, rh);
	float sx = (float)vw / rw, sy = (float)vh / rh;
	glUniform1i(u_box, sx > 1.5f || sy > 1.5f);
	glUniform2f(u_scale, sx, sy);
	glUniform2i(u_vmax, vw - 1, vh - 1);
	glUniformMatrix3fv(u_m, 1, GL_FALSE, vh >= 720 ? m709 : m601);
	glUniform3f(u_off, 16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f);
	glBindVertexArray(gvao);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	/* the buffer this swap attaches replaces a scan-out buffer, if one was on the surface */
	return eglSwapBuffers(edpy, esurf);
}

/* --- placement: letterboxed into the window, by the display aspect ratio --- */
static void video_geometry(void)
{
	if (!vsurf || vw <= 0 || vh <= 0) return;
	double dar = (double)vw * vpar_n / ((double)vh * vpar_d);
	int w = W, h = (int)(W / dar + 0.5);
	if (h > H) { h = H; w = (int)(H * dar + 0.5); }
	vdw = w; vdh = h; vx = (W - w) / 2; vy = (H - h) / 2;
	wl_subsurface_set_position(vss, vx, vy);
	wp_viewport_set_destination(vvp, vdw, vdh);
	struct wl_region *r = wl_compositor_create_region(comp);
	wl_region_add(r, 0, 0, vdw, vdh);
	wl_surface_set_opaque_region(vsurf, r);
	wl_region_destroy(r);
	vgeom_dirty = 0;
}

static void video_present(GstBuffer *buf)
{
	if (!vsurf || !buf) return;
	if (vgeom_dirty) { video_geometry(); wl_surface_commit(surf); }
	/* frames above 2560x1600 stay in GL: the plane fetches the whole frame every refresh (4K: ~750 MB/s at
	 * 60 Hz on top of the decoder's own traffic) and 4K30 crawled on the plane while GL kept 30 fps */
	if (scan_offered && !scan_failed && !overlay_up && !zc_noscan && (long)vw * vh <= 2560L * 1600) {
		zbuf *z = zbuf_get(buf);
		if (z) {
			if (z->held != buf) { if (z->held) gst_buffer_unref(z->held); z->held = gst_buffer_ref(buf); }
			wl_surface_attach(vsurf, z->b, 0, 0);
			wl_surface_damage_buffer(vsurf, 0, 0, INT32_MAX, INT32_MAX);
			wl_surface_commit(vsurf);
			vmode = VM_SCAN;
			return;
		}
		scan_failed = 1;
	}
	if (gl_draw(buf)) vmode = VM_GL;
	else zglfail++;
}

static void video_redraw(void)
{
	if (last_buf) video_present(last_buf);
}

static void fb_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f)
{
	int o = fb_pend_scan;
	fb_pend_scan = 0;
	if (o == scan_offered) return;
	scan_offered = o;
	if (zdebug) fprintf(stderr, "milux-videos: scan-out %s\n", o ? "offered" : "not offered");
	/* a scan-out buffer that has to be composited is drawn black: re-render the frame in GL at once */
	if ((o && vmode != VM_SCAN) || (!o && vmode == VM_SCAN)) video_redraw();
}

/* called before our panels go up / after they are gone */
static void video_overlay(int up)
{
	if (up == overlay_up) return;
	overlay_up = up;
	if ((up && vmode == VM_SCAN) || (!up && scan_offered && vmode != VM_SCAN)) video_redraw();
}

/* streaming thread: newest frame wins; the main loop presents it */
static void zhand(GstBuffer *b)
{
	g_mutex_lock(&zlock);
	if (zpend) { gst_buffer_unref(zpend); zskipped++; }
	zpend = gst_buffer_ref(b);
	g_mutex_unlock(&zlock);
	uint64_t one = 1;
	if (write(zfd, &one, 8) < 0) {}
}
static GstFlowReturn z_sample(GstAppSink *s, gpointer d)
{
	GstSample *smp = gst_app_sink_pull_sample(s);
	if (!smp) return GST_FLOW_EOS;
	GstBuffer *b = gst_sample_get_buffer(smp);
	if (b) zhand(b);
	gst_sample_unref(smp);
	return GST_FLOW_OK;
}
static GstFlowReturn z_preroll(GstAppSink *s, gpointer d)
{
	GstSample *smp = gst_app_sink_pull_preroll(s);
	if (!smp) return GST_FLOW_EOS;
	GstBuffer *b = gst_sample_get_buffer(smp);
	if (b) zhand(b);
	gst_sample_unref(smp);
	return GST_FLOW_OK;
}

static void zc_take(void)
{
	uint64_t v;
	if (read(zfd, &v, 8) < 0) {}
	g_mutex_lock(&zlock);
	GstBuffer *b = zpend;
	zpend = NULL;
	int gen = zcaps_gen;
	g_mutex_unlock(&zlock);
	if (!b) return;
	if (gen != zcaps_seen) { zcaps_seen = gen; zbufs_drop(); gtex_drop(); scan_failed = 0; }
	if (last_buf) gst_buffer_unref(last_buf);
	last_buf = b;
	zshown++;
	video_present(b);
	static long long dbg_t;
	static unsigned long long dbg_n;
	if (zdebug && now_ms() - dbg_t >= 2000) {
		long long t = now_ms();
		fprintf(stderr, "milux-videos: %.1f fps, %s, %d scan-out buffers, %d textures, %llu replaced, %llu GL failures\n",
			(zshown - dbg_n) * 1000.0 / (t - dbg_t), vmode == VM_SCAN ? "scan-out" : vmode == VM_GL ? "GL" : "-", nzbuf, ngtex,
			zskipped, zglfail);
		dbg_t = t; dbg_n = zshown;
	}
}

/* the appsink's caps: video size and pixel aspect for the placement (main thread reads them on the next frame) */
static GstPadProbeReturn zsink_probe(GstPad *pad, GstPadProbeInfo *info, gpointer d)
{
	if (info->type & GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM) {
		GstQuery *q = GST_PAD_PROBE_INFO_QUERY(info);
		if (GST_QUERY_TYPE(q) != GST_QUERY_ALLOCATION) return GST_PAD_PROBE_OK;
		/* the decoder needs GstVideoMeta (padded planes); frames held here: the queue's 3, the one being
		 * handed over, the one on screen and the one before it (scan-out keeps it until the next flip) */
		gst_query_add_allocation_meta(q, GST_VIDEO_META_API_TYPE, NULL);
		GstBufferPool *pool = gst_buffer_pool_new();
		gst_query_add_allocation_pool(q, pool, 4 << 20, 7, 0);
		gst_object_unref(pool);
		return GST_PAD_PROBE_HANDLED;
	}
	GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
	if (GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
		GstCaps *c;
		GstStructure *s;
		gst_event_parse_caps(ev, &c);
		if (c && (s = gst_caps_get_structure(c, 0))) {
			int w = 0, h = 0, pn = 1, pd = 1;
			gst_structure_get_int(s, "width", &w);
			gst_structure_get_int(s, "height", &h);
			if (!gst_structure_get_fraction(s, "pixel-aspect-ratio", &pn, &pd) || pn <= 0 || pd <= 0) pn = pd = 1;
			g_mutex_lock(&zlock);
			if (w != vw || h != vh || pn != vpar_n || pd != vpar_d) { vw = w; vh = h; vpar_n = pn; vpar_d = pd; vgeom_dirty = 1; zcaps_gen++; }
			g_mutex_unlock(&zlock);
		}
	}
	return GST_PAD_PROBE_OK;
}

/* light hardware playback (zero copy, up to 1080p): tell mocha-powercap (Mi Pad) to keep the CPU/GPU ceilings low
 * while it lasts; it drops the caps by itself a few seconds after the last hint. No such FIFO elsewhere: no-op. */
static long long hint_tick;
static void power_hint(long long t)
{
	if (t < hint_tick) return;
	hint_tick = t + 4000;
	if (!zsink || !want_play || !started || eos || vw <= 0 || (long)vw * vh > 1920L * 1088) return;
	int fd = open("/run/mocha-powercap.fifo", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return;
	if (write(fd, "video\n", 6) < 0) {}
	close(fd);
}

/* main thread, at start_player for a hardware-capable pipeline */
static void zc_start(void)
{
	if (zc_off || !dmabuf_mgr || !vporter || vsurf) return;
	if (zfd < 0) zfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	vsurf = wl_compositor_create_surface(comp);
	vss = wl_subcompositor_get_subsurface(subcomp, vsurf, surf);
	wl_subsurface_set_desync(vss);
	vvp = wp_viewporter_get_viewport(vporter, vsurf);
	empty_input(vsurf);
	vfb = zwp_linux_dmabuf_v1_get_surface_feedback(dmabuf_mgr, vsurf);
	zwp_linux_dmabuf_feedback_v1_add_listener(vfb, &fb_l, NULL);
	scan_offered = scan_failed = overlay_up = 0;
	vmode = VM_NONE;
	vgeom_dirty = 1;
	zshown = zskipped = 0;
	zcaps_gen = zcaps_seen = 0;
}

/* main thread, after the pipeline is in NULL */
static void zc_stop(void)
{
	g_mutex_lock(&zlock);
	if (zpend) gst_buffer_unref(zpend);
	zpend = NULL;
	g_mutex_unlock(&zlock);
	if (last_buf) gst_buffer_unref(last_buf);
	last_buf = NULL;
	if (!vsurf) return;
	if (getenv("MILUX_VIDEOS_STATS")) fprintf(stderr, "milux-videos: zero copy: %llu frames shown, %llu replaced before shown\n", zshown, zskipped);
	esurf_drop();
	gtex_drop();
	if (vfb) zwp_linux_dmabuf_feedback_v1_destroy(vfb);
	vfb = NULL;
	wp_viewport_destroy(vvp);
	wl_subsurface_destroy(vss);
	wl_surface_destroy(vsurf);
	vsurf = NULL; vss = NULL; vvp = NULL;
	zbufs_drop();
	if (fb_table) munmap(fb_table, fb_table_size);
	fb_table = NULL;
	vw = vh = 0;
	vmode = VM_NONE;
}

/* ---------- the video sink bin: identity ! ([queue ! appsink] | [queue ! nb12glconvert ! queue ! glimagesink] |
 * glimagesink) ---------- */
static GstElement *mkqueue(int n)
{
	GstElement *q = gst_element_factory_make("queue", NULL);
	if (q) g_object_set(q, "max-size-buffers", n, "max-size-time", (guint64)0, "max-size-bytes", 0, NULL);
	return q;
}

static GstElement *make_glsink(void)
{
	GstElement *s = gst_element_factory_make("glimagesink", NULL);
	if (s) gst_object_ref_sink(s);
	return s;
}

/* zero-copy branch: ident ! queue(3) ! appsink, replacing glimagesink (runs in the streaming thread, on the
 * caps event, before anything reached the sink) */
static int set_branch_zc(int hw)
{
	if (hw) {
		if (!vsurf) return 0;
		zq = mkqueue(3);        /* the VDE decodes ahead while the sink waits for the clock */
		zsink = gst_element_factory_make("appsink", NULL);
		if (!zq || !zsink) {
			if (zq) gst_object_unref(zq);
			if (zsink) gst_object_unref(zsink);
			zq = zsink = NULL;
			return 0;
		}
		GstCaps *c = gst_caps_from_string(NB12_CAPS);
		g_object_set(zsink, "caps", c, "sync", !getenv("MILUX_VIDEOS_NOSYNC"), "qos", TRUE, "max-lateness", (gint64)(20 * GST_MSECOND),
			"enable-last-sample", FALSE, "max-buffers", 1, "drop", FALSE, "wait-on-eos", FALSE, NULL);
		gst_caps_unref(c);
		GstAppSinkCallbacks cb = { 0 };
		cb.new_sample = z_sample;
		cb.new_preroll = z_preroll;
		gst_app_sink_set_callbacks(GST_APP_SINK(zsink), &cb, NULL, NULL);
		GstPad *p = gst_element_get_static_pad(zsink, "sink");
		gst_pad_add_probe(p, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, zsink_probe, NULL, NULL);
		gst_object_unref(p);
		GstElement *old = vsink;
		gst_element_unlink(ident, old);
		gst_bin_remove(GST_BIN(vbin), old);
		gst_element_set_state(old, GST_STATE_NULL);
		vsink = NULL;
		gst_object_unref(old);
		gst_bin_add_many(GST_BIN(vbin), zq, zsink, NULL);
		gst_element_link_many(ident, zq, zsink, NULL);
		gst_element_sync_state_with_parent(zsink);
		gst_element_sync_state_with_parent(zq);
		used_hw = 1;
	} else {
		GstElement *g = make_glsink();
		if (!g) return 0;
		gst_element_unlink_many(ident, zq, zsink, NULL);
		gst_bin_remove_many(GST_BIN(vbin), zq, zsink, NULL);
		gst_element_set_state(zq, GST_STATE_NULL);
		gst_element_set_state(zsink, GST_STATE_NULL);
		zq = zsink = NULL;
		vsink = g;
		gst_bin_add(GST_BIN(vbin), g);
		gst_element_link(ident, g);
		gst_element_sync_state_with_parent(g);
	}
	branch_hw = hw;
	return 1;
}

static void set_branch(int hw)
{
	if (hw == branch_hw) return;
	if (zsink || (hw && vsurf)) { if (set_branch_zc(hw)) return; if (zsink) return; }
	if (hw) {
		/* queue(4) before the convert: the VDE decodes the next frame while the GPU converts this one
		 * (1440p30 dropped 121 of 141 frames without it); queue(3) after it lets decoding run ahead
		 * of the display clock (1080p dropped ~2 % without) */
		nbinq = mkqueue(4);
		nbconv = gst_element_factory_make("nb12glconvert", NULL);
		nbqueue = mkqueue(3);
		if (!nbinq || !nbconv || !nbqueue) {
			if (nbinq) gst_object_unref(nbinq);
			if (nbconv) gst_object_unref(nbconv);
			if (nbqueue) gst_object_unref(nbqueue);
			nbinq = nbconv = nbqueue = NULL;
			return;
		}
		gst_bin_add_many(GST_BIN(vbin), nbinq, nbconv, nbqueue, NULL);
		gst_element_unlink(ident, vsink);
		gst_element_link_many(ident, nbinq, nbconv, nbqueue, vsink, NULL);
		gst_element_sync_state_with_parent(nbqueue);
		gst_element_sync_state_with_parent(nbconv);
		gst_element_sync_state_with_parent(nbinq);
		used_hw = 1;
	} else {
		gst_element_unlink_many(ident, nbinq, nbconv, nbqueue, vsink, NULL);
		gst_element_set_state(nbinq, GST_STATE_NULL);
		gst_element_set_state(nbconv, GST_STATE_NULL);
		gst_element_set_state(nbqueue, GST_STATE_NULL);
		gst_bin_remove_many(GST_BIN(vbin), nbinq, nbconv, nbqueue, NULL);
		nbinq = nbconv = nbqueue = NULL;
		gst_element_link(ident, vsink);
	}
	branch_hw = hw;
}

static int caps_are_nb12(GstCaps *caps)
{
	return nb12_caps && caps && gst_caps_can_intersect(caps, nb12_caps);
}

/* upstream queries: we accept NB12 dmabufs (the nb12glconvert branch) as well as what glimagesink takes */
static GstPadProbeReturn sinkpad_probe(GstPad *pad, GstPadProbeInfo *info, gpointer d)
{
	(void)pad; (void)d;
	GstQuery *q = GST_PAD_PROBE_INFO_QUERY(info);
	if (!pipe_hw) return GST_PAD_PROBE_OK;
	if (GST_QUERY_TYPE(q) == GST_QUERY_CAPS) {
		GstCaps *filter, *down, *res;
		gst_query_parse_caps(q, &filter);
		GstPad *src = gst_element_get_static_pad(ident, "src");
		down = gst_pad_peer_query_caps(src, filter);
		gst_object_unref(src);
		if (branch_hw) res = down;
		else {
			GstCaps *nb = filter ? gst_caps_intersect_full(filter, nb12_caps, GST_CAPS_INTERSECT_FIRST) : gst_caps_ref(nb12_caps);
			res = gst_caps_merge(nb, down);
		}
		gst_query_set_caps_result(q, res);
		gst_caps_unref(res);
		return GST_PAD_PROBE_HANDLED;
	}
	if (GST_QUERY_TYPE(q) == GST_QUERY_ACCEPT_CAPS && !branch_hw) {
		GstCaps *c;
		gst_query_parse_accept_caps(q, &c);
		if (caps_are_nb12(c)) { gst_query_set_accept_caps_result(q, TRUE); return GST_PAD_PROBE_HANDLED; }
	}
	return GST_PAD_PROBE_OK;
}

/* the caps event picks the branch before it reaches the sink */
static GstPadProbeReturn srcpad_probe(GstPad *pad, GstPadProbeInfo *info, gpointer d)
{
	(void)pad; (void)d;
	GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
	if (GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
		GstCaps *c;
		gst_event_parse_caps(ev, &c);
		set_branch(caps_are_nb12(c));
	}
	return GST_PAD_PROBE_OK;
}

static GstElement *make_vbin(void)
{
	GstElement *bin = gst_bin_new("milux-vsink");
	ident = gst_element_factory_make("identity", NULL);
	vsink = make_glsink();
	if (!ident || !vsink) return NULL;
	g_object_set(ident, "silent", TRUE, NULL);
	gst_bin_add_many(GST_BIN(bin), ident, vsink, NULL);
	gst_element_link(ident, vsink);
	GstPad *sp = gst_element_get_static_pad(ident, "sink");
	gst_element_add_pad(bin, gst_ghost_pad_new("sink", sp));
	gst_pad_add_probe(sp, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM, sinkpad_probe, NULL, NULL);
	gst_object_unref(sp);
	GstPad *srcp = gst_element_get_static_pad(ident, "src");
	gst_pad_add_probe(srcp, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, srcpad_probe, NULL, NULL);
	gst_object_unref(srcp);
	branch_hw = 0;
	nbinq = nbconv = nbqueue = NULL;
	zq = zsink = NULL;
	return bin;
}

/* The sound server's own rate (pactl info, once): when it is 48 kHz (the Mi Pad's codec link is fixed at 48 kHz)
 * we resample and downmix here, which cost less in total than PulseAudio doing it (44.1 kHz AAC: PulseAudio
 * ~12 % of a core resampling vs ~5 % without, our audioresample quality 2 within the noise). 0 = unknown: leave it. */
static int server_rate(void)
{
	static int rate = -1;
	if (rate >= 0) return rate;
	rate = 0;
	FILE *p = popen("pactl info 2>/dev/null", "re");
	if (!p) return 0;
	char l[256];
	while (fgets(l, sizeof l, p)) {
		char *s = strstr(l, "Default Sample Specification:");
		char *hz = s ? strstr(s, "Hz") : NULL;
		if (hz) { char *b = hz; while (b > s && isdigit((unsigned char)b[-1])) b--; rate = atoi(b); }
	}
	pclose(p);
	return rate;
}

static GstElement *make_afilter(void)
{
	int r = server_rate();
	if (r <= 0 || getenv("MILUX_VIDEOS_NO_AFILTER")) return NULL;
	char d[160];
	snprintf(d, sizeof d, "audioconvert ! audioresample quality=2 ! capsfilter caps=audio/x-raw,rate=%d,channels=2", r);
	return gst_parse_bin_from_description(d, TRUE, NULL);
}

static void set_hw_rank(int on)
{
	GstPluginFeature *f = gst_registry_lookup_feature(gst_registry_get(), "v4l2slh264dec");
	if (f) { gst_plugin_feature_set_rank(f, on ? GST_RANK_PRIMARY + 100 : GST_RANK_NONE); gst_object_unref(f); }
}

static int init_gst(void)
{
	if (gst_ready) return 1;
	/* (gst's Wayland EGL context uses swap interval 0: a hidden window never blocks the sink) */
	if (!gst_init_check(NULL, NULL, NULL)) return 0;
	hw_off = getenv("MILUX_VIDEOS_SW") != NULL;
	GstElementFactory *nf = gst_element_factory_find("nb12glconvert");
	if (nf) {
		const GList *l = gst_element_factory_get_static_pad_templates(nf);
		for (; l; l = l->next) {
			GstStaticPadTemplate *t = l->data;
			if (t->direction == GST_PAD_SINK) nb12_caps = gst_static_caps_get(&t->static_caps);
		}
		gst_object_unref(nf);
	}
	zc_off = getenv("MILUX_VIDEOS_NOZC") != NULL;
	zc_noscan = getenv("MILUX_VIDEOS_NOSCANOUT") != NULL;
	zdebug = getenv("MILUX_VIDEOS_DEBUG") != NULL;
	if (!zc_off && dmabuf_mgr && vporter) {   /* our own branch takes the decoder's NB12 output directly */
		if (nb12_caps) gst_caps_unref(nb12_caps);
		nb12_caps = gst_caps_from_string(NB12_CAPS);
	}
	if (!nb12_caps) hw_off = 1;
	gldisp = GST_GL_DISPLAY(gst_gl_display_wayland_new_with_display(dpy));
	gst_ready = 1;
	return 1;
}

/* glimagesink sizes its Wayland window in surface (logical) pixels and never sets a buffer scale, so
 * at output scale 2 a 1080p video would be drawn at 1024x768 and doubled by sway. We give it a render
 * rectangle in device pixels instead and put a wp_viewport on its surface that maps the buffer back
 * to the window size (its wl_surface is version 1: no set_buffer_scale). This executable exports
 * wl_egl_window_create, which libgstgl calls with that surface; we forward to libwayland-egl. */
static int gl_scale = 1;
static struct wp_viewport *gl_vp;
static GMutex gl_vp_lock;
struct wl_egl_window;
struct wl_egl_window *wl_egl_window_create(struct wl_surface *s, int w, int h)
{
	static struct wl_egl_window *(*real)(struct wl_surface *, int, int);
	if (!real) real = (struct wl_egl_window *(*)(struct wl_surface *, int, int))dlsym(RTLD_NEXT, "wl_egl_window_create");
	if (!real) return NULL;
	if (s != surf && s != vsurf && gl_scale > 1 && vporter) {
		g_mutex_lock(&gl_vp_lock);
		if (gl_vp) wp_viewport_destroy(gl_vp);
		gl_vp = wp_viewporter_get_viewport(vporter, s);
		wp_viewport_set_destination(gl_vp, w / gl_scale > 0 ? w / gl_scale : 1, h / gl_scale > 0 ? h / gl_scale : 1);
		g_mutex_unlock(&gl_vp_lock);
	}
	return real(s, w, h);
}

static void gl_vp_size(void)
{
	g_mutex_lock(&gl_vp_lock);
	if (gl_vp) wp_viewport_set_destination(gl_vp, W, H);
	g_mutex_unlock(&gl_vp_lock);
}

static void gl_vp_drop(void)
{
	g_mutex_lock(&gl_vp_lock);
	if (gl_vp) wp_viewport_destroy(gl_vp);
	gl_vp = NULL;
	g_mutex_unlock(&gl_vp_lock);
}

static void set_render_rect(GstVideoOverlay *ov)
{
	gst_video_overlay_set_render_rectangle(ov, 0, 0, W * gl_scale, H * gl_scale);
}

static GstBusSyncReply bus_sync(GstBus *b, GstMessage *m, gpointer d)
{
	(void)b; (void)d;
	if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_NEED_CONTEXT) {
		const gchar *type;
		if (gst_message_parse_context_type(m, &type) && !strcmp(type, GST_GL_DISPLAY_CONTEXT_TYPE)) {
			GstContext *ctx = gst_context_new(GST_GL_DISPLAY_CONTEXT_TYPE, TRUE);
			gst_context_set_gl_display(ctx, gldisp);
			gst_element_set_context(GST_ELEMENT(GST_MESSAGE_SRC(m)), ctx);
			gst_context_unref(ctx);
			gst_message_unref(m);
			return GST_BUS_DROP;
		}
	}
	if (gst_is_video_overlay_prepare_window_handle_message(m)) {
		GstVideoOverlay *ov = GST_VIDEO_OVERLAY(GST_MESSAGE_SRC(m));
		gst_video_overlay_set_window_handle(ov, (guintptr)surf);
		set_render_rect(ov);
		gst_message_unref(m);
		return GST_BUS_DROP;
	}
	return GST_BUS_PASS;
}

static long long query_pos(void)
{
	gint64 p;
	if (pipe_ && gst_element_query_position(pipe_, GST_FORMAT_TIME, &p) && p >= 0) pos_ms = p / 1000000;
	return pos_ms;
}

static void query_dur(void)
{
	gint64 d;
	if (pipe_ && gst_element_query_duration(pipe_, GST_FORMAT_TIME, &d) && d > 0) dur_ms = d / 1000000;
}

static void save_resume(void)
{
	if (!cur_path[0] || !started) return;
	long long p = seek_target >= 0 ? seek_target : query_pos();
	if (eos || (dur_ms > 0 && p > dur_ms - 15000) || p < 5000) resume_set(cur_path, 0);
	else resume_set(cur_path, (int)p);
}

static void do_seek(long long ms, int accurate)
{
	if (!pipe_) return;
	if (ms < 0) ms = 0;
	if (dur_ms > 0 && ms > dur_ms - 200) ms = dur_ms - 200;
	if (ms < 0) ms = 0;
	GstSeekFlags fl = GST_SEEK_FLAG_FLUSH | (accurate ? GST_SEEK_FLAG_ACCURATE : (GST_SEEK_FLAG_KEY_UNIT | GST_SEEK_FLAG_SNAP_NEAREST));
	gst_element_seek_simple(pipe_, GST_FORMAT_TIME, fl, ms * GST_MSECOND);
	seek_target = ms;
	pos_ms = ms;
	last_seek_sent = now_ms();
	if (eos) {
		eos = 0;
		if (want_play) gst_element_set_state(pipe_, GST_STATE_PLAYING);
	}
	ctl_dirty = 1;
}

static void set_playing(int on)
{
	if (!pipe_) return;
	if (on && eos) { eos = 0; want_play = 1; do_seek(0, 0); }
	want_play = on;
	if (started) gst_element_set_state(pipe_, on ? GST_STATE_PLAYING : GST_STATE_PAUSED);
	set_inhibit(on);
	if (!on) save_resume();
	show_controls(1);
}

static void apply_toplevel(void);

/* MILUX_VIDEOS_STATS=1: frames rendered/dropped by the video sink, on stderr at the end */
static void print_stats(void)
{
	if (!getenv("MILUX_VIDEOS_STATS") || (!vsink && !zsink)) return;
	GstElement *inner = NULL;
	GstStructure *st = NULL;
	if (zsink) inner = gst_object_ref(zsink);
	else g_object_get(vsink, "sink", &inner, NULL);
	if (inner) { g_object_get(inner, "stats", &st, NULL); gst_object_unref(inner); }
	guint64 r = 0, d = 0;
	if (st) { gst_structure_get_uint64(st, "rendered", &r); gst_structure_get_uint64(st, "dropped", &d); gst_structure_free(st); }
	fprintf(stderr, "milux-videos: %s: rendered %llu, dropped %llu (%s)\n", cur_name,
		(unsigned long long)r, (unsigned long long)d, zsink ? "hardware, zero copy" : used_hw ? "hardware" : "software");
}

static void stop_player(void)
{
	if (!pipe_) return;
	print_stats();
	save_resume();
	gst_element_set_state(pipe_, GST_STATE_NULL);
	gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
	gst_object_unref(bus);
	bus = NULL;
	busfd.fd = -1;
	gst_object_unref(pipe_);
	if (vsink) gst_object_unref(vsink);
	gl_vp_drop();
	pipe_ = vbin = ident = vsink = nbinq = nbconv = nbqueue = zq = zsink = NULL;
	zc_stop();
	branch_hw = 0;
	set_inhibit(0);
	destroy_panels();
}

static int start_player(const char *path, long long at_ms)
{
	stop_player();
	if (!init_gst()) { snprintf(errmsg, sizeof errmsg, "GStreamer failed to start"); return 0; }
	make_1x1();
	snprintf(cur_path, sizeof cur_path, "%s", path);
	const char *b = strrchr(path, '/');
	snprintf(cur_name, sizeof cur_name, "%s", b ? b + 1 : path);
	char *dot = strrchr(cur_name, '.');
	if (dot && dot != cur_name) *dot = 0;
	errmsg[0] = 0;
	eos = 0; started = 0; dur_ms = 0; pos_ms = 0; seek_target = -1; used_hw = 0; buffering_pct = 100;
	start_resume_ms = at_ms;
	want_play = 1;
	pipe_hw = !hw_off && !sw_retry;
	gl_scale = getenv("MILUX_VIDEOS_LOWRES") || !vporter ? 1 : S;
	set_hw_rank(pipe_hw);
	if (pipe_hw) zc_start();

	pipe_ = gst_element_factory_make("playbin", NULL);
	vbin = make_vbin();
	if (!pipe_ || !vbin) { snprintf(errmsg, sizeof errmsg, "playbin / glimagesink missing"); return 0; }
	gchar *uri = gst_filename_to_uri(path, NULL);
	/* video | audio | soft-volume; no subtitles/deinterlace/colorbalance (they would force system memory) */
	g_object_set(pipe_, "uri", uri, "video-sink", vbin, "flags", 0x1 | 0x2 | 0x10, NULL);
	/* with our filter, playsink's own audioconvert ! audioresample goes (native-audio): it negotiated the
	 * stream back to the source rate after the filter, and resamples at quality 4 */
	GstElement *af = make_afilter();
	if (af) g_object_set(pipe_, "audio-filter", af, "flags", 0x1 | 0x2 | 0x10 | 0x20, NULL);
	g_free(uri);
	GstContext *ctx = gst_context_new(GST_GL_DISPLAY_CONTEXT_TYPE, TRUE);
	gst_context_set_gl_display(ctx, gldisp);
	gst_element_set_context(pipe_, ctx);
	gst_context_unref(ctx);
	bus = gst_element_get_bus(pipe_);
	gst_bus_set_sync_handler(bus, bus_sync, NULL, NULL);
	gst_bus_get_pollfd(bus, &busfd);

	mode = M_PLAYER;
	apply_toplevel();
	show_controls(1);
	gst_element_set_state(pipe_, GST_STATE_PAUSED);   /* PLAYING after the first preroll (and resume seek) */
	return 1;
}

static void back_to_library(void);

static void handle_msg(GstMessage *m)
{
	switch (GST_MESSAGE_TYPE(m)) {
	case GST_MESSAGE_ERROR: {
		GError *e = NULL;
		gchar *dbg = NULL;
		gst_message_parse_error(m, &e, &dbg);
		fprintf(stderr, "milux-videos: error from %s: %s\n%s\n", GST_OBJECT_NAME(GST_MESSAGE_SRC(m)), e ? e->message : "?", dbg ? dbg : "");
		int retry = used_hw && !sw_retry;
		snprintf(errmsg, sizeof errmsg, "%s", e ? e->message : "Playback error");
		g_clear_error(&e);
		g_free(dbg);
		if (retry) {        /* the hardware decoder choked: same file in software */
			char p[PATH_MAX];
			long long at = query_pos();
			snprintf(p, sizeof p, "%s", cur_path);
			sw_retry = 1;
			start_player(p, at > 1000 ? at : start_resume_ms);
			return;
		}
		if (pipe_) gst_element_set_state(pipe_, GST_STATE_PAUSED);
		want_play = 0;
		set_inhibit(0);
		create_panels();
		show_bubble("Cannot play this file", 0, 4000);
		show_controls(0);
		break;
	}
	case GST_MESSAGE_EOS:
		print_stats();
		eos = 1;
		want_play = 0;
		gst_element_set_state(pipe_, GST_STATE_PAUSED);
		resume_set(cur_path, 0);
		set_inhibit(0);
		pos_ms = dur_ms;
		show_controls(0);
		break;
	case GST_MESSAGE_ASYNC_DONE:
		create_panels();
		seek_target = -1;
		query_dur();
		if (!started) {
			started = 1;
			if (start_resume_ms > 0 && (dur_ms <= 0 || start_resume_ms < dur_ms - 3000)) {
				gst_element_seek_simple(pipe_, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT | GST_SEEK_FLAG_SNAP_BEFORE,
					start_resume_ms * GST_MSECOND);
				char t[32], s[64];
				fmt_time(t, sizeof t, start_resume_ms);
				snprintf(s, sizeof s, "Resumed at %s", t);
				show_bubble(s, 0, 1800);
			}
			if (want_play) { gst_element_set_state(pipe_, GST_STATE_PLAYING); set_inhibit(1); }
		}
		ctl_dirty = 1;
		break;
	case GST_MESSAGE_DURATION_CHANGED:
		query_dur();
		ctl_dirty = 1;
		break;
	case GST_MESSAGE_BUFFERING: {
		int pc;
		gst_message_parse_buffering(m, &pc);
		buffering_pct = pc;
		break;
	}
	default:
		break;
	}
}

static void pump_bus(void)
{
	GstMessage *m;
	while (bus && (m = gst_bus_pop(bus))) {
		GstBus *b0 = bus;
		handle_msg(m);
		gst_message_unref(m);
		if (bus != b0) break;     /* the player was restarted / stopped */
	}
}

/* ================= library view ================= */
static float scroll_y, fling_v;
static int fling;
static int lib_cols, row_h, row_gap, hdr_h, side_pad;
static int pressed_item = -1;
static long long press_t;

static void lib_layout(void)
{
	side_pad = 16;
	row_gap = 12;
	hdr_h = 96;
	lib_cols = W >= 1000 ? 2 : 1;
	row_h = 132;
}

static int content_h(void)
{
	int rows = (nitems + lib_cols - 1) / lib_cols;
	return hdr_h + rows * (row_h + row_gap) + side_pad;
}

static float max_scroll(void)
{
	float m = content_h() - H;
	return m > 0 ? m : 0;
}

static rect item_rect(int i)
{
	int cw = (W - 2 * side_pad - (lib_cols - 1) * row_gap) / lib_cols;
	int c = i % lib_cols, r = i / lib_cols;
	return (rect){ side_pad + c * (cw + row_gap), hdr_h + r * (row_h + row_gap) - (int)scroll_y, cw, row_h };
}

/* thumbnail box inside a row (logical) */
#define TB_W 192
#define TB_H 108

static void load_thumb(item *it)
{
	if (it->thumb || it->tfail || !it->has_thumb) return;
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/thumbs/%s.jpg", cachedir, it->key);
	int w, h, n;
	unsigned char *img = stbi_load(p, &w, &h, &n, 3);
	if (!img) { it->tfail = 1; return; }
	int dw = TB_W * S, dh = TB_H * S;
	uint32_t *t = malloc((size_t)dw * dh * 4);
	if (!t) { stbi_image_free(img); return; }
	/* cover: scale to fill the box, crop the overflow; bilinear */
	float sc = fmaxf((float)dw / w, (float)dh / h);
	float ox = (w * sc - dw) / 2, oy = (h * sc - dh) / 2;
	for (int y = 0; y < dh; y++) {
		float sy = (y + oy + 0.5f) / sc - 0.5f;
		int y0 = (int)floorf(sy);
		float fy = sy - y0;
		int ya = y0 < 0 ? 0 : y0 >= h ? h - 1 : y0, yb = y0 + 1 >= h ? h - 1 : y0 + 1 < 0 ? 0 : y0 + 1;
		for (int x = 0; x < dw; x++) {
			float sx = (x + ox + 0.5f) / sc - 0.5f;
			int x0 = (int)floorf(sx);
			float fx = sx - x0;
			int xa = x0 < 0 ? 0 : x0 >= w ? w - 1 : x0, xb = x0 + 1 >= w ? w - 1 : x0 + 1 < 0 ? 0 : x0 + 1;
			uint32_t v = 0xff000000u;
			for (int k = 0; k < 3; k++) {
				float a = img[(ya * w + xa) * 3 + k] * (1 - fx) + img[(ya * w + xb) * 3 + k] * fx;
				float b = img[(yb * w + xa) * 3 + k] * (1 - fx) + img[(yb * w + xb) * 3 + k] * fx;
				int c = (int)(a * (1 - fy) + b * fy + 0.5f);
				v |= (uint32_t)(c > 255 ? 255 : c) << (16 - 8 * k);
			}
			t[y * dw + x] = v;
		}
	}
	stbi_image_free(img);
	it->thumb = t; it->tw = dw; it->th = dh;
}

static void blit_rounded(const uint32_t *src, int sw, int sh, int x, int y, int r)
{
	for (int j = 0; j < sh; j++) {
		int yy = y + j;
		if (yy < cy0 || yy >= cy1) continue;
		for (int i = 0; i < sw; i++) {
			int xx = x + i;
			if (xx < cx0 || xx >= cx1) continue;
			/* rounded corners */
			int cxr = i < r ? r - i : i >= sw - r ? i - (sw - r - 1) : 0;
			int cyr = j < r ? r - j : j >= sh - r ? j - (sh - r - 1) : 0;
			if (cxr && cyr) {
				float dx = cxr - 0.5f, dy = cyr - 0.5f, cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
				if (cov <= 0) continue;
				if (cov < 1) { px_over(&pix[yy * bufw + xx], src[j * sw + i] & 0xffffff, (int)(cov * 255)); continue; }
			}
			pix[yy * bufw + xx] = src[j * sw + i];
		}
	}
}

static void lib_draw(void)
{
	lib_layout();
	float ms = max_scroll();
	if (scroll_y > ms) scroll_y = ms;
	if (scroll_y < 0) scroll_y = 0;
	if (lbusy) drop_lbuf();
	if (!make_lbuf()) return;
	pix = lpix; bufw = lbw; bufh = lbh;
	clip_reset();
	fill_rect(0, 0, bufw, bufh, C_BG, 255);
#define L(v) ((v) * S)
	int first = -1, last = -1;
	for (int i = 0; i < nitems; i++) {
		rect r = item_rect(i);
		if (r.y + r.h < 0 || r.y > H) continue;
		if (first < 0) first = i;
		last = i;
		item *it = &items[i];
		clip_reset();
		round_rect(L(r.x), L(r.y), L(r.w), L(r.h), L(18), i == pressed_item ? C_PRESS : C_CARD, 255);
		int tx = r.x + 12, ty = r.y + (r.h - TB_H) / 2;
		load_thumb(it);
		if (it->thumb && it->tw == L(TB_W)) blit_rounded(it->thumb, it->tw, it->th, L(tx), L(ty), L(12));
		else {
			round_rect(L(tx), L(ty), L(TB_W), L(TB_H), L(12), C_THUMB, 255);
			icon_play(L(tx + TB_W / 2), L(ty + TB_H / 2), L(30), it->meta ? C_DIM : pal.faint, 255);
		}
		char d[32];
		if (it->dur_ms > 0) {          /* duration badge */
			fmt_time(d, sizeof d, it->dur_ms);
			int tw = text_width(d, L(17));
			round_rect(L(tx + TB_W - 8) - tw - L(12), L(ty + TB_H - 8 - 26), tw + L(12), L(26), L(8), C_BLACK, 170);
			draw_text(d, L(tx + TB_W - 8) - tw - L(6), L(ty + TB_H - 8 - 13), L(17), C_WHITE, 255);
		}
		int rp = resume_get(it->path);
		if (rp > 0 && it->dur_ms > 0) {   /* watched part */
			int bw = TB_W - 16;
			clip_set(L(tx), L(ty), L(tx + TB_W), L(ty + TB_H));
			round_rect(L(tx + 8), L(ty + TB_H - 6), L(bw), L(4), L(2), C_WHITE, 110);
			int fw = (int)((long long)bw * rp / it->dur_ms);
			if (fw > 0) round_rect(L(tx + 8), L(ty + TB_H - 6), L(fw > bw ? bw : fw), L(4), L(2), C_ACCENT, 255);
			clip_reset();
		}
		/* name (up to two lines), then folder and duration */
		int x = tx + TB_W + 18, w = r.x + r.w - x - 14;
		char l1[512], l2[512];
		clip_set(L(r.x), L(r.y), L(r.x + r.w), L(r.y + r.h));
		int nl = wrap2(it->name, L(25), L(w), l1, l2, sizeof l1);
		int ny = r.y + (nl == 2 ? 36 : 46);
		draw_text(l1, L(x), L(ny), L(25), C_TEXT, 255);
		if (nl == 2) draw_text(l2, L(x), L(ny + 32), L(25), C_TEXT, 255);
		char sub[400];
		if (it->dur_ms > 0 && rp > 0) {
			char a[32];
			fmt_time(a, sizeof a, it->dur_ms - rp);
			snprintf(sub, sizeof sub, "%s left · %s", a, it->where);
		} else snprintf(sub, sizeof sub, "%s", it->where);
		ellipsize(sub, sizeof sub, L(19), L(w));
		draw_text(sub, L(x), L(r.y + r.h - 28), L(19), C_DIM, 255);
	}
	/* free thumbnails far off screen */
	for (int i = 0; i < nitems; i++)
		if (items[i].thumb && (first < 0 || i < first - 6 || i > last + 6)) { free(items[i].thumb); items[i].thumb = NULL; }

	/* header */
	clip_reset();
	int hb = (int)scroll_y > 0 ? 255 : 0;
	if (hb) {
		fill_rect(0, 0, bufw, L(hdr_h - 12), C_BG, 255);
		fill_rect(0, L(hdr_h - 12), bufw, S, pal.sep, 255);
	}
	draw_text("Videos", L(24), L((hdr_h - 12) / 2), L(40), C_TEXT, 255);
	if (nitems) {
		char c[32];
		snprintf(c, sizeof c, "%d video%s", nitems, nitems == 1 ? "" : "s");
		draw_text(c, L(W - 24) - text_width(c, L(20)), L((hdr_h - 12) / 2), L(20), C_DIM, 255);
	} else {
		int cy = H / 2 - 60;
		icon_film(L(W / 2), L(cy), L(110), pal.faint, 255);
		text_centered("No videos yet", L(W / 2), L(cy + 100), L(30), C_TEXT, 255);
		text_centered("Put videos in Videos, Movies or Downloads,", L(W / 2), L(cy + 150), L(20), C_DIM, 255);
		text_centered("or plug in a USB drive or SD card.", L(W / 2), L(cy + 180), L(20), C_DIM, 255);
	}
	if (max_scroll() > 0) {             /* scroll indicator */
		int ch = content_h(), th = H * H / ch, tyy = (int)((H - th) * scroll_y / max_scroll());
		round_rect(L(W - 6), L(tyy), L(3), L(th), L(1), C_DIM, 120);
	}

	wl_surface_set_buffer_scale(surf, S);
	wl_surface_attach(surf, lbuf, 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, lbw, lbh);
	struct wl_callback *cb = wl_surface_frame(surf);
	extern const struct wl_callback_listener frame_l;
	wl_callback_add_listener(cb, &frame_l, NULL);
	frame_pending = 1;
	wl_surface_commit(surf);
	lbusy = 1;
	dirty = 0;
	last_draw = now_ms();
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); frame_pending = 0; }
const struct wl_callback_listener frame_l = { frame_done };

/* ================= player controls drawing ================= */
static void ctl_layout(void)
{
	panel *pt = &panels[P_TOP], *pb = &panels[P_BOT];
	pt->x = 0; pt->y = 0; pt->w = W; pt->h = 120;
	pb->w = W; pb->h = 230; pb->x = 0; pb->y = H - pb->h;
	r_back = (rect){ 8, 8, 84, 84 };
	int by = pb->y + 160;                         /* button row centre */
	r_play = (rect){ W / 2 - 52, by - 52, 104, 104 };
	r_rew = (rect){ W / 2 - 52 - 150, by - 44, 88, 88 };
	r_fwd = (rect){ W / 2 + 52 + 62, by - 44, 88, 88 };
	bar_y_abs = pb->y + 72;
	r_bar = (rect){ 32, bar_y_abs - 30, W - 64, 60 };
}

static long long shown_pos(void)
{
	if (dragging_seek) return drag_ms;
	if (seek_target >= 0) return seek_target;
	return pos_ms;
}

static void draw_top(void)
{
	panel *p = &panels[P_TOP];
	if (!panel_begin(p)) return;
	for (int y = 0; y < bufh; y++) {        /* gradient: dark at the top edge */
		float f = 1.0f - (float)y / bufh;
		fill_rect(0, y, bufw, 1, C_BLACK, (int)(190 * f * f));
	}
	icon_back(L(r_back.x + r_back.w / 2), L(r_back.y + r_back.h / 2), L(44), C_WHITE, 255);
	char t[512];
	snprintf(t, sizeof t, "%s", cur_name);
	ellipsize(t, sizeof t, L(26), L(W - 110 - 24));
	draw_text(t, L(104), L(50), L(26), C_WHITE, 255);
	panel_end(p);
}

static void draw_bot(void)
{
	panel *p = &panels[P_BOT];
	if (!panel_begin(p)) return;
	for (int y = 0; y < bufh; y++) {
		float f = (float)y / bufh;
		fill_rect(0, y, bufw, 1, C_BLACK, (int)(205 * sqrtf(f)));
	}
	int oy = p->y;
	char a[32], b[32];
	long long sp = shown_pos();
	fmt_time(a, sizeof a, sp);
	if (dur_ms > 0) fmt_time(b, sizeof b, dur_ms); else snprintf(b, sizeof b, "--:--");
	int by = bar_y_abs - oy;
	draw_text(a, L(32), L(by - 32), L(21), C_WHITE, 255);
	draw_text(b, L(W - 32) - text_width(b, L(21)), L(by - 32), L(21), C_WHITE, 230);
	/* seek bar */
	int bx = 32, bw = W - 64;
	round_rect(L(bx), L(by) - L(3), L(bw), L(6), L(3), C_WHITE, 80);
	float f = dur_ms > 0 ? (float)sp / dur_ms : 0;
	if (f < 0) f = 0;
	if (f > 1) f = 1;
	int fw = (int)(L(bw) * f);
	if (fw > 0) round_rect(L(bx), L(by) - L(3), fw, L(6), L(3), C_ACCENT, 255);
	disk(L(bx) + fw, L(by), L(dragging_seek ? 16 : 11), C_WHITE, 255);
	/* buttons */
	int cyb = r_play.y + r_play.h / 2 - oy;
	disk(L(r_play.x + r_play.w / 2), L(cyb), L(r_play.w / 2), C_WHITE, 235);
	if (eos) icon_skip(L(r_play.x + r_play.w / 2), L(cyb), L(24), 1, NULL, C_BLACK, 255);
	else if (want_play) icon_pause(L(r_play.x + r_play.w / 2), L(cyb), L(40), C_BLACK, 255);
	else icon_play(L(r_play.x + r_play.w / 2 + 4), L(cyb), L(44), C_BLACK, 255);
	icon_skip(L(r_rew.x + r_rew.w / 2), L(r_rew.y + r_rew.h / 2 - oy), L(28), -1, "10", C_WHITE, 255);
	icon_skip(L(r_fwd.x + r_fwd.w / 2), L(r_fwd.y + r_fwd.h / 2 - oy), L(28), 1, "10", C_WHITE, 255);
	panel_end(p);
}

static void draw_bubble(void)
{
	panel *p = &panels[P_BUB];
	int tw = text_width(bubble, 30);   /* logical estimate at scale 1 */
	p->w = tw + 64; p->h = 84;
	if (p->w < 180) p->w = 180;
	if (p->w > W - 32) p->w = W - 32;
	p->y = H / 2 - p->h / 2;
	p->x = bubble_side < 0 ? W / 5 - p->w / 2 : bubble_side > 0 ? W * 4 / 5 - p->w / 2 : W / 2 - p->w / 2;
	if (p->x < 16) p->x = 16;
	if (p->x + p->w > W - 16) p->x = W - 16 - p->w;
	if (!panel_begin(p)) return;
	round_rect(0, 0, bufw, bufh, L(p->h / 2), C_BLACK, 165);
	char t[64];
	snprintf(t, sizeof t, "%s", bubble);
	ellipsize(t, sizeof t, L(30), L(p->w - 40));
	text_centered(t, bufw / 2, bufh / 2, L(30), C_WHITE, 255);
	panel_end(p);
}

static void ctl_draw(void)
{
	if (!panels_ok) return;            /* until the video sub-surface exists */
	ctl_layout();
	int bub = bubble[0] && now_ms() < bubble_until;
	/* scan-out cannot show our panels: the video goes to GL before they appear, back after they left */
	if (ctl_visible || bub) video_overlay(1);
	if (ctl_visible) { draw_top(); draw_bot(); }
	else { panel_hide(&panels[P_TOP]); panel_hide(&panels[P_BOT]); }
	if (bub) draw_bubble();
	else { bubble[0] = 0; panel_hide(&panels[P_BUB]); }
	wl_surface_commit(surf);              /* sub-surface positions apply on the parent's commit */
	if (!ctl_visible && !bub) video_overlay(0);
	ctl_dirty = 0;
}

/* ================= mode switching ================= */
static void apply_toplevel(void)
{
	make_1x1();
	if (mode == M_PLAYER) {
		if (!fullscreen) { xdg_toplevel_set_fullscreen(top, NULL); fullscreen = 1; }
		if (configured) {
			wl_surface_set_buffer_scale(surf, 1);
			if (viewport) wp_viewport_set_destination(viewport, W, H);
			wl_surface_attach(surf, blackbuf, 0, 0);
			wl_surface_damage_buffer(surf, 0, 0, 1, 1);
			wl_surface_commit(surf);
		}
		drop_lbuf();
	} else {
		if (fullscreen) { xdg_toplevel_unset_fullscreen(top); fullscreen = 0; }
		if (viewport) wp_viewport_set_destination(viewport, -1, -1);
		dirty = 1;
	}
}

static int player_only;              /* this process plays one file and exits (see main) */
static void back_to_library(void)
{
	if (player_only) { quit = 1; return; }
	stop_player();
	cur_path[0] = 0;
	mode = M_LIBRARY;
	rescan();
	apply_toplevel();
	dirty = 1;
}

/* ================= scanner child ================= */
static pid_t scan_pid = -1;
static int scan_fd = -1;
static char scan_out[4096];
static size_t scan_len;
static char scan_cur[17];            /* first key not yet reported: blamed if the child dies */
static char **scan_keys;
static int scan_nkeys, scan_done;

static void start_scanner(void)
{
	if (scan_pid > 0) return;
	int n = 0;
	for (int i = 0; i < nitems; i++) if (!items[i].meta) n++;
	if (!n) return;
	char **argv = calloc(2 * n + 4, sizeof *argv);
	char self[PATH_MAX];
	ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
	if (sl <= 0) { free(argv); return; }
	self[sl] = 0;
	int a = 0;
	argv[a++] = "milux-videos";
	argv[a++] = "--scan";
	for (int i = 0; i < nitems; i++) if (!items[i].meta) { argv[a++] = items[i].key; argv[a++] = items[i].path; }
	argv[a] = NULL;
	for (int i = 0; i < scan_nkeys; i++) free(scan_keys[i]);
	free(scan_keys);
	scan_keys = calloc(n, sizeof *scan_keys);
	scan_nkeys = 0; scan_done = 0;
	for (int i = 0; i < nitems; i++) if (!items[i].meta) scan_keys[scan_nkeys++] = strdup(items[i].key);
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0) { free(argv); return; }
	pid_t pid = fork();
	if (pid == 0) {
		sigset_t ss;
		sigemptyset(&ss);
		sigprocmask(SIG_SETMASK, &ss, NULL);
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0); dup2(p[1], 1);
		if (!getenv("MILUX_VIDEOS_DEBUG")) dup2(nul, 2);
		setpriority(PRIO_PROCESS, 0, 10);
		execv(self, argv);
		_exit(127);
	}
	free(argv);
	close(p[1]);
	if (pid < 0) { close(p[0]); return; }
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	scan_pid = pid; scan_fd = p[0]; scan_len = 0;
}

static void scan_result(const char *key, int dur, int thumb)
{
	meta_add(key, dur, thumb, 1);
	for (int i = 0; i < nitems; i++)
		if (!strcmp(items[i].key, key)) { apply_meta(&items[i]); items[i].tfail = 0; free(items[i].thumb); items[i].thumb = NULL; }
	dirty = 1;
}

static void scan_read(void)
{
	for (;;) {
		ssize_t n = read(scan_fd, scan_out + scan_len, sizeof scan_out - 1 - scan_len);
		if (n > 0) {
			scan_len += n;
			scan_out[scan_len] = 0;
			char *l = scan_out, *nl;
			while ((nl = strchr(l, '\n'))) {
				*nl = 0;
				char key[64];
				int d, t;
				if (sscanf(l, "%63s %d %d", key, &d, &t) == 3) { scan_result(key, d, t); scan_done++; }
				l = nl + 1;
			}
			memmove(scan_out, l, strlen(l) + 1);
			scan_len = strlen(scan_out);
			continue;
		}
		if (n < 0 && errno == EAGAIN) return;
		break;
	}
	int ws = 0;
	close(scan_fd); scan_fd = -1;
	waitpid(scan_pid, &ws, 0); scan_pid = -1;
	if (!(WIFEXITED(ws) && WEXITSTATUS(ws) == 0) && scan_done < scan_nkeys)
		scan_result(scan_keys[scan_done], 0, 0);   /* the file it died on: don't try again */
	(void)scan_cur;
	start_scanner();                                 /* anything left (or added meanwhile) */
}

/* child: one frame per file, software decoding, `key dur_ms has_thumb` per line */
static int scan_one(const char *path, const char *out, int *dur)
{
	gchar *uri = gst_filename_to_uri(path, NULL);
	char desc[PATH_MAX * 3 + 512];
	snprintf(desc, sizeof desc,
		"uridecodebin name=d ! videoconvert ! videoscale ! "
		"video/x-raw,format=RGB,width=%d,pixel-aspect-ratio=1/1 ! fakesink name=s sync=false enable-last-sample=true",
		THUMB_W);
	GError *err = NULL;
	GstElement *p = gst_parse_launch(desc, &err);
	if (!p) { g_clear_error(&err); g_free(uri); return 0; }
	GstElement *d = gst_bin_get_by_name(GST_BIN(p), "d");
	g_object_set(d, "uri", uri, NULL);
	gst_object_unref(d);
	g_free(uri);
	GstBus *b = gst_element_get_bus(p);
	int ok = 0;
	*dur = 0;
	gst_element_set_state(p, GST_STATE_PAUSED);
	GstMessage *m = gst_bus_timed_pop_filtered(b, 10 * GST_SECOND, GST_MESSAGE_ASYNC_DONE | GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
	if (m && GST_MESSAGE_TYPE(m) == GST_MESSAGE_ASYNC_DONE) {
		gst_message_unref(m);
		gint64 dd = 0;
		if (gst_element_query_duration(p, GST_FORMAT_TIME, &dd) && dd > 0) *dur = (int)(dd / 1000000);
		if (*dur > 2000) {
			long long at = (long long)*dur / 10;
			if (at > 60000) at = 60000;
			gst_element_seek_simple(p, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT | GST_SEEK_FLAG_SNAP_AFTER, at * GST_MSECOND);
			m = gst_bus_timed_pop_filtered(b, 10 * GST_SECOND, GST_MESSAGE_ASYNC_DONE | GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
			if (m) gst_message_unref(m);
			m = NULL;
		}
		GstElement *s = gst_bin_get_by_name(GST_BIN(p), "s");
		GstSample *smp = NULL;
		g_object_get(s, "last-sample", &smp, NULL);
		gst_object_unref(s);
		if (smp) {
			GstVideoInfo vi;
			GstBuffer *buf = gst_sample_get_buffer(smp);
			GstMapInfo mi;
			if (gst_video_info_from_caps(&vi, gst_sample_get_caps(smp)) && buf && gst_buffer_map(buf, &mi, GST_MAP_READ)) {
				int w = GST_VIDEO_INFO_WIDTH(&vi), h = GST_VIDEO_INFO_HEIGHT(&vi), st = GST_VIDEO_INFO_PLANE_STRIDE(&vi, 0);
				if (h > THUMB_W * 2) h = THUMB_W * 2;      /* very tall portrait video: the top part is enough */
				if (w > 0 && h > 0 && (size_t)st * h <= mi.size) {
					char tmp[PATH_MAX + 8];
					snprintf(tmp, sizeof tmp, "%s.tmp", out);
					if (stbi_write_jpg(tmp, w, h, 3, mi.data, 82) && rename(tmp, out) == 0) ok = 1;
					(void)st;
				}
				gst_buffer_unmap(buf, &mi);
			}
			gst_sample_unref(smp);
		}
	} else if (m) gst_message_unref(m);
	gst_element_set_state(p, GST_STATE_NULL);
	gst_object_unref(b);
	gst_object_unref(p);
	return ok;
}

static int scan_main(int argc, char **argv)
{
	/* never the hardware decoder here: its tiled frames are for the GPU */
	setenv("GST_PLUGIN_FEATURE_RANK", "v4l2slh264dec:NONE", 1);
	gst_init(NULL, NULL);
	stbi_write_jpg_to_func(NULL, NULL, 0, 0, 0, NULL, 0);   /* keeps the static function referenced */
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s/thumbs", cachedir);
	mkdirs(dir);
	for (int i = 2; i + 1 < argc; i += 2) {
		char out[PATH_MAX];
		snprintf(out, sizeof out, "%s/%s.jpg", dir, argv[i]);
		int dur = 0, ok = scan_one(argv[i + 1], out, &dur);
		printf("%s %d %d\n", argv[i], dur, ok);
		fflush(stdout);
	}
	return 0;
}

/* ================= input ================= */
static int down, moved, down_x, down_y, cur_x, cur_y;
static float down_scroll;
static long long last_motion_t;
static float last_motion_y, vel;
static int press_target;              /* player: what the press started on */
enum { T_NONE, T_BACK, T_PLAY, T_REW, T_FWD, T_BAR, T_VIDEO };
static long long tap_deadline;        /* pending single tap (waiting for a double tap) */
static int tap_side;
static long long last_tap_t;
static int last_tap_side, seek_accum;

static int in_rect(rect r, int x, int y, int pad) { return x >= r.x - pad && y >= r.y - pad && x < r.x + r.w + pad && y < r.y + r.h + pad; }

/* Playback runs in its own process (`milux-videos <file>`, its own fullscreen window over ours):
 * GStreamer, Mesa and their buffers then leave memory completely when it exits, and the library
 * process stays at a few MB. */
static pid_t player_pid = -1;
static long long player_started;
static void open_item(int i)
{
	if (i < 0 || i >= nitems) return;
	if (player_pid > 0 && now_ms() - player_started < 3000) return;   /* double tap */
	char self[PATH_MAX];
	ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
	if (sl <= 0) return;
	self[sl] = 0;
	pid_t pid = fork();
	if (pid == 0) {
		sigset_t ss;
		sigemptyset(&ss);
		sigprocmask(SIG_SETMASK, &ss, NULL);
		execl(self, "milux-videos", items[i].path, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) { player_pid = pid; player_started = now_ms(); }
}

static void player_exited(void)
{
	for (int i = 0; i < nresumes; i++) free(resumes[i].path);
	free(resumes);
	resumes = NULL; nresumes = 0;
	load_resumes();
	dirty = 1;
}

static void seek_rel(long long d)
{
	long long base = seek_target >= 0 ? seek_target : query_pos();
	do_seek(base + d, 1);
}

static void press(int x, int y)
{
	down = 1; moved = 0; down_x = cur_x = x; down_y = cur_y = y;
	last_motion_t = now_ms(); last_motion_y = y; vel = 0;
	if (mode == M_LIBRARY) {
		fling = 0;
		down_scroll = scroll_y;
		pressed_item = -1;
		for (int i = 0; i < nitems; i++) { rect r = item_rect(i); if (in_rect(r, x, y, 0) && y > hdr_h - 12) { pressed_item = i; break; } }
		press_t = now_ms();
		dirty = 1;
		return;
	}
	press_target = T_VIDEO;
	if (ctl_visible) {
		ctl_layout();
		if (in_rect(r_back, x, y, 10)) press_target = T_BACK;
		else if (in_rect(r_play, x, y, 10)) press_target = T_PLAY;
		else if (in_rect(r_rew, x, y, 14)) press_target = T_REW;
		else if (in_rect(r_fwd, x, y, 14)) press_target = T_FWD;
		else if (in_rect(r_bar, x, y, 6) && dur_ms > 0) {
			press_target = T_BAR;
			dragging_seek = 1;
			float f = (float)(x - r_bar.x) / r_bar.w;
			drag_ms = (long long)(dur_ms * (f < 0 ? 0 : f > 1 ? 1 : f));
			ctl_hide_at = 0;
			ctl_dirty = 1;
		}
	}
}

static void motion(int x, int y)
{
	if (!down) return;
	cur_x = x; cur_y = y;
	if (abs(x - down_x) > 14 || abs(y - down_y) > 14) moved = 1;
	long long t = now_ms();
	if (t > last_motion_t) { vel = 0.6f * vel + 0.4f * (last_motion_y - y) / (float)(t - last_motion_t); last_motion_t = t; last_motion_y = y; }
	if (mode == M_LIBRARY) {
		if (moved) { pressed_item = -1; scroll_y = down_scroll - (y - down_y); dirty = 1; }
		return;
	}
	if (press_target == T_BAR) {
		float f = (float)(x - r_bar.x) / r_bar.w;
		drag_ms = (long long)(dur_ms * (f < 0 ? 0 : f > 1 ? 1 : f));
		if (t - last_seek_sent > 250) do_seek(drag_ms, 0);     /* live preview at key frames */
		ctl_dirty = 1;
	}
}

static void release(void)
{
	if (!down) return;
	down = 0;
	long long t = now_ms();
	if (mode == M_LIBRARY) {
		if (!moved && pressed_item >= 0) { int i = pressed_item; pressed_item = -1; open_item(i); }
		else if (moved && fabsf(vel) > 0.3f) { fling = 1; fling_v = vel * 16; }
		pressed_item = -1;
		dirty = 1;
		return;
	}
	switch (press_target) {
	case T_BACK: if (!moved) back_to_library(); return;
	case T_PLAY: if (!moved) set_playing(eos || !want_play); return;
	case T_REW: if (!moved) { seek_rel(-10000); show_controls(1); } return;
	case T_FWD: if (!moved) { seek_rel(10000); show_controls(1); } return;
	case T_BAR:
		dragging_seek = 0;
		do_seek(drag_ms, 1);
		show_controls(1);
		return;
	default: break;
	}
	if (moved) return;
	/* taps on the video: left/right fifth... third: double tap seeks; otherwise toggle the controls */
	int side = down_x < W * 35 / 100 ? -1 : down_x > W * 65 / 100 ? 1 : 0;
	if (side && last_tap_side == side && t - last_tap_t < 650) {
		tap_deadline = 0;
		seek_accum += side * 10;
		seek_rel(side * 10000);
		char s[32];
		snprintf(s, sizeof s, side < 0 ? "« %d s" : "%d s »", abs(seek_accum));
		show_bubble(s, side, 800);
		if (ctl_visible) show_controls(1);
		last_tap_t = t;
		return;
	}
	seek_accum = 0;
	last_tap_side = side;
	last_tap_t = t;
	if (side) { tap_deadline = t + 280; tap_side = side; }
	else if (ctl_visible) hide_controls(); else show_controls(1);
}

/* touch */
static int touch_id = -1;
static void t_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)serial; (void)time; (void)s;
	if (touch_id >= 0) return;
	touch_id = id;
	press(wl_fixed_to_int(x), wl_fixed_to_int(y));
}
static void t_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
	(void)d; (void)t; (void)serial; (void)time;
	if (id != touch_id) return;
	touch_id = -1;
	release();
}
static void t_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)time;
	if (id == touch_id) motion(wl_fixed_to_int(x), wl_fixed_to_int(y));
}
static void t_frame(void *d, struct wl_touch *t) { (void)d; (void)t; }
static void t_cancel(void *d, struct wl_touch *t)
{
	(void)d; (void)t;
	touch_id = -1; down = 0; pressed_item = -1; dirty = 1;
	if (dragging_seek) { dragging_seek = 0; ctl_dirty = 1; }
}
static void t_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) { (void)d; (void)t; (void)id; (void)a; (void)b; }
static void t_orient(void *d, struct wl_touch *t, int32_t id, wl_fixed_t o) { (void)d; (void)t; (void)id; (void)o; }
static const struct wl_touch_listener touch_l = { t_down, t_up, t_motion, t_frame, t_cancel, t_shape, t_orient };

/* pointer */
static int px_, py_;
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y)
{ (void)d; (void)p; (void)s; (void)sf; px_ = wl_fixed_to_int(x); py_ = wl_fixed_to_int(y); }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d; (void)p; (void)s; (void)sf; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{ (void)d; (void)p; (void)t; px_ = wl_fixed_to_int(x); py_ = wl_fixed_to_int(y); motion(px_, py_); }
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t state)
{
	(void)d; (void)p; (void)s; (void)t;
	if (b != 0x110) return;
	if (state) press(px_, py_); else release();
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v)
{
	(void)d; (void)p; (void)t;
	if (axis == 0 && mode == M_LIBRARY) { scroll_y += wl_fixed_to_int(v) * 3; dirty = 1; }
}
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_asrc(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_astop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_adisc(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_l = { .enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button, .axis = p_axis, .frame = p_frame, .axis_source = p_asrc, .axis_stop = p_astop, .axis_discrete = p_adisc };

/* keyboard (xkbcommon keysyms: works with real and virtual keyboards) */
static struct xkb_context *xctx;
static struct xkb_keymap *xkeymap;
static struct xkb_state *xstate;
static void k_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t sz)
{
	(void)d; (void)k;
	if (f != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (m == MAP_FAILED) return;
	if (!xctx) xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *km = xctx ? xkb_keymap_new_from_string(xctx, m, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
	munmap(m, sz);
	if (!km) return;
	if (xstate) xkb_state_unref(xstate);
	if (xkeymap) xkb_keymap_unref(xkeymap);
	xkeymap = km;
	xstate = xkb_state_new(km);
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *a) { (void)d; (void)k; (void)s; (void)sf; (void)a; }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)d; (void)k; (void)s; (void)sf; }
static void k_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t state)
{
	(void)d; (void)k; (void)s; (void)t;
	if (!state || !xstate) return;
	xkb_keysym_t ks = xkb_state_key_get_one_sym(xstate, key + 8);
	if (mode == M_PLAYER) {
		switch (ks) {
		case XKB_KEY_Escape: case XKB_KEY_BackSpace: case XKB_KEY_XF86Back: back_to_library(); break;
		case XKB_KEY_space: case XKB_KEY_XF86AudioPlay: case XKB_KEY_XF86AudioPause: case XKB_KEY_k:
			set_playing(eos || !want_play); break;
		case XKB_KEY_Left: seek_rel(-10000); show_controls(1); break;
		case XKB_KEY_Right: seek_rel(10000); show_controls(1); break;
		case XKB_KEY_q: quit = 1; break;
		}
	} else {
		switch (ks) {
		case XKB_KEY_Escape: case XKB_KEY_q: quit = 1; break;
		case XKB_KEY_Up: scroll_y -= 120; dirty = 1; break;
		case XKB_KEY_Down: scroll_y += 120; dirty = 1; break;
		case XKB_KEY_Return: if (nitems) open_item(0); break;
		}
	}
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g)
{
	(void)d; (void)k; (void)s;
	if (xstate) xkb_state_update_mask(xstate, a, b, c, 0, 0, g);
}
static void k_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) { (void)d; (void)k; (void)r; (void)dl; }
static const struct wl_keyboard_listener kbd_l = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) { touch = wl_seat_get_touch(s); wl_touch_add_listener(touch, &touch_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch) { wl_touch_release(touch); touch = NULL; touch_id = -1; down = 0; }
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) { wl_pointer_release(pointer); pointer = NULL; }
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) { keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard, &kbd_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) { wl_keyboard_release(keyboard); keyboard = NULL; }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

/* ================= output / xdg / registry ================= */
static void set_scale(int ns)
{
	if (ns < 1) ns = 1;
	if (ns == S) return;
	S = ns;
	gc_clear();
	for (int i = 0; i < nitems; i++) { free(items[i].thumb); items[i].thumb = NULL; }
	dirty = 1; ctl_dirty = 1;
}
static void o_geom(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw_, int32_t ph, int32_t sp, const char *mk, const char *md, int32_t tr)
{ (void)d; (void)o; (void)x; (void)y; (void)pw_; (void)ph; (void)sp; (void)mk; (void)md; (void)tr; }
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void o_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; out_scale = f < 1 ? 1 : f; set_scale(out_scale); }
static const struct wl_output_listener out_l = { .geometry = o_geom, .mode = o_mode, .done = o_done, .scale = o_scale };

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t s) { (void)d; xdg_wm_base_pong(w, s); }
static const struct xdg_wm_base_listener wm_l = { wm_ping };

static int pend_w, pend_h, pend_act, pend_susp;
static void xs_configure(void *d, struct xdg_surface *x, uint32_t s)
{
	(void)d;
	xdg_surface_ack_configure(x, s);
	int resized = 0;
	if (pend_w > 0 && pend_h > 0 && (pend_w != W || pend_h != H)) { W = pend_w; H = pend_h; resized = 1; }
	int first = !configured;
	configured = 1;
	activated = pend_act;
	if (pend_susp != suspended) {
		suspended = pend_susp;
		/* not on screen any more (another app in front): pause, like a phone player does */
		if (suspended && mode == M_PLAYER && want_play) set_playing(0);
	}
	if (mode == M_PLAYER) {
		if (first || resized) apply_toplevel();
		if (resized && vsurf) { vgeom_dirty = 1; video_redraw(); }
		if (resized && vsink) {
			gl_vp_size();
			set_render_rect(GST_VIDEO_OVERLAY(vsink));
			gst_video_overlay_expose(GST_VIDEO_OVERLAY(vsink));
		}
		ctl_dirty = 1;
	}
	dirty = 1;
}
static const struct xdg_surface_listener xs_l = { xs_configure };

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st_)
{
	(void)d; (void)t;
	pend_w = w; pend_h = h;
	pend_act = 0; pend_susp = 0;
	uint32_t *s;
	wl_array_for_each(s, st_) {
		if (*s == XDG_TOPLEVEL_STATE_ACTIVATED) pend_act = 1;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
		if (*s == XDG_TOPLEVEL_STATE_SUSPENDED) pend_susp = 1;
#endif
	}
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; quit = 1; }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) { (void)d; (void)t; (void)w; (void)h; }
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_l = { top_configure, top_close, top_bounds, top_caps };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d;
	if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_subcompositor_interface.name)) subcomp = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
	else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) { wm = wl_registry_bind(r, name, &xdg_wm_base_interface, ver < 6 ? ver : 6); xdg_wm_base_add_listener(wm, &wm_l, NULL); }
	else if (!strcmp(iface, wl_seat_interface.name) && !seat) { seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5); wl_seat_add_listener(seat, &seat_l, NULL); }
	else if (!strcmp(iface, wl_output_interface.name) && !output) { output = wl_registry_bind(r, name, &wl_output_interface, ver < 2 ? ver : 2); wl_output_add_listener(output, &out_l, NULL); }
	else if (!strcmp(iface, wp_viewporter_interface.name)) vporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
	else if (!strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name)) inhib_mgr = wl_registry_bind(r, name, &zwp_idle_inhibit_manager_v1_interface, 1);
	else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && ver >= 4) dmabuf_mgr = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 4);
	else if (!strcmp(iface, wp_single_pixel_buffer_manager_v1_interface.name)) spb_mgr = wl_registry_bind(r, name, &wp_single_pixel_buffer_manager_v1_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

/* ================= fonts ================= */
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

/* ================= single instance ================= */
static int running_pid(void)
{
	char p[PATH_MAX], b[64];
	snprintf(p, sizeof p, "%s/milux-videos.pid", rundir);
	FILE *f = fopen(p, "re");
	if (!f) return 0;
	int pid = 0;
	if (fgets(b, sizeof b, f)) pid = atoi(b);
	fclose(f);
	if (pid <= 0 || pid == getpid()) return 0;
	snprintf(p, sizeof p, "/proc/%d/comm", pid);
	f = fopen(p, "re");
	if (!f) return 0;
	int ok = fgets(b, sizeof b, f) && !strncmp(b, "milux-videos", 12);
	fclose(f);
	return ok ? pid : 0;
}

/* file:// URIs (from file managers) to paths */
static void arg_to_path(const char *a, char *out, size_t n)
{
	if (!strncmp(a, "file://", 7)) {
		gchar *f = g_filename_from_uri(a, NULL, NULL);
		if (f) { snprintf(out, n, "%s", f); g_free(f); return; }
	}
	char *r = realpath(a, NULL);
	snprintf(out, n, "%s", r ? r : a);
	free(r);
}

int main(int argc, char **argv)
{
	const char *h = getenv("HOME");
	snprintf(homedir, sizeof homedir, "%s", h ? h : "/tmp");
	const char *xc = getenv("XDG_CACHE_HOME");
	if (xc && *xc) snprintf(cachedir, sizeof cachedir, "%s/milux-videos", xc);
	else snprintf(cachedir, sizeof cachedir, "%s/.cache/milux-videos", homedir);
	const char *xr = getenv("XDG_RUNTIME_DIR");
	snprintf(rundir, sizeof rundir, "%s", xr && *xr ? xr : "/tmp");

	if (argc >= 2 && !strcmp(argv[1], "--scan")) return scan_main(argc, argv);
	if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
		printf("usage: milux-videos [video file]\n");
		return 0;
	}
	char open_path[PATH_MAX] = "";
	if (argc >= 2) arg_to_path(argv[1], open_path, sizeof open_path);

	/* with a file: a player process (its window closes when you go back); without: the library,
	 * one instance (a second start brings it to the front) */
	player_only = open_path[0] != 0;
	if (!player_only && running_pid()) {
		execlp("swaymsg", "swaymsg", "-q", "[app_id=\"milux-videos\" title=\"^Videos$\"] focus", (char *)NULL);
		return 0;
	}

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
	if (!load_font(&font, main_fonts)) { fprintf(stderr, "milux-videos: no usable TTF font found\n"); return 1; }
	have_fallback = load_font(&fallback, fb_fonts);

	signal(SIGPIPE, SIG_IGN);
	theme_load();
	char thd[4096];
	theme_dir(thd, sizeof thd);
	mkdir(thd, 0755);
	int thfd = player_only ? -1 : inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (thfd >= 0) inotify_add_watch(thfd, thd, IN_CLOSE_WRITE | IN_MOVED_TO);
	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGCHLD);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);

	mkdirs(cachedir);
	load_resumes();
	if (!player_only) { load_meta(); rescan(); }

	dpy = wl_display_connect(NULL);
	if (!dpy) { fprintf(stderr, "milux-videos: cannot connect to Wayland\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !wm || !subcomp) { fprintf(stderr, "milux-videos: compositor lacks wl_shm/xdg-shell/subcompositor\n"); return 1; }
	wl_display_roundtrip(dpy);

	if (!player_only) {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/milux-videos.pid", rundir);
		FILE *f = fopen(p, "we");
		if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
	}

	surf = wl_compositor_create_surface(comp);
	if (vporter) viewport = wp_viewporter_get_viewport(vporter, surf);
	xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
	xdg_surface_add_listener(xsurf, &xs_l, NULL);
	top = xdg_surface_get_toplevel(xsurf);
	xdg_toplevel_add_listener(top, &top_l, NULL);
	xdg_toplevel_set_title(top, "Videos");
	xdg_toplevel_set_app_id(top, "milux-videos");
	if (open_path[0]) { xdg_toplevel_set_fullscreen(top, NULL); fullscreen = 1; }
	wl_surface_commit(surf);
	while (!configured && wl_display_dispatch(dpy) >= 0) ;

	if (player_only) {
		if (!start_player(open_path, resume_get(open_path))) {
			fprintf(stderr, "milux-videos: %s\n", errmsg);
			return 1;
		}
		xdg_toplevel_set_title(top, cur_name);
	} else start_scanner();

	int wfd = wl_display_get_fd(dpy);
	long long rescan_tick = now_ms() + 10000;
	while (!quit) {
		long long t = now_ms();
		if (mode == M_LIBRARY) {
			if (fling && !frame_pending) {
				scroll_y += fling_v;
				fling_v *= 0.95f;
				float ms = max_scroll();
				if (scroll_y < 0) { scroll_y = 0; fling = 0; }
				if (scroll_y > ms) { scroll_y = ms; fling = 0; }
				if (fabsf(fling_v) < 0.5f) fling = 0;
				dirty = 1;
			}
			if (configured && dirty && !frame_pending) lib_draw();
		} else {
			if (ctl_visible && want_play && !dragging_seek && pipe_ && t >= pos_tick) {
				pos_tick = t + 250;
				long long old = pos_ms;
				query_pos();
				if (pos_ms / 1000 != old / 1000 || seek_target >= 0) ctl_dirty = 1;
			}
			if (ctl_dirty && configured) ctl_draw();
		}
		while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
		if (wl_display_flush(dpy) < 0 && errno != EAGAIN) { wl_display_cancel_read(dpy); break; }

		long long dl = -1;
#define DL(v) do { long long _v = (v); if (_v > 0 && (dl < 0 || _v < dl)) dl = _v; } while (0)
		if (mode == M_LIBRARY) {
			if (fling) DL(t + 16);
			if (lbuf && !dirty && !down && !fling) DL(last_draw + (lbusy ? 4000 : 2000));
			if (activated) DL(rescan_tick);
		} else {
			if (ctl_hide_at) DL(ctl_hide_at);
			if (tap_deadline) DL(tap_deadline);
			if (bubble[0]) DL(bubble_until);
			if (ctl_visible && want_play) DL(pos_tick);
			if (want_play) DL(resume_tick);
			if (want_play && zsink) DL(hint_tick);
		}
		int timeout = dl < 0 ? -1 : dl > t ? (int)(dl - t) : 0;

		struct pollfd pf[6] = { { wfd, POLLIN, 0 }, { sfd, POLLIN, 0 }, { scan_fd, POLLIN, 0 }, { busfd.fd, POLLIN, 0 }, { thfd, POLLIN, 0 }, { zfd, POLLIN, 0 } };
		int n = poll(pf, 6, timeout);
		if (n > 0 && (pf[4].revents & POLLIN)) { char tb[1024]; while (read(thfd, tb, sizeof tb) > 0) {} theme_load(); dirty = 1; }
		if (n > 0 && (pf[0].revents & POLLIN)) { if (wl_display_read_events(dpy) < 0) break; }
		else wl_display_cancel_read(dpy);
		if (n > 0 && (pf[0].revents & (POLLERR | POLLHUP))) break;
		if (wl_display_dispatch_pending(dpy) < 0) break;
		if (n > 0 && scan_fd >= 0 && (pf[2].revents & (POLLIN | POLLHUP | POLLERR))) scan_read();
		if (n > 0 && zfd >= 0 && (pf[5].revents & POLLIN)) zc_take();
		if (bus) pump_bus();
		if (n > 0 && (pf[1].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGCHLD) {
					if (player_pid > 0 && waitpid(player_pid, NULL, WNOHANG) == player_pid) { player_pid = -1; player_exited(); }
				} else quit = 1;
			}
		}
		t = now_ms();
		if (mode == M_LIBRARY) {
			if (lbuf && !lbusy && !dirty && !down && !fling && t - last_draw >= 2000) drop_lbuf();
			if (lbuf && lbusy && !dirty && !down && !fling && t - last_draw >= 4000) drop_lbuf();
			if (activated && t >= rescan_tick) {
				rescan_tick = t + 10000;
				if (rescan()) { dirty = 1; start_scanner(); }
			}
		} else {
			if (ctl_hide_at && t >= ctl_hide_at && !down) hide_controls();
			if (tap_deadline && t >= tap_deadline) {
				tap_deadline = 0;
				if (ctl_visible) hide_controls(); else show_controls(1);
			}
			if (bubble[0] && t >= bubble_until) ctl_dirty = 1;
			if (want_play && t >= resume_tick) { resume_tick = t + 10000; if (started) save_resume(); }
			power_hint(t);
		}
	}
	stop_player();
	if (!player_only) {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/milux-videos.pid", rundir);
		unlink(p);
	}
	if (scan_pid > 0) kill(scan_pid, SIGTERM);
	return 0;
}
