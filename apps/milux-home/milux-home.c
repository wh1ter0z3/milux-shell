// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-home: the MiLux home screen (wallpaper + clock + app grid) for Sxmo on sway.
 *
 * Plain Wayland client: wl_shm + wlr-layer-shell, no toolkit, no GL; text by stb_truetype,
 * images by stb_image. It replaces swaybg (and Sxmo's conky clock).
 *
 * Two layer surfaces:
 *   - "milux-wallpaper" on the BACKGROUND layer, full screen (exclusive zone -1), rendered at the
 *     output scale (2 on the Mi Pad: 1536x2048, sharp). The buffer only lives until sway has
 *     uploaded it into a texture (wl_buffer.release): then we destroy it and unmap it, so the
 *     wallpaper costs us no RAM while idle. It is decoded and rendered again only on rotation /
 *     config reload.
 *   - "milux-home" on the BOTTOM layer (exclusive zone 0, so it sits below Sxmo's bar), ARGB with
 *     transparency: clock, date, battery, the app grid (bare icons, uniform visual size) and a favourites dock
 *     on a plate. Windows cover it, so it shows on any empty workspace.
 *
 * Memory: the UI is rendered at the output scale (2 on the Mi Pad: crisp text and icons), but its buffer
 * (1536x2048x4 = 12.6 MB) only exists while it is in use: once sway has uploaded it (wl_buffer.release) and
 * nothing has touched the screen for UI_KEEP_MS, it is unmapped like the wallpaper; sway keeps showing its
 * texture. The next change (a tap, a scroll, the minute tick) maps a fresh buffer and redraws everything
 * (~tens of ms). Idle RSS is then ~5 MB: the icons (64 KB each at 128 px) and label masks. ui_scale=1 in
 * home.conf renders at half resolution (3 MB buffer, pixel-doubled by sway).
 *
 * App-open animation: a sub-surface of the home surface (below windows and the bar) grows from the tapped icon
 * to the whole screen, then the app's window covers it; buffers are throwaway (see la_* below).
 *
 * Quick settings (quick.c, included below): `milux-home --quick [open|close|toggle]` shows a panel on the
 * OVERLAY layer that exists only while open (it covers Sxmo's bar and blurs/dims what is behind it).
 * Menus (menu.c): `milux-home --power` / `--appmenu [open|close|toggle]`, the power menu and the app menu, small
 * animated cards that also exist only while open.
 *
 * Config: ~/.config/milux/home.conf (key=value), re-read on SIGHUP (`milux-home --reload`).
 * Debugging: MILUX_DEBUG=1 (draw/animation timings on stderr), MILUX_SLOW=n (animations n times slower),
 * MILUX_QUICK_DRYRUN=1 (quick panel commands and app launches are printed, not run).
 * Apps are launched through `swaymsg exec 'milux-home --launch <file.desktop>'` so they belong to
 * sway (not to us) and survive restarts of the home screen; fallback: double fork + setsid.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "alpha-modifier-v1-client-protocol.h"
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

/* ---------- colours (shared with the keyboard / radio theme) ---------- */
#define C_ACCENT TH.accent
/* Day (light) / night (dark) palette: the scheme in effect is ~/.config/milux/scheme, written by milux-theme
 * (see that script); we watch it with inotify and re-render. ~/.config/milux/theme holds the mode (dark,
 * light, auto + its hours): in auto mode the minute timer runs `milux-theme apply` when the scheme is due. */
static struct {
	int light;
	uint32_t text, dim, dim2, title, ok, barbg, barfill;
	int glass_a, dock_a, barbg_a;
	uint32_t card, qtile, qtext, qdim, edge;     /* quick panel: glass card tint, tiles, 1 px edge */
	int card_a, card_a_apps, qtile_a, edge_a, drop_a, scrim_a, blur_d;
	int wlight;                                  /* the wallpaper is bright: dark text straight on it */
	uint32_t accent, on_accent, glass, state;    /* M3: primary, on-primary, card tint, state layer colour */
} TH;
/* text drawn straight on the wallpaper (clock, date, labels) follows the wallpaper, not the scheme: a dark
 * wallpaper without a light variant keeps white labels in the light scheme */
#define W_TEXT   (TH.wlight ? 0x17181du : 0xf2f2f5u)
#define W_SHADOW (TH.wlight ? 0xffffffu : 0x000000u)
static int th_mode;                             /* 0 dark, 1 light, 2 auto */
static int th_from = 700, th_to = 1900;         /* auto: light from..to (HHMM) */
#define C_TEXT   TH.text
#define C_DIM    TH.dim
#define C_TILE   0x2c2e36
#define A_TILE   179              /* ~70 % */
#define C_LOW    0xff6b6b

typedef struct { int x, y, w, h; } rect;

/* ---------- config ---------- */
#define DEF_FAVS "mocha-radio.desktop;badwolf.desktop|org.mozilla.firefox-esr.desktop|firefox-esr.desktop|firefox.desktop;" \
	"koreader.desktop;foot.desktop|org.gnome.Console.desktop"
#define DEF_HIDE "foot-server.desktop;footclient.desktop;conky.desktop;geoclue-*.desktop;imv-dir.desktop;" \
	"mobi.phosh.*;lxshortcut.desktop;libfm-pref-apps.desktop;pcmanfm-desktop-pref.desktop;" \
	"org.freedesktop.IBus.*;rygel-preferences.desktop;user-dirs-update-gtk.desktop;" \
	"sxmo-phone-menu.desktop;sxmo-zathura.desktop;"    /* no modem; Papers is the document viewer */ \
	"mpv.desktop;umpv.desktop"   /* mpv is the engine for Smedio, Headlines and file opening; alone it has no file picker */
static struct {
	char wallpaper[PATH_MAX];
	char favorites[1024];
	char hide[2048];
	char icon_theme[128];         /* icon themes looked up first, in order ("Papirus") */
	int ui_scale;                 /* 0 = output scale */
	int quick_scale;              /* quick settings panel; 0 = output scale */
	int battery, dock, clock12;
	char preload[1024];           /* desktop ids opened in the background after login (first tap is instant) */
	int preload_min_mb;           /* only with this much MemAvailable */
	int recents_thumbs;           /* Recents: window thumbnails (one screen capture per open) */
	int edge_gestures;            /* bottom-edge swipe: flick = home, hold = Recents; side edges = Back (gesture.c) */
} cfg;
static char cfgpath[PATH_MAX], cachedir[PATH_MAX], homedir[PATH_MAX], self_exe[PATH_MAX];
static char bat_dir[PATH_MAX];

/* ---------- apps ---------- */
typedef struct {
	char id[128], name[96], path[256], icon[160], key[160];
	uint32_t *ic;                 /* P x P premultiplied ARGB: real icon or letter tile */
	int real_icon, svg_wait;      /* svg_wait: an rsvg-convert run will provide the icon */
	int styled;                   /* the icon comes from our theme: already a squircle tile */
	char *svg;
	uint8_t *lm, *ls;             /* label mask and its blurred shadow */
	int lw, lh, lbase, lmaxw;
	char wm[96], bin[64], ipath[256];   /* Recents: StartupWMClass, Exec's program name, the icon file (PNG) */
} app;
static app *apps;
static int napps, fav[8], nfav;

/* ---------- wayland ---------- */
static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_touch *touch;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct wl_output *output;
static struct zwlr_layer_shell_v1 *lshell;
static struct wl_subcompositor *subcomp;
static struct wp_viewporter *vporter;
static struct wl_surface *bg_surf, *ui_surf;
static struct zwlr_layer_surface_v1 *bg_ls, *ui_ls;
static int out_scale = 1, quit, exit_code;
static int bg_w, bg_h, bg_dirty;                       /* logical size */
static int ui_w, ui_h, S = 1;                          /* logical size, UI buffer scale */
static struct wl_buffer *ui_buf;
static uint32_t *ui_pix;
static size_t ui_size;
static int ui_bw, ui_bh, busy, frame_pending;
static long long frame_at;
static int dirty_all = 1, dirty_clock, dirty_grid, dirty_dock;
static int debug;                    /* MILUX_DEBUG=1: draw timings on stderr */
static long long ui_drop_at;                            /* when the idle UI buffer may be unmapped */
static long long ui_commit_at;                          /* last commit of the UI buffer */
#define UI_KEEP_MS 2500

/* ---------- fonts ---------- */
static stbtt_fontinfo font, fallback;
static int have_fallback;

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* ================= small helpers ================= */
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
	if (fd < 0) return -1;
	ssize_t r = read(fd, b, n - 1);
	close(fd);
	if (r < 0) return -1;
	b[r] = 0;
	return (int)r;
}

static int in_path(const char *cmd)
{
	if (!*cmd) return 0;
	if (strchr(cmd, '/')) return access(cmd, X_OK) == 0;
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

static void expand_home(const char *in, char *out, size_t n)
{
	if (in[0] == '~' && (in[1] == '/' || !in[1])) snprintf(out, n, "%s%s", homedir, in + 1);
	else snprintf(out, n, "%s", in);
}

/* "a;b,c" with fnmatch patterns */
static int list_has(const char *list, const char *id)
{
	char tok[256];
	const char *p = list;
	while (*p) {
		size_t n = strcspn(p, ";,");
		if (n && n < sizeof tok) {
			memcpy(tok, p, n); tok[n] = 0; trim(tok);
			if (*tok && fnmatch(tok, id, 0) == 0) return 1;
		}
		p += n;
		if (*p) p++;
	}
	return 0;
}

/* children must not inherit our blocked signals or ignored SIGCHLD */
static void child_reset(void)
{
	sigset_t s;
	sigemptyset(&s);
	sigprocmask(SIG_SETMASK, &s, NULL);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);
}

/* ================= config ================= */
static void load_config(void)
{
	cfg.wallpaper[0] = 0;
	snprintf(cfg.favorites, sizeof cfg.favorites, "%s", DEF_FAVS);
	snprintf(cfg.hide, sizeof cfg.hide, "%s", DEF_HIDE);
	snprintf(cfg.icon_theme, sizeof cfg.icon_theme, "Papirus");
	cfg.ui_scale = 0;
	cfg.quick_scale = 0;
	cfg.battery = 1;
	cfg.preload[0] = 0;                  /* off: idle memory stays low (opt-in per user, home.conf) */
	cfg.preload_min_mb = 700;
	cfg.recents_thumbs = 1;
	cfg.edge_gestures = 0;
	cfg.dock = 1;
	cfg.clock12 = 0;
	FILE *f = fopen(cfgpath, "re");
	if (!f) return;
	char line[2048];
	while (fgets(line, sizeof line, f)) {
		trim(line);
		if (!line[0] || line[0] == '#') continue;
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = line, *v = eq + 1;
		trim(k); trim(v);
		if (!strcmp(k, "wallpaper")) expand_home(v, cfg.wallpaper, sizeof cfg.wallpaper);
		else if (!strcmp(k, "favorites") || !strcmp(k, "favourites")) snprintf(cfg.favorites, sizeof cfg.favorites, "%s", v);
		else if (!strcmp(k, "icon_theme")) snprintf(cfg.icon_theme, sizeof cfg.icon_theme, "%s", v);
		else if (!strcmp(k, "hide")) snprintf(cfg.hide, sizeof cfg.hide, "%s", v);
		else if (!strcmp(k, "preload")) snprintf(cfg.preload, sizeof cfg.preload, "%s", v);
		else if (!strcmp(k, "preload_min_mb")) cfg.preload_min_mb = atoi(v);
		else if (!strcmp(k, "recents_thumbnails")) cfg.recents_thumbs = atoi(v);
		else if (!strcmp(k, "edge_gestures")) cfg.edge_gestures = atoi(v);
		else if (!strcmp(k, "hide+")) { size_t n = strlen(cfg.hide); snprintf(cfg.hide + n, sizeof cfg.hide - n, ";%s", v); }
		else if (!strcmp(k, "ui_scale")) { cfg.ui_scale = !strcmp(v, "auto") ? 0 : atoi(v); if (cfg.ui_scale < 0 || cfg.ui_scale > 3) cfg.ui_scale = 0; }
		else if (!strcmp(k, "quick_scale")) { cfg.quick_scale = !strcmp(v, "auto") ? 0 : atoi(v); if (cfg.quick_scale < 0 || cfg.quick_scale > 3) cfg.quick_scale = 0; }
		else if (!strcmp(k, "battery")) cfg.battery = atoi(v);
		else if (!strcmp(k, "dock")) cfg.dock = atoi(v);
		else if (!strcmp(k, "clock")) cfg.clock12 = atoi(v) == 12;
	}
	fclose(f);
}

/* ================= day / night scheme ================= */
static void ini_value(const char *file, const char *key, char *out, size_t n);
static void m3_update(int reseed);
static void q_run(const char *cmd);
static void th_set(int light)
{
	TH.light = light;
	if (!light) {
		TH.text = 0xf2f2f5; TH.dim = 0xc9cbd6; TH.dim2 = 0xb9bcc8; TH.title = 0xe9ebf2; TH.ok = 0x7ee28f;
		TH.barbg = 0xffffff; TH.barbg_a = 60; TH.barfill = 0xffffff;
		TH.glass_a = 40; TH.dock_a = 46;
		TH.card = 0x1a1b22; TH.qtile = 0xffffff; TH.qtext = 0xf2f2f5; TH.qdim = 0xc9cbd6; TH.edge = 0xffffff;
		TH.card_a = 196; TH.card_a_apps = 224; TH.qtile_a = 24; TH.edge_a = 50; TH.drop_a = 110;
		TH.scrim_a = 0x80; TH.blur_d = 190;
		TH.accent = 0x4f7cff; TH.on_accent = 0xffffff; TH.glass = 0xffffff; TH.state = 0xffffff;
	} else {                                   /* frosted white cards, dark text (iPadOS light) */
		TH.text = 0x17181d; TH.dim = 0x4a4d59; TH.dim2 = 0x7a7d88; TH.title = 0x3a3d48; TH.ok = 0x15803d;
		TH.barbg = 0x000000; TH.barbg_a = 30; TH.barfill = 0x3a3d48;
		TH.glass_a = 150; TH.dock_a = 140;
		TH.card = 0xf6f7fa; TH.qtile = 0x000000; TH.qtext = 0x17181d; TH.qdim = 0x555865; TH.edge = 0xffffff;
		TH.card_a = 200; TH.card_a_apps = 230; TH.qtile_a = 18; TH.edge_a = 210; TH.drop_a = 60;
		TH.scrim_a = 0x48; TH.blur_d = 255;
		TH.accent = 0x4f7cff; TH.on_accent = 0xffffff; TH.glass = 0xffffff; TH.state = 0x000000;
	}
}

static void th_dir(char *out, size_t n)
{
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && *x) snprintf(out, n, "%s/milux", x);
	else snprintf(out, n, "%s/.config/milux", homedir);
}

/* the mode (~/.config/milux/theme) */
static void th_load_mode(void)
{
	char p[PATH_MAX], v[32] = "";
	th_dir(p, sizeof p);
	strncat(p, "/theme", sizeof p - strlen(p) - 1);
	ini_value(p, "mode", v, sizeof v);
	th_mode = !strcmp(v, "light") ? 1 : !strcmp(v, "auto") ? 2 : 0;
	int h, m;
	v[0] = 0; ini_value(p, "light_from", v, sizeof v);
	th_from = sscanf(v, "%d:%d", &h, &m) == 2 ? h * 100 + m : 700;
	v[0] = 0; ini_value(p, "light_to", v, sizeof v);
	th_to = sscanf(v, "%d:%d", &h, &m) == 2 ? h * 100 + m : 1900;
}

/* the scheme in effect (~/.config/milux/scheme); 1 if it changed */
static int th_load_scheme(void)
{
	char p[PATH_MAX], b[16] = "";
	th_dir(p, sizeof p);
	strncat(p, "/scheme", sizeof p - strlen(p) - 1);
	int light = read_small(p, b, sizeof b) > 0 && !strncmp(b, "light", 5);
	if (TH.text && light == TH.light) return 0;
	th_set(light);
	m3_update(0);
	return 1;
}

/* auto mode: should the scheme flip now? */
static int th_due(void)
{
	if (th_mode != 2) return 0;
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	int now = tm.tm_hour * 100 + tm.tm_min;
	int light = th_from <= th_to ? now >= th_from && now < th_to : now >= th_from || now < th_to;
	return light != TH.light;
}

/* ================= Material 3 dynamic colour ================= */
/* A seed colour is taken from the wallpaper (its most colourful frequent hue, from the small blurred copy),
 * then the M3 tonal palettes are built: primary (the seed's hue and chroma, limited), secondary (same hue,
 * low chroma), tertiary (hue + 60 deg), neutral and neutral variant, error. Approximation of M3's HCT space:
 * hue and chroma in OKLCH, a tone T (0..100) is CIELAB lightness L* mapped to OKLab L through luminance,
 * colours outside sRGB lose chroma. The roles of the scheme in effect are written to ~/.config/milux/palette
 * ("role=rrggbb" lines; milux-settings, mocha-radio, milux-videos, milux-lock and milux-theme's GTK css
 * read it) whenever the wallpaper or the scheme changes. */
static struct {
	uint32_t primary, on_primary, primary_container, on_primary_container, secondary_container, on_secondary_container,
		tertiary, surface, surface_container_low, surface_container, surface_container_high, surface_container_highest,
		on_surface, on_surface_variant, outline, outline_variant, error;
	float seed_h, seed_c;
	int valid;
} M3;
static uint32_t *wall_small;                     /* defined with the wallpaper code */
static int wsm_w, wsm_h;

static float srgb_lin(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static float lin_srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1 / 2.4f) - 0.055f; }

static void rgb_oklab(uint32_t c, float *L, float *A, float *B)
{
	float r = srgb_lin((c >> 16 & 255) / 255.0f), g = srgb_lin((c >> 8 & 255) / 255.0f), b = srgb_lin((c & 255) / 255.0f);
	float l = cbrtf(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
	float m = cbrtf(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
	float s = cbrtf(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
	*L = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
	*A = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
	*B = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
}

static int oklab_rgb(float L, float A, float B, uint32_t *out)       /* 0 if outside sRGB */
{
	float l = L + 0.3963377774f * A + 0.2158037573f * B, m = L - 0.1055613458f * A - 0.0638541728f * B, s = L - 0.0894841775f * A - 1.2914855480f * B;
	l = l * l * l; m = m * m * m; s = s * s * s;
	float c[3] = { 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s,
		-1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s,
		-0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s };
	int ok = 1;
	uint32_t o = 0;
	for (int k = 0; k < 3; k++) {
		if (c[k] < -0.0005f || c[k] > 1.0005f) ok = 0;
		float v = lin_srgb(c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k]);
		o = o << 8 | (uint32_t)(v * 255 + 0.5f);
	}
	*out = o;
	return ok;
}

/* tone T of the palette with hue h (degrees) and chroma C (OKLCH) */
static uint32_t m3_tone(float h, float C, float T)
{
	float fy = (T + 16) / 116, Y = T > 8 ? fy * fy * fy : T / 903.3f, L = cbrtf(Y);
	float a = cosf(h * (float)M_PI / 180), b = sinf(h * (float)M_PI / 180);
	uint32_t o = 0;
	for (int i = 0; i < 24 && !oklab_rgb(L, C * a, C * b, &o); i++) C *= 0.85f;   /* out of gamut: less chroma */
	return o;
}

/* the seed: hue histogram of the small wallpaper copy, weighted by chroma squared */
static void m3_seed(void)
{
	float wt[36] = { 0 }, hs[36] = { 0 }, cs[36] = { 0 }, ws[36] = { 0 };
	M3.seed_h = 265; M3.seed_c = 0.12f;                          /* fallback: the MiLux blue */
	if (!wall_small) return;
	for (int i = 0; i < wsm_w * wsm_h; i += 2) {
		float L, A, B;
		rgb_oklab(wall_small[i], &L, &A, &B);
		float C = sqrtf(A * A + B * B);
		if (C < 0.03f || L < 0.15f || L > 0.97f) continue;
		float h = atan2f(B, A) * 180 / (float)M_PI;
		if (h < 0) h += 360;
		int k = (int)(h / 10) % 36;
		wt[k] += C * C; hs[k] += h * C; cs[k] += C * C; ws[k] += C;
	}
	int best = -1;
	float bw = 0;
	for (int k = 0; k < 36; k++) {                               /* a bin with its neighbours */
		float w = wt[k] + 0.5f * (wt[(k + 35) % 36] + wt[(k + 1) % 36]);
		if (w > bw) { bw = w; best = k; }
	}
	if (best < 0 || ws[best] <= 0 || bw < 0.5f) return;
	M3.seed_h = hs[best] / ws[best];
	M3.seed_c = cs[best] / ws[best];
}

static void m3_build(void)
{
	float h = M3.seed_h, pc = M3.seed_c < 0.09f ? 0.09f : M3.seed_c > 0.16f ? 0.16f : M3.seed_c;
	float th = fmodf(h + 60, 360);
#define P(t)  m3_tone(h, pc, t)
#define SC(t) m3_tone(h, 0.035f, t)
#define N(t)  m3_tone(h, 0.008f, t)
#define NV(t) m3_tone(h, 0.018f, t)
	if (!TH.light) {
		M3.primary = P(80); M3.on_primary = P(20); M3.primary_container = P(30); M3.on_primary_container = P(90);
		M3.secondary_container = SC(30); M3.on_secondary_container = SC(90); M3.tertiary = m3_tone(th, 0.07f, 80);
		M3.surface = N(6); M3.surface_container_low = N(10); M3.surface_container = N(12); M3.surface_container_high = N(17);
		M3.surface_container_highest = N(22); M3.on_surface = N(90); M3.on_surface_variant = NV(80); M3.outline = NV(60);
		M3.outline_variant = NV(30); M3.error = m3_tone(25, 0.17f, 80);
	} else {
		M3.primary = P(40); M3.on_primary = P(100); M3.primary_container = P(90); M3.on_primary_container = P(10);
		M3.secondary_container = SC(90); M3.on_secondary_container = SC(10); M3.tertiary = m3_tone(th, 0.07f, 40);
		M3.surface = N(98); M3.surface_container_low = N(96); M3.surface_container = N(94); M3.surface_container_high = N(92);
		M3.surface_container_highest = N(90); M3.on_surface = N(10); M3.on_surface_variant = NV(30); M3.outline = NV(50);
		M3.outline_variant = NV(80); M3.error = m3_tone(25, 0.17f, 40);
	}
#undef P
#undef SC
#undef N
#undef NV
	M3.valid = 1;
}

/* the roles file; returns 1 if its content changed */
static int m3_write(void)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8], b[1400], old[1400] = "";
	th_dir(p, sizeof p);
	strncat(p, "/palette", sizeof p - strlen(p) - 1);
	int n = snprintf(b, sizeof b,
		"# MiLux Material 3 colours (milux-home: seed from the wallpaper), scheme in effect\nscheme=%s\nseed_hue=%.0f\n"
		"primary=%06x\non_primary=%06x\nprimary_container=%06x\non_primary_container=%06x\n"
		"secondary_container=%06x\non_secondary_container=%06x\ntertiary=%06x\nsurface=%06x\n"
		"surface_container_low=%06x\nsurface_container=%06x\nsurface_container_high=%06x\n"
		"surface_container_highest=%06x\non_surface=%06x\non_surface_variant=%06x\noutline=%06x\n"
		"outline_variant=%06x\nerror=%06x\n",
		TH.light ? "light" : "dark", M3.seed_h, M3.primary, M3.on_primary, M3.primary_container, M3.on_primary_container,
		M3.secondary_container, M3.on_secondary_container, M3.tertiary, M3.surface, M3.surface_container_low,
		M3.surface_container, M3.surface_container_high, M3.surface_container_highest, M3.on_surface,
		M3.on_surface_variant, M3.outline, M3.outline_variant, M3.error);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) { ssize_t r = read(fd, old, sizeof old - 1); close(fd); old[r > 0 ? r : 0] = 0; }
	if (!strcmp(old, b)) return 0;
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "we");
	if (!f) return 0;
	fwrite(b, 1, n, f);
	fclose(f);
	rename(tmp, p);
	return 1;
}

/* the M3 roles onto our palette; reseed: the wallpaper changed */
static void m3_update(int reseed)
{
	if (reseed) m3_seed();
	if (!reseed && !M3.valid) return;                /* no wallpaper seen yet: the built-in palette */
	m3_build();
	TH.accent = M3.primary; TH.on_accent = M3.on_primary;
	TH.text = M3.on_surface; TH.dim = M3.on_surface_variant; TH.dim2 = M3.outline; TH.title = M3.on_surface_variant;
	TH.barbg = M3.secondary_container; TH.barbg_a = 255; TH.barfill = M3.primary; TH.ok = M3.tertiary;
	TH.glass = TH.light ? M3.surface_container_low : M3.surface_container_high;
	TH.glass_a = TH.light ? 190 : 165; TH.dock_a = TH.light ? 175 : 150;
	TH.card = M3.surface_container; TH.qtile = M3.surface_container_highest; TH.qtile_a = 215;
	TH.qtext = M3.on_surface; TH.qdim = M3.on_surface_variant;
	TH.state = M3.on_surface;
	if (m3_write()) q_run("milux-theme palette");    /* GTK accent from the palette */
}

/* ================= drawing primitives (premultiplied ARGB target) ================= */
static uint32_t *cv;                 /* current target */
static int cvw, cvh, cx0, cy0, cx1, cy1;

static void target(uint32_t *p, int w, int h) { cv = p; cvw = w; cvh = h; cx0 = cy0 = 0; cx1 = w; cy1 = h; }
static void clip_set(int x0, int y0, int x1, int y1)
{
	cx0 = x0 < 0 ? 0 : x0; cy0 = y0 < 0 ? 0 : y0;
	cx1 = x1 > cvw ? cvw : x1; cy1 = y1 > cvh ? cvh : y1;
}
static void clip_reset(void) { clip_set(0, 0, cvw, cvh); }

static inline uint32_t mul8(uint32_t a, uint32_t b) { uint32_t t = a * b + 128; return (t + (t >> 8)) >> 8; }

static inline void px_over(uint32_t *d, uint32_t rgb, int A)
{
	if (A <= 0) return;
	if (A >= 255) { *d = 0xff000000u | rgb; return; }
	uint32_t o = *d, ia = 255 - A;
	uint32_t r = mul8(rgb >> 16 & 255, A) + mul8(o >> 16 & 255, ia);
	uint32_t g = mul8(rgb >> 8 & 255, A) + mul8(o >> 8 & 255, ia);
	uint32_t b = mul8(rgb & 255, A) + mul8(o & 255, ia);
	uint32_t a = A + mul8(o >> 24, ia);
	*d = a << 24 | r << 16 | g << 8 | b;
}

static inline void px_over_pm(uint32_t *d, uint32_t s)
{
	uint32_t sa = s >> 24;
	if (!sa) return;
	if (sa == 255) { *d = s; return; }
	uint32_t o = *d, ia = 255 - sa;
	*d = (sa + mul8(o >> 24, ia)) << 24 | ((s >> 16 & 255) + mul8(o >> 16 & 255, ia)) << 16 |
	     ((s >> 8 & 255) + mul8(o >> 8 & 255, ia)) << 8 | ((s & 255) + mul8(o & 255, ia));
}

static inline void blend(int x, int y, uint32_t rgb, int a)
{
	if (x < cx0 || y < cy0 || x >= cx1 || y >= cy1 || a <= 0) return;
	px_over(&cv[y * cvw + x], rgb, a);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb, int a)
{
	int x0 = x < cx0 ? cx0 : x, x1 = x + w > cx1 ? cx1 : x + w;
	int y0 = y < cy0 ? cy0 : y, y1 = y + h > cy1 ? cy1 : y + h;
	for (int j = y0; j < y1; j++)
		for (int i = x0; i < x1; i++) px_over(&cv[j * cvw + i], rgb, a);
}

static void clear_rect(rect r)
{
	int x0 = r.x < 0 ? 0 : r.x, x1 = r.x + r.w > cvw ? cvw : r.x + r.w;
	int y0 = r.y < 0 ? 0 : r.y, y1 = r.y + r.h > cvh ? cvh : r.y + r.h;
	if (x1 <= x0) return;
	for (int j = y0; j < y1; j++) memset(&cv[j * cvw + x0], 0, (size_t)(x1 - x0) * 4);
}

static void round_rect(int x, int y, int w, int h, int r, uint32_t c, int a)
{
	if (r * 2 > h) r = h / 2;
	if (r * 2 > w) r = w / 2;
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

/* clip a w x h source placed at (x, y) against the clip rect: source column/row range */
static int clip_src(int x, int y, int w, int h, int *i0, int *i1, int *j0, int *j1)
{
	*i0 = x < cx0 ? cx0 - x : 0; *i1 = x + w > cx1 ? cx1 - x : w;
	*j0 = y < cy0 ? cy0 - y : 0; *j1 = y + h > cy1 ? cy1 - y : h;
	return *i1 > *i0 && *j1 > *j0;
}

static void blit_pm(const uint32_t *src, int w, int h, int x, int y)
{
	int i0, i1, j0, j1;
	if (!clip_src(x, y, w, h, &i0, &i1, &j0, &j1)) return;
	for (int j = j0; j < j1; j++) {
		const uint32_t *s = src + (size_t)j * w;
		uint32_t *d = cv + (size_t)(y + j) * cvw + x;
		for (int i = i0; i < i1; i++) px_over_pm(&d[i], s[i]);
	}
}

/* bilinear scaled blit of a premultiplied image into dw x dh at (x, y), times alpha */
static void blit_scaled_pm(const uint32_t *src, int sw, int sh, int x, int y, int dw, int dh, int alpha)
{
	int i0, i1, j0, j1;
	if (dw < 1 || dh < 1 || alpha <= 0 || !clip_src(x, y, dw, dh, &i0, &i1, &j0, &j1)) return;
	float fx = (float)sw / dw, fy = (float)sh / dh;
	for (int j = j0; j < j1; j++) {
		float v = (j + 0.5f) * fy - 0.5f;
		if (v < 0) v = 0;
		int y0 = (int)v, y1 = y0 + 1 < sh ? y0 + 1 : y0, wy = (int)((v - y0) * 256);
		uint32_t *d = cv + (size_t)(y + j) * cvw + x;
		for (int i = i0; i < i1; i++) {
			float u = (i + 0.5f) * fx - 0.5f;
			if (u < 0) u = 0;
			int x0 = (int)u, x1 = x0 + 1 < sw ? x0 + 1 : x0, wx = (int)((u - x0) * 256);
			uint32_t a = src[y0 * sw + x0], b = src[y0 * sw + x1], c = src[y1 * sw + x0], e = src[y1 * sw + x1], o = 0;
			for (int k = 0; k < 32; k += 8) {
				uint32_t t = ((a >> k & 255) * (256 - wx) + (b >> k & 255) * wx) * (256 - wy) +
					((c >> k & 255) * (256 - wx) + (e >> k & 255) * wx) * wy;
				o |= mul8((t + 32768) >> 16, alpha) << k;
			}
			px_over_pm(&d[i], o);
		}
	}
}

static void draw_mask(const uint8_t *m, int w, int h, int x, int y, uint32_t rgb, int alpha)
{
	int i0, i1, j0, j1;
	if (!clip_src(x, y, w, h, &i0, &i1, &j0, &j1)) return;
	for (int j = j0; j < j1; j++) {
		const uint8_t *s = m + (size_t)j * w;
		uint32_t *d = cv + (size_t)(y + j) * cvw + x;
		for (int i = i0; i < i1; i++) {
			int v = s[i];
			if (v) px_over(&d[i], rgb, alpha >= 255 ? v : (int)mul8(v, alpha));
		}
	}
}

/* ================= text ================= */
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

static unsigned char gbm[400 * 400];

static int cap_height(int px)
{
	int caph, x0, y0, x1;                /* not cached: the big clock switches to the thin face */
	stbtt_GetCodepointBox(&font, 'H', &x0, &y0, &x1, &caph);
	if (caph <= 0) caph = 1;
	return (int)(caph * stbtt_ScaleForPixelHeight(&font, px) + 0.5f);
}

/* renders text into an 8-bit mask (max-combined); pen starts at x, baseline at base */
static void text_render(const char *s, int px, float x, int base, uint8_t *m, int mw, int mh)
{
	float pen = x;
	int prev = 0;
	stbtt_fontinfo *pf = NULL;
	while (*s) {
		int g, adv, lsb, x0, y0, x1, y1;
		stbtt_fontinfo *f = pick(utf8(&s), &g);
		float sc = stbtt_ScaleForPixelHeight(f, px);
		if (prev && f == pf) pen += sc * stbtt_GetGlyphKernAdvance(f, prev, g);
		stbtt_GetGlyphHMetrics(f, g, &adv, &lsb);
		float sx = pen - floorf(pen);
		stbtt_GetGlyphBitmapBoxSubpixel(f, g, sc, sc, sx, 0, &x0, &y0, &x1, &y1);
		int gw = x1 - x0, gh = y1 - y0;
		if (gw > 0 && gh > 0 && gw <= 400 && gh <= 400) {
			stbtt_MakeGlyphBitmapSubpixel(f, gbm, gw, gh, gw, sc, sc, sx, 0, g);
			int ox = (int)floorf(pen) + x0, oy = base + y0;
			for (int j = 0; j < gh; j++) {
				int yy = oy + j;
				if (yy < 0 || yy >= mh) continue;
				for (int i = 0; i < gw; i++) {
					int xx = ox + i;
					uint8_t v = gbm[j * gw + i];
					if (xx < 0 || xx >= mw || !v) continue;
					if (v > m[yy * mw + xx]) m[yy * mw + xx] = v;
				}
			}
		}
		pen += sc * adv;
		prev = g; pf = f;
	}
}

/* text mask with `pad` px of room around it; *base = baseline row */
static uint8_t *text_mask(const char *s, int px, int pad, int *w, int *h, int *base)
{
	int asc, desc, gap;
	stbtt_GetFontVMetrics(&font, &asc, &desc, &gap);
	float sc = stbtt_ScaleForPixelHeight(&font, px);
	int a = (int)ceilf(asc * sc), d = (int)ceilf(-desc * sc);
	*w = text_width(s, px) + 2 * pad + 2;
	*h = a + d + 2 * pad;
	*base = pad + a;
	uint8_t *m = calloc((size_t)*w * *h, 1);
	if (m) text_render(s, px, pad, *base, m, *w, *h);
	return m;
}

/* two box-blur passes in each direction ~ gaussian */
static uint8_t *blur_mask(const uint8_t *src, int w, int h, int r)
{
	uint8_t *a = malloc((size_t)w * h), *b = malloc((size_t)w * h);
	if (!a || !b) { free(a); free(b); return NULL; }
	memcpy(a, src, (size_t)w * h);
	int n = 2 * r + 1;
	for (int pass = 0; pass < 2; pass++) {
		for (int y = 0; y < h; y++) {          /* horizontal a -> b */
			int sum = 0;
			for (int x = -r; x <= r; x++) sum += (x >= 0 && x < w) ? a[y * w + x] : 0;
			for (int x = 0; x < w; x++) {
				b[y * w + x] = sum / n;
				int xo = x - r, xi = x + r + 1;
				if (xo >= 0) sum -= a[y * w + xo];
				if (xi < w) sum += a[y * w + xi];
			}
		}
		for (int x = 0; x < w; x++) {          /* vertical b -> a */
			int sum = 0;
			for (int y = -r; y <= r; y++) sum += (y >= 0 && y < h) ? b[y * w + x] : 0;
			for (int y = 0; y < h; y++) {
				a[y * w + x] = sum / n;
				int yo = y - r, yi = y + r + 1;
				if (yo >= 0) sum -= b[yo * w + x];
				if (yi < h) sum += b[yi * w + x];
			}
		}
	}
	free(b);
	return a;
}

/* text with a soft drop shadow; x = left edge of the text, cy = centre of the cap height */
static void draw_text_shadow(const char *s, int x, int cy, int px, uint32_t rgb, int salpha)
{
	int r = px / 16 > 1 ? px / 16 : 1, dy = px / 40 > 1 ? px / 40 : 1, pad = r * 2 + dy;
	int w, h, base;
	uint8_t *m = text_mask(s, px, pad, &w, &h, &base);
	if (!m) return;
	int top = cy + cap_height(px) / 2 - base;
	uint8_t *sh = blur_mask(m, w, h, r);
	if (sh) { draw_mask(sh, w, h, x - pad, top + dy, W_SHADOW, TH.wlight ? salpha * 3 / 2 : salpha); free(sh); }
	draw_mask(m, w, h, x - pad, top, rgb, 255);
	free(m);
}

static void draw_text(const char *s, int x, int cy, int px, uint32_t rgb)
{
	int w, h, base;
	uint8_t *m = text_mask(s, px, 0, &w, &h, &base);
	if (!m) return;
	draw_mask(m, w, h, x, cy + cap_height(px) / 2 - base, rgb, 255);
	free(m);
}

/* copies s into out, shortened with an ellipsis to fit maxw */
static void fit_text(const char *s, int px, int maxw, char *out, size_t n)
{
	snprintf(out, n, "%s", s);
	if (text_width(out, px) <= maxw) return;
	size_t len = strlen(out);
	char tmp[256];
	while (len > 1) {
		len--;
		while (len > 0 && ((unsigned char)out[len] & 0xc0) == 0x80) len--;   /* UTF-8 boundary */
		snprintf(tmp, sizeof tmp, "%.*s…", (int)len, out);
		/* drop trailing space before the ellipsis */
		if (text_width(tmp, px) <= maxw) {
			while (len > 0 && out[len - 1] == ' ') len--;
			snprintf(out, n, "%.*s…", (int)len, s);
			return;
		}
	}
	snprintf(out, n, "…");
}

/* ================= image resampling ================= */
/* tent filter taps for destination sample d (dn samples) over a source of sn samples */
static int taps_for(int d, int sn, int dn, int *i0, float *w, int maxn)
{
	float scale = (float)sn / dn, r = scale > 1 ? scale : 1, c = (d + 0.5f) * scale;
	int a = (int)floorf(c - r), b = (int)ceilf(c + r), n = 0;
	float sum = 0;
	if (a < 0) a = 0;
	if (b > sn) b = sn;
	for (int i = a; i < b && n < maxn; i++) {
		float t = 1 - fabsf(i + 0.5f - c) / r;
		if (t < 0) t = 0;
		w[n++] = t; sum += t;
	}
	if (sum <= 0) { w[0] = 1; n = 1; if (a >= sn) a = sn - 1; sum = 1; }
	for (int i = 0; i < n; i++) w[i] /= sum;
	*i0 = a;
	return n;
}

/* RGBA (straight, row stride sstride pixels) -> premultiplied ARGB dw x dh written into dst (stride dstride) */
static void resample_icon(const uint8_t *src, int sw, int sh, int sstride, uint32_t *dst, int dstride, int dw, int dh)
{
	float *tmp = malloc(sizeof(float) * 4 * dw * sh), w[160];
	if (!tmp) return;
	for (int x = 0; x < dw; x++) {
		int i0, n = taps_for(x, sw, dw, &i0, w, 160);
		for (int y = 0; y < sh; y++) {
			float acc[4] = { 0, 0, 0, 0 };
			for (int k = 0; k < n; k++) {
				const uint8_t *p = src + ((size_t)y * sstride + i0 + k) * 4;
				float a = p[3] * w[k];
				acc[0] += p[0] * a; acc[1] += p[1] * a; acc[2] += p[2] * a; acc[3] += a;
			}
			float *t = tmp + ((size_t)y * dw + x) * 4;
			t[0] = acc[0] / 255; t[1] = acc[1] / 255; t[2] = acc[2] / 255; t[3] = acc[3];
		}
	}
	for (int y = 0; y < dh; y++) {
		int i0, n = taps_for(y, sh, dh, &i0, w, 160);
		for (int x = 0; x < dw; x++) {
			float acc[4] = { 0, 0, 0, 0 };
			for (int k = 0; k < n; k++) {
				const float *t = tmp + ((size_t)(i0 + k) * dw + x) * 4;
				acc[0] += t[0] * w[k]; acc[1] += t[1] * w[k]; acc[2] += t[2] * w[k]; acc[3] += t[3] * w[k];
			}
			int a = (int)(acc[3] + 0.5f);
			if (a > 255) a = 255;
			if (a < 0) a = 0;
			int c[3];
			for (int k = 0; k < 3; k++) { c[k] = (int)(acc[k] + 0.5f); if (c[k] > a) c[k] = a; if (c[k] < 0) c[k] = 0; }
			dst[(size_t)y * dstride + x] = (uint32_t)a << 24 | c[0] << 16 | c[1] << 8 | c[2];
		}
	}
	free(tmp);
}

/* ================= icons ================= */
typedef struct { char *path; int rank; } idir;
static idir *idirs;
static int nidirs, icon_px, have_rsvg;

static int idir_cmp(const void *a, const void *b) { return ((const idir *)a)->rank - ((const idir *)b)->rank; }

static void add_theme_dirs(const char *base, int theme_idx)
{
	DIR *d = opendir(base);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		int size = 0, scal = 0, x2 = 0, s1, s2;
		if (!strcmp(e->d_name, "scalable")) scal = 1;
		else if (sscanf(e->d_name, "%dx%d", &s1, &s2) == 2) { size = s1; x2 = strstr(e->d_name, "@2") != NULL; if (x2) size *= 2; }
		else continue;
		if (!scal && (size < 16 || size > 512)) continue;
		int rank;
		if (scal) rank = 100000;
		else if (size >= icon_px) rank = size - icon_px;
		else rank = 200000 + (icon_px - size);
		char sub[PATH_MAX];
		snprintf(sub, sizeof sub, "%s/%s", base, e->d_name);
		DIR *c = opendir(sub);
		if (!c) continue;
		struct dirent *ce;
		while ((ce = readdir(c))) {
			if (ce->d_name[0] == '.') continue;
			char full[PATH_MAX];
			snprintf(full, sizeof full, "%s/%s", sub, ce->d_name);
			struct stat sb;
			if (stat(full, &sb) || !S_ISDIR(sb.st_mode)) continue;
			int cat = !strcmp(ce->d_name, "apps") || !strcmp(ce->d_name, "applications") ? 0 : 1;
			idir *nd = realloc(idirs, sizeof *idirs * (nidirs + 1));
			if (!nd) break;
			idirs = nd;
			idirs[nidirs].path = strdup(full);
			idirs[nidirs].rank = theme_idx * 1000000 + rank * 2 + cat;
			nidirs++;
		}
		closedir(c);
	}
	closedir(d);
}

static void ini_value(const char *file, const char *key, char *out, size_t n)
{
	FILE *f = fopen(file, "re");
	char line[512];
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = 0;
		trim(line);
		if (!strcmp(line, key)) { char *v = eq + 1; trim(v); snprintf(out, n, "%s", v); break; }
	}
	fclose(f);
}

static void build_icon_dirs(void)
{
	for (int i = 0; i < nidirs; i++) free(idirs[i].path);
	free(idirs); idirs = NULL; nidirs = 0;
	char theme[128] = "", p[PATH_MAX];
	snprintf(p, sizeof p, "%s/.config/gtk-3.0/settings.ini", homedir);
	ini_value(p, "gtk-icon-theme-name", theme, sizeof theme);
	if (!theme[0]) { snprintf(p, sizeof p, "%s/.config/gtk-4.0/settings.ini", homedir); ini_value(p, "gtk-icon-theme-name", theme, sizeof theme); }
	if (!theme[0]) ini_value("/etc/gtk-3.0/settings.ini", "gtk-icon-theme-name", theme, sizeof theme);
	char list[128], *themes[10];
	int nt = 0;
	snprintf(list, sizeof list, "%s", cfg.icon_theme);
	for (char *t = strtok(list, ";,"); t && nt < 6; t = strtok(NULL, ";,")) { trim(t); if (*t) themes[nt++] = t; }
	themes[nt++] = theme; themes[nt++] = "Adwaita"; themes[nt++] = "hicolor";
	char bases[8][PATH_MAX];
	int nb = 0;
	const char *xdh = getenv("XDG_DATA_HOME");
	if (xdh && *xdh) snprintf(bases[nb++], PATH_MAX, "%s/icons", xdh);
	else snprintf(bases[nb++], PATH_MAX, "%s/.local/share/icons", homedir);
	snprintf(bases[nb++], PATH_MAX, "%s/.icons", homedir);
	const char *dd = getenv("XDG_DATA_DIRS");
	if (!dd || !*dd) dd = "/usr/local/share:/usr/share";
	while (*dd && nb < 8) {
		size_t n = strcspn(dd, ":");
		if (n) snprintf(bases[nb++], PATH_MAX, "%.*s/icons", (int)n, dd);
		dd += n + (dd[n] ? 1 : 0);
	}
	for (int t = 0; t < nt; t++) {
		int dup = 0;
		for (int u = 0; u < t; u++) dup |= !strcmp(themes[t], themes[u]);
		if (!themes[t][0] || dup) continue;
		for (int b = 0; b < nb; b++) {
			snprintf(p, sizeof p, "%s/%s", bases[b], themes[t]);
			add_theme_dirs(p, t);
		}
	}
	qsort(idirs, nidirs, sizeof *idirs, idir_cmp);
}

static int find_icon_r(const char *name, char *out, size_t n, int *svg, int maxrank);
static int find_icon(const char *name, char *out, size_t n, int *svg) { return find_icon_r(name, out, n, svg, 1 << 30); }

/* maxrank < 1000000: only the first theme of icon_theme */
static int find_icon_r(const char *name, char *out, size_t n, int *svg, int maxrank)
{
	char nm[160];
	if (name[0] == '/') {
		if (access(name, R_OK)) return 0;
		snprintf(out, n, "%s", name);
		size_t l = strlen(name);
		*svg = l > 4 && !strcasecmp(name + l - 4, ".svg");
		return 1;
	}
	snprintf(nm, sizeof nm, "%s", name);
	size_t l = strlen(nm);
	if (l > 4 && (!strcasecmp(nm + l - 4, ".png") || !strcasecmp(nm + l - 4, ".svg"))) nm[l - 4] = 0;
	for (int i = 0; i < nidirs && idirs[i].rank < maxrank; i++) {
		snprintf(out, n, "%s/%s.png", idirs[i].path, nm);
		if (!access(out, R_OK)) { *svg = 0; return 1; }
		snprintf(out, n, "%s/%s.svg", idirs[i].path, nm);
		if (!access(out, R_OK)) { *svg = 1; return 1; }
	}
	if (maxrank < 1000000) return 0;
	snprintf(out, n, "/usr/share/pixmaps/%s.png", nm);
	if (!access(out, R_OK)) { *svg = 0; return 1; }
	snprintf(out, n, "/usr/share/pixmaps/%s.svg", nm);
	if (!access(out, R_OK)) { *svg = 1; return 1; }
	return 0;
}

/* ---------- squircle tiles ----------
 * Every icon on the home screen is a squircle (superellipse, n = 5) of the same size. Our theme (MiLux,
 * gen-icons.py) draws them as such; any other icon gets an automatic tile: a full-bleed square icon is clipped
 * to the squircle, anything else sits (trimmed, fitted, centred) on a soft gradient tile whose colour is
 * picked from the icon; apps without an icon get a vivid tile with their initial. */
static uint8_t *sq_mask;                 /* P x P coverage, 4x4 supersampled (16 KB at 128 px) */
static int sq_px;

static const uint8_t *squircle_mask(void)
{
	int P = icon_px;
	if (sq_mask && sq_px == P) return sq_mask;
	free(sq_mask);
	if (!(sq_mask = malloc((size_t)P * P))) { sq_px = 0; return NULL; }
	sq_px = P;
	float r = P / 2.0f;
	for (int y = 0; y < P; y++)
		for (int x = 0; x < P; x++) {
			int c = 0;
			for (int j = 0; j < 4; j++)
				for (int i = 0; i < 4; i++) {
					float u = fabsf((x + (i + 0.5f) / 4 - r) / r), v = fabsf((y + (j + 0.5f) / 4 - r) / r);
					float u2 = u * u, v2 = v * v;
					c += u2 * u2 * u + v2 * v2 * v <= 1;
				}
			sq_mask[y * P + x] = (uint8_t)(c * 255 / 16);
		}
	return sq_mask;
}

static uint32_t mix(uint32_t a, uint32_t b, int t)      /* t/255 of b */
{
	uint32_t o = 0;
	for (int k = 0; k < 24; k += 8) o |= (uint32_t)(((a >> k & 255) * (255 - t) + (b >> k & 255) * t) / 255) << k;
	return o;
}

/* gradient squircle (top-left colour to bottom-right), with a soft highlight on the upper half, as in the SVGs */
static void squircle_fill(uint32_t *ic, uint32_t c1, uint32_t c2)
{
	const uint8_t *m = squircle_mask();
	int P = icon_px;
	if (!m) return;
	for (int y = 0; y < P; y++)
		for (int x = 0; x < P; x++) {
			int a = m[y * P + x];
			if (!a) { ic[y * P + x] = 0; continue; }
			uint32_t c = mix(c1, c2, (int)(255 * (x * 0.3f + y) / (P * 1.3f)));
			if (y < P / 2) c = mix(c, 0xffffff, (int)(46 * (1 - 2.0f * y / P)));
			ic[y * P + x] = (uint32_t)a << 24 | mul8(c >> 16 & 255, a) << 16 | mul8(c >> 8 & 255, a) << 8 | mul8(c & 255, a);
		}
}

#define ICON_SQUARE 0.90f
static uint32_t *icon_from_png(const char *path, int styled)
{
	int w, h, n;
	uint8_t *img = stbi_load(path, &w, &h, &n, 4);
	if (!img) return NULL;
	int P = icon_px;
	uint32_t *ic = calloc((size_t)P * P, 4);
	if (!ic) { stbi_image_free(img); return NULL; }
	(void)styled;                                     /* our squircles get the same size treatment */
	int x0 = w, y0 = h, x1 = -1, y1 = -1;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
			if (img[((size_t)y * w + x) * 4 + 3] > 10) {
				if (x < x0) x0 = x;
				if (x > x1) x1 = x;
				if (y < y0) y0 = y;
				if (y > y1) y1 = y;
			}
	if (x1 < 0) { x0 = y0 = 0; x1 = w - 1; y1 = h - 1; }
	int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
	double sum = 0;
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++) sum += img[((size_t)y * w + x) * 4 + 3];
	/* a bare icon (Papirus' flat icons, or any other theme's): every one gets the same visual size, trimmed,
	 * fitted (aspect kept, centred), full-bleed shapes a little smaller so they look as big as round ones */
	float cov = (float)(sum / (255.0 * bw * bh)), f = cov > 0.785f ? sqrtf(0.785f / cov) : 1;
	if (f < ICON_SQUARE) f = ICON_SQUARE;
	int box = (int)(P * f + 0.5f), dw = box, dh = box;
	if (bw > bh) dh = (int)((float)bh * box / bw + 0.5f);
	else if (bh > bw) dw = (int)((float)bw * box / bh + 0.5f);
	resample_icon(img + ((size_t)y0 * w + x0) * 4, bw, bh, w, ic + ((P - (dh < 1 ? 1 : dh)) / 2) * P + (P - (dw < 1 ? 1 : dw)) / 2, P,
		dw < 1 ? 1 : dw, dh < 1 ? 1 : dh);
	stbi_image_free(img);
	return ic;
}

static uint32_t hsv(float h, float s, float v)
{
	float r, g, b, f = h * 6 - floorf(h * 6), p = v * (1 - s), q = v * (1 - f * s), t = v * (1 - (1 - f) * s);
	switch ((int)floorf(h * 6) % 6) {
	case 0: r = v; g = t; b = p; break;
	case 1: r = q; g = v; b = p; break;
	case 2: r = p; g = v; b = t; break;
	case 3: r = p; g = q; b = v; break;
	case 4: r = t; g = p; b = v; break;
	default: r = v; g = p; b = q; break;
	}
	return (uint32_t)(r * 255) << 16 | (uint32_t)(g * 255) << 8 | (uint32_t)(b * 255);
}

/* fallback: a vivid squircle with the first letter, colour from the name */
/* Recents: an icon file at px x px (not the grid's size); NULL if it cannot be read */
static int is_styled(const char *path);
static uint32_t *icon_load(const char *path, int px)
{
	int sv = icon_px;
	icon_px = px;
	uint32_t *ic = icon_from_png(path, is_styled(path));
	icon_px = sv;
	(void)squircle_mask();                              /* back to the grid's size */
	return ic;
}

static uint32_t *letter_icon(const char *name)
{
	int P = icon_px;
	uint32_t *ic = calloc((size_t)P * P, 4);
	if (!ic) return NULL;
	uint32_t hsh = 2166136261u;
	for (const char *s = name; *s; s++) hsh = (hsh ^ (unsigned char)*s) * 16777619u;
	float hue = (hsh % 360) / 360.0f;
	squircle_fill(ic, hsv(hue, 0.50f, 0.98f), hsv(hue + 0.06f > 1 ? hue - 0.94f : hue + 0.06f, 0.80f, 0.78f));
	uint32_t *sv = cv; int sw = cvw, sh = cvh, a = cx0, b0 = cy0, c = cx1, d = cy1;
	target(ic, P, P);
	const char *s = name;
	uint32_t cp = *s ? utf8(&s) : '?';
	if (cp < 128) cp = toupper((int)cp);
	char l[8] = { 0 };
	if (cp < 0x80) l[0] = cp;
	else if (cp < 0x800) { l[0] = 0xc0 | cp >> 6; l[1] = 0x80 | (cp & 63); }
	else if (cp < 0x10000) { l[0] = 0xe0 | cp >> 12; l[1] = 0x80 | (cp >> 6 & 63); l[2] = 0x80 | (cp & 63); }
	else { l[0] = 0xf0 | cp >> 18; l[1] = 0x80 | (cp >> 12 & 63); l[2] = 0x80 | (cp >> 6 & 63); l[3] = 0x80 | (cp & 63); }
	int px = P * 50 / 100;
	draw_text(l, (P - text_width(l, px)) / 2, P / 2, px, 0xffffff);
	cv = sv; cvw = sw; cvh = sh; cx0 = a; cy0 = b0; cx1 = c; cy1 = d;
	return ic;
}

/* SVGs are rendered at twice the icon size, then downscaled. The cache name carries a hash of the SVG's path,
 * so the same icon name from another theme never reuses a stale render. */
#define SVG_PX (icon_px * 2)
static void cache_path(const char *key, char *out, size_t n)
{
	snprintf(out, n, "%s/%s-%d.png", cachedir, key, SVG_PX);
}

static int is_styled(const char *path) { return strstr(path, "/icons/MiLux/") != NULL; }   /* our squircle art */

/* apps the first theme (Papirus) has no icon of their own for: its generic one in the same style, rather than
 * another theme's icon (keyed by Icon= stem or desktop id); Papirus everywhere */
static const char *icon_alias(const char *id, const char *stem)
{
	static const char *const al[][2] = {
		{ "badwolf", "web-browser" }, { "koreader", "accessories-ebook-reader" },
		{ "org.freedesktop.MalcontentControl", "preferences-system-parental-controls" },
		{ "org.gnome.Decibels", "audio-player" }, { "org.gnome.Showtime", "multimedia-video-player" },
		{ "sxmo-zathura", "zathura" }, { "mocha-radio", "goodvibes" }, { "milux-settings", "preferences-system" },
		{ "milux-videos", "video-player" }, { "eu.lucaweiss.lpa_gtk", "blueman-cellular" },
		{ "sxmo-phone-menu", "gnome-phone-manager" },
	};
	char idst[128];
	snprintf(idst, sizeof idst, "%s", id);
	char *dot = strstr(idst, ".desktop");
	if (dot) *dot = 0;
	for (unsigned i = 0; i < sizeof al / sizeof al[0]; i++)
		if (!strcmp(al[i][0], idst) || !strcmp(al[i][0], stem)) return al[i][1];
	return NULL;
}

static void load_icon(app *a)
{
	char p[PATH_MAX], stem[160];
	int svg = 0;
	a->ic = NULL; a->real_icon = 0; a->svg_wait = 0; a->styled = 0;
	/* the name to look up: Icon=, or for a path / nothing its basename / the desktop id */
	const char *b = a->icon[0] ? (strrchr(a->icon, '/') ? strrchr(a->icon, '/') + 1 : a->icon) : a->id;
	snprintf(stem, sizeof stem, "%s", b);
	char *dot = strrchr(stem, '.');
	if (dot && (!strcasecmp(dot, ".png") || !strcasecmp(dot, ".svg") || !strcasecmp(dot, ".desktop"))) *dot = 0;
	const char *al = icon_alias(a->id, stem);
	int found = !strcmp(a->id, "mocha-radio.desktop") ? 0 : find_icon_r(stem, p, sizeof p, &svg, 1000000);   /* the first theme */
	if (!found && al) found = find_icon_r(al, p, sizeof p, &svg, 1000000);                                  /* its generic icon */
	if (!found) found = find_icon(stem, p, sizeof p, &svg);                                                  /* any theme */
	if (!found && a->icon[0] == '/') found = find_icon(a->icon, p, sizeof p, &svg);                          /* the file itself */
	if (!found && a->icon[0] && a->icon[0] != '/') {
		/* known aliases, then the spec's generic fallback: foo-bar-baz -> foo-bar -> foo */
		static const char *const alias[][2] = {
			{ "multimedia-audio-player", "audio-headphones" }, { "utilities-terminal", "org.gnome.Console" },
			{ "system-file-manager", "org.gnome.Nautilus" }, { "pcmanfm", "system-file-manager" },
		};
		char nm[160];
		for (unsigned i = 0; i < sizeof alias / sizeof alias[0] && !found; i++)
			if (!strcmp(a->icon, alias[i][0])) {
				found = find_icon(alias[i][1], p, sizeof p, &svg);
				if (!found && !strcmp(alias[i][1], "system-file-manager")) found = find_icon("org.gnome.Nautilus", p, sizeof p, &svg);
			}
		snprintf(nm, sizeof nm, "%s", a->icon);
		char *dash;
		while (!found && (dash = strrchr(nm, '-')) && dash != nm) { *dash = 0; found = find_icon(nm, p, sizeof p, &svg); }
	}
	if (found) {
		a->styled = is_styled(p);
		if (!svg) { a->ic = icon_from_png(p, a->styled); snprintf(a->ipath, sizeof a->ipath, "%s", p); }
		else {
			uint32_t hsh = 2166136261u;
			for (const char *q = p; *q; q++)          /* "//" (a trailing / in XDG_DATA_DIRS) counts once */
				if (!(q[0] == '/' && q[1] == '/')) hsh = (hsh ^ (unsigned char)*q) * 16777619u;
			const char *b = strrchr(p, '/') + 1;
			snprintf(a->key, sizeof a->key, "%.*s-%08x", (int)(strlen(b) > 4 ? strlen(b) - 4 : strlen(b)), b, hsh);
			char c[PATH_MAX];
			struct stat ss, cs;
			cache_path(a->key, c, sizeof c);
			if (!stat(c, &cs) && !stat(p, &ss) && cs.st_mtime >= ss.st_mtime && cs.st_size > 0) { a->ic = icon_from_png(c, a->styled); snprintf(a->ipath, sizeof a->ipath, "%s", c); }
			else if (have_rsvg) { a->svg = strdup(p); a->svg_wait = 1; }
		}
	}
	if (a->ic) a->real_icon = 1;
	else a->ic = letter_icon(a->name);
}

/* ---------- rsvg-convert jobs (SVG -> PNG cache, once per icon) ---------- */
#define NJOBS 2
static struct { pid_t pid; int fd; char key[160], tmp[PATH_MAX], out[PATH_MAX]; } job[NJOBS];

static void svg_start(void)
{
	for (int s = 0; s < NJOBS; s++) {
		if (job[s].fd >= 0) continue;
		app *a = NULL;
		for (int i = 0; i < napps; i++) {
			if (!apps[i].svg) continue;
			int running = 0;
			for (int k = 0; k < NJOBS; k++) if (job[k].fd >= 0 && !strcmp(job[k].key, apps[i].key)) running = 1;
			if (!running) { a = &apps[i]; break; }
		}
		if (!a) return;
		snprintf(job[s].key, sizeof job[s].key, "%s", a->key);
		cache_path(a->key, job[s].out, sizeof job[s].out);
		snprintf(job[s].tmp, sizeof job[s].tmp, "%s.%d.tmp", job[s].out, (int)getpid());
		int pfd[2];
		if (pipe2(pfd, O_CLOEXEC) < 0) return;
		char sz[16];
		snprintf(sz, sizeof sz, "%d", SVG_PX);
		pid_t pid = fork();
		if (pid < 0) { close(pfd[0]); close(pfd[1]); return; }
		if (pid == 0) {
			child_reset();
			int nul = open("/dev/null", O_RDWR);
			dup2(nul, 0); dup2(pfd[1], 1); dup2(nul, 2);
			if (nice(10) < 0) { /* ignore */ }
			execlp("rsvg-convert", "rsvg-convert", "-w", sz, "-h", sz, "-a", "-f", "png", "-o", job[s].tmp, a->svg, (char *)NULL);
			_exit(127);
		}
		close(pfd[1]);
		job[s].pid = pid;
		job[s].fd = pfd[0];
		/* every app sharing this icon waits for this job */
		for (int i = 0; i < napps; i++)
			if (apps[i].svg && !strcmp(apps[i].key, a->key)) { free(apps[i].svg); apps[i].svg = NULL; }
	}
}

static void svg_done(int s)
{
	char b[64];
	while (read(job[s].fd, b, sizeof b) > 0) {}
	close(job[s].fd);
	job[s].fd = -1;
	struct stat sb;
	if (!stat(job[s].tmp, &sb) && sb.st_size > 0 && !rename(job[s].tmp, job[s].out)) {
		for (int i = 0; i < napps; i++) {
			app *a = &apps[i];
			if (!a->svg_wait || strcmp(a->key, job[s].key)) continue;
			uint32_t *ic = icon_from_png(job[s].out, a->styled);
			if (ic) { free(a->ic); a->ic = ic; a->real_icon = 1; snprintf(a->ipath, sizeof a->ipath, "%s", job[s].out); }
			a->svg_wait = 0;
			dirty_grid = dirty_dock = 1;
		}
	} else {
		unlink(job[s].tmp);
		for (int i = 0; i < napps; i++) if (!strcmp(apps[i].key, job[s].key)) apps[i].svg_wait = 0;
	}
	svg_start();
}

/* ================= .desktop files ================= */
typedef struct {
	char type[32], name[96], exec[1024], tryexec[256], icon[160], path[256], onlyshow[256], notshow[256];
	char wmclass[128];
	int nodisplay, hidden, terminal;
} dentry;

static void unescape(char *s)
{
	char *d = s;
	for (; *s; s++) {
		if (*s == '\\' && s[1]) {
			s++;
			switch (*s) {
			case 's': *d++ = ' '; break;
			case 'n': *d++ = '\n'; break;
			case 't': *d++ = '\t'; break;
			case 'r': *d++ = '\r'; break;
			case '\\': *d++ = '\\'; break;
			default: *d++ = '\\'; *d++ = *s; break;   /* keep for the Exec quoting rules */
			}
		} else *d++ = *s;
	}
	*d = 0;
}

static int read_desktop(const char *file, dentry *e)
{
	FILE *f = fopen(file, "re");
	if (!f) return 0;
	memset(e, 0, sizeof *e);
	char line[2048];
	int in = 0, seen = 0;
	while (fgets(line, sizeof line, f)) {
		trim(line);
		if (line[0] == '[') { in = !strcmp(line, "[Desktop Entry]"); seen |= in; continue; }
		if (!in || line[0] == '#') continue;
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = line, *v = eq + 1;
		trim(k); trim(v);
		if (strchr(k, '[')) continue;                 /* localised keys */
#define SET(key, field) else if (!strcmp(k, key)) snprintf(e->field, sizeof e->field, "%s", v)
		if (0) {}
		SET("Type", type);
		SET("Name", name);
		SET("Exec", exec);
		SET("TryExec", tryexec);
		SET("Icon", icon);
		SET("Path", path);
		SET("OnlyShowIn", onlyshow);
		SET("NotShowIn", notshow);
		SET("StartupWMClass", wmclass);
		else if (!strcmp(k, "NoDisplay")) e->nodisplay = !strcmp(v, "true");
		else if (!strcmp(k, "Hidden")) e->hidden = !strcmp(v, "true");
		else if (!strcmp(k, "Terminal")) e->terminal = !strcmp(v, "true");
#undef SET
	}
	fclose(f);
	unescape(e->name);
	unescape(e->exec);
	unescape(e->tryexec);
	return seen;
}

/* any of the ;-separated desktop names in `list` is one of $XDG_CURRENT_DESKTOP */
static int desktop_in(const char *list)
{
	const char *cur = getenv("XDG_CURRENT_DESKTOP");
	char tok[64], c[64];
	if (!cur || !*cur) cur = "sway";
	for (const char *p = list; *p;) {
		size_t n = strcspn(p, ";");
		if (n && n < sizeof tok) {
			memcpy(tok, p, n); tok[n] = 0;
			for (const char *q = cur; *q;) {
				size_t m = strcspn(q, ":");
				if (m && m < sizeof c) { memcpy(c, q, m); c[m] = 0; if (!strcmp(c, tok)) return 1; }
				q += m + (q[m] ? 1 : 0);
			}
		}
		p += n + (p[n] ? 1 : 0);
	}
	return 0;
}

static int app_cmp(const void *a, const void *b) { return strcasecmp(((const app *)a)->name, ((const app *)b)->name); }

static void free_apps(void)
{
	for (int i = 0; i < napps; i++) { free(apps[i].ic); free(apps[i].svg); free(apps[i].lm); free(apps[i].ls); }
	free(apps); apps = NULL; napps = 0; nfav = 0;
}

static void scan_dir(const char *dir, int *cap)
{
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *de;
	while ((de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l < 9 || strcmp(de->d_name + l - 8, ".desktop") || l >= 128) continue;
		int dup = 0;
		for (int i = 0; i < napps && !dup; i++) dup = !strcmp(apps[i].id, de->d_name);
		if (dup) continue;
		char p[PATH_MAX];
		dentry e;
		snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
		if (strlen(p) >= sizeof apps[0].path || !read_desktop(p, &e)) continue;
		/* a hidden entry in ~/.local still shadows the system one */
		int show = !strcmp(e.type, "Application") && e.exec[0] && e.name[0] && !e.nodisplay && !e.hidden &&
			(!e.onlyshow[0] || desktop_in(e.onlyshow)) && !(e.notshow[0] && desktop_in(e.notshow)) &&
			(!e.tryexec[0] || in_path(e.tryexec)) && !list_has(cfg.hide, de->d_name);
		if (napps == *cap) {
			app *na = realloc(apps, sizeof *apps * (*cap ? *cap * 2 : 64));
			if (!na) break;
			apps = na; *cap = *cap ? *cap * 2 : 64;
		}
		app *a = &apps[napps++];
		memset(a, 0, sizeof *a);
		snprintf(a->id, sizeof a->id, "%s", de->d_name);
		if (!show) { a->name[0] = 0; continue; }             /* placeholder, removed below */
		snprintf(a->name, sizeof a->name, "%s", e.name);
		snprintf(a->path, sizeof a->path, "%s", p);
		snprintf(a->icon, sizeof a->icon, "%s", e.icon);
		snprintf(a->wm, sizeof a->wm, "%s", e.wmclass);
		{                                                       /* Exec's program: env VAR=x prog ... -> prog */
			char eb[sizeof e.exec], *t, *sv = NULL;
			snprintf(eb, sizeof eb, "%s", e.exec);
			for (t = strtok_r(eb, " \t", &sv); t && (!strcmp(t, "env") || strchr(t, '=')); t = strtok_r(NULL, " \t", &sv)) { }
			if (t) { if (*t == '"') t++; char *q = strchr(t, '"'); if (q) *q = 0; snprintf(a->bin, sizeof a->bin, "%s", strrchr(t, '/') ? strrchr(t, '/') + 1 : t); }
		}
		const char *k = strrchr(e.icon, '/') ? strrchr(e.icon, '/') + 1 : e.icon;
		snprintf(a->key, sizeof a->key, "%s", k);
		char *dot = strrchr(a->key, '.');
		if (dot && (!strcasecmp(dot, ".svg") || !strcasecmp(dot, ".png"))) *dot = 0;
	}
	closedir(d);
}

static int layout_gen;                   /* bumped when the grid's meaning changes (rotation, app list) */
static long long quiet_until;            /* touches starting before this never launch (see tap_refusal) */
#define QUIET_MS 300
static void scan_apps(void)
{
	layout_gen++;
	free_apps();
	int cap = 0;
	char p[PATH_MAX];
	const char *xdh = getenv("XDG_DATA_HOME");
	if (xdh && *xdh) snprintf(p, sizeof p, "%s/applications", xdh);
	else snprintf(p, sizeof p, "%s/.local/share/applications", homedir);
	scan_dir(p, &cap);
	const char *dd = getenv("XDG_DATA_DIRS");
	if (!dd || !*dd) dd = "/usr/local/share:/usr/share";
	while (*dd) {
		size_t n = strcspn(dd, ":");
		if (n) { snprintf(p, sizeof p, "%.*s/applications", (int)n, dd); scan_dir(p, &cap); }
		dd += n + (dd[n] ? 1 : 0);
	}
	int j = 0;                                   /* drop hidden placeholders */
	for (int i = 0; i < napps; i++) if (apps[i].name[0]) apps[j++] = apps[i];
	napps = j;
	qsort(apps, napps, sizeof *apps, app_cmp);
	for (int i = 0; i < napps; i++) load_icon(&apps[i]);
	/* favourites: "a.desktop|alt.desktop;b.desktop" */
	nfav = 0;
	for (const char *f = cfg.favorites; *f && nfav < 8;) {
		size_t n = strcspn(f, ";,");
		char tok[512];
		snprintf(tok, sizeof tok, "%.*s", (int)n, f);
		for (char *alt = strtok(tok, "|"); alt; alt = strtok(NULL, "|")) {
			trim(alt);
			int hit = -1;
			for (int i = 0; i < napps && hit < 0; i++) if (!strcmp(apps[i].id, alt)) hit = i;
			if (hit >= 0) { fav[nfav++] = hit; break; }
		}
		f += n + (f[n] ? 1 : 0);
	}
	svg_start();
}

/* ---------- Exec= parsing and launching ---------- */
static int exec_argv(const char *s, char **argv, int max, char *buf, size_t bufsz)
{
	int argc = 0;
	char *o = buf, *end = buf + bufsz - 1;
	while (*s && argc < max - 1) {
		while (*s == ' ' || *s == '\t') s++;
		if (!*s) break;
		char *start = o;
		int q = 0;
		while (*s && (q || (*s != ' ' && *s != '\t')) && o < end) {
			if (*s == '"') { q = !q; s++; continue; }
			if (q && *s == '\\' && s[1]) { s++; *o++ = *s++; continue; }
			if (*s == '%' && s[1]) {
				if (s[1] == '%') *o++ = '%';
				s += 2;                       /* field codes: %f %u %F %U %i %c %k ... dropped */
				continue;
			}
			*o++ = *s++;
		}
		*o++ = 0;
		if (*start || q) argv[argc++] = start;
		if (o >= end) break;
	}
	argv[argc] = NULL;
	return argc;
}

/* An app that is already open comes back instead of starting again (a second start takes as long as the first:
 * GTK apps and Firefox spend 3-6 s building their window on the Mi Pad 1; Home only switches workspaces and
 * leaves them running). Its window is the one whose Wayland app_id (or X11 class) is the desktop file's name, its
 * StartupWMClass or its program's name. Returns 1 when such a window was focused (sway switches to it). */
static long running_window(const char *file, const dentry *e, const char *prog)
{
	if (!getenv("SWAYSOCK") || !in_path("jq") || e->terminal) return 0;
	char id[160], cand[3][160];
	const char *b = strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
	snprintf(id, sizeof id, "%s", b);
	char *dot = strrchr(id, '.');
	if (dot && !strcmp(dot, ".desktop")) *dot = 0;
	const char *pb = strrchr(prog, '/') ? strrchr(prog, '/') + 1 : prog;
	snprintf(cand[0], sizeof cand[0], "%s", id);
	snprintf(cand[1], sizeof cand[1], "%s", e->wmclass[0] ? e->wmclass : id);
	snprintf(cand[2], sizeof cand[2], "%s", pb);
	for (int i = 0; i < 3; i++) if (strpbrk(cand[i], "'\\\"$`")) return 0;    /* only plain names in the jq call */
	char cmd[1200];
	snprintf(cmd, sizeof cmd, "swaymsg -t get_tree | jq -r --arg a '%s' --arg b '%s' --arg c '%s' "
		"'[.. | objects | select((.type == \"con\" or .type == \"floating_con\") and .pid != null) "
		"| select((.app_id // .window_properties.class // \"\" | ascii_downcase) as $i "
		"| [$a, $b, $c] | map(ascii_downcase) | index($i) != null)] | .[0].id // empty' 2>/dev/null",
		cand[0], cand[1], cand[2]);
	FILE *f = popen(cmd, "r");
	if (!f) return 0;
	char out[32] = "";
	if (!fgets(out, sizeof out, f)) out[0] = 0;
	pclose(f);
	return strtol(out, NULL, 10);
}

static int focus_running(const char *file, const dentry *e, const char *prog)
{
	long con = running_window(file, e, prog);
	if (con <= 0) return 0;
	char focus[64];
	snprintf(focus, sizeof focus, "[con_id=%ld] focus", con);
	pid_t q = fork();
	if (q == 0) { execlp("swaymsg", "swaymsg", "-q", "--", focus, (char *)NULL); _exit(127); }
	int st = 0;
	return q > 0 && waitpid(q, &st, 0) == q && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* App freezer (milux-freezer, on while ~/.config/milux/freezer.conf exists): every app gets its own systemd user
 * scope, app.slice/app-milux-<id>-<pid>.scope, which the freezer pauses while the app is in the background.
 * systemd-run --scope registers the scope and then execs the app itself (~30 ms on the Mi Pad 1). */
static int freezer_on(void)
{
	const char *h = getenv("HOME"), *rt = getenv("XDG_RUNTIME_DIR");
	char p[PATH_MAX];
	if (!h || !rt) return 0;
	snprintf(p, sizeof p, "%s/.config/milux/freezer.conf", h);
	if (access(p, F_OK)) return 0;
	snprintf(p, sizeof p, "%s/bus", rt);
	return !access(p, F_OK) && in_path("systemd-run");
}

/* thaw the scope of a frozen app before asking it to close (a frozen app cannot answer); no-op for other pids */
static void app_thaw(int pid)
{
	char p[64], b[512], f[600];
	if (pid <= 0) return;
	snprintf(p, sizeof p, "/proc/%d/cgroup", pid);
	if (read_small(p, b, sizeof b) <= 0) return;
	char *l = strstr(b, "0::"), *e;
	if (!l || !strstr(l, "/app-milux-") || !(e = strstr(l, ".scope"))) return;
	e[6] = 0;
	snprintf(f, sizeof f, "/sys/fs/cgroup%s/cgroup.freeze", l + 3);
	int fd = open(f, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return;
	if (write(fd, "0", 1) != 1) { /* not ours */ }
	close(fd);
}

static int launch_main(const char *file, int preload)
{
	dentry e;
	if (!read_desktop(file, &e) || !e.exec[0]) { fprintf(stderr, "milux-home: cannot read %s\n", file); return 1; }
	char buf[2048], *argv[72], **av = argv;
	int n = exec_argv(e.exec, argv + 2, 70, buf, sizeof buf);
	if (!n) return 1;
	if (e.terminal) {
		if (in_path("sxmo_terminal.sh")) { argv[1] = "sxmo_terminal.sh"; av = argv + 1; }
		else { argv[0] = "foot"; argv[1] = "-e"; av = argv; }
		if (!in_path(av[0])) av = argv + 2;
	} else av = argv + 2;
	if (preload ? running_window(file, &e, argv[2]) > 0 : focus_running(file, &e, argv[2])) return 0;   /* already open */
	if (!(e.path[0] && chdir(e.path) == 0)) { const char *h = getenv("HOME"); if (h && chdir(h)) { /* stay */ } }
	child_reset();
	/* apps go before the shell under memory pressure: raise their OOM score (allowed without privileges; inherited
	 * through systemd-run --scope, which execs the app itself). sway, milux-home and milux-lock keep 0. */
	{ int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC); if (fd >= 0) { if (write(fd, "300", 3) != 3) { /* keep 0 */ } close(fd); } }
	if (freezer_on()) {
		char unit[200], *sv[90];
		const char *b = strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
		int k = snprintf(unit, sizeof unit, "--unit=app-milux-");
		for (const char *c = b; *c && k < (int)sizeof unit - 24; c++) {
			if (!strcmp(c, ".desktop")) break;
			unit[k++] = (isalnum((unsigned char)*c) || *c == '.' || *c == '_' || *c == '-') ? *c : '_';
		}
		snprintf(unit + k, sizeof unit - k, "-%d.scope", (int)getpid());
		int n2 = 0;
		sv[n2++] = "systemd-run"; sv[n2++] = "--user"; sv[n2++] = "--scope"; sv[n2++] = "--quiet"; sv[n2++] = "--collect";
		sv[n2++] = "--slice=app.slice"; sv[n2++] = unit; sv[n2++] = "--";
		for (char **a = av; *a && n2 < 89; a++) sv[n2++] = *a;
		sv[n2] = NULL;
		execvp(sv[0], sv);
	}
	execvp(av[0], av);
	fprintf(stderr, "milux-home: cannot run %s: %s\n", av[0], strerror(errno));
	return 127;
}

/* Preload (cfg.preload): open these apps in the background once, 20 s after we start, on workspace 10, so their
 * first tap is instant too (focus_running). sway opens a window on the workspace its program was started from,
 * so `workspace 10; exec ...; workspace back_and_forth` leaves the user where they were. Costs their memory
 * (Firefox ~350 MB, Smedio ~260 MB with its helpers on the Mi Pad 1): only with preload_min_mb available. */
static app *find_app(const char *id);
static long long preload_at;
static long mem_available_mb(void)
{
	char b[4096];
	if (read_small("/proc/meminfo", b, sizeof b) <= 0) return -1;
	const char *m = strstr(b, "MemAvailable:");
	return m ? atol(m + 13) / 1024 : -1;
}
static void preload_apps(void)
{
	preload_at = 0;
	if (!cfg.preload[0] || !getenv("SWAYSOCK") || strchr(self_exe, '\'')) return;
	long avail = mem_available_mb();
	if (avail >= 0 && avail < cfg.preload_min_mb) {
		fprintf(stderr, "milux-home: preload skipped: %ld MB available, %d needed\n", avail, cfg.preload_min_mb);
		return;
	}
	char cmd[4096] = "workspace number 10";
	size_t n = strlen(cmd);
	char list[1024];
	snprintf(list, sizeof list, "%s", cfg.preload);
	for (char *save = NULL, *id = strtok_r(list, ";", &save); id; id = strtok_r(NULL, ";", &save)) {
		app *a = find_app(id);
		if (!a || strchr(a->path, '\'')) continue;
		n += snprintf(cmd + n, sizeof cmd - n, "; exec '%s' --preload '%s'", self_exe, a->path);
		if (n >= sizeof cmd - 64) break;
	}
	if (!strstr(cmd, "exec")) return;
	snprintf(cmd + n, sizeof cmd - n, "; workspace back_and_forth");
	fprintf(stderr, "milux-home: preload %s\n", cfg.preload);
	pid_t q = fork();
	if (q == 0) {
		child_reset(); setsid();
		int nul = open("/dev/null", O_RDWR); dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
		execlp("swaymsg", "swaymsg", "-q", "--", cmd, (char *)NULL); _exit(127);
	}
}

/* launch boost (MILUX_BOOST_FIFO in device.conf, e.g. mocha-powercap's): "boost" before an app starts, so the CPU
 * runs at the top of its power budget for the few seconds an app needs to start (Android's launch boost).
 * ui_boost(): "ui" when the quick panel or Recents opens: the budget goes to the GPU (sway composites the slide) and
 * the clocks are pinned for a few seconds; a CPU boost there left the GPU at its idle ceiling (252 MHz on battery).
 * A listener that does not know "ui" takes it for a wake-up. Non-blocking: nothing happens when no one listens. */
static void boost_send(const char *what, int n)
{
	static char fifo[PATH_MAX];
	static int looked;
	if (!looked) { looked = 1; if (!milux_conf("MILUX_BOOST_FIFO", fifo, sizeof fifo)) fifo[0] = 0; }
	if (!fifo[0]) return;
	int fd = open(fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return;
	if (write(fd, what, n) != n) { /* a full or gone FIFO: no boost this time */ }
	close(fd);
}
static void launch_boost(void) { boost_send("boost\n", 6); }
static void ui_boost(void) { boost_send("ui\n", 3); }

static void launch_app(const app *a)
{
	launch_boost();
	pid_t p = fork();
	if (p != 0) return;                 /* parent (SIGCHLD is ignored: auto-reaped) */
	child_reset();
	setsid();
	int nul = open("/dev/null", O_RDWR);
	dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
	if (!strchr(a->path, '\'') && !strchr(self_exe, '\'') && getenv("SWAYSOCK")) {
		/* let sway start it: the app then belongs to sway, not to our process tree */
		char cmd[PATH_MAX * 2 + 64];
		snprintf(cmd, sizeof cmd, "exec '%s' --launch '%s'", self_exe, a->path);
		pid_t q = fork();
		if (q == 0) { execlp("swaymsg", "swaymsg", "-q", "--", cmd, (char *)NULL); _exit(127); }
		int st = 0;
		if (q > 0 && waitpid(q, &st, 0) == q && WIFEXITED(st) && WEXITSTATUS(st) == 0) _exit(0);
	}
	if (fork() == 0) _exit(launch_main(a->path, 0));   /* fallback: orphaned grandchild */
	_exit(0);
}

/* ================= battery ================= */
/* MILUX_BATTERY from device.conf, else the first power supply of type Battery; none: no battery card */
static void find_battery(void)
{
	milux_sysfs_dev("power_supply", "MILUX_BATTERY", "Battery", NULL, bat_dir, sizeof bat_dir);
}

static int battery(int *charging)
{
	char p[PATH_MAX], b[32];
	*charging = 0;
	if (!bat_dir[0]) return -1;
	snprintf(p, sizeof p, "%s/capacity", bat_dir);
	if (read_small(p, b, sizeof b) <= 0) return -1;
	int c = atoi(b);
	snprintf(p, sizeof p, "%s/status", bat_dir);
	if (read_small(p, b, sizeof b) > 0) *charging = !strncmp(b, "Charging", 8) || !strncmp(b, "Full", 4);
	return c < 0 ? 0 : c > 100 ? 100 : c;
}

static int sysfs_int(const char *dir, const char *f, int def)
{
	char p[PATH_MAX], b[32];
	snprintf(p, sizeof p, "%s/%s", dir, f);
	return read_small(p, b, sizeof b) > 0 ? atoi(b) : def;
}

/* FM radio state directory (MILUX_FM_RUNDIR, e.g. /run/mocha-fm: hold.pid, freq, vol, rds-<kHz>);
 * unset: the device has no FM radio integration */
static const char *fm_rundir(void)
{
	static char d[128];
	static int done;
	if (!done) { milux_conf("MILUX_FM_RUNDIR", d, sizeof d); done = 1; }
	return d;
}

static int fm_running(void)
{
	char b[32], p[PATH_MAX];
	if (!fm_rundir()[0]) return 0;
	snprintf(p, sizeof p, "%s/hold.pid", fm_rundir());
	if (read_small(p, b, sizeof b) <= 0 || atoi(b) <= 0) return 0;
	snprintf(p, sizeof p, "/proc/%d", atoi(b));
	return access(p, F_OK) == 0;
}

static void fmt_dur(char *o, size_t n, long s)
{
	long m = (s + 59) / 60;
	if (m >= 60) snprintf(o, n, "%ld h %02ld min", m / 60, m % 60);
	else snprintf(o, n, "%ld min", m);
}

/* "Charging · full in 1 h 05 min", "3 h 10 min left", ... */
static void battery_status(char *sb, size_t n)
{
	char st[32] = "";
	sb[0] = 0;
	if (!bat_dir[0]) return;
	{ char p[PATH_MAX]; snprintf(p, sizeof p, "%s/status", bat_dir); read_small(p, st, sizeof st); trim(st); }
	long tte = sysfs_int(bat_dir, "time_to_empty_now", -1), ttf = sysfs_int(bat_dir, "time_to_full_now", -1);
	long cur = labs((long)sysfs_int(bat_dir, "current_now", 0)), now_c = sysfs_int(bat_dir, "charge_now", -1), full = sysfs_int(bat_dir, "charge_full", -1);
	char d[48];
	if (!strcmp(st, "Charging")) {
		if (ttf <= 0 && cur > 1000 && now_c >= 0 && full > now_c) ttf = (long)((double)(full - now_c) / cur * 3600);
		if (ttf > 0) { fmt_dur(d, sizeof d, ttf); snprintf(sb, n, "Charging · full in %s", d); }
		else snprintf(sb, n, "Charging");
	} else if (!strcmp(st, "Full")) snprintf(sb, n, "Fully charged");
	else if (!strcmp(st, "Not charging")) snprintf(sb, n, "Plugged in, not charging");
	else {
		if (tte <= 0 && cur > 1000 && now_c > 0) tte = (long)((double)now_c / cur * 3600);
		if (tte > 0) { fmt_dur(d, sizeof d, tte); snprintf(sb, n, "%s left", d); }
		else snprintf(sb, n, "On battery");
	}
}

/* ================= weather ================= */
/* The place is ~/.config/milux/weather (city=, lat=, lon=; milux-settings → Privacy & location writes it). The
 * forecast comes from Open-Meteo (no key, no account): curl runs in the background (its stdout is one more fd in the
 * main poll) at most every WX_EVERY s and only while the screen is on; the answer (~1 KB of JSON) is parsed into WX
 * and kept in ~/.cache/milux-home/weather, so a restart shows it at once. Only the portrait home shows it. */
#define WX_EVERY (30 * 60)
#define WX_RETRY (10 * 60)                 /* after a failed fetch (offline) */
static struct {
	int place;                           /* a place is set */
	char city[96];
	double lat, lon;
	int ok, code, day;                   /* a forecast is in; the current WMO weather code; daylight */
	float temp, hi[4], lo[4];
	int dcode[4], dwday[4], ndays;       /* today and the next days */
	time_t at, tried;                    /* when the forecast was fetched, the last attempt */
	int fd, len;
	char buf[4096];
} WX = { .fd = -1 };

static void wx_cache_path(char *out, size_t n) { snprintf(out, n, "%s/../weather", cachedir); }

/* number after "key": (or the first element after "key":[), searched from p; NULL when absent */
static const char *js_at(const char *p, const char *key)
{
	char k[64];
	snprintf(k, sizeof k, "\"%s\":", key);
	const char *q = p ? strstr(p, k) : NULL;
	return q ? q + strlen(k) : NULL;
}

static int wx_parse(const char *b)
{
	const char *cur = js_at(b, "current"), *dly = js_at(b, "daily"), *v;
	if (!cur || !dly || *cur != '{') return 0;
	if (!(v = js_at(cur, "temperature_2m")) || v > dly) return 0;
	WX.temp = strtof(v, NULL);
	WX.code = (v = js_at(cur, "weather_code")) && v < dly ? atoi(v) : 0;
	WX.day = (v = js_at(cur, "is_day")) && v < dly ? atoi(v) : 1;
	const char *tm = js_at(dly, "time"), *wc = js_at(dly, "weather_code"), *hi = js_at(dly, "temperature_2m_max"), *lo = js_at(dly, "temperature_2m_min");
	if (!tm || !wc || !hi || !lo || *tm != '[' || *wc != '[' || *hi != '[' || *lo != '[') return 0;
	tm++; wc++; hi++; lo++;
	int n = 0;
	while (n < 4) {
		int y, mo, d;
		while (*tm == ' ' || *tm == '"') tm++;
		if (sscanf(tm, "%d-%d-%d", &y, &mo, &d) != 3) break;
		struct tm t = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = 12, .tm_isdst = -1 };
		mktime(&t);
		char *e1, *e2, *e3;
		WX.dwday[n] = t.tm_wday;
		WX.dcode[n] = (int)strtol(wc, &e1, 10);
		WX.hi[n] = strtof(hi, &e2);
		WX.lo[n] = strtof(lo, &e3);
		if (e1 == wc || e2 == hi || e3 == lo) break;
		n++;
		if (!(tm = strchr(tm, ',')) || *e1 != ',' || *e2 != ',' || *e3 != ',') break;
		tm++; wc = e1 + 1; hi = e2 + 1; lo = e3 + 1;
	}
	WX.ndays = n;
	return n > 0;
}

/* re-read the place; 1 when it changed (the old forecast no longer applies) */
static int wx_place(void)
{
	char p[PATH_MAX], b[512], city[96] = "";
	double lat = 0, lon = 0;
	int got = 0;
	th_dir(p, sizeof p);
	strncat(p, "/weather", sizeof p - strlen(p) - 1);
	if (read_small(p, b, sizeof b) > 0)
		for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) {
			if (!strncmp(l, "city=", 5)) snprintf(city, sizeof city, "%s", l + 5);
			else if (!strncmp(l, "lat=", 4)) { lat = strtod(l + 4, NULL); got |= 1; }
			else if (!strncmp(l, "lon=", 4)) { lon = strtod(l + 4, NULL); got |= 2; }
		}
	int place = got == 3;
	int changed = place != WX.place || (place && (fabs(lat - WX.lat) > 1e-4 || fabs(lon - WX.lon) > 1e-4));
	if (strcmp(city, WX.city)) { snprintf(WX.city, sizeof WX.city, "%s", city); dirty_grid = 1; }
	WX.place = place; WX.lat = lat; WX.lon = lon;
	if (changed) { WX.ok = 0; WX.at = WX.tried = 0; dirty_grid = 1; }
	return changed;
}

/* the cached answer, when it is for this place */
static void wx_load_cache(void)
{
	char p[PATH_MAX], b[4096];
	struct stat st;
	wx_cache_path(p, sizeof p);
	if (!WX.place || stat(p, &st) < 0 || read_small(p, b, sizeof b) <= 0) return;
	double lat, lon;
	char *nl = strchr(b, '\n');
	if (!nl || sscanf(b, "%lf %lf", &lat, &lon) != 2 || fabs(lat - WX.lat) > 1e-4 || fabs(lon - WX.lon) > 1e-4) return;
	if (wx_parse(nl + 1)) { WX.ok = 1; WX.at = st.st_mtime; }
}

static int screen_off(void)
{
	char st[32] = "", p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/sxmo.state", rd ? rd : "/tmp");
	read_small(p, st, sizeof st);
	return !strncmp(st, "screenoff", 9);
}

static void wx_fetch(void)
{
	if (!WX.place || WX.fd >= 0 || screen_off()) return;
	WX.tried = time(NULL);
	char url[400];
	snprintf(url, sizeof url, "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
		"&current=temperature_2m,weather_code,is_day&daily=weather_code,temperature_2m_max,temperature_2m_min"
		"&timezone=auto&forecast_days=4", WX.lat, WX.lon);
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) < 0) return;
	pid_t pid = fork();
	if (pid == 0) {
		child_reset();
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0); dup2(pfd[1], 1); dup2(nul, 2);
		execlp("curl", "curl", "-sf", "--connect-timeout", "10", "--max-time", "25", url, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	if (pid < 0) { close(pfd[0]); return; }
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	WX.fd = pfd[0]; WX.len = 0;
	if (debug) fprintf(stderr, "milux-home: weather: fetching for %s\n", WX.city);
}

static void wx_read(void)
{
	ssize_t r;
	while ((r = read(WX.fd, WX.buf + WX.len, sizeof WX.buf - 1 - WX.len)) > 0) WX.len += r;
	if (r < 0 && errno == EAGAIN && WX.len < (int)sizeof WX.buf - 1) return;
	close(WX.fd); WX.fd = -1;
	WX.buf[WX.len] = 0;
	int ok = WX.len > 0 && wx_parse(WX.buf);
	if (debug) fprintf(stderr, "milux-home: weather: %s (%d bytes)\n", ok ? "updated" : "fetch failed", WX.len);
	if (!ok) return;
	WX.ok = 1; WX.at = time(NULL); dirty_grid = 1;
	char p[PATH_MAX], t[PATH_MAX + 8];
	wx_cache_path(p, sizeof p);
	snprintf(t, sizeof t, "%s.new", p);
	FILE *f = fopen(t, "we");
	if (!f) return;
	fprintf(f, "%.4f %.4f\n%s\n", WX.lat, WX.lon, WX.buf);
	if (fclose(f) == 0) rename(t, p);
}

/* the minute tick (and start-up): fetch when the forecast is old */
static void wx_tick(void)
{
	time_t now = time(NULL);
	if (WX.place && WX.fd < 0 && now - WX.at >= WX_EVERY && now - WX.tried >= WX_RETRY) wx_fetch();
}

/* ================= layout ================= */
/* Landscape: a left column (thin clock, date, widget cards: month, battery, FM radio) beside a 6-column grid.
 * Portrait: a block of three glance widgets (weather, an analog clock, the date) takes the top-left 2 x 3 cells of
 * a 5-column grid and scrolls with it; the icons flow beside and below it. A floating glass dock holds the
 * favourites (portrait: and, after a divider, the apps last opened from here). All in buffer px (logical * S). */
static struct {
	int land, cols, rows, cellw, cellh, cardw, cardh, label_px, content, smax, gx, gw;
	rect side, pane, view, dock, dockbar, cal, bat, radio, sys;
	int dcell;
	int wcols, wrows;             /* portrait: grid cells taken by the widget block (0 in landscape) */
	rect wx, wc, wd;              /* portrait widgets (weather, clock, date) at scroll 0 */
	int dk[12], ndk, nrec;        /* dock: app indices, favourites first, then nrec recent apps */
} L;
static long long wblk_key;                 /* the cached widget picture's state (see draw_widgets) */
static float scroll, vel;
static int pressed = -1, dock_pressed = -1, radio_pressed, flash = -1;
static long long flash_until;

static app *find_app(const char *id);

/* week rows of this month's calendar (4-6, Monday first) */
static int cal_weeks(void)
{
	static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	int yr = 1900 + tm.tm_year, nd = mdays[tm.tm_mon] + (tm.tm_mon == 1 && ((yr % 4 == 0 && yr % 100) || yr % 400 == 0));
	int first = ((tm.tm_wday - (tm.tm_mday - 1) % 7) % 7 + 7 + 6) % 7;
	return (first + nd + 6) / 7;
}
static int cal_height_rows(int weeks, int rowh) { return 40 * S + 20 * S + weeks * rowh * S + 10 * S; }
static int cal_height(void) { return cal_height_rows(6, 24); }

static void dock_build(void);
static void layout(void)
{
	int W = ui_bw, H = ui_bh, P = icon_px;
	L.land = W > H;
	/* portrait: the dock floats higher, clear of the bottom-edge gesture strip */
	int dockh = cfg.dock && nfav ? P + 24 * S + (L.land ? 22 : 34) * S : 12 * S;
	L.wcols = L.wrows = 0;
	L.wx = L.wc = L.wd = (rect){ 0, 0, 0, 0 };
	L.cal = L.sys = (rect){ 0, 0, 0, 0 };
	if (L.land) {
		int sw = W * 33 / 100, cx = 36 * S, cw = sw - cx - 16 * S, y = 176 * S, gap = 14 * S, ch = 96 * S;
		L.side = (rect){ 0, 0, sw, H - dockh };
		L.pane = (rect){ sw, 0, W - sw, H - dockh };
		/* calendar, memory & storage, battery, radio; tighter cards when all four only fit that way */
		/* the calendar only as tall as this month's weeks (rows a little closer in a 6-week month) */
		int sysh = 76 * S, wk = cal_weeks(), calh = cal_height_rows(wk, 24), rest = sysh + 2 * 80 * S + 3 * 9 * S;
		if (y + calh + rest > L.side.h) calh = cal_height_rows(wk, 21);
		if (y + calh + rest <= L.side.h) {
			gap = 9 * S; ch = 80 * S;
			L.cal = (rect){ cx, y, cw, calh }; y += L.cal.h + gap;
			L.sys = (rect){ cx, y, cw, sysh }; y += sysh + gap;
		} else if (y + cal_height() + 2 * (96 * S + gap) <= L.side.h) { L.cal = (rect){ cx, y, cw, cal_height() }; y += L.cal.h + gap; }
		L.bat = (rect){ cx, y, cw, ch }; y += ch + gap;
		L.radio = (rect){ cx, y, cw, ch };
	} else {
		/* portrait: no big clock and no landscape cards (cramped here); a strip under the bar, then the grid with
		 * its widget block. The side strip stays empty. */
		int hh = 34 * S;
		L.side = (rect){ 0, 0, W, hh };
		L.pane = (rect){ 0, hh, W, H - hh - dockh };
		L.bat = L.radio = (rect){ 0, 0, 0, 0 };
	}
	if (!find_app("mocha-radio.desktop")) L.radio = (rect){ 0, 0, 0, 0 };   /* FM radio card only with the radio app */
	L.dock = (rect){ 0, H - dockh, W, dockh };
	L.gx = L.pane.x + (L.land ? 4 * S : 16 * S);
	L.gw = L.pane.x + L.pane.w - (L.land ? 24 * S : 16 * S) - L.gx;
	L.cols = L.land ? 6 : 5;
	while (L.cols > 3 && L.gw / L.cols < 92 * S) L.cols--;
	L.cellw = L.gw / L.cols;
	L.cellh = (L.land ? 100 : 116) * S;
	L.cardw = L.cellw - 4 * S;
	L.cardh = L.cellh - 8 * S;
	L.label_px = 13 * S;
	int top = L.land ? 28 * S : 0;
	L.view = (rect){ L.pane.x, L.pane.y + top, L.pane.w, L.pane.h - top };
	if (!L.land && L.cols >= 4) {
		/* the widget block: weather across the top, below it the clock face and the date side by side */
		L.wcols = 2; L.wrows = 3;
		int bx = L.gx + 8 * S, by = L.view.y + 6 * S, bw = L.wcols * L.cellw - 16 * S, bh = L.wrows * L.cellh - 14 * S;
		int g = 14 * S, wh = bh * 48 / 100, hw = (bw - g) / 2;
		L.wx = (rect){ bx, by, bw, wh };
		L.wc = (rect){ bx, by + wh + g, hw, bh - wh - g };
		L.wd = (rect){ bx + hw + g, by + wh + g, bw - hw - g, bh - wh - g };
	}
	int beside = (L.cols - L.wcols) * L.wrows;            /* icons to the right of the widget block */
	L.rows = napps <= beside ? (napps ? L.wrows : 0) : L.wrows + (napps - beside + L.cols - 1) / L.cols;
	L.content = L.rows * L.cellh + 4 * S;
	L.smax = L.content - L.view.h;
	if (L.smax < 0) L.smax = 0;
	if (scroll > L.smax) scroll = L.smax;
	if (scroll < 0) scroll = 0;
	L.dcell = P + 24 * S;
	dock_build();
	wblk_key = -1;                       /* theme, scale or place changed: the widget picture is redrawn */
}

static rect cell_rect(int i)
{
	int c, r, beside = (L.cols - L.wcols) * L.wrows;
	if (i < beside) { r = i / (L.cols - L.wcols); c = L.wcols + i % (L.cols - L.wcols); }
	else { r = L.wrows + (i - beside) / L.cols; c = (i - beside) % L.cols; }
	return (rect){ L.gx + c * L.cellw + (L.cellw - L.cardw) / 2, L.view.y + 4 * S + r * L.cellh - (int)scroll, L.cardw, L.cardh };
}

/* a widget's place on screen now (the block scrolls with the grid) */
static rect wscroll(rect r) { r.y -= (int)scroll; return r; }
static int in_rect(rect r, int x, int y) { return r.w > 0 && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

#define DOCK_SEP (24 * S)                 /* the gap holding the divider between favourites and recent apps */
static rect dock_rect(int k)
{
	return (rect){ L.dockbar.x + 10 * S + k * L.dcell + (k >= L.ndk - L.nrec && L.nrec ? DOCK_SEP : 0), L.dockbar.y, L.dcell, L.dockbar.h };
}

static app *find_app(const char *id)
{
	for (int i = 0; i < napps; i++) if (!strcmp(apps[i].id, id)) return &apps[i];
	return NULL;
}

/* Apps last opened from the home screen (desktop ids, newest first), kept in ~/.cache/milux-home/recent-apps so
 * they survive restarts. Portrait shows up to DOCK_REC of them that are not favourites, after the dock's divider. */
#define DOCK_REC 3
static char recent_ids[8][128];
static int nrecent, recent_loaded;
static void recent_path(char *out, size_t n) { snprintf(out, n, "%s/../recent-apps", cachedir); }
static void recent_load(void)
{
	char p[PATH_MAX], b[1200];
	recent_loaded = 1; nrecent = 0;
	recent_path(p, sizeof p);
	if (read_small(p, b, sizeof b) <= 0) return;
	for (char *l = strtok(b, "\n"); l && nrecent < 8; l = strtok(NULL, "\n"))
		if (*l) snprintf(recent_ids[nrecent++], sizeof recent_ids[0], "%s", l);
}
static void recent_push(const char *id)
{
	if (!recent_loaded) recent_load();
	int k = 0;
	while (k < nrecent && strcmp(recent_ids[k], id)) k++;
	if (k == nrecent && nrecent < 8) nrecent++;
	if (k >= nrecent) k = nrecent - 1;
	memmove(recent_ids[1], recent_ids[0], (size_t)k * sizeof recent_ids[0]);
	snprintf(recent_ids[0], sizeof recent_ids[0], "%s", id);
	char p[PATH_MAX], t[PATH_MAX + 8];
	recent_path(p, sizeof p);
	snprintf(t, sizeof t, "%s.new", p);
	FILE *f = fopen(t, "we");
	if (!f) return;
	for (int i = 0; i < nrecent; i++) fprintf(f, "%s\n", recent_ids[i]);
	if (fclose(f) == 0) rename(t, p);
}

/* the dock's contents and plate (buffer px); recent apps in portrait only */
static void dock_build(void)
{
	if (!recent_loaded) recent_load();
	L.ndk = L.nrec = 0;
	for (int k = 0; k < nfav && L.ndk < 12; k++) L.dk[L.ndk++] = fav[k];
	for (int i = 0; i < nrecent && !L.land && L.nrec < DOCK_REC && L.ndk < 12; i++) {
		app *a = find_app(recent_ids[i]);
		if (!a) continue;
		int ai = (int)(a - apps), dup = 0;
		for (int k = 0; k < L.ndk; k++) dup |= L.dk[k] == ai;
		if (!dup) { L.dk[L.ndk++] = ai; L.nrec++; }
	}
	int bw = L.ndk * L.dcell + 20 * S + (L.nrec ? DOCK_SEP : 0);
	L.dockbar = (rect){ (ui_bw - bw) / 2, L.dock.y + 8 * S, bw, icon_px + 24 * S };
}

/* ================= drawing ================= */
static const char *wd[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *mon[] = { "January", "February", "March", "April", "May", "June", "July", "August",
	"September", "October", "November", "December" };
static stbtt_fontinfo thin;                /* light face for the big clock (DejaVu Sans ExtraLight) */
static int have_thin;
#define C_GLASS TH.glass                   /* widget cards and dock: a tinted glass over the wallpaper */
#define C_RED   0xff5a4f

static void battery_icon(int x, int cy, int pct, int charging)
{
	int w = 24 * S, h = 12 * S, t = S > 1 ? 2 : 1, y = cy - h / 2;
	uint32_t c = pct <= 15 && !charging ? C_LOW : C_DIM;
	fill_rect(x, y, w, t, c, 230);
	fill_rect(x, y + h - t, w, t, c, 230);
	fill_rect(x, y + t, t, h - 2 * t, c, 230);
	fill_rect(x + w - t, y + t, t, h - 2 * t, c, 230);
	fill_rect(x + w, y + h / 3, 2 * S, h / 3, c, 230);
	int iw = (w - 4 * t) * pct / 100;
	if (iw < 1) iw = 1;
	fill_rect(x + 2 * t, y + 2 * t, iw, h - 4 * t, charging ? C_ACCENT : c, 255);
}

static void text_fit(const char *s, int x, int cy, int px, uint32_t rgb, int maxw)
{
	char t[256];
	fit_text(s, px, maxw, t, sizeof t);
	draw_text(t, x, cy, px, rgb);
}

/* a glass card with a small caps title (and an app's icon in front of it); returns the title's right end */
static void widget(rect r, const char *title, const app *a)
{
	round_rect(r.x, r.y, r.w, r.h, 16 * S, C_GLASS, TH.glass_a);          /* M3 large shape */
	int x = r.x + 16 * S, cy = r.y + 21 * S, is = 18 * S;
	if (a && a->ic) { blit_scaled_pm(a->ic, icon_px, icon_px, x, cy - is / 2, is, is, 255); x += is + 8 * S; }
	text_fit(title, x, cy, 12 * S, TH.title, r.x + r.w - 16 * S - x);
}

static void draw_month(rect r, const struct tm *tm)
{
	char t[48];
	snprintf(t, sizeof t, "%s %d", mon[tm->tm_mon], 1900 + tm->tm_year);
	for (char *c = t; *c; c++) *c = toupper((unsigned char)*c);
	widget(r, t, find_app("org.gnome.Calendar.desktop"));
	static const char *const dn[] = { "M", "T", "W", "T", "F", "S", "S" };
	static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	int yr = 1900 + tm->tm_year, nd = mdays[tm->tm_mon] + (tm->tm_mon == 1 && ((yr % 4 == 0 && yr % 100) || yr % 400 == 0));
	int first = ((tm->tm_wday - (tm->tm_mday - 1) % 7) % 7 + 7 + 6) % 7;      /* Monday = 0 */
	int cw = (r.w - 24 * S) / 7, x0 = r.x + 12 * S;
	int weeks = (first + nd + 6) / 7, rowh = (r.h - 70 * S) / weeks;    /* the rows fill the card */
	if (rowh > 24 * S) rowh = 24 * S;
	int y = r.y + 50 * S + ((r.h - 70 * S) - weeks * rowh) / 2;      /* centre fewer weeks */
	for (int k = 0; k < 7; k++) draw_text(dn[k], x0 + k * cw + (cw - text_width(dn[k], 11 * S)) / 2, y, 11 * S, k >= 5 ? TH.dim2 : C_DIM);
	for (int d = 1; d <= nd; d++) {
		int cell = first + d - 1, cx = x0 + (cell % 7) * cw + cw / 2, cy = y + 24 * S + (cell / 7) * rowh;
		char b[4];
		snprintf(b, sizeof b, "%d", d);
		int px = 13 * S;
		if (d == tm->tm_mday) {
			int rr = 11 * S;
			round_rect(cx - rr, cy - rr, 2 * rr, 2 * rr, rr, C_ACCENT, 255);
		}
		draw_text(b, cx - text_width(b, px) / 2, cy, px, d == tm->tm_mday ? TH.on_accent : C_TEXT);
	}
}

static void draw_battery_card(rect r)
{
	int charging, pct = cfg.battery ? battery(&charging) : -1;
	widget(r, "BATTERY", NULL);
	if (pct < 0) { draw_text("No battery", r.x + 16 * S, r.y + 54 * S, 16 * S, C_DIM); return; }
	char pb[16], sb[96];
	snprintf(pb, sizeof pb, "%d%%", pct);
	int px = 28 * S, x = r.x + 16 * S, cy = r.y + r.h * 52 / 96, tw = text_width(pb, px);
	draw_text(pb, x, cy, px, C_TEXT);
	int bx = x + tw + 14 * S, bw = r.x + r.w - 18 * S - bx, bh = 8 * S;     /* level bar */
	if (bw > 20 * S) {
		round_rect(bx, cy - bh / 2, bw, bh, bh / 2, TH.barbg, TH.barbg_a);
		int fw = bw * pct / 100;
		if (fw >= bh) round_rect(bx, cy - bh / 2, fw, bh, bh / 2, charging ? 0x34c759 : pct <= 15 ? C_LOW : TH.barfill, 235);
	}
	battery_status(sb, sizeof sb);
	text_fit(sb, x, r.y + r.h * 78 / 96, 13 * S, C_DIM, r.w - 32 * S);
}

/* memory (MemTotal - MemAvailable, what apps can still get) and the root filesystem, refreshed with the clock */
static void sys_row(rect r, int cy, const char *label, double used, double total)
{
	char v[48];
	int narrow = r.w < 220 * S;
	if (total <= 0) snprintf(v, sizeof v, "--");
	else if (narrow) snprintf(v, sizeof v, "%.1f/%.*f GB", used, total < 10 ? 1 : 0, total);
	else snprintf(v, sizeof v, "%.1f of %.*f GB", used, total < 10 ? 1 : 0, total);
	int x = r.x + 16 * S, tw = text_width(v, 13 * S);
	draw_text(label, x, cy, 13 * S, C_DIM);
	draw_text(v, r.x + r.w - 16 * S - tw, cy, 13 * S, C_TEXT);
	int by = cy + 8 * S, bw = r.w - 32 * S, bh = 5 * S;
	round_rect(x, by, bw, bh, bh / 2, TH.barbg, TH.barbg_a);
	if (total > 0) {
		double f = used / total;
		int fw = (int)(bw * (f > 1 ? 1 : f));
		if (fw >= bh) round_rect(x, by, fw, bh, bh / 2, f > 0.9 ? C_LOW : TH.barfill, 235);
	}
}

static void draw_sys_card(rect r)
{
	if (!r.w) return;
	widget(r, r.w < 220 * S ? "SYSTEM" : "MEMORY & STORAGE", NULL);
	/* in use as `free` counts it: total - free - buffers - page cache - reclaimable slab. Not MemTotal - MemAvailable:
	 * on a 32-bit HighMem kernel MemAvailable holds back the lowmem reserves and part of the cache (~0.45 GB more
	 * "used" on the Mi Pad 1 at idle) */
	char b[4096];
	double mt = 0, used = 0;
	if (read_small("/proc/meminfo", b, sizeof b) > 0) {
		static const char *const k[] = { "MemTotal:", "MemFree:", "Buffers:", "\nCached:", "SReclaimable:" };
		double v[5] = { 0 };
		for (int i = 0; i < 5; i++) { const char *p = strstr(b, k[i]); if (p) v[i] = atof(p + strlen(k[i])) / 1048576.0; }
		mt = v[0]; used = v[0] - v[1] - v[2] - v[3] - v[4];
		if (used < 0) used = 0;
	}
	sys_row(r, r.y + r.h * 39 / 76, "RAM", used, mt);
	struct statvfs v;
	double dt = 0, du = 0;
	if (!statvfs("/", &v)) { dt = (double)v.f_blocks * v.f_frsize / 1e9; du = (double)(v.f_blocks - v.f_bfree) * v.f_frsize / 1e9; }
	sys_row(r, r.y + r.h * 59 / 76, r.w < 220 * S ? "Disk" : "Storage", du, dt);
}

/* the station: /run/mocha-fm/freq while the radio plays (its RDS name from the rds-<kHz> cache), else the last
 * one mocha-radio saved */
static void draw_radio_card(rect r)
{
	if (!r.w) return;   /* no FM radio app on this device */
	char f[32] = "", st[96] = "", b[512], line[64];
	int on = fm_running();
	char fp[PATH_MAX];
	snprintf(fp, sizeof fp, "%s/freq", fm_rundir());
	if (on && read_small(fp, f, sizeof f) > 0) {
		trim(f);
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/rds-%d", fm_rundir(), (int)(atof(f) * 1000 + 0.5));
		if (read_small(p, b, sizeof b) > 0)
			for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) if (!strncmp(l, "PS=", 3)) { snprintf(line, sizeof line, "%s", l + 3); trim(line); if (*line) snprintf(st, sizeof st, "Playing · %s", line); }
		if (!st[0]) snprintf(st, sizeof st, "Playing");
	} else {
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/.config/mocha-radio/state", homedir);
		ini_value(p, "freq", f, sizeof f);
		snprintf(st, sizeof st, r.w < 220 * S ? "Tap to listen" : "Not playing · tap to listen");
	}
	widget(r, "FM RADIO", find_app("mocha-radio.desktop"));
	char fb[48];
	snprintf(fb, sizeof fb, "%s MHz", f[0] ? f : "--");
	int fpx = 26 * S;
	while (fpx > 16 * S && text_width(fb, fpx) > r.w - 32 * S) fpx -= S;      /* narrow card: smaller digits */
	draw_text(fb, r.x + 16 * S, r.y + r.h * 52 / 96, fpx, C_TEXT);
	text_fit(st, r.x + 16 * S, r.y + r.h * 78 / 96, 13 * S, on ? TH.ok : C_DIM, r.w - 32 * S);
	if (radio_pressed) round_rect(r.x, r.y, r.w, r.h, 16 * S, TH.state, 31);   /* M3 pressed state layer, 12 % */
}

/* ---- portrait glance widgets: weather, clock face, date ----
 * Vector shapes drawn per pixel with a distance test (antialiased by coverage), only inside the clip, no images:
 * a capsule (a thick line with round ends; a disc when both ends meet) is the one shape most things are made of. */
static void capsule(float x0, float y0, float x1, float y1, float r, uint32_t c, int a)
{
	int i0 = (int)floorf(fminf(x0, x1) - r - 1), i1 = (int)ceilf(fmaxf(x0, x1) + r + 1);
	int j0 = (int)floorf(fminf(y0, y1) - r - 1), j1 = (int)ceilf(fmaxf(y0, y1) + r + 1);
	if (i0 < cx0) i0 = cx0;
	if (j0 < cy0) j0 = cy0;
	if (i1 > cx1) i1 = cx1;
	if (j1 > cy1) j1 = cy1;
	float dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
	for (int j = j0; j < j1; j++)
		for (int i = i0; i < i1; i++) {
			float px = i + 0.5f - x0, py = j + 0.5f - y0, t = l2 > 0 ? (px * dx + py * dy) / l2 : 0;
			t = t < 0 ? 0 : t > 1 ? 1 : t;
			float ex = px - t * dx, ey = py - t * dy, cov = r + 0.5f - sqrtf(ex * ex + ey * ey);
			if (cov > 0) px_over(&cv[j * cvw + i], c, cov >= 1 ? a : (int)(cov * a));
		}
}
static void disc(float x, float y, float r, uint32_t c, int a) { capsule(x, y, x, y, r, c, a); }

/* a ring of thickness t (outer radius r) */
static void ring(float x, float y, float r, float t, uint32_t c, int a)
{
	for (int j = (int)(y - r - 1); j <= (int)(y + r + 1); j++)
		for (int i = (int)(x - r - 1); i <= (int)(x + r + 1); i++) {
			float d = hypotf(i + 0.5f - x, j + 0.5f - y), c1 = r + 0.5f - d, c2 = d - (r - t) + 0.5f;
			float cov = c1 < c2 ? c1 : c2;
			if (cov > 0) blend(i, j, c, cov >= 1 ? a : (int)(cov * a));
		}
}

/* a crescent moon: a disc less an offset one */
static void crescent(float x, float y, float r, uint32_t c, int a)
{
	float ox = x + r * 0.48f, oy = y - r * 0.36f, orr = r * 0.8f;
	for (int j = (int)(y - r - 1); j <= (int)(y + r + 1); j++)
		for (int i = (int)(x - r - 1); i <= (int)(x + r + 1); i++) {
			float c1 = r + 0.5f - hypotf(i + 0.5f - x, j + 0.5f - y), c2 = hypotf(i + 0.5f - ox, j + 0.5f - oy) - orr + 0.5f;
			c1 = c1 > 1 ? 1 : c1; c2 = c2 > 1 ? 1 : c2;
			if (c1 > 0 && c2 > 0) blend(i, j, c, (int)(c1 * c2 * a));
		}
}

/* Soft shadow outside a rounded rect (offset dy down, fading over b px): nothing under the shape itself, the glass
 * card on top is translucent. Rows inside the shape only visit its ends. */
static void soft_shadow(rect s, int r, int b, int dy, int alpha)
{
	float hw = s.w * 0.5f, hh = s.h * 0.5f, mx = s.x + hw, my = s.y + hh + dy;
	for (int j = s.y + dy - b; j < s.y + s.h + dy + b; j++) {
		if (j < cy0 || j >= cy1) continue;
		/* the span of this row the shape covers (whole pixels, a pixel in from its curved edge) is skipped */
		int skip0 = INT_MAX, skip1 = 0;
		if (j >= s.y && j < s.y + s.h) {
			int jj = j - s.y < s.h - 1 - (j - s.y) ? j - s.y : s.h - 1 - (j - s.y);
			float in = 0, ddy = r - jj - 0.5f;
			if (ddy > 0) in = r - sqrtf(r * r - ddy * ddy > 0 ? r * r - ddy * ddy : 0);
			skip0 = s.x + (int)ceilf(in) + 1; skip1 = s.x + s.w - (int)ceilf(in) - 1;
		}
		for (int i = s.x - b; i < s.x + s.w + b; i++) {
			if (i == skip0 && skip1 > skip0) i = skip1;
			if (i < cx0 || i >= cx1) continue;
			if (i >= s.x && i < s.x + s.w && j >= s.y && j < s.y + s.h) {     /* under the shape: only its corners' outside */
				float qx = fabsf(i + 0.5f - mx) - (hw - r), qy = fabsf(j + 0.5f - (s.y + hh)) - (hh - r);
				if (qx <= 0 || qy <= 0 || qx * qx + qy * qy <= (float)r * r) continue;
			}
			float qx = fabsf(i + 0.5f - mx) - (hw - r), qy = fabsf(j + 0.5f - my) - (hh - r);
			float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
			float d = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;     /* < 0 inside the shadow's shape */
			if (d >= b) continue;
			float t = d <= 0 ? 1 : 1 - d / b;
			px_over(&cv[j * cvw + i], 0, (int)(alpha * t * t));
		}
	}
}
#define SHADOW_A (TH.wlight ? 40 : 64)

/* a rounded card whose tint runs from c0 (top) to c1 (bottom) */
static void card_grad(rect q, int r, uint32_t c0, uint32_t c1, int a)
{
	if (r * 2 > q.h) r = q.h / 2;
	for (int j = 0; j < q.h; j++) {
		int y = q.y + j;
		if (y < cy0 || y >= cy1) continue;
		uint32_t c = mix(c0, c1, q.h > 1 ? j * 255 / (q.h - 1) : 0);
		int jj = j < r ? j : q.h - 1 - j;
		if (jj >= r) { fill_rect(q.x, y, q.w, 1, c, a); continue; }
		fill_rect(q.x + r, y, q.w - 2 * r, 1, c, a);
		for (int i = 0; i < r; i++) {
			float dx = r - i - 0.5f, dy = r - jj - 0.5f, cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
			if (cov <= 0) continue;
			int aa = cov >= 1 ? a : (int)(cov * a);
			blend(q.x + i, y, c, aa);
			blend(q.x + q.w - 1 - i, y, c, aa);
		}
	}
}

/* weather glyphs, s = box size (WMO codes: 0 clear, 1-2 partly, 3 overcast, 45-48 fog, 51-67 + 80-82 rain,
 * 71-77 + 85-86 snow, 95-99 thunder) */
#define WX_SUN  0xffc23du
#define WX_MOON 0xf1e3a6u
#define WX_RAIN 0x5ba8ffu
#define WX_SNOW 0xcfe8ffu
static void wx_sun(float x, float y, float s)
{
	disc(x, y, s * 0.2f, WX_SUN, 255);
	for (int k = 0; k < 8; k++) {
		float a = k * (float)M_PI / 4, c = cosf(a), n = sinf(a);
		capsule(x + c * s * 0.31f, y + n * s * 0.31f, x + c * s * 0.41f, y + n * s * 0.41f, s * 0.035f, WX_SUN, 255);
	}
}
static void wx_cloud(float x, float y, float s, uint32_t c)
{
	disc(x - s * 0.17f, y + s * 0.03f, s * 0.17f, c, 255);
	disc(x + s * 0.03f, y - s * 0.07f, s * 0.23f, c, 255);
	disc(x + s * 0.21f, y + s * 0.05f, s * 0.15f, c, 255);
	capsule(x - s * 0.2f, y + s * 0.12f, x + s * 0.24f, y + s * 0.12f, s * 0.08f, c, 255);
}
static int wx_kind(int code)
{
	return code <= 0 ? 0 : code <= 2 ? 1 : code == 3 ? 2 : code <= 48 ? 3 : code >= 95 ? 6 :
		(code >= 71 && code <= 77) || code == 85 || code == 86 ? 5 : 4;
}
static void wx_glyph(int code, int day, float x, float y, float s)
{
	uint32_t cl = TH.light ? 0xa3acbfu : 0xe9edf4u, dk = TH.light ? 0x7d879bu : 0xb4bbc8u;
	switch (wx_kind(code)) {
	case 0: if (day) wx_sun(x, y, s); else crescent(x, y, s * 0.3f, WX_MOON, 255); break;
	case 1:
		if (day) wx_sun(x - s * 0.14f, y - s * 0.13f, s * 0.72f); else crescent(x - s * 0.12f, y - s * 0.14f, s * 0.22f, WX_MOON, 255);
		wx_cloud(x + s * 0.07f, y + s * 0.09f, s * 0.78f, cl);
		break;
	case 2: wx_cloud(x + s * 0.12f, y - s * 0.1f, s * 0.62f, dk); wx_cloud(x - s * 0.03f, y + s * 0.05f, s * 0.86f, cl); break;
	case 3:
		for (int k = 0; k < 3; k++) {
			float w = s * (k == 1 ? 0.36f : 0.28f), o = k == 2 ? s * 0.06f : -s * 0.03f * k;
			capsule(x - w + o, y + (k - 1) * s * 0.16f, x + w + o, y + (k - 1) * s * 0.16f, s * 0.045f, cl, 255);
		}
		break;
	case 4: case 5:
		wx_cloud(x, y - s * 0.1f, s * 0.86f, cl);
		for (int k = -1; k <= 1; k++) {
			float dx = x + k * s * 0.15f;
			if (wx_kind(code) == 4) capsule(dx, y + s * 0.2f, dx - s * 0.05f, y + s * 0.33f, s * 0.035f, WX_RAIN, 255);
			else disc(dx - s * 0.02f, y + s * 0.27f + (k & 1) * s * 0.05f, s * 0.045f, WX_SNOW, 255);
		}
		break;
	default:
		wx_cloud(x, y - s * 0.12f, s * 0.86f, dk);
		capsule(x + s * 0.05f, y + s * 0.1f, x - s * 0.05f, y + s * 0.25f, s * 0.035f, WX_SUN, 255);
		capsule(x - s * 0.05f, y + s * 0.25f, x + s * 0.05f, y + s * 0.25f, s * 0.035f, WX_SUN, 255);
		capsule(x + s * 0.05f, y + s * 0.25f, x - s * 0.04f, y + s * 0.41f, s * 0.035f, WX_SUN, 255);
	}
}
static const char *wx_text(int code)
{
	switch (code) {
	case 0: return "Clear";
	case 1: return "Mostly clear";
	case 2: return "Partly cloudy";
	case 3: return "Overcast";
	case 45: case 48: return "Fog";
	case 51: case 53: case 55: return "Drizzle";
	case 56: case 57: return "Freezing drizzle";
	case 61: return "Light rain";
	case 63: return "Rain";
	case 65: return "Heavy rain";
	case 66: case 67: return "Freezing rain";
	case 71: case 73: case 75: return "Snow";
	case 77: return "Snow grains";
	case 80: case 81: case 82: return "Showers";
	case 85: case 86: return "Snow showers";
	case 95: return "Thunderstorm";
	case 96: case 99: return "Thunder, hail";
	}
	return "—";
}

#define W_R (24 * S)                       /* widget card corner radius */
static void wtemp(char *b, size_t n, float t) { int v = (int)lrintf(t); snprintf(b, n, "%d°", v == 0 ? 0 : v); }

/* Weather: place, a big thin temperature and the glyph; the condition with today's high / low; the next three days.
 * The card's tint runs from the scheme's primary container (top) into the plain glass. */
static void draw_weather(rect r, int hl)
{
	soft_shadow(r, W_R, 16 * S, 5 * S, SHADOW_A);
	card_grad(r, W_R, M3.valid ? mix(C_GLASS, M3.primary_container, 170) : C_GLASS, C_GLASS, TH.glass_a);
	int x = r.x + 18 * S, rx = r.x + r.w - 18 * S;
	char t[128], b[32];
	snprintf(t, sizeof t, "%s", WX.place && WX.city[0] ? WX.city : "WEATHER");
	for (char *c = t; *c; c++) *c = toupper((unsigned char)*c);
	text_fit(t, x, r.y + 24 * S, 12 * S, TH.title, r.w - 36 * S);
	float gs = 66 * S;
	if (!WX.place || !WX.ok) {
		wx_glyph(WX.place ? 3 : 2, 1, rx - gs / 2, r.y + r.h * 0.42f, gs);
		draw_text(WX.place ? "No forecast yet" : "Set your city", x, r.y + r.h * 46 / 100, 20 * S, C_TEXT);
		text_fit(WX.place ? (WX.fd >= 0 ? "Updating…" : "Needs Wi‑Fi; tries every 10 min") : "Settings › Privacy & location",
			x, r.y + r.h * 66 / 100, 13 * S, C_DIM, r.w - 36 * S - (int)gs);
	} else {
		snprintf(b, sizeof b, "%d", (int)lrintf(WX.temp));
		stbtt_fontinfo sv = font;
		if (have_thin) font = thin;
		int tw = text_width(b, 54 * S);
		draw_text(b, x - 2 * S, r.y + 66 * S, 54 * S, C_TEXT);
		font = sv;
		/* the thin face's degree sign sits far off: a small ring of our own instead */
		float dr = 5.5f * S, dx = x + tw + 3 * S + dr, dy = r.y + 66 * S - cap_height(54 * S) / 2 + dr;
		ring(dx, dy, dr, 1.6f * S, C_TEXT, 255);
		wx_glyph(WX.code, WX.day, rx - gs / 2 + 4 * S, r.y + 60 * S, gs);
		char hl2[48], h1[16], l1[16];
		wtemp(h1, sizeof h1, WX.hi[0]); wtemp(l1, sizeof l1, WX.lo[0]);
		snprintf(hl2, sizeof hl2, "%s / %s", h1, l1);
		int hw = text_width(hl2, 13 * S), cyl = r.y + 106 * S;
		text_fit(wx_text(WX.code), x, cyl, 14 * S, C_TEXT, rx - hw - 12 * S - x);
		draw_text(hl2, rx - hw, cyl, 13 * S, C_DIM);
		fill_rect(x, r.y + 124 * S, rx - x, S, TH.text, 28);            /* hairline over the coming days */
		static const char *const dn[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
		int nd = WX.ndays - 1 < 3 ? WX.ndays - 1 : 3, cw = (rx - x) / 3, cy = r.y + (124 * S + r.h) / 2;
		for (int k = 0; k < nd; k++) {                   /* day | glyph | high, the high right-aligned in its third */
			int c0 = x + k * cw, c1 = c0 + cw - (k < 2 ? 14 * S : 0);
			draw_text(dn[WX.dwday[k + 1]], c0, cy, 12 * S, C_DIM);
			wtemp(b, sizeof b, WX.hi[k + 1]);
			int bw2 = text_width(b, 13 * S), d0 = c0 + text_width("Wed", 12 * S);
			draw_text(b, c1 - bw2, cy, 13 * S, C_TEXT);
			wx_glyph(WX.dcode[k + 1], 1, (d0 + c1 - bw2) / 2.0f, cy, 22 * S);
		}
	}
	if (hl) round_rect(r.x, r.y, r.w, r.h, W_R, TH.state, 31);
}

/* Clock: a round glass face (no card), twelve dots (the 12 o'clock one in the accent colour), a short thick hour
 * hand and a long accent minute hand with round ends. It changes once a minute, like the rest. */
static void draw_clock_face(rect r, int hl, const struct tm *tm)
{
	int d = r.w < r.h ? r.w : r.h;
	rect f = { r.x + (r.w - d) / 2, r.y + (r.h - d) / 2, d, d };
	float R = d * 0.5f, cx = f.x + R, cy = f.y + R;
	soft_shadow(f, d / 2, 16 * S, 5 * S, SHADOW_A);
	round_rect(f.x, f.y, d, d, d / 2, C_GLASS, TH.glass_a + (255 - TH.glass_a) / 5);
	for (int k = 0; k < 12; k++) {
		float a = k * (float)M_PI / 6, rr = R * 0.8f;
		disc(cx + sinf(a) * rr, cy - cosf(a) * rr, k % 3 ? R * 0.025f : R * 0.045f, k ? TH.dim : C_ACCENT, k % 3 ? 150 : 255);
	}
	float mm = tm->tm_min, hh = (tm->tm_hour % 12) + mm / 60;
	float ha = hh * (float)M_PI / 6, ma = mm * (float)M_PI / 30;
	capsule(cx - sinf(ha) * R * 0.08f, cy + cosf(ha) * R * 0.08f, cx + sinf(ha) * R * 0.46f, cy - cosf(ha) * R * 0.46f, R * 0.055f, C_TEXT, 255);
	capsule(cx - sinf(ma) * R * 0.1f, cy + cosf(ma) * R * 0.1f, cx + sinf(ma) * R * 0.68f, cy - cosf(ma) * R * 0.68f, R * 0.035f, C_ACCENT, 255);
	disc(cx, cy, R * 0.06f, C_ACCENT, 255);
	disc(cx, cy, R * 0.025f, TH.on_accent, 255);
	if (hl) round_rect(f.x, f.y, d, d, d / 2, TH.state, 31);
}

/* Date: the weekday in the accent colour, the day of the month large, the month, and a strip of this week's days
 * (Monday first) with today on an accent pill. */
static void draw_date(rect r, int hl, const struct tm *tm)
{
	soft_shadow(r, W_R, 16 * S, 5 * S, SHADOW_A);
	round_rect(r.x, r.y, r.w, r.h, W_R, C_GLASS, TH.glass_a);
	int x = r.x + 16 * S;
	char t[32];
	snprintf(t, sizeof t, "%s", wd[tm->tm_wday]);
	for (char *c = t; *c; c++) *c = toupper((unsigned char)*c);
	text_fit(t, x, r.y + 22 * S, 12 * S, C_ACCENT, r.w - 32 * S);
	snprintf(t, sizeof t, "%d", tm->tm_mday);
	int px = r.h * 36 / 100;
	draw_text(t, x - S, r.y + r.h * 46 / 100, px, C_TEXT);
	text_fit(mon[tm->tm_mon], x, r.y + r.h * 66 / 100, 13 * S, C_DIM, r.w - 32 * S);
	static const char *const dl[] = { "M", "T", "W", "T", "F", "S", "S" };
	int today = (tm->tm_wday + 6) % 7, cw = (r.w - 20 * S) / 7, x0 = r.x + 10 * S + (r.w - 20 * S - 7 * cw) / 2, cy = r.y + r.h - 20 * S;
	for (int k = 0; k < 7; k++) {
		int c = x0 + k * cw + cw / 2, w = text_width(dl[k], 10 * S);
		if (k == today) round_rect(c - 8 * S, cy - 9 * S, 16 * S, 18 * S, 8 * S, C_ACCENT, 255);
		draw_text(dl[k], c - w / 2, cy, 10 * S, k == today ? TH.on_accent : k >= 5 ? TH.dim2 : C_DIM);
	}
	if (hl) round_rect(r.x, r.y, r.w, r.h, W_R, TH.state, 31);
}

static int wid_pressed;                     /* 1 weather, 2 clock, 3 date */
/* The block (cards, shadows) is drawn once into its own picture (~2 MB at scale 2, premultiplied) and blitted on
 * every grid redraw (scrolling, a pressed icon: ~6 ms instead of ~50 ms of blending); it is redrawn when the minute,
 * the weather or a widget's pressed state changes, and freed with the UI buffer. */
static uint32_t *wblk;
static int wblk_w, wblk_h, wblk_pad;
static long long wblk_key = -1;
static void wblk_free(void) { free(wblk); wblk = NULL; wblk_key = -1; }
static void draw_widgets(void)
{
	if (!L.wx.w) return;
	time_t t = time(NULL);
	long long key = ((((long long)(t / 60) * 4 + wid_pressed) * 2 + WX.ok) * 2 + WX.place) * 2 + (WX.fd >= 0);
	key = key * 1000003 + WX.at;
	int pad = 22 * S, bw = L.wx.w + 2 * pad, bh = L.wd.y + L.wd.h - L.wx.y + 2 * pad;
	if (!wblk || wblk_w != bw || wblk_h != bh) { free(wblk); wblk = malloc((size_t)bw * bh * 4); wblk_w = bw; wblk_h = bh; wblk_key = -1; }
	if (!wblk) return;
	wblk_pad = pad;
	if (key != wblk_key) {
		long long t0 = debug ? now_ms() : 0;
		uint32_t *scv = cv;
		int sw = cvw, sh = cvh, s0 = cx0, s1 = cy0, s2 = cx1, s3 = cy1;
		memset(wblk, 0, (size_t)bw * bh * 4);
		target(wblk, bw, bh);
		struct tm tm;
		localtime_r(&t, &tm);
		int ox = L.wx.x - pad, oy = L.wx.y - pad;
		rect a = L.wx, b = L.wc, c = L.wd;
		a.x -= ox; a.y -= oy; b.x -= ox; b.y -= oy; c.x -= ox; c.y -= oy;
		draw_weather(a, wid_pressed == 1);
		draw_clock_face(b, wid_pressed == 2, &tm);
		draw_date(c, wid_pressed == 3, &tm);
		cv = scv; cvw = sw; cvh = sh; cx0 = s0; cy0 = s1; cx1 = s2; cy1 = s3;
		wblk_key = key;
		if (debug) fprintf(stderr, "milux-home: widgets drawn in %lld ms\n", now_ms() - t0);
	}
	rect a = wscroll(L.wx);
	blit_pm(wblk, bw, bh, a.x - pad, a.y - pad);
}
/* the app a widget opens: weather → Settings (the place), clock → Clocks, date → Calendar */
static app *widget_app(int k)
{
	return k == 1 ? find_app("milux-settings.desktop") : k == 2 ? find_app("org.gnome.clocks.desktop") :
		k == 3 ? find_app("org.gnome.Calendar.desktop") : NULL;
}
static int hit_widget(int x, int y)
{
	if (!L.wx.w || y < L.view.y || y >= L.view.y + L.view.h) return 0;
	int k = in_rect(wscroll(L.wx), x, y) ? 1 : in_rect(wscroll(L.wc), x, y) ? 2 : in_rect(wscroll(L.wd), x, y) ? 3 : 0;
	return k && widget_app(k) ? k : 0;
}

static void draw_side(void)
{
	clear_rect(L.side);
	if (!L.land) return;                 /* portrait: the clock and date are widgets in the grid */
	clip_set(L.side.x, L.side.y, L.side.x + L.side.w, L.side.y + L.side.h);
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char tb[16], db[64];
	int hr = tm.tm_hour;
	if (cfg.clock12) { hr %= 12; if (!hr) hr = 12; }
	snprintf(tb, sizeof tb, cfg.clock12 ? "%d:%02d" : "%02d:%02d", hr, tm.tm_min);
	snprintf(db, sizeof db, "%s, %s %d", wd[tm.tm_wday], mon[tm.tm_mon], tm.tm_mday);
	int x = (L.land ? 36 : 32) * S, tpx = (L.land ? 96 : 88) * S, maxw = (L.land || !L.bat.w ? L.side.w : L.bat.x) - x - 12 * S;
	stbtt_fontinfo sv = font;
	if (have_thin) font = thin;
	while (tpx > 40 * S && text_width(tb, tpx) > maxw) tpx -= 4 * S;
	draw_text_shadow(tb, x - tpx / 24, 84 * S, tpx, W_TEXT, 90);
	font = sv;
	int dpx = 21 * S;
	while (dpx > 12 * S && text_width(db, dpx) > maxw) dpx -= S;
	draw_text_shadow(db, x, 146 * S, dpx, W_TEXT, 110);
	if (L.cal.w) draw_month(L.cal, &tm);
	if (L.sys.w) draw_sys_card(L.sys);
	if (L.bat.w) draw_battery_card(L.bat);
	if (L.radio.w) draw_radio_card(L.radio);
	clip_reset();
}

/* Labels: grayscale antialiased (stb_truetype, unhinted) at the UI scale, slightly emboldened (light text on a
 * busy wallpaper reads thin otherwise), ellipsized, with a soft dark halo + drop shadow so they read on any
 * wallpaper. The baseline is the same for every label (font ascent, not the text's own box). */
#define LBL_R (S * 2)                          /* shadow blur radius */
#define LBL_PAD (LBL_R * 2 + S)
static void build_label(app *a, int maxw)
{
	static uint8_t lut[256];
	if (!lut[255]) for (int i = 0; i < 256; i++) lut[i] = (uint8_t)(255 * powf(i / 255.0f, 0.78f) + 0.5f);
	char t[256];
	free(a->lm); free(a->ls); a->lm = a->ls = NULL;
	fit_text(a->name, L.label_px, maxw, t, sizeof t);
	a->lm = text_mask(t, L.label_px, LBL_PAD, &a->lw, &a->lh, &a->lbase);
	if (!a->lm) return;
	for (int i = 0; i < a->lw * a->lh; i++) a->lm[i] = lut[a->lm[i]];
	if ((a->ls = blur_mask(a->lm, a->lw, a->lh, LBL_R)))
		for (int i = 0; i < a->lw * a->lh; i++) { int v = a->ls[i] * 2; a->ls[i] = v > 255 ? 255 : v; }
	a->lmaxw = maxw;
}

/* an icon, darkened while pressed */
static void draw_icon(const app *a, int x, int y, int hl)
{
	if (!a->ic) return;
	if (!hl) { blit_pm(a->ic, icon_px, icon_px, x, y); return; }
	int i0, i1, j0, j1;
	if (!clip_src(x, y, icon_px, icon_px, &i0, &i1, &j0, &j1)) return;
	for (int j = j0; j < j1; j++)
		for (int i = i0; i < i1; i++) {
			uint32_t c = a->ic[j * icon_px + i];
			c = (c & 0xff000000u) | mul8(c >> 16 & 255, 150) << 16 | mul8(c >> 8 & 255, 150) << 8 | mul8(c & 255, 150);
			px_over_pm(&cv[(size_t)(y + j) * cvw + x + i], c);
		}
}

/* icon box of a grid card (buffer px) */
static rect card_icon(rect r) { return (rect){ r.x + (r.w - icon_px) / 2, r.y + 4 * S, icon_px, icon_px }; }

static void draw_card(app *a, rect r, int hl)
{
	rect ib = card_icon(r);
	draw_icon(a, ib.x, ib.y, hl);
	int maxw = r.w - 4 * S;
	if (!a->lm || a->lmaxw != maxw) build_label(a, maxw);
	if (!a->lm) return;
	int x = r.x + r.w / 2 - (a->lw - 2 * LBL_PAD) / 2 - LBL_PAD;
	int cy = ib.y + ib.h + 15 * S;
	int top = cy + cap_height(L.label_px) / 2 - a->lbase;
	if (a->ls) draw_mask(a->ls, a->lw, a->lh, x, top + S, W_SHADOW, TH.wlight ? 170 : 150);
	draw_mask(a->lm, a->lw, a->lh, x, top, W_TEXT, 255);
}

static void draw_grid(void)
{
	clear_rect(L.pane);
	clip_set(L.view.x, L.view.y, L.view.x + L.view.w, L.view.y + L.view.h);
	draw_widgets();
	long long t = now_ms();
	for (int i = 0; i < napps; i++) {
		rect r = cell_rect(i);
		if (r.y + r.h <= L.view.y || r.y >= L.view.y + L.view.h) continue;
		draw_card(&apps[i], r, i == pressed || (i == flash && t < flash_until));
	}
	/* soft fade where the grid scrolls under the edges */
	int fade = 18 * S;
	for (int e = 0; e < 2; e++) {
		if (e == 0 && scroll <= 0) continue;
		if (e == 1 && scroll >= L.smax) continue;
		for (int j = 0; j < fade; j++) {
			int y = e == 0 ? L.view.y + j : L.view.y + L.view.h - 1 - j;
			uint32_t f = (uint32_t)(255 * (j + 0.5f) / fade);
			uint32_t *row = &cv[y * cvw + L.view.x];
			for (int i = 0; i < L.view.w; i++) {
				uint32_t p = row[i];
				if (!p) continue;
				row[i] = mul8(p >> 24, f) << 24 | mul8(p >> 16 & 255, f) << 16 | mul8(p >> 8 & 255, f) << 8 | mul8(p & 255, f);
			}
		}
	}
	if (L.smax > 0) {                    /* scroll indicator */
		int th = L.view.h * L.view.h / L.content, ty = L.view.y + (int)((L.view.h - th) * scroll / L.smax);
		round_rect(L.pane.x + L.pane.w - 7 * S, ty, 3 * S, th, (3 * S) / 2, W_TEXT, 90);
	}
	clip_reset();
}

static void draw_dock(void)
{
	clear_rect(L.dock);
	if (!L.dock.h || !nfav || !cfg.dock) return;
	clip_set(L.dock.x, L.dock.y, L.dock.x + L.dock.w, L.dock.y + L.dock.h);
	rect b = L.dockbar;
	if (!L.land) soft_shadow(b, 30 * S, 18 * S, 6 * S, SHADOW_A);       /* portrait: it floats */
	round_rect(b.x, b.y, b.w, b.h, (L.land ? 28 : 30) * S, C_GLASS, TH.dock_a);   /* M3 extra-large shape */
	if (L.nrec) {                        /* divider between the favourites and the recent apps */
		int dx = dock_rect(L.ndk - L.nrec).x - DOCK_SEP / 2 - S;
		round_rect(dx, b.y + b.h / 4, 2 * S, b.h / 2, S, TH.text, 60);
	}
	long long t = now_ms();
	for (int k = 0; k < L.ndk; k++) {
		rect r = dock_rect(k);
		draw_icon(&apps[L.dk[k]], r.x + (r.w - icon_px) / 2, r.y + (r.h - icon_px) / 2,
			k == dock_pressed || (L.dk[k] == flash && t < flash_until));
	}
	clip_reset();
}

/* ================= buffers ================= */
static void buf_release(void *d, struct wl_buffer *b) { (void)d; if (b == ui_buf) busy = 0; else wl_buffer_destroy(b); }
static const struct wl_buffer_listener buf_l = { buf_release };

static int memfd_buffer(const char *name, int w, int h, uint32_t fmt, uint32_t **pix, struct wl_buffer **buf)
{
	size_t sz = (size_t)w * h * 4;
	int fd = memfd_create(name, MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, sz) < 0) { if (fd >= 0) close(fd); return -1; }
	*pix = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (*pix == MAP_FAILED) { close(fd); return -1; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, sz);
	*buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, fmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	return 0;
}

/* the idle UI buffer goes away (sway keeps its texture); the next draw maps a new one and redraws all */
static int snap_used;                /* this buffer starts from the cached frame: damage all of it */
static int ui_hidden, snap_ok, snap_bw, snap_bh;   /* see snap_save() */
static int snap_load(void);
static void fonts_drop(void);
static int slow = 1;                 /* MILUX_SLOW=n: animations n times slower (debugging) */

static void ui_drop_buffer(void)
{
	if (!ui_buf || busy) return;
	if (debug) fprintf(stderr, "milux-home: ui buffer dropped\n");
	fonts_drop();
	wblk_free();
	wl_buffer_destroy(ui_buf);
	munmap(ui_pix, ui_size);
	ui_buf = NULL; ui_pix = NULL;
}

static void ui_make_buffer(void)
{
	int bw = ui_w * S, bh = ui_h * S;
	if (ui_buf && bw == ui_bw && bh == ui_bh) return;
	if (ui_buf) {
		if (busy) busy = 0;                   /* destroyed on release (buf_release) */
		else wl_buffer_destroy(ui_buf);
		struct wl_buffer *old = ui_buf;
		ui_buf = NULL;
		(void)old;
		munmap(ui_pix, ui_size);
	}
	ui_bw = bw; ui_bh = bh;
	ui_size = (size_t)bw * bh * 4;
	if (memfd_buffer("milux-home", bw, bh, WL_SHM_FORMAT_ARGB8888, &ui_pix, &ui_buf) < 0) { perror("milux-home: buffer"); exit(1); }
	wl_buffer_add_listener(ui_buf, &buf_l, NULL);
	long long t0 = now_ms();
	if (snap_ok && bw == snap_bw && bh == snap_bh && !dirty_all && !dirty_grid && !dirty_dock && snap_load()) {
		snap_ok = 0;                          /* the frame from before hiding; the clock is redrawn on top */
		dirty_clock = 1; snap_used = 1;
		if (debug) fprintf(stderr, "milux-home: frame restored from the cache in %lld ms\n", now_ms() - t0);
		return;
	}
	snap_ok = 0;
	dirty_all = 1;
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t t)
{
	static int first = 1;
	(void)d; (void)t;
	wl_callback_destroy(cb);
	frame_pending = 0;
	/* the home screen is up: the boot logo background (swaybg, 90-milux-boot.conf) is not needed any more */
	if (first) { first = 0; q_run("pkill -x swaybg"); }
}
static const struct wl_callback_listener frame_l = { frame_done };

static int down, dragging, flinging;

static int ui_idle(void)             /* the UI buffer exists but nothing needs it */
{
	return ui_buf && !busy && !down && !flinging && flash < 0 && !(dirty_all || dirty_clock || dirty_grid || dirty_dock);
}

/* Hidden (the PIN lock covers everything, the screen is off) sway never renders the surface and never
 * releases the buffer: after UI_STUCK_MS without a release and with nothing going on it is destroyed anyway
 * (sway keeps what it has; the next change redraws everything into a new buffer). */
#define UI_STUCK_MS 3000
static int ui_stuck(void)
{
	return ui_buf && busy && !down && !flinging && now_ms() - ui_commit_at > UI_STUCK_MS;
}

/* The last frame before hiding is kept in a file (~/.cache/milux-home/frame.raw: disk and page cache, no
 * RAM of ours). While hidden nothing is redrawn (a frame callback says when the surface shows again);
 * then the frame is copied back and only what changed meanwhile (the clock) is redrawn. */
static void snap_path(char *out, size_t n) { snprintf(out, n, "%s/../frame.raw", cachedir); }
static void snap_save(void)
{
	char p[PATH_MAX];
	snap_path(p, sizeof p);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	snap_ok = 0;
	if (fd < 0) return;
	size_t off = 0;
	while (off < ui_size) { ssize_t w = write(fd, (char *)ui_pix + off, ui_size - off); if (w <= 0) break; off += w; }
	close(fd);
	if (off == ui_size) { snap_ok = 1; snap_bw = ui_bw; snap_bh = ui_bh; }
}
static int snap_load(void)                 /* into the new buffer; 0: not usable */
{
	char p[PATH_MAX];
	snap_path(p, sizeof p);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	size_t off = 0;
	while (off < ui_size) { ssize_t r = read(fd, (char *)ui_pix + off, ui_size - off); if (r <= 0) break; off += r; }
	close(fd);
	return off == ui_size;
}

static void hidden_frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); ui_hidden = 0; }
static const struct wl_callback_listener hidden_frame_l = { hidden_frame_done };

static void ui_force_drop(void)
{
	if (debug) fprintf(stderr, "milux-home: ui buffer never released (hidden): dropped\n");
	if (!dirty_all && !dirty_grid && !dirty_dock) snap_save();     /* the frame as it was shown */
	ui_hidden = 1;
	struct wl_callback *cb = wl_surface_frame(ui_surf);          /* comes when we are shown again */
	wl_callback_add_listener(cb, &hidden_frame_l, NULL);
	wl_surface_commit(ui_surf);
	wl_buffer_destroy(ui_buf);
	munmap(ui_pix, ui_size);
	ui_buf = NULL; ui_pix = NULL; busy = 0;
	fonts_drop();
	wblk_free();
}


static void ui_draw(void)
{
	long long t0 = debug ? now_ms() : 0;
	int full = dirty_all || !ui_buf;
	if (!L.land && dirty_clock) dirty_grid = 1;      /* portrait: the clock and date widgets scroll with the grid */
	ui_make_buffer();
	target(ui_pix, ui_bw, ui_bh);
	if (dirty_all) {
		layout();
		memset(ui_pix, 0, ui_size);
		draw_side(); draw_grid(); draw_dock();
		wl_surface_damage_buffer(ui_surf, 0, 0, ui_bw, ui_bh);
	} else {
		if (snap_used) { wl_surface_damage_buffer(ui_surf, 0, 0, ui_bw, ui_bh); snap_used = 0; }
		if (dirty_clock) { draw_side(); wl_surface_damage_buffer(ui_surf, L.side.x, L.side.y, L.side.w, L.side.h); }
		if (dirty_grid) { draw_grid(); wl_surface_damage_buffer(ui_surf, L.pane.x, L.pane.y, L.pane.w, L.pane.h); }
		if (dirty_dock) { draw_dock(); wl_surface_damage_buffer(ui_surf, L.dock.x, L.dock.y, L.dock.w, L.dock.h); }
	}
	if (dragging || flinging) {
		struct wl_callback *cb = wl_surface_frame(ui_surf);
		wl_callback_add_listener(cb, &frame_l, NULL);
		frame_pending = 1;
		frame_at = now_ms();
	}
	wl_surface_set_buffer_scale(ui_surf, S);
	wl_surface_attach(ui_surf, ui_buf, 0, 0);
	wl_surface_commit(ui_surf);
	busy = 1;
	dirty_all = dirty_clock = dirty_grid = dirty_dock = 0;
	ui_drop_at = now_ms() + UI_KEEP_MS;
	ui_commit_at = now_ms();
	if (debug) fprintf(stderr, "milux-home: ui %s draw %lld ms\n", full ? "full" : "partial", now_ms() - t0);
}

/* ================= wallpaper ================= */
static int wall_path(int land, char *out, size_t n)
{
	if (!cfg.wallpaper[0]) return 0;
	snprintf(out, n, "%s", cfg.wallpaper);
	/* foo-portrait.jpg <-> foo-landscape.jpg */
	const char *want = land ? "-landscape" : "-portrait", *other = land ? "-portrait" : "-landscape";
	char *p = strstr(out, other);
	if (p) {
		char alt[PATH_MAX];
		snprintf(alt, sizeof alt, "%.*s%s%s", (int)(p - out), out, want, p + strlen(other));
		if (!access(alt, R_OK)) snprintf(out, n, "%s", alt);
	}
	/* the light scheme: foo-portrait.jpg -> foo-light-portrait.jpg, if there is one */
	char *o = strstr(out, want);
	if (TH.light && o && !strstr(out, "-light-")) {
		char alt[PATH_MAX];
		snprintf(alt, sizeof alt, "%.*s-light%s", (int)(o - out), out, o);
		if (!access(alt, R_OK)) snprintf(out, n, "%s", alt);
	}
	return access(out, R_OK) == 0;
}

static inline float dither(int x, int y)
{
	uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return ((h >> 24) & 255) / 255.0f - 0.5f;
}

static void paint_gradient(uint32_t *d, int W, int H)
{
	float m = W > H ? W : H;
	float g1x = W * 0.20f, g1y = H * 0.10f, g2x = W * 0.92f, g2y = H * 0.90f;
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			float t = (x * 0.35f / W + y * 0.65f / H);
			float r = 11 + 9 * t, g = 13 + 3 * t, b = 24 + 14 * t;
			float dx = (x - g1x) / m, dy = (y - g1y) / m, k1 = 1 / (1 + (dx * dx + dy * dy) * 9);
			dx = (x - g2x) / m; dy = (y - g2y) / m;
			float k2 = 1 / (1 + (dx * dx + dy * dy) * 12);
			k1 *= k1; k2 *= k2;
			r += 79 * 0.30f * k1 + 122 * 0.20f * k2;
			g += 124 * 0.30f * k1 + 80 * 0.20f * k2;
			b += 255 * 0.30f * k1 + 220 * 0.20f * k2;
			float n = dither(x, y);
			int R = (int)(r + n + 0.5f), G = (int)(g + n + 0.5f), B = (int)(b + n + 0.5f);
			R = R < 0 ? 0 : R > 255 ? 255 : R; G = G < 0 ? 0 : G > 255 ? 255 : G; B = B < 0 ? 0 : B > 255 ? 255 : B;
			d[(size_t)y * W + x] = 0xff000000u | R << 16 | G << 8 | B;
		}
}

/* scale-to-fill (cover + centre crop) of an RGB image */
static int paint_image(const char *path, uint32_t *d, int W, int H)
{
	int iw, ih, n;
	uint8_t *img = stbi_load(path, &iw, &ih, &n, 3);
	if (!img) { fprintf(stderr, "milux-home: cannot load %s: %s\n", path, stbi_failure_reason()); return 0; }
	float s = fmaxf((float)W / iw, (float)H / ih);
	if (s < 0.5f) {                        /* integer box pre-shrink, in place */
		int k = (int)(1 / s), ow = iw / k, oh = ih / k;
		for (int y = 0; y < oh; y++)
			for (int x = 0; x < ow; x++) {
				int acc[3] = { 0, 0, 0 };
				for (int j = 0; j < k; j++)
					for (int i = 0; i < k; i++) {
						const uint8_t *p = img + ((size_t)(y * k + j) * iw + x * k + i) * 3;
						acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2];
					}
				uint8_t *o = img + ((size_t)y * ow + x) * 3;
				o[0] = acc[0] / (k * k); o[1] = acc[1] / (k * k); o[2] = acc[2] / (k * k);
			}
		iw = ow; ih = oh;
		s = fmaxf((float)W / iw, (float)H / ih);
	}
	float ox = (iw - W / s) / 2, oy = (ih - H / s) / 2, inv = 1 / s;
	for (int y = 0; y < H; y++) {
		float v = oy + (y + 0.5f) * inv - 0.5f;
		if (v < 0) v = 0;
		if (v > ih - 1) v = ih - 1;
		int y0 = (int)v, y1 = y0 + 1 < ih ? y0 + 1 : y0;
		int fy = (int)((v - y0) * 256);
		const uint8_t *r0 = img + (size_t)y0 * iw * 3, *r1 = img + (size_t)y1 * iw * 3;
		for (int x = 0; x < W; x++) {
			float u = ox + (x + 0.5f) * inv - 0.5f;
			if (u < 0) u = 0;
			if (u > iw - 1) u = iw - 1;
			int x0 = (int)u, x1 = x0 + 1 < iw ? x0 + 1 : x0;
			int fx = (int)((u - x0) * 256);
			uint32_t px = 0xff000000u;
			for (int c = 0; c < 3; c++) {
				int a = r0[x0 * 3 + c] * (256 - fx) + r0[x1 * 3 + c] * fx;
				int b = r1[x0 * 3 + c] * (256 - fx) + r1[x1 * 3 + c] * fx;
				int val = (a * (256 - fy) + b * fy + 32768) >> 16;
				px |= (uint32_t)val << (16 - 8 * c);
			}
			d[(size_t)y * W + x] = px;
		}
	}
	stbi_image_free(img);
	return 1;
}

/* A small blurred copy of the wallpaper (short side 128 px, ~90 KB), the quick panel's backdrop over an empty
 * workspace: sway cannot blur, and reading the screen back (grim) takes over a second on this GPU. */
static void blur_rgb(uint32_t *p, int w, int h, int r)
{
	uint32_t *t = malloc((size_t)w * h * 4);
	if (!t) return;
	int n = 2 * r + 1;
	for (int pass = 0; pass < 2; pass++)
		for (int dir = 0; dir < 2; dir++) {                /* horizontal p -> t, then vertical t -> p */
			int len = dir ? h : w, lines = dir ? w : h;
			uint32_t *src = dir ? t : p, *dst = dir ? p : t;
			for (int l = 0; l < lines; l++) {
				size_t base = dir ? (size_t)l : (size_t)l * w, step = dir ? (size_t)w : 1;
				int s[3] = { 0, 0, 0 };
				for (int i = -r; i <= r; i++) {
					uint32_t v = src[base + step * (i < 0 ? 0 : i >= len ? len - 1 : i)];
					s[0] += v >> 16 & 255; s[1] += v >> 8 & 255; s[2] += v & 255;
				}
				for (int i = 0; i < len; i++) {
					dst[base + step * i] = 0xff000000u | (s[0] / n) << 16 | (s[1] / n) << 8 | s[2] / n;
					uint32_t o = src[base + step * (i - r < 0 ? 0 : i - r)], in = src[base + step * (i + r + 1 >= len ? len - 1 : i + r + 1)];
					s[0] += (int)(in >> 16 & 255) - (int)(o >> 16 & 255);
					s[1] += (int)(in >> 8 & 255) - (int)(o >> 8 & 255);
					s[2] += (int)(in & 255) - (int)(o & 255);
				}
			}
		}
	free(t);
}

static void make_wall_small(const uint32_t *pix, int W, int H)
{
	int f = (W < H ? W : H) / 128;
	if (f < 1) f = 1;
	int w = W / f, h = H / f;
	uint32_t *n = realloc(wall_small, (size_t)w * h * 4);
	if (!n) return;
	wall_small = n; wsm_w = w; wsm_h = h;
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t r = 0, g = 0, b = 0;
			for (int j = 0; j < f; j++) {
				const uint32_t *row = pix + (size_t)(y * f + j) * W + x * f;
				for (int i = 0; i < f; i++) { r += row[i] >> 16 & 255; g += row[i] >> 8 & 255; b += row[i] & 255; }
			}
			uint32_t k = f * f;
			n[y * w + x] = 0xff000000u | (r / k) << 16 | (g / k) << 8 | b / k;
		}
	blur_rgb(n, w, h, 4);
	uint64_t sum = 0;                                    /* mean luminance -> text colour on the wallpaper */
	for (int i = 0; i < w * h; i++) sum += ((n[i] >> 16 & 255) * 3 + (n[i] >> 8 & 255) * 6 + (n[i] & 255)) / 10;
	int wl = sum / (uint64_t)(w * h) > 150;
	if (wl != TH.wlight) TH.wlight = wl;
	m3_update(1);                                        /* dynamic colour from this wallpaper */
	dirty_all = 1;
}

static void wall_release(void *d, struct wl_buffer *b) { (void)d; wl_buffer_destroy(b); }
static const struct wl_buffer_listener wall_l = { wall_release };

static void draw_wallpaper(void)
{
	int W = bg_w * out_scale, H = bg_h * out_scale;
	uint32_t *pix;
	struct wl_buffer *buf;
	if (memfd_buffer("milux-wallpaper", W, H, WL_SHM_FORMAT_XRGB8888, &pix, &buf) < 0) return;
	char p[PATH_MAX];
	long long t0 = now_ms();
	if (!(wall_path(W > H, p, sizeof p) && paint_image(p, pix, W, H))) paint_gradient(pix, W, H);
	make_wall_small(pix, W, H);
	fprintf(stderr, "milux-home: wallpaper %dx%d in %lld ms\n", W, H, now_ms() - t0);
	/* our mapping goes right away; sway keeps its own until the buffer is released and destroyed */
	munmap(pix, (size_t)W * H * 4);
	wl_buffer_add_listener(buf, &wall_l, NULL);
	wl_surface_set_buffer_scale(bg_surf, out_scale);
	wl_surface_attach(bg_surf, buf, 0, 0);
	wl_surface_damage_buffer(bg_surf, 0, 0, W, H);
	wl_surface_commit(bg_surf);
	bg_dirty = 0;
}

/* ================= motion ================= */
/* Material 3 easing: cubic-bezier(x1, y1, x2, y2) evaluated at time fraction t (x solved by bisection). Every
 * MiLux animation is paced by frame callbacks and starts its clock with its first real frame. */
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
#define EZ_DECEL(t)  bezier(0.05f, 0.7f, 0.1f, 1.0f, t)    /* emphasized decelerate: things entering */
#define EZ_ACCEL(t)  bezier(0.3f, 0.0f, 0.8f, 0.15f, t)    /* emphasized accelerate: things leaving */
#define EZ_STD(t)    bezier(0.2f, 0.0f, 0.0f, 1.0f, t)     /* standard: small moves */
/* critically damped spring toward 0: x0 the start offset, v0 its velocity (px/ms), after tt ms */
#define SPRING_W 0.026f                                    /* ~250 ms to settle */
static float spring(float x0, float v0, float tt) { return (x0 + (v0 + SPRING_W * x0) * tt) * expf(-SPRING_W * tt); }

/* ================= app-open animation ================= */
/* A sub-surface of the home surface, so it is stacked below windows and Sxmo's bar: a rounded rect in a dark
 * tint of the app's icon colour grows from the tapped icon to the whole screen (LA_GROW ms, eased, paced by
 * frame callbacks) while the icon scales up and fades. It then stays as a solid colour (a 1x1 buffer stretched
 * by wp_viewporter) until the app's window maps on top of it, and fades out after LA_HOLD ms if the app is
 * slow. MiLux: the icon stays (the launch screen), and the hold ends when sway reports the app's window (a
 * window "new" or "focus" event on a sway IPC subscription opened for the launch), so a slow app (Firefox, GTK
 * apps: 3-6 s on the Mi Pad 1) never shows the home screen again before its window; LA_HOLD is only the limit
 * for an app that never opens a window. Frames are rendered at scale 1 into throwaway buffers (at most 3 MB, released by sway right after the
 * upload); the surface is destroyed at the end, nothing stays allocated. */
#define C_LA 0x18191f                    /* the tint is 35 % icon colour, 65 % this */
#define LA_GROW (280 * slow)
#define LA_HOLD (10000 * slow)
#define LA_FADE (200 * slow)
static struct {
	struct wl_surface *s;
	struct wl_subsurface *sub;
	struct wp_viewport *vp;
	int on, frame_pending, held, frames, missed, isz;
	int ipc;                                     /* sway IPC subscription (window events), -1: none */
	char ib[8192]; int ibn;                      /* its unread input */
	long long t0, frame_at, arrived;
	rect from;                                   /* logical px, relative to the home surface */
	uint32_t col;
	uint32_t *ic;                                /* copy of the icon (icon_px square) */
} LA;

static void la_ipc_close(void)
{
	if (LA.ipc >= 0) close(LA.ipc);
	LA.ipc = -1; LA.ibn = 0;
}

/* subscribe to sway's window events: the launch screen ends when the app's window arrives */
static void la_ipc_open(void)
{
	const char *sock = getenv("SWAYSOCK");
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	la_ipc_close();
	if (!sock || !*sock || strlen(sock) >= sizeof sa.sun_path) return;
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return;
	static const char pl[] = "[\"window\"]";
	char msg[14 + sizeof pl];
	uint32_t v[2] = { sizeof pl - 1, 2 };                 /* payload length, SUBSCRIBE */
	memcpy(msg, "i3-ipc", 6); memcpy(msg + 6, v, 8); memcpy(msg + 14, pl, sizeof pl - 1);
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || write(fd, msg, 14 + sizeof pl - 1) != (ssize_t)(14 + sizeof pl - 1)) {
		close(fd); return;
	}
	fcntl(fd, F_SETFL, O_NONBLOCK);
	LA.ipc = fd; LA.ibn = 0;
}

/* read what sway sent: a window "new" or "focus" event means the app is there */
static void la_ipc_read(void)
{
	for (;;) {
		ssize_t r = read(LA.ipc, LA.ib + LA.ibn, sizeof LA.ib - 1 - LA.ibn);
		if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { la_ipc_close(); return; }
		if (r < 0) break;
		LA.ibn += r;
		while (LA.ibn >= 14) {                             /* whole messages: header + payload */
			uint32_t v[2];
			memcpy(v, LA.ib + 6, 8);
			if (memcmp(LA.ib, "i3-ipc", 6) || v[0] > sizeof LA.ib - 15) { la_ipc_close(); return; }
			if (LA.ibn < 14 + (int)v[0]) break;
			char c = LA.ib[14 + v[0]];
			LA.ib[14 + v[0]] = 0;
			const char *pj = LA.ib + 14;
			if ((v[1] & 0x80000000u) && (strstr(pj, "\"change\": \"new\"") || strstr(pj, "\"change\":\"new\"") ||
			    strstr(pj, "\"change\": \"focus\"") || strstr(pj, "\"change\":\"focus\"")) && !LA.arrived)
				LA.arrived = now_ms();
			LA.ib[14 + v[0]] = c;
			memmove(LA.ib, LA.ib + 14 + v[0], LA.ibn - 14 - v[0]);
			LA.ibn -= 14 + v[0];
		}
		if (LA.ibn >= (int)sizeof LA.ib - 1) LA.ibn = 0;    /* an oversized message: drop it */
	}
}

static void la_stop(void)
{
	if (debug && LA.on) fprintf(stderr, "milux-home: launch animation: %d frames\n", LA.frames);
	if (LA.vp) wp_viewport_destroy(LA.vp);
	if (LA.sub) wl_subsurface_destroy(LA.sub);
	if (LA.s) wl_surface_destroy(LA.s);
	free(LA.ic);
	la_ipc_close();
	memset(&LA, 0, sizeof LA);
	LA.ipc = -1;
	if (ui_surf) wl_surface_commit(ui_surf);
}

static void la_buf_release(void *d, struct wl_buffer *b) { (void)d; wl_buffer_destroy(b); }
static const struct wl_buffer_listener la_buf_l = { la_buf_release };
static void la_frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); LA.frame_pending = LA.missed = 0; }
static const struct wl_callback_listener la_frame_l = { la_frame_done };

/* r: the icon box in buffer px */
static void la_start(const app *a, rect r)
{
	if (!subcomp || !vporter || !ui_surf || !a->ic) return;
	if (LA.on) la_stop();
	size_t n = (size_t)icon_px * icon_px;
	if (!(LA.ic = malloc(n * 4))) return;
	memcpy(LA.ic, a->ic, n * 4);
	uint64_t sr = 0, sg = 0, sb = 0, sa = 0;            /* average icon colour */
	for (size_t i = 0; i < n; i++) { uint32_t p = LA.ic[i]; sr += p >> 16 & 255; sg += p >> 8 & 255; sb += p & 255; sa += p >> 24; }
	uint32_t ar = sa ? sr * 255 / sa : 40, ag = sa ? sg * 255 / sa : 40, ab = sa ? sb * 255 / sa : 40;
	LA.col = (ar * 35 + (C_LA >> 16 & 255) * 65) / 100 << 16 | (ag * 35 + (C_LA >> 8 & 255) * 65) / 100 << 8 |
		(ab * 35 + (C_LA & 255) * 65) / 100;
	LA.s = wl_compositor_create_surface(comp);
	struct wl_region *empty = wl_compositor_create_region(comp);
	wl_surface_set_input_region(LA.s, empty);
	wl_region_destroy(empty);
	LA.sub = wl_subcompositor_get_subsurface(subcomp, LA.s, ui_surf);
	LA.vp = wp_viewporter_get_viewport(vporter, LA.s);
	wl_subsurface_place_above(LA.sub, ui_surf);
	LA.from = (rect){ r.x / S, r.y / S, r.w / S, r.h / S };
	LA.isz = icon_px / S;
	LA.on = 1;
	LA.t0 = now_ms();
	la_ipc_open();
}

static void la_frame(void)
{
	long long t = now_ms() - LA.t0;
	if (t >= LA_GROW + LA_HOLD + LA_FADE || ui_w <= 0 || ui_h <= 0) { la_stop(); return; }
	if (LA.held && t < LA_GROW + LA_HOLD) return;      /* holding: nothing to draw */
	uint32_t *px;
	struct wl_buffer *b;
	int bw = 1, bh = 1, x = 0, y = 0, dw = ui_w, dh = ui_h;
	if (t < LA_GROW) {
		float k = EZ_DECEL(t / (float)LA_GROW);
		rect f = LA.from;
		x = (int)(f.x * (1 - k) + 0.5f); y = (int)(f.y * (1 - k) + 0.5f);
		bw = dw = (int)(f.w + (ui_w - f.w) * k + 0.5f); bh = dh = (int)(f.h + (ui_h - f.h) * k + 0.5f);
		if (memfd_buffer("milux-launch", bw, bh, WL_SHM_FORMAT_ARGB8888, &px, &b) < 0) { la_stop(); return; }
		uint32_t *sv = cv; int sw = cvw, sh = cvh, a0 = cx0, b0 = cy0, c0 = cx1, d0 = cy1;
		target(px, bw, bh);
		int r0 = (f.w < f.h ? f.w : f.h) * 23 / 100;
		round_rect(0, 0, bw, bh, (int)((r0 > 20 ? 20 : r0) * (1 - k * k)), LA.col, 255);
		int is = (int)(LA.isz * (1 + 0.6f * k)), ia = 255;     /* the icon stays: the launch screen */
		blit_scaled_pm(LA.ic, icon_px, icon_px, (bw - is) / 2, (bh - is) / 2, is, is, ia);
		cv = sv; cvw = sw; cvh = sh; cx0 = a0; cy0 = b0; cx1 = c0; cy1 = d0;
	} else if (t < LA_GROW + LA_HOLD) {                 /* the launch screen: drawn once, then held */
		dw = bw = ui_w; dh = bh = ui_h;
		if (memfd_buffer("milux-launch", bw, bh, WL_SHM_FORMAT_ARGB8888, &px, &b) < 0) { la_stop(); return; }
		uint32_t *sv = cv; int sw = cvw, sh = cvh, a0 = cx0, b0 = cy0, c0 = cx1, d0 = cy1;
		target(px, bw, bh);
		fill_rect(0, 0, bw, bh, LA.col, 255);
		int is = (int)(LA.isz * 1.6f);
		blit_scaled_pm(LA.ic, icon_px, icon_px, (bw - is) / 2, (bh - is) / 2, is, is, 255);
		cv = sv; cvw = sw; cvh = sh; cx0 = a0; cy0 = b0; cx1 = c0; cy1 = d0;
		LA.held = 1;
	} else {
		int a = 255;
		if (t >= LA_GROW + LA_HOLD) a = (int)(255 * (1 - (t - LA_GROW - LA_HOLD) / (float)LA_FADE));
		if (a < 0) a = 0;
		if (memfd_buffer("milux-launch", 1, 1, WL_SHM_FORMAT_ARGB8888, &px, &b) < 0) { la_stop(); return; }
		*px = (uint32_t)a << 24 | mul8(LA.col >> 16 & 255, a) << 16 | mul8(LA.col >> 8 & 255, a) << 8 | mul8(LA.col & 255, a);
		LA.held = 0;
	}
	munmap(px, (size_t)bw * bh * 4);
	wl_buffer_add_listener(b, &la_buf_l, NULL);
	wp_viewport_set_destination(LA.vp, dw, dh);
	wl_subsurface_set_position(LA.sub, x, y);
	wl_surface_attach(LA.s, b, 0, 0);
	wl_surface_damage_buffer(LA.s, 0, 0, bw, bh);
	if (!LA.held) {
		struct wl_callback *cb = wl_surface_frame(LA.s);
		wl_callback_add_listener(cb, &la_frame_l, NULL);
		LA.frame_pending = 1;
		LA.frame_at = now_ms();
		LA.frames++;
	}
	wl_surface_commit(LA.s);
	wl_surface_commit(ui_surf);                        /* applies the synchronised sub-surface state */
}

static int la_timeout(void)          /* ms until the animation needs the loop again, -1 = idle */
{
	if (!LA.on) return -1;
	if (LA.arrived) { long long w = LA.arrived + 120 - now_ms(); return w > 0 ? (int)w : 0; }
	if (LA.held) { long long w = LA.t0 + LA_GROW + LA_HOLD - now_ms(); return w > 0 ? (int)w : 0; }
	if (!LA.frame_pending) return 0;
	long long w = LA.frame_at + 40 - now_ms();
	return w > 0 ? (int)w : 0;
}

/* sway sends no frame callbacks to a surface it does not show: when they stop coming, the app's window
 * covers the animation, which then has nothing left to do */
static void la_tick(void)
{
	if (!LA.on) return;
	if (LA.arrived && now_ms() - LA.arrived >= 120) { la_stop(); return; }    /* its first frame is up */
	if (LA.frame_pending && now_ms() - LA.frame_at >= 40) {
		LA.frame_pending = 0;
		if (++LA.missed >= 3) { la_stop(); return; }
	}
	if (!LA.frame_pending) la_frame();
}

/* ================= rotation cover ================= */
/* sxmo_autorotate.sh runs sxmo_rotate.sh through PATH, where our wrapper (ui/sxmo) comes first: it asks for this
 * cover (`milux-home --rotate-cover rotleft`), waits for $XDG_RUNTIME_DIR/milux-rotate-ready (at most 250 ms) and
 * turns the output. The cover is a full-screen overlay (input passes through) showing one capture of the screen,
 * taken before the turn and kept at a quarter of the panel's resolution (~0.8 MB; the full capture is freed at
 * once). When the output has turned, the picture turns with it, from where it physically was to upright, shrinking
 * to fit the new shape (RC_TURN ms, M3 emphasized decelerate), drawn on the CPU at that size and scaled up by the
 * compositor (~1 ms a frame). It stays while the apps re-lay out (at most RC_MAX ms in all) and fades out through
 * the alpha modifier (RC_OUT ms); then everything is freed. Pictures are in panel coordinates: wl_surface's buffer
 * transform follows the output's. The wrapper is told to turn only once the compositor has shown the picture (its
 * first frame callback), and when the output has turned, the new size and the picture for it go in one commit (the
 * old buffer stretched to the new size would show for a frame). Without a capture (no screencopy; it fails, as it
 * does at once while the panel is powered off: sway 1.12 disables the output, wlroots refuses; or it is late)
 * there is no cover at all: a flat colour fade over the turn looked worse than the turn itself. */
#define RC_TURN 380
#define RC_OUT 220
#define RC_MAX 2200
#define RC_DIV 4
static int out_transform;
static struct zwlr_screencopy_manager_v1 *scm;   /* bound in registry_global; also used by recents.c */
static struct wp_alpha_modifier_v1 *amod;
static struct {
	struct wl_surface *s;
	struct zwlr_layer_surface_v1 *ls;
	struct wp_viewport *vp;
	struct wp_alpha_modifier_surface_v1 *am;
	struct wl_buffer *b;
	struct zwlr_screencopy_frame_v1 *cf;     /* the capture */
	struct wl_buffer *cb;
	uint32_t *cpix, *snap;                   /* full capture (briefly), the quarter-size picture */
	size_t csize;
	int cw, ch, cstride, cfmt, chave, cyinv, sw, sh;
	int on, phase, w, h, w0, h0, frame_pending, from, to, frames, ready;
	long long t0, pt0, frame_at, turned_at, anim0;
} RC;

static void rc_ready_flag(void)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-rotate-ready", rd ? rd : "/tmp");
	int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	if (fd >= 0) close(fd);
	RC.ready = 1;
}

static void rc_cap_free(void)
{
	if (RC.cf) zwlr_screencopy_frame_v1_destroy(RC.cf);
	if (RC.cb) wl_buffer_destroy(RC.cb);
	if (RC.cpix) munmap(RC.cpix, RC.csize);
	RC.cf = NULL; RC.cb = NULL; RC.cpix = NULL;
}

static void rc_stop(void)
{
	rc_cap_free();
	if (RC.am) wp_alpha_modifier_surface_v1_destroy(RC.am);
	if (RC.vp) wp_viewport_destroy(RC.vp);
	if (RC.ls) zwlr_layer_surface_v1_destroy(RC.ls);
	if (RC.s) wl_surface_destroy(RC.s);
	if (RC.b) wl_buffer_destroy(RC.b);
	free(RC.snap);
	if (debug && RC.on && RC.snap) fprintf(stderr, "milux-home: rotation cover: %d frames, %lld ms, turned after %lld ms, turn began %lld ms later\n",
		RC.frames, now_ms() - RC.t0, RC.turned_at ? RC.turned_at - RC.t0 : -1, RC.anim0 && RC.turned_at ? RC.anim0 - RC.turned_at : -1);
	if (!RC.ready && RC.on) rc_ready_flag();
	memset(&RC, 0, sizeof RC);
}
static void rc_frame(void);
static void rc_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	int resized = RC.w0 && ((int)w != RC.w || (int)h != RC.h);
	RC.w = w; RC.h = h;
	if (!RC.w0) { RC.w0 = w; RC.h0 = h; }
	if (RC.vp) wp_viewport_set_destination(RC.vp, w, h);
	if (resized && RC.snap && RC.phase == 1) {         /* the output turned: new size + its picture, one commit */
		if (!RC.turned_at) RC.turned_at = now_ms();
		rc_frame();
		return;
	}
	wl_surface_commit(RC.s);
}
static void rc_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; rc_stop(); }
static const struct zwlr_layer_surface_v1_listener rc_ls_l = { rc_configure, rc_closed };
static void rc_frame_done(void *d, struct wl_callback *cb, uint32_t t)
{
	(void)d; (void)t;
	wl_callback_destroy(cb);
	RC.frame_pending = 0;
	if (!RC.ready && RC.snap) {                          /* the picture is on screen: the output may turn now */
		if (debug) fprintf(stderr, "milux-home: rotation cover: shown after %lld ms\n", now_ms() - RC.t0);
		rc_ready_flag();
	}
}
static const struct wl_callback_listener rc_frame_l = { rc_frame_done };

/* ---- the capture: full panel resolution in, a quarter-size picture out ---- */
static void rc_go_flat(void)                             /* no picture: no cover (and the wrapper turns at once) */
{
	if (debug) fprintf(stderr, "milux-home: rotation cover: none (scm %d, have %d, buffer %d, %lld ms)\n", !!scm, RC.chave, !!RC.cb, now_ms() - RC.t0);
	rc_stop();
}
static void rc_cap_copy(void)
{
	RC.csize = (size_t)RC.cstride * RC.ch;
	int fd = memfd_create("milux-rotate-capture", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, RC.csize) < 0) { if (fd >= 0) close(fd); rc_go_flat(); return; }
	RC.cpix = mmap(NULL, RC.csize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (RC.cpix == MAP_FAILED) { RC.cpix = NULL; close(fd); rc_go_flat(); return; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, RC.csize);
	RC.cb = wl_shm_pool_create_buffer(pool, 0, RC.cw, RC.ch, RC.cstride, RC.cfmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	zwlr_screencopy_frame_v1_copy(RC.cf, RC.cb);
}
static void rc_c_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride)
{
	(void)d; (void)f;
	if (debug) fprintf(stderr, "milux-home: rotation cover: capture offers %.4s %ux%u\n", (char *)&fmt, w, h);
	if (RC.chave || (fmt != WL_SHM_FORMAT_XRGB8888 && fmt != WL_SHM_FORMAT_ARGB8888 &&
		fmt != WL_SHM_FORMAT_XBGR8888 && fmt != WL_SHM_FORMAT_ABGR8888)) return;
	RC.cfmt = fmt; RC.cw = w; RC.ch = h; RC.cstride = stride; RC.chave = 1;
	if (zwlr_screencopy_manager_v1_get_version(scm) < 3) rc_cap_copy();
}
static void rc_c_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl) { (void)d; (void)f; RC.cyinv = fl & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT; }
static void rc_c_failed(void *d, struct zwlr_screencopy_frame_v1 *f) { (void)d; (void)f; if (debug) fprintf(stderr, "milux-home: rotation cover: capture failed\n"); if (RC.on) rc_go_flat(); }
static void rc_c_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)d; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void rc_c_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h) { (void)d; (void)f; (void)fmt; (void)w; (void)h; }
static void rc_c_bdone(void *d, struct zwlr_screencopy_frame_v1 *f) { (void)d; (void)f; if (!RC.chave) rc_go_flat(); else if (!RC.cb) rc_cap_copy(); }
static void rc_c_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c)
{
	(void)d; (void)f; (void)a; (void)b; (void)c;
	if (!RC.on) return;
	int sw = RC.cw / RC_DIV, sh = RC.ch / RC_DIV, st = RC.cstride / 4;
	RC.snap = malloc((size_t)sw * sh * 4);
	if (!RC.snap) { rc_go_flat(); return; }
	for (int y = 0; y < sh; y++) {                       /* 2x2 of each 4x4 block: cheap and smooth enough */
		int sy = y * RC_DIV + 1, sy0 = RC.cyinv ? RC.ch - 1 - sy : sy, sy1 = RC.cyinv ? sy0 - 1 : sy0 + 1;
		const uint32_t *r0 = RC.cpix + (size_t)sy0 * st, *r1 = RC.cpix + (size_t)sy1 * st;
		uint32_t *o = RC.snap + (size_t)y * sw;
		for (int x = 0; x < sw; x++) {
			int sx = x * RC_DIV + 1;
			uint32_t p0 = r0[sx], p1 = r0[sx + 1], p2 = r1[sx], p3 = r1[sx + 1];
			uint32_t rb = ((p0 & 0xff00ff) + (p1 & 0xff00ff) + (p2 & 0xff00ff) + (p3 & 0xff00ff)) >> 2 & 0xff00ff;
			uint32_t g = ((p0 & 0xff00) + (p1 & 0xff00) + (p2 & 0xff00) + (p3 & 0xff00)) >> 2 & 0xff00;
			o[x] = 0xff000000u | rb | g;
		}
		if (RC.cfmt == WL_SHM_FORMAT_XBGR8888 || RC.cfmt == WL_SHM_FORMAT_ABGR8888)   /* R and B swapped */
			for (int x = 0; x < sw; x++) { uint32_t q = o[x]; o[x] = (q & 0xff00ff00u) | (q >> 16 & 0xff) | (q & 0xff) << 16; }
	}
	RC.sw = sw; RC.sh = sh;
	rc_cap_free();                                       /* the 12 MB capture goes right away */
	if (debug) fprintf(stderr, "milux-home: rotation cover: capture %dx%d in %lld ms\n", RC.cw, RC.ch, now_ms() - RC.t0);
	RC.phase = 1;
	rc_frame();                                          /* the picture, exactly as on screen; ready once shown */
}
static const struct zwlr_screencopy_frame_v1_listener rc_c_l = { rc_c_buffer, rc_c_flags, rc_c_ready, rc_c_failed, rc_c_damage, rc_c_dmabuf, rc_c_bdone };

static void rc_start(int tr)
{
	char st[32] = "", p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/sxmo.state", rd ? rd : "/tmp");
	read_small(p, st, sizeof st);
	if (debug && getenv("MILUX_RC_FORCE")) st[0] = 0;       /* testing with the screen off */
	if (RC.on || tr == out_transform || !strncmp(st, "screenoff", 9) || !lshell || !vporter) { rc_ready_flag(); return; }
	RC.s = wl_compositor_create_surface(comp);
	struct wl_region *empty = wl_compositor_create_region(comp);
	wl_surface_set_input_region(RC.s, empty);
	wl_region_destroy(empty);
	RC.vp = wp_viewporter_get_viewport(vporter, RC.s);
	RC.am = amod ? wp_alpha_modifier_v1_get_surface(amod, RC.s) : NULL;
	RC.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, RC.s, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-rotate");
	zwlr_layer_surface_v1_set_anchor(RC.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(RC.ls, -1);
	zwlr_layer_surface_v1_add_listener(RC.ls, &rc_ls_l, NULL);
	wl_surface_commit(RC.s);
	RC.on = 1; RC.from = out_transform; RC.to = tr; RC.t0 = now_ms(); RC.pt0 = 0;
	snprintf(p, sizeof p, "%s/milux-rotate-ready", rd ? rd : "/tmp");
	unlink(p);                                           /* the wrapper waits for it */
	if (scm && output && shm && wl_proxy_get_version((struct wl_proxy *)comp) >= 2 && (RC.cf = zwlr_screencopy_manager_v1_capture_output(scm, 0, output))) {
		zwlr_screencopy_frame_v1_add_listener(RC.cf, &rc_c_l, NULL);
		RC.phase = 0;                                    /* capturing: nothing shown yet */
	} else rc_go_flat();
}

/* wl_output transform -> how far (degrees, clockwise on the panel) upright content is turned */
static int rc_deg(int tr) { return (tr & 3) * 90; }

static struct wl_buffer *rc_draw_turned(float ang, float sc, float alpha_unused)
{
	(void)alpha_unused;
	int W = RC.sw, H = RC.sh;
	uint32_t *px;
	struct wl_buffer *b;
	if (memfd_buffer("milux-rotate", W, H, WL_SHM_FORMAT_XRGB8888, &px, &b) < 0) return NULL;
	/* destination pixel d -> source: rotate by -ang about the centre, divide by the scale (16.16 fixed point) */
	float cs = cosf(ang) / sc, sn = sinf(ang) / sc, cx = W * 0.5f, cy = H * 0.5f;
	int32_t dxx = (int32_t)(cs * 65536), dxy = (int32_t)(-sn * 65536), dyx = (int32_t)(sn * 65536), dyy = (int32_t)(cs * 65536);
	for (int y = 0; y < H; y++) {
		float fy = y + 0.5f - cy, fx = 0.5f - cx;
		int32_t u = (int32_t)((cs * fx + sn * fy + cx) * 65536), v = (int32_t)((-sn * fx + cs * fy + cy) * 65536);
		uint32_t *o = px + (size_t)y * W;
		for (int x = 0; x < W; x++, u += dxx, v += dxy) {
			int su = u >> 16, sv = v >> 16;
			o[x] = (unsigned)su < (unsigned)W && (unsigned)sv < (unsigned)H ? RC.snap[(size_t)sv * W + su] : 0xff000000u;
		}
		(void)dyx; (void)dyy;
	}
	munmap(px, (size_t)W * H * 4);
	return b;
}

static void rc_commit(struct wl_buffer *b, int bw, int bh, int tr, long long t)
{
	struct wl_buffer *old = RC.b;
	RC.b = b;
	wl_surface_set_buffer_transform(RC.s, tr);
	wl_surface_attach(RC.s, b, 0, 0);
	wl_surface_damage_buffer(RC.s, 0, 0, bw, bh);
	struct wl_callback *cb = wl_surface_frame(RC.s);
	wl_callback_add_listener(cb, &rc_frame_l, NULL);
	RC.frame_pending = 1; RC.frame_at = t; RC.frames++;
	wl_surface_commit(RC.s);
	if (old) wl_buffer_destroy(old);
}

/* the transform to draw for: the output's, or, when its new geometry has not come yet but the overlay already has
 * the turned size, the one asked for */
static int rc_tr(void)
{
	int odd = (RC.w > RC.h) != (RC.sw > RC.sh);
	return (out_transform & 1) == odd ? out_transform : RC.to;
}

static void rc_frame(void)
{
	long long t = now_ms();
	if (!RC.w || RC.phase == 0 || !RC.snap) return;     /* not configured yet, or still capturing */
	int tr = rc_tr();
	if (RC.phase == 1) {                                 /* before and around the turn: the picture where it was */
		/* start once the overlay has its new size (a quarter turn swaps it; at most 100 ms of waiting) */
		int sized = !((RC.from ^ tr) & 1) || (RC.w == RC.h0 && RC.h == RC.w0) || t - RC.turned_at > 100;
		if (RC.turned_at && !RC.anim0) { if (!sized) return; RC.anim0 = t; }
		float ang = 0, sc = 1;
		if (RC.anim0) {
			float k = (t - RC.anim0) / (float)(RC_TURN * slow);
			if (k >= 1) { k = 1; RC.phase = 2; }
			int d = rc_deg(RC.from) - rc_deg(tr);
			d = ((d % 360) + 540) % 360 - 180;           /* shortest way, 180 stays 180 */
			if (d == -180) d = 180;
			float e = EZ_DECEL(k), fit = (d == 90 || d == -90) ? (float)(RC.sw < RC.sh ? RC.sw : RC.sh) / (RC.sw > RC.sh ? RC.sw : RC.sh) : 1;
			ang = d * (float)M_PI / 180 * e;
			sc = 1 + (fit - 1) * e;
		}
		struct wl_buffer *b = rc_draw_turned(ang, sc, 1);
		if (b) rc_commit(b, RC.sw, RC.sh, tr, t);
		return;
	}
	if (RC.phase == 2) {                                 /* turned: wait for the apps (and our home) to redraw */
		int done = t - RC.anim0 > RC_TURN * slow + 60 && !bg_dirty && !dirty_all && !busy;
		if (!done && t - RC.t0 < RC_MAX) return;
		RC.phase = 3; RC.pt0 = t - 16;
		if (!RC.am) rc_stop();
		return;
	}
	float k = (t - RC.pt0) / (float)(RC_OUT * slow);
	if (k >= 1) { rc_stop(); return; }
	wp_alpha_modifier_surface_v1_set_multiplier(RC.am, (uint32_t)((1 - EZ_STD(k)) * 4294967295.0));
	struct wl_callback *cb = wl_surface_frame(RC.s);
	wl_callback_add_listener(cb, &rc_frame_l, NULL);
	RC.frame_pending = 1; RC.frame_at = t; RC.frames++;
	wl_surface_commit(RC.s);
}

static int rc_timeout(void)
{
	if (!RC.on) return -1;
	if (RC.phase == 0 || RC.phase == 2) return 16;
	if (RC.phase == 1 && !RC.turned_at && RC.frames) return 50;     /* waiting for the turn (an event) */
	return RC.frame_pending ? 40 : 0;
}

static void rc_tick(void)
{
	if (!RC.on) return;
	long long t = now_ms();
	if (RC.phase == 0 && t - RC.t0 > 200) { if (debug) fprintf(stderr, "milux-home: rotation cover: capture late\n"); rc_go_flat(); return; }
	if (RC.frame_pending && t - RC.frame_at > 40) RC.frame_pending = 0;
	/* the picture was committed but no frame callback came (seen once on the tablet): let the output turn anyway,
	 * rather than have the wrapper wait out its 230 ms */
	if (!RC.ready && RC.frames && t - RC.frame_at > 40) { if (debug) fprintf(stderr, "milux-home: rotation cover: no frame callback, ready anyway\n"); rc_ready_flag(); }
	/* the output turned: show the picture with the new buffer transform at once (it stays physically in place) */
	if (RC.phase == 1 && RC.turned_at && !RC.anim0) RC.frame_pending = 0;
	/* before the turn the picture stands still: one commit is enough (re-drawing it would only cost frames) */
	if (RC.phase == 1 && !RC.turned_at && RC.frames) {
		if (t - RC.t0 > RC_MAX && RC.am) { RC.phase = 3; RC.pt0 = t - 16; }   /* it never turned: fade away */
		else if (t - RC.t0 > RC_MAX) rc_stop();
		return;
	}
	if (!RC.frame_pending || RC.phase == 2) rc_frame();
}

static void cancel(void);
static int rv_key(uint32_t key);
static int mn_key(uint32_t key);
#include "quick.c"
#include "osd.c"
#include "recents.c"
#include "menu.c"
#include "gesture.c"
#include "barclock.c"

/* ================= input ================= */
static float down_x, down_y, last_x, last_y;
static double down_scroll;
static long long last_t;

/* Launching needs a clean tap: down and up on the same target, less than TAP_SLOP of movement, shorter than
 * TAP_MS, one finger only, the layout (and the app list) unchanged in between, not within QUIET_MS after the
 * quick panel closed or the screen rotated, not while the layout is being redone, and not within
 * LAUNCH_GAP of the previous launch. Every launch, and every refused tap on a target, is logged on stderr
 * (the superd log) with the position, duration, movement and the touch event's age. */
#define TAP_SLOP (12.0f * S)
#define TAP_MS 500
#define LAUNCH_GAP 800
static long long down_t, last_launch;
static int down_gen, multi, down_age;
static float moved;
static const char *down_refused;               /* reason known at touch-down (quiet period, layout in flux) */

/* why a finished touch must not launch, NULL for a clean tap */
static const char *tap_refusal(const char *at_down, long long dur, float mv, float slop, int multi_touch, int gen_changed, long long since_launch)
{
	if (at_down) return at_down;
	if (multi_touch) return "a second finger touched";
	if (gen_changed) return "the layout changed during the touch";
	if (mv > slop) return "the finger moved";
	if (dur > TAP_MS) return "held too long";
	if (since_launch < LAUNCH_GAP) return "too soon after the previous launch";
	return NULL;
}

static int hit_grid(int x, int y)
{
	if (x < L.view.x || y < L.view.y || x >= L.view.x + L.view.w || y >= L.view.y + L.view.h) return -1;
	for (int i = 0; i < napps; i++) {
		rect r = cell_rect(i);
		if (x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h) return i;
	}
	return -1;
}

static int hit_dock(int x, int y)
{
	for (int k = 0; k < L.ndk && L.dock.h; k++) {
		rect r = dock_rect(k);
		if (x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h) return k;
	}
	return -1;
}

static int in_pane(int x, int y) { return x >= L.pane.x && y >= L.pane.y && x < L.pane.x + L.pane.w && y < L.pane.y + L.pane.h; }

static void press(float lx, float ly)
{
	ui_hidden = 0;
	float x = lx * S, y = ly * S;
	down = 1; dragging = 0;
	down_x = x; down_y = y; last_x = x; last_y = y; down_scroll = scroll; last_t = down_t = now_ms(); vel = 0;
	down_gen = layout_gen; multi = 0; moved = 0;
	down_refused = down_t < quiet_until ? "just after the quick panel closed or the screen rotated" :
		(ui_w * S != ui_bw || ui_h * S != ui_bh || dirty_all) ? "the layout is being redone" : NULL;
	if (flinging) { flinging = 0; pressed = dock_pressed = -1; return; }   /* a touch just stops the fling */
	pressed = hit_grid((int)x, (int)y);
	dock_pressed = pressed < 0 ? hit_dock((int)x, (int)y) : -1;
	radio_pressed = pressed < 0 && dock_pressed < 0 && in_rect(L.radio, (int)x, (int)y);
	if (radio_pressed) dirty_clock = 1;
	wid_pressed = pressed < 0 && dock_pressed < 0 && !radio_pressed ? hit_widget((int)x, (int)y) : 0;
	if (pressed >= 0 || wid_pressed) dirty_grid = 1;
	if (dock_pressed >= 0) dirty_dock = 1;
}

static void motion(float lx, float ly)
{
	if (!down) return;
	float x = lx * S, y = ly * S;
	long long t = now_ms();
	float mv = hypotf(x - down_x, y - down_y);
	if (mv > moved) moved = mv;
	last_x = x;
	if (!dragging && in_pane((int)down_x, (int)down_y) && fabsf(y - down_y) > 10 * S) {
		dragging = 1;
		if (pressed >= 0) { pressed = -1; }
		wid_pressed = 0;
		dirty_grid = 1;
	}
	if (dragging) {
		float dt = t - last_t;
		if (dt > 0) {
			float v = (last_y - y) / dt;
			vel = dt > 40 ? v : vel * 0.4f + v * 0.6f;
		}
		scroll = down_scroll - (y - down_y);
		if (scroll < 0) scroll = 0;
		if (scroll > L.smax) scroll = L.smax;
		dirty_grid = 1;
	} else if (pressed >= 0 && hit_grid((int)x, (int)y) != pressed) { pressed = -1; dirty_grid = 1; }
	else if (dock_pressed >= 0 && hit_dock((int)x, (int)y) != dock_pressed) { dock_pressed = -1; dirty_dock = 1; }
	else if (radio_pressed && !in_rect(L.radio, (int)x, (int)y)) { radio_pressed = 0; dirty_clock = 1; }
	else if (wid_pressed && hit_widget((int)x, (int)y) != wid_pressed) { wid_pressed = 0; dirty_grid = 1; }
	last_y = y; last_t = t;
}

static void release(void)
{
	if (!down) return;
	down = 0;
	if (dragging) {
		dragging = 0;
		if (now_ms() - last_t > 80) vel = 0;
		if (fabsf(vel) > 0.3f * S && L.smax > 0) { flinging = 1; last_t = now_ms(); }
		dirty_grid = 1;
		return;
	}
	int target_app = pressed >= 0 ? pressed : dock_pressed >= 0 ? L.dk[dock_pressed] : -1, was_dock = pressed >= 0 ? -1 : dock_pressed;
	if (pressed >= 0) dirty_grid = 1;
	if (dock_pressed >= 0) dirty_dock = 1;
	int radio = radio_pressed, wk = wid_pressed;
	if (radio) { radio_pressed = 0; dirty_clock = 1; }
	if (wk) { wid_pressed = 0; dirty_grid = 1; }
	pressed = dock_pressed = -1;
	/* the finger must still be on the target it went down on (the layout may have been redone meanwhile) */
	if (target_app >= 0 && (was_dock >= 0 ? hit_dock((int)last_x, (int)last_y) != was_dock : hit_grid((int)last_x, (int)last_y) != target_app)) target_app = -1;
	if (radio && !in_rect(L.radio, (int)last_x, (int)last_y)) radio = 0;
	if (wk && hit_widget((int)last_x, (int)last_y) != wk) wk = 0;
	app *a = radio ? find_app("mocha-radio.desktop") : wk ? widget_app(wk) : target_app >= 0 && target_app < napps ? &apps[target_app] : NULL;
	if (!a && !radio) return;
	long long t = now_ms();
	const char *why = tap_refusal(down_refused, t - down_t, moved, TAP_SLOP, multi, layout_gen != down_gen, t - last_launch);
	const char *name = a ? a->id : "mocha-radio";
	const char *from = radio ? "radio card" : wk ? "widget" : was_dock >= 0 ? "dock" : "grid";
	if (why) {
		fprintf(stderr, "milux-home: tap on %s (%s) ignored: %s [%.0f,%.0f -> %.0f,%.0f, %lld ms, moved %.0f px, event age %d ms]\n",
			name, from, why, down_x / S, down_y / S, last_x / S, last_y / S, t - down_t, moved / S, down_age);
		return;
	}
	fprintf(stderr, "milux-home: launch %s (%s) [%.0f,%.0f -> %.0f,%.0f, %lld ms, moved %.0f px, event age %d ms]\n",
		name, from, down_x / S, down_y / S, last_x / S, last_y / S, t - down_t, moved / S, down_age);
	last_launch = t;
	if (radio && !a) { launch_boost(); q_run_sway("mocha-radio"); return; }
	if (q_dryrun) fprintf(stderr, "milux-home: would launch %s\n", a->path);
	else launch_app(a);
	if (radio) { la_start(a, L.radio); return; }
	if (wk) { la_start(a, wscroll(wk == 1 ? L.wx : wk == 2 ? L.wc : L.wd)); return; }
	rect ib = was_dock >= 0 ? (rect){ dock_rect(was_dock).x + (L.dcell - icon_px) / 2, dock_rect(was_dock).y + (L.dockbar.h - icon_px) / 2,
		icon_px, icon_px } : card_icon(cell_rect(target_app));
	la_start(a, ib);
	if (!LA.on) { flash = target_app; flash_until = now_ms() + 350; }   /* no animation possible: flash the tile */
	recent_push(a->id);                  /* after the animation's start: the dock may change */
	dock_build();
	dirty_grid = dirty_dock = 1;
}

static void cancel(void) { down = dragging = 0; pressed = dock_pressed = -1; if (radio_pressed) dirty_clock = 1; radio_pressed = wid_pressed = 0; dirty_grid = dirty_dock = 1; }

static void fling_step(void)
{
	long long t = now_ms();
	float dt = t - last_t;
	last_t = t;
	if (dt > 50) dt = 50;
	scroll += vel * dt;
	vel *= expf(-dt / 325.0f);
	if (scroll <= 0) { scroll = 0; vel = 0; }
	if (scroll >= L.smax) { scroll = L.smax; vel = 0; }
	if (fabsf(vel) < 0.02f * S) { vel = 0; flinging = 0; }
	dirty_grid = 1;
}

static int touch_id = -1, touch_q;       /* touch_q: 1 the quick settings panel, 2 the pull-down strip, 3 Recents, 4 the bottom-edge gesture, 5 a menu */
static void t_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)serial;
	if (touch_id >= 0) {                 /* a second finger: a gesture, never a tap */
		if (touch_q == 2) pull_cancel();
		if (touch_q == 3) rv_cancel();
		if (touch_q == 4) g_cancel();
		if (touch_q == 5) mn_cancel();
		if (!touch_q && down && !multi) { multi = 1; if (pressed >= 0) dirty_grid = 1; if (dock_pressed >= 0) dirty_dock = 1; pressed = dock_pressed = -1; }
		return;
	}
	if (mn_owns(s)) { touch_id = id; touch_q = 5; mn_press(wl_fixed_to_double(x), wl_fixed_to_double(y)); return; }
	if (g_owns(s)) { touch_id = id; touch_q = 4; g_press(wl_fixed_to_double(y)); return; }
	if (rv_owns(s)) { touch_id = id; touch_q = 3; rv_press(wl_fixed_to_double(x), wl_fixed_to_double(y)); return; }
	if (pull_owns(s)) { touch_id = id; touch_q = 2; pull_press(wl_fixed_to_double(y)); return; }
	if (q_owns(s)) { touch_id = id; touch_q = 1; q_press(s, wl_fixed_to_double(x), wl_fixed_to_double(y)); return; }
	if (s != ui_surf) return;
	touch_id = id; touch_q = 0;
	press(wl_fixed_to_double(x), wl_fixed_to_double(y));
	down_age = (int)((uint32_t)now_ms() - time);         /* compositor ms on CLOCK_MONOTONIC: how late it came */
}
static void t_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id)
{
	(void)d; (void)t; (void)serial; (void)time;
	if (id != touch_id) return;
	touch_id = -1;
	if (touch_q == 5) mn_release(); else if (touch_q == 4) g_release(); else if (touch_q == 3) rv_release(); else if (touch_q == 2) pull_release(); else if (touch_q) q_release(); else release();
}
static void t_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)time;
	if (id != touch_id) return;
	if (touch_q == 5) mn_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
	else if (touch_q == 4) g_motion(wl_fixed_to_double(y));
	else if (touch_q == 3) rv_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
	else if (touch_q == 2) pull_motion(wl_fixed_to_double(y));
	else if (touch_q) q_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
	else motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void t_frame(void *d, struct wl_touch *t) { (void)d; (void)t; }
static void t_cancel(void *d, struct wl_touch *t) { (void)d; (void)t; touch_id = -1; if (touch_q == 5) mn_cancel(); else if (touch_q == 4) g_cancel(); else if (touch_q == 3) rv_cancel(); else if (touch_q == 2) pull_cancel(); else if (touch_q) q_cancel(); else cancel(); }
static void t_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) { (void)d; (void)t; (void)id; (void)a; (void)b; }
static void t_orient(void *d, struct wl_touch *t, int32_t id, wl_fixed_t o) { (void)d; (void)t; (void)id; (void)o; }
static const struct wl_touch_listener touch_l = { t_down, t_up, t_motion, t_frame, t_cancel, t_shape, t_orient };

static float px_, py_;
static int p_on;
static struct wl_surface *p_surf;
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y)
{ (void)d; (void)p; (void)s; p_surf = sf; p_on = sf == ui_surf; px_ = wl_fixed_to_double(x); py_ = wl_fixed_to_double(y); }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf)
{ (void)d; (void)p; (void)s; (void)sf; p_on = 0; p_surf = NULL; if (down) cancel(); if (Q.down) q_cancel(); if (RV.down) rv_cancel(); if (MN.down) mn_cancel(); }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)p; (void)t; px_ = wl_fixed_to_double(x); py_ = wl_fixed_to_double(y);
	if (mn_owns(p_surf)) mn_motion(px_, py_); else if (rv_owns(p_surf)) rv_motion(px_, py_); else if (q_owns(p_surf)) q_motion(px_, py_); else motion(px_, py_);
}
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t state)
{
	(void)d; (void)p; (void)s; (void)t;
	if (b != 0x110) return;
	if (mn_owns(p_surf)) { if (state) mn_press(px_, py_); else mn_release(); return; }
	if (rv_owns(p_surf)) { if (state) rv_press(px_, py_); else rv_release(); return; }
	if (q_owns(p_surf)) { if (state) q_press(p_surf, px_, py_); else q_release(); return; }
	if (!p_on) return;
	if (state) press(px_, py_); else release();
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v)
{
	(void)d; (void)p; (void)t;
	if (axis != 0) return;
	scroll += wl_fixed_to_double(v) * 3 * S;
	if (scroll < 0) scroll = 0;
	if (scroll > L.smax) scroll = L.smax;
	dirty_grid = 1;
}
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_asrc(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_astop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_adisc(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static const struct wl_pointer_listener pointer_l = { .enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button,
	.axis = p_axis, .frame = p_frame, .axis_source = p_asrc, .axis_stop = p_astop, .axis_discrete = p_adisc };

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) { touch = wl_seat_get_touch(s); wl_touch_add_listener(touch, &touch_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch) { wl_touch_release(touch); touch = NULL; touch_id = -1; cancel(); }
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) { pointer = wl_seat_get_pointer(s); wl_pointer_add_listener(pointer, &pointer_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_POINTER) && pointer) { wl_pointer_release(pointer); pointer = NULL; }
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) { keyboard = wl_seat_get_keyboard(s); wl_keyboard_add_listener(keyboard, &kbd_l, NULL); }
	if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && keyboard) { wl_keyboard_release(keyboard); keyboard = NULL; }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

/* ================= output, layer surfaces, registry ================= */
static void ui_set_scale(void)
{
	int ns = cfg.ui_scale ? cfg.ui_scale : out_scale;
	if (ns != S) {
		S = ns;
		icon_px = 64 * S;
		build_icon_dirs();
		scan_apps();
		dirty_all = 1;
	}
}

static void o_geom(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp, const char *mk, const char *md, int32_t tr)
{
	(void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)mk; (void)md;
	if (tr != out_transform && RC.on && !RC.turned_at) RC.turned_at = now_ms();
	out_transform = tr;
}
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void o_scale(void *d, struct wl_output *o, int32_t f)
{
	(void)d; (void)o;
	if (f < 1) f = 1;
	if (f != out_scale) { out_scale = f; bg_dirty = 1; ui_set_scale(); }
}
static const struct wl_output_listener out_l = { .geometry = o_geom, .mode = o_mode, .done = o_done, .scale = o_scale };

static void ls_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (ls == bg_ls) {
		if ((int)w != bg_w || (int)h != bg_h || !bg_w) { bg_w = w; bg_h = h; bg_dirty = 1; }
	} else {
		if ((int)w != ui_w || (int)h != ui_h) { ui_w = w; ui_h = h; dirty_all = 1; layout_gen++; quiet_until = now_ms() + QUIET_MS; }
	}
}
static void ls_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; quit = 1; exit_code = 1; }
static const struct zwlr_layer_surface_v1_listener ls_l = { ls_configure, ls_closed };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d;
	if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) lshell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, wl_seat_interface.name) && !seat) { seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5); wl_seat_add_listener(seat, &seat_l, NULL); }
	else if (!strcmp(iface, wl_subcompositor_interface.name)) subcomp = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
	else if (!strcmp(iface, wp_viewporter_interface.name)) vporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
	else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) scm = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface, ver < 3 ? ver : 3);
	else if (!strcmp(iface, wp_alpha_modifier_v1_interface.name)) amod = wl_registry_bind(r, name, &wp_alpha_modifier_v1_interface, 1);
	else if (!strcmp(iface, wl_output_interface.name) && !output && ver >= 2) { output = wl_registry_bind(r, name, &wl_output_interface, 2); wl_output_add_listener(output, &out_l, NULL); }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

/* ================= fonts ================= */
/* The font files are mapped read-only; when the UI goes idle their touched pages are dropped from our RSS
 * (MADV_DONTNEED: they come back from the page cache at the next draw), ~0.6 MB with three faces. */
static struct { void *p; size_t n; } fmap[4];

static void fonts_drop(void)
{
	for (int i = 0; i < 4; i++) if (fmap[i].p) madvise(fmap[i].p, fmap[i].n, MADV_DONTNEED);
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
		if (stbtt_InitFont(fi, m, stbtt_GetFontOffsetForIndex(m, 0))) {
			for (int i = 0; i < 4; i++) if (!fmap[i].p) { fmap[i].p = m; fmap[i].n = sb.st_size; break; }
			return 1;
		}
		munmap(m, sb.st_size);
	}
	return 0;
}

/* ================= main ================= */
static void arm_minute(int tfd)
{
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	struct itimerspec its = { { 60, 0 }, { (now.tv_sec / 60 + 1) * 60, 0 } };
	timerfd_settime(tfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL);
}

static void pidfile_path(char *p, size_t n)
{
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, n, "%s/milux-home.pid", rd && *rd ? rd : "/tmp");
}

static int reload_main(void)
{
	char p[PATH_MAX], b[32];
	pidfile_path(p, sizeof p);
	if (read_small(p, b, sizeof b) <= 0 || atoi(b) <= 0) { fprintf(stderr, "milux-home: not running\n"); return 1; }
	if (kill(atoi(b), SIGHUP) < 0) { perror("milux-home: kill"); return 1; }
	return 0;
}

static void add_watches(int ifd)
{
	char p[PATH_MAX];
	const char *xdh = getenv("XDG_DATA_HOME");
	uint32_t m = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE;
	if (xdh && *xdh) snprintf(p, sizeof p, "%s/applications", xdh);
	else snprintf(p, sizeof p, "%s/.local/share/applications", homedir);
	inotify_add_watch(ifd, p, m);
	const char *dd = getenv("XDG_DATA_DIRS");
	if (!dd || !*dd) dd = "/usr/local/share:/usr/share";
	while (*dd) {
		size_t n = strcspn(dd, ":");
		if (n) { snprintf(p, sizeof p, "%.*s/applications", (int)n, dd); inotify_add_watch(ifd, p, m); }
		dd += n + (dd[n] ? 1 : 0);
	}
}

/* debug: render the home screen offscreen (any size/orientation) into a PPM, no compositor needed */
static int snapshot_main(const char *size, const char *out, float sc)
{
	if (sscanf(size, "%dx%d", &ui_w, &ui_h) != 2 || ui_w < 100 || ui_h < 100) return 2;
	S = cfg.ui_scale ? cfg.ui_scale : 1;
	icon_px = 64 * S;
	have_rsvg = 0;
	build_icon_dirs();
	scan_apps();
	ui_bw = ui_w * S; ui_bh = ui_h * S; ui_size = (size_t)ui_bw * ui_bh * 4;
	ui_pix = calloc(ui_size, 1);
	uint32_t *wall = malloc(ui_size);
	if (!ui_pix || !wall) return 1;
	char p[PATH_MAX];
	if (!(wall_path(ui_bw > ui_bh, p, sizeof p) && paint_image(p, wall, ui_bw, ui_bh))) paint_gradient(wall, ui_bw, ui_bh);
	make_wall_small(wall, ui_bw, ui_bh);
	target(ui_pix, ui_bw, ui_bh);
	wx_place();
	wx_load_cache();
	layout();
	scroll = sc * L.smax;
	draw_side(); draw_grid(); draw_dock();
	FILE *f = fopen(out, "we");
	if (!f) return 1;
	fprintf(f, "P6\n%d %d\n255\n", ui_bw, ui_bh);
	for (size_t i = 0; i < (size_t)ui_bw * ui_bh; i++) {
		uint32_t d = wall[i];
		px_over_pm(&d, ui_pix[i]);
		unsigned char rgb[3] = { d >> 16 & 255, d >> 8 & 255, d & 255 };
		fwrite(rgb, 3, 1, f);
	}
	fclose(f);
	char b[256];
	FILE *st = fopen("/proc/self/status", "re");
	while (st && fgets(b, sizeof b, st)) if (!strncmp(b, "VmRSS", 5) || !strncmp(b, "VmHWM", 5)) fputs(b, stderr);
	if (st) fclose(st);
	return 0;
}

int main(int argc, char **argv)
{
	LA.ipc = -1;                         /* no launch subscription yet (0 would be stdin) */
	if (argc > 2 && !strcmp(argv[1], "--launch")) return launch_main(argv[2], 0);
	if (argc > 2 && !strcmp(argv[1], "--preload")) return launch_main(argv[2], 1);
	if (argc > 1 && !strcmp(argv[1], "--reload")) return reload_main();
	if (argc > 1 && !strcmp(argv[1], "--quick")) return quick_main(argc > 2 ? argv[2] : NULL);
	if (argc > 1 && !strcmp(argv[1], "--recents")) return recents_main(argc > 2 ? argv[2] : NULL);
	if (argc > 1 && !strcmp(argv[1], "--power")) return menu_main(MN_POWER, argc > 2 ? argv[2] : NULL);
	if (argc > 1 && !strcmp(argv[1], "--appmenu")) return menu_main(MN_APP, argc > 2 ? argv[2] : NULL);
	if (argc > 2 && !strcmp(argv[1], "--rotate-cover")) {        /* sxmo's rotnormal / rotright / rotinvert / rotleft */
		static const char *const r[] = { "rotnormal", "rotright", "rotinvert", "rotleft" };
		for (int i = 0; i < 4; i++) if (!strcmp(argv[2], r[i])) return home_signal(10 + i);
		return 2;
	}
	if (argc > 1 && !strcmp(argv[1], "--version")) { puts("milux-home " VERSION); return 0; }
	if (argc > 1 && strcmp(argv[1], "--snapshot")) { fprintf(stderr, "usage: milux-home [--reload | --quick|--recents|--power|--appmenu [open|close|toggle] | --launch file.desktop | --version]\n"); return 2; }

	const char *h = getenv("HOME");
	snprintf(homedir, sizeof homedir, "%s", h ? h : "/tmp");
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && *x) snprintf(cfgpath, sizeof cfgpath, "%s/milux/home.conf", x);
	else snprintf(cfgpath, sizeof cfgpath, "%s/.config/milux/home.conf", homedir);
	x = getenv("XDG_CACHE_HOME");
	if (x && *x) snprintf(cachedir, sizeof cachedir, "%s/milux-home/icons", x);
	else snprintf(cachedir, sizeof cachedir, "%s/.cache/milux-home/icons", homedir);
	mkdirs(cachedir);
	ssize_t sl = readlink("/proc/self/exe", self_exe, sizeof self_exe - 1);
	if (sl > 0) self_exe[sl] = 0; else snprintf(self_exe, sizeof self_exe, "milux-home");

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
	if (!load_font(&font, main_fonts)) { fprintf(stderr, "milux-home: no usable TTF font found\n"); return 1; }
	have_fallback = load_font(&fallback, fb_fonts);
	static const char *const thin_fonts[] = {
		"/usr/share/fonts/dejavu/DejaVuSans-ExtraLight.ttf",
		"/usr/share/fonts/TTF/DejaVuSans-ExtraLight.ttf",
		"/usr/share/fonts/truetype/dejavu/DejaVuSans-ExtraLight.ttf",
		NULL };
	have_thin = load_font(&thin, thin_fonts);
	if (argc > 3 && !strcmp(argv[1], "--snapshot")) { load_config(); th_load_mode(); th_load_scheme(); find_battery(); return snapshot_main(argv[2], argv[3], argc > 4 ? atof(argv[4]) : 0); }
	/* one instance per session */
	char pf[PATH_MAX];
	pidfile_path(pf, sizeof pf);
	int pfd = open(pf, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (pfd >= 0 && flock(pfd, LOCK_EX | LOCK_NB) < 0) { fprintf(stderr, "milux-home: already running\n"); return 0; }
	if (pfd >= 0) { char b[32]; int n = snprintf(b, sizeof b, "%d\n", (int)getpid()); if (ftruncate(pfd, 0) == 0 && write(pfd, b, n) < 0) { /* ignore */ } }


	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);                /* launchers and rsvg-convert are auto-reaped */
	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGHUP); sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGUSR1);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);
	int tfd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
	arm_minute(tfd);
	int ifd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	add_watches(ifd);
	for (int i = 0; i < NJOBS; i++) job[i].fd = -1;

	load_config();
	char thd[PATH_MAX];
	th_dir(thd, sizeof thd);
	mkdirs(thd);
	int thfd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	inotify_add_watch(thfd, thd, IN_CLOSE_WRITE | IN_MOVED_TO);
	th_load_mode();
	th_load_scheme();
	have_rsvg = in_path("rsvg-convert");
	find_battery();
	q_dryrun = getenv("MILUX_QUICK_DRYRUN") && *getenv("MILUX_QUICK_DRYRUN");
	debug = getenv("MILUX_DEBUG") && *getenv("MILUX_DEBUG");
	if (getenv("MILUX_SLOW") && atoi(getenv("MILUX_SLOW")) > 0) slow = atoi(getenv("MILUX_SLOW"));
	q_flag(0);

	dpy = wl_display_connect(NULL);
	if (!dpy) { fprintf(stderr, "milux-home: cannot connect to Wayland\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !lshell) { fprintf(stderr, "milux-home: compositor lacks wl_shm/wlr-layer-shell\n"); return 1; }
	wl_display_roundtrip(dpy);                /* output scale */

	S = cfg.ui_scale ? cfg.ui_scale : out_scale;
	icon_px = 64 * S;
	build_icon_dirs();
	scan_apps();
	q_prewarm(24 * (cfg.quick_scale ? cfg.quick_scale : out_scale));   /* quick settings icons, in the background */
	if (in_path("milux-theme")) q_run("milux-theme apply --force");    /* the bar colours belong to this sway session */

	uint32_t all = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
	bg_surf = wl_compositor_create_surface(comp);
	struct wl_region *empty = wl_compositor_create_region(comp);
	wl_surface_set_input_region(bg_surf, empty);
	wl_region_destroy(empty);
	bg_ls = zwlr_layer_shell_v1_get_layer_surface(lshell, bg_surf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "milux-wallpaper");
	zwlr_layer_surface_v1_set_anchor(bg_ls, all);
	zwlr_layer_surface_v1_set_exclusive_zone(bg_ls, -1);
	zwlr_layer_surface_v1_set_size(bg_ls, 0, 0);
	zwlr_layer_surface_v1_add_listener(bg_ls, &ls_l, NULL);
	wl_surface_commit(bg_surf);

	ui_surf = wl_compositor_create_surface(comp);
	ui_ls = zwlr_layer_shell_v1_get_layer_surface(lshell, ui_surf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, "milux-home");
	zwlr_layer_surface_v1_set_anchor(ui_ls, all);
	zwlr_layer_surface_v1_set_exclusive_zone(ui_ls, 0);
	zwlr_layer_surface_v1_set_size(ui_ls, 0, 0);
	zwlr_layer_surface_v1_set_keyboard_interactivity(ui_ls, 0);
	zwlr_layer_surface_v1_add_listener(ui_ls, &ls_l, NULL);
	wl_surface_commit(ui_surf);
	pull_strip_create();                         /* the pull-down strip over the bar */
	g_keyboard_check();                          /* the bottom-edge gesture strip (edge_gestures=1) */
	osd_fifo_open();                          /* the volume / brightness levels (wob's FIFO) */
	O.ready_at = now_ms() + 4000;             /* nothing on screen for what login sets up */
	O.bl_raw = backlight_raw(&(int){ 0 });
	wl_display_roundtrip(dpy);
	si_connect();                             /* Recents: sway window events (focus order, closed windows) */

	int wfd = wl_display_get_fd(dpy);
	long long rescan_at = 0;
	int gfd = -1;                             /* $XDG_RUNTIME_DIR: wvkbd.visible (the gesture strip makes way) */
	if (cfg.edge_gestures && getenv("XDG_RUNTIME_DIR") && (gfd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC)) >= 0 &&
		inotify_add_watch(gfd, getenv("XDG_RUNTIME_DIR"), IN_CLOSE_WRITE | IN_MOVED_TO) < 0) { close(gfd); gfd = -1; }
	preload_at = now_ms() + 20000;           /* background apps once the session has settled */
	wx_place();
	wx_load_cache();
	wx_tick();
	while (!quit) {
		/* while the rotation cover turns, the wallpaper (~450 ms) and home (~140 ms) redraws wait: drawn in this
		 * same loop they took every frame of the turn (8 frames in ~1.1 s); the cover hides them until they are done */
		int rc_turning = RC.on && RC.phase <= 1;
		if (bg_dirty && bg_w && bg_h && !rc_turning) draw_wallpaper();
		int anim = dragging || flinging;
		if (frame_pending && now_ms() - frame_at > 500) frame_pending = 0;   /* hidden: callbacks don't come */
		/* while an app-open animation runs, the home redraw waits (it is covered, and must not steal its frames) */
		if (ui_w && ui_h && (dirty_all || dirty_clock || dirty_grid || dirty_dock) && !busy && (!anim || !frame_pending) && !LA.on && !ui_hidden && !rc_turning)
			ui_draw();
		q_flush();
		rv_flush();
		osd_flush();
		mn_flush();
		bc_flush();
		while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
		if (wl_display_flush(dpy) < 0 && errno != EAGAIN) { wl_display_cancel_read(dpy); break; }

		long long t = now_ms();
		int timeout = -1;
		if (rescan_at) timeout = rescan_at > t ? (int)(rescan_at - t) : 0;
		if (flash >= 0) { int ft = flash_until > t ? (int)(flash_until - t) : 0; if (timeout < 0 || ft < timeout) timeout = ft; }
		if (frame_pending && anim) { int ft = 500; if (timeout < 0 || ft < timeout) timeout = ft; }
		{ int qt = q_timeout(); if (qt >= 0 && (timeout < 0 || qt < timeout)) timeout = qt; }
		{ int lt = la_timeout(); if (lt >= 0 && (timeout < 0 || lt < timeout)) timeout = lt; }
		if (preload_at) { int pt = preload_at > t ? (int)(preload_at - t) : 0; if (timeout < 0 || pt < timeout) timeout = pt; }
		{ int ot = osd_timeout(); if (ot >= 0 && (timeout < 0 || ot < timeout)) timeout = ot; }
		{ int rt = rc_timeout(); if (rt >= 0 && (timeout < 0 || rt < timeout)) timeout = rt; }
		{ int vt = rv_timeout(); if (vt >= 0 && (timeout < 0 || vt < timeout)) timeout = vt; }
		{ int mt = mn_timeout(); if (mt >= 0 && (timeout < 0 || mt < timeout)) timeout = mt; }
		{ int bt = bc_timeout(); if (bt >= 0 && (timeout < 0 || bt < timeout)) timeout = bt; }
		if (ui_idle()) { int dt = ui_drop_at > t ? (int)(ui_drop_at - t) : 0; if (timeout < 0 || dt < timeout) timeout = dt; }
		if (ui_buf && busy) { long long st = ui_commit_at + UI_STUCK_MS + 1 - t; int dt = st > 0 ? (int)st : 0; if (timeout < 0 || dt < timeout) timeout = dt; }
		struct pollfd p[10 + NJOBS + QJN] = { { wfd, POLLIN, 0 }, { tfd, POLLIN, 0 }, { sfd, POLLIN, 0 }, { ifd, POLLIN, 0 } };
		p[9 + NJOBS + QJN] = (struct pollfd){ WX.fd, POLLIN, 0 };      /* the weather fetch */
		p[7 + NJOBS + QJN] = (struct pollfd){ SI.fd, POLLIN, 0 };      /* sway IPC (Recents) */
		p[8 + NJOBS + QJN] = (struct pollfd){ gfd, POLLIN, 0 };
		p[6 + NJOBS + QJN] = (struct pollfd){ LA.on ? LA.ipc : -1, POLLIN, 0 };
		p[4 + NJOBS + QJN] = (struct pollfd){ thfd, POLLIN, 0 };
		p[5 + NJOBS + QJN] = (struct pollfd){ O.fd, POLLIN, 0 };
		for (int i = 0; i < NJOBS; i++) p[4 + i] = (struct pollfd){ job[i].fd, POLLIN, 0 };
		for (int i = 0; i < QJN; i++) p[4 + NJOBS + i] = (struct pollfd){ qj[i].fd, POLLIN, 0 };
		int n = poll(p, 10 + NJOBS + QJN, timeout);
		if (n > 0 && (p[0].revents & POLLIN)) {
			if (wl_display_read_events(dpy) < 0) break;
		} else wl_display_cancel_read(dpy);
		if (n > 0 && (p[0].revents & (POLLERR | POLLHUP))) break;
		int fp = frame_pending;
		if (wl_display_dispatch_pending(dpy) < 0) break;
		if (fp && !frame_pending && flinging) fling_step();

		if (n > 0 && (p[1].revents & POLLIN)) {
			uint64_t v;
			if (read(tfd, &v, sizeof v) < 0 && errno == ECANCELED) arm_minute(tfd);   /* clock was set */
			dirty_clock = 1;
			wx_tick();
			q_minute();
			bc_minute();
			if (th_due()) q_run("milux-theme apply");          /* auto mode: sunrise / sunset */
			osd_fifo_check();
		}
		if (n > 0 && (p[2].revents & POLLIN)) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGHUP) {
					load_config();
					int old = S;
					ui_set_scale();
					if (S == old) { build_icon_dirs(); scan_apps(); }
					find_battery();
					arm_minute(tfd);
					g_keyboard_check();
					bg_dirty = 1; dirty_all = 1;
					pressed = dock_pressed = -1;
				} else if (si.ssi_signo == SIGUSR1) {
					if (si.ssi_int >= 30 && si.ssi_int <= 35) mn_toggle(si.ssi_int >= 33 ? MN_APP : MN_POWER, (si.ssi_int - 30) % 3);
					else if (si.ssi_int >= 20 && si.ssi_int <= 22) { if (MN.open && (si.ssi_int == 21 || !RV.want)) mn_close(); rv_toggle(si.ssi_int - 20); }
					else if (si.ssi_int >= 10) rc_start(si.ssi_int - 10);
					else { if (RV.open || RV.want) rv_toggle(2); if (MN.open && si.ssi_int != 2) mn_close(); q_toggle(si.ssi_int); }
				}
				else quit = 1;
			}
		}
		if (n > 0 && (p[3].revents & POLLIN)) {
			char b[4096];
			while (read(ifd, b, sizeof b) > 0) {}
			rescan_at = now_ms() + 1000;
		}
		if (n > 0 && O.fd >= 0 && (p[5 + NJOBS + QJN].revents & POLLIN)) osd_read();     /* a volume / brightness level */
		if (n > 0 && (p[4 + NJOBS + QJN].revents & POLLIN)) {      /* ~/.config/milux changed */
			char b[4096];
			while (read(thfd, b, sizeof b) > 0) {}
			th_load_mode();
			if (th_load_scheme()) { bg_dirty = 1; dirty_all = 1; q_theme(); }
			else q_mode();
			if (wx_place()) wx_tick();                         /* a new weather place */
		}
		if (n > 0 && WX.fd >= 0 && (p[9 + NJOBS + QJN].revents & (POLLIN | POLLHUP | POLLERR))) wx_read();
		for (int i = 0; i < NJOBS; i++)
			if (job[i].fd >= 0 && n > 0 && (p[4 + i].revents & (POLLIN | POLLHUP | POLLERR))) svg_done(i);
		for (int i = 0; i < QJN; i++)
			if (qj[i].fd >= 0 && n > 0 && (p[4 + NJOBS + i].revents & (POLLIN | POLLHUP | POLLERR))) q_job_read(i);
		if (n > 0 && LA.on && LA.ipc >= 0 && (p[6 + NJOBS + QJN].revents & (POLLIN | POLLHUP | POLLERR))) la_ipc_read();
		if (n > 0 && SI.fd >= 0 && (p[7 + NJOBS + QJN].revents & (POLLIN | POLLHUP | POLLERR))) si_read();
		if (n > 0 && gfd >= 0 && (p[8 + NJOBS + QJN].revents & POLLIN)) {
			char b[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
			ssize_t r;
			int kb = 0;
			while ((r = read(gfd, b, sizeof b)) > 0)
				for (char *q = b; q < b + r; q += sizeof(struct inotify_event) + ((struct inotify_event *)q)->len)
					if (((struct inotify_event *)q)->len && !strcmp(((struct inotify_event *)q)->name, "wvkbd.visible")) kb = 1;
			if (kb) g_keyboard_check();
		}
		q_tick();
		rv_tick();
		mn_tick();
		bc_tick();
		la_tick();
		if (preload_at && now_ms() >= preload_at) preload_apps();
		rc_tick();
		t = now_ms();
		if (ui_idle() && t >= ui_drop_at) ui_drop_buffer();
		else if (ui_stuck()) ui_force_drop();
		if (rescan_at && t >= rescan_at) {
			rescan_at = 0;
			if (!down) { scan_apps(); pressed = dock_pressed = -1; flash = -1; dirty_all = 1; }
			else rescan_at = t + 1000;
		}
		if (flash >= 0 && t >= flash_until) { flash = -1; dirty_grid = dirty_dock = 1; }
	}
	if (pfd >= 0) unlink(pf);
	osd_fifo_close();
	pull_flag(0);
	q_flag(0);
	rv_flag(0);
	mn_flag(0);
	g_flag(0);
	bc_exit();
	return exit_code;
}
