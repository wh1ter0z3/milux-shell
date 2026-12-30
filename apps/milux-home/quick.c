// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* quick.c -- MiLux quick settings panel. Part of milux-home: #included by milux-home.c, shares its statics
 * (drawing primitives, text, buffers, launcher).
 *
 * Opened/closed with `milux-home --quick [open|close|toggle]` (a SIGUSR1 carrying the action as its sigqueue
 * value); Sxmo's "downtopedge" lisgd gesture runs `milux-home --quick open`, "uptopedge" and the Back key close it.
 *
 * Two OVERLAY layer surfaces, created on open and destroyed on close, so the panel costs no RAM while closed:
 *   - "milux-quick-scrim": full screen (over Sxmo's bar too). Over an empty workspace (asked to sway over its
 *     IPC socket) it shows the blurred small copy of the wallpaper that milux-home keeps (~90 KB), dimmed;
 *     over windows a translucent black 1x1 buffer. Either is stretched by wp_viewporter (a full-size scale-1
 *     buffer if the compositor has no viewporter), shown at once (see q_scrim_attach). Tapping or swiping on
 *     it closes the panel.
 *   - "milux-quick": the card, full width and anchored to the top edge so it covers Sxmo's bar (its header
 *     has the clock, date and battery): the bar and the panel never look stacked. The controls sit in a
 *     centred column of at most Q_COLW. It slides in and out by animating its top margin (eased, paced by
 *     frame callbacks, the clock starts with the first frame shown), so the animation never redraws.
 *     Dragging the card up closes it. Rendered at quick_scale (default: the output scale, 2 = crisp;
 *     6-8 MB while open), only changed elements are redrawn.
 * State is read when the panel opens: sysfs (battery, backlight, rfkill, the Sxmo autorotate job, the FM
 * radio), plus two asynchronous probes (nmcli, pactl) whose results arrive a moment later. Every command runs
 * detached (sh -c in its own session, auto-reaped); the slider setters keep at most one process in flight.
 */

#define Q_COLW 640                   /* controls column, logical px */
#define C_CARD  TH.card              /* the palettes: th_set() in milux-home.c */
#define C_QTILE TH.qtile
#define A_QTILE TH.qtile_a
#define QSH     22                   /* soft shadow band under the card, logical px */
#define A_SCRIM TH.scrim_a           /* dim over windows */
#define D_BLUR  TH.blur_d            /* brightness of the blurred wallpaper backdrop, /255 */

#define QT_N 11                      /* tiles, 4 per row */
#define QT_ROWS ((QT_N + 3) / 4)
enum { QE_BRIGHT, QE_VOL, QE_T0, QE_P0 = QE_T0 + QT_N, QE_N = QE_P0 + 4, QE_HDR = QE_N, QE_HANDLE, QE_ALL };
enum { T_WIFI, T_BT, T_ROT, T_KBD, T_RADIO, T_SHOT, T_THEME, T_SETTINGS, T_EYE, T_READ, T_SENS };
enum { P_LOCK, P_SLEEP, P_REBOOT, P_OFF };
enum { I_BRIGHT, I_VOL, I_MUTE, I_WIFI, I_WIFI_OFF, I_BT, I_BT_OFF, I_ROTLOCK, I_ROT, I_KBD, I_RADIO, I_SHOT,
	I_LOCK, I_SLEEP, I_REBOOT, I_OFF, I_SUN, I_AUTO, I_SETTINGS, I_VOL_LO, I_VOL_MID, I_READ, I_SENS,
	I_FULL, I_UNFULL, I_CLOSE, I_RECOVERY, I_FASTBOOT, I_BACK, I_N };   /* the last six: the menus (menu.c) */
static const char *const q_icon_name[I_N] = {
	"display-brightness", "audio-volume-high", "audio-volume-muted", "network-wireless-signal-excellent",
	"network-wireless-disabled", "bluetooth-active", "bluetooth-disabled", "rotation-locked", "rotation-allowed",
	"input-keyboard", "audio-x-generic", "applets-screenshooter", "system-lock-screen", "weather-clear-night",
	"system-reboot", "system-shutdown", "weather-clear", "night-light", "emblem-system",
	"audio-volume-low", "audio-volume-medium", "accessories-dictionary", "camera-disabled",
	"view-fullscreen", "view-restore", "window-close", "system-software-install", "computer", "go-previous" };
/* Lock (here and in the power menu, menu.c): the PIN lock at once when it is set up (milux-lockctl), screen off */
#define MN_LOCK_CMD "sleep 0.25; command -v milux-lockctl >/dev/null && milux-lockctl lock; sxmo_state.sh set screenoff"

static struct {
	int open, closing, S;
	struct wl_surface *scrim, *card;
	struct zwlr_layer_surface_v1 *scrim_ls, *card_ls;
	struct wp_viewport *vp;
	struct wl_buffer *scrim_buf, *buf;
	uint32_t *pix;
	size_t size;
	int busy, scrim_w, scrim_h, blur, cw, ch, cb, bw, bh, configured;   /* ch: card + shadow, cb: card */
	int dirty[QE_ALL + 1];
	/* slide animation: off = how far the card is pushed up (logical px) */
	float off, a_from, a_to, a_v0;          /* a_v0: initial velocity of a spring (px/ms) */
	long long a_t0, frame_at;
	int anim, a_ms, a_ease, frame_pending, frames;
	int pulling, margin;                 /* pulling: the card follows a finger on the top-edge strip */
	int scrim_hold;                      /* the backdrop is still transparent (a pull not yet moving) */
	long long pf_last, pf_max; int pf_n;  /* MILUX_DEBUG: frames while following the finger */
	/* state */
	int bright, bmax, vol, vol_known, muted, fm, wifi, wifi_known, bt, bt_known, rot_locked, fm_playing;
	int ee_on, ee_k;                     /* EasyEye night light: milux-easyeye running, its temperature */
	int rd_on, rd_reprobe;               /* reading mode (milux-reading-mode): its state file exists; re-read all */
	int se_on;                           /* sensors off (milux-sensors, milux-settings): its state file exists */
	long long se_until;                  /* a milux-sensors run in flight until then (it takes a few seconds) */
	char ssid[64], bl_name[64];
	int set_b_want, set_b_sent, set_v_want, set_v_sent;
	int confirm;
	long long confirm_until, reprobe_at;
	/* touch */
	int down, elem, drag, slider, on_scrim;
	float dx, dy, ly;
	long long lt, down_t;
	float vel;
	uint8_t *icon[I_N];
	int icon_px;
} Q = { .confirm = -1, .elem = -1, .slider = -1 };

static rect q_r[QE_ALL];                 /* element rects, logical card coordinates */
static int q_dryrun;

/* frame log: while $XDG_RUNTIME_DIR/milux-home-debug exists, every open of the panel appends its timings (ms since
 * the touch-down / signal: set-up, configure, draws, commits, frame callbacks, the end of the slide) to
 * $XDG_RUNTIME_DIR/milux-home-frames.log. Buffered: written when the panel closes, nothing per frame. */
static FILE *q_log;
static long long q_log_t0;               /* us */
static long long now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}
#define QLOG(...) do { if (q_log) { fprintf(q_log, "%8.1f ", (now_us() - q_log_t0) / 1000.0); fprintf(q_log, __VA_ARGS__); fputc('\n', q_log); } } while (0)
static void q_log_open(int pull)
{
	char p[PATH_MAX], ts[16];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	if (q_log) { fclose(q_log); q_log = NULL; }
	if (!rd || !*rd) return;
	snprintf(p, sizeof p, "%s/milux-home-debug", rd);
	if (access(p, F_OK)) return;
	snprintf(p, sizeof p, "%s/milux-home-frames.log", rd);
	if (!(q_log = fopen(p, "ae"))) return;
	q_log_t0 = now_us();
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(ts, sizeof ts, "%H:%M:%S", &tm);
	fprintf(q_log, "--- %s open by %s\n", ts, pull ? "touch-down on the bar" : "signal");
}
static void q_log_close(void) { if (q_log) { QLOG("closed"); fclose(q_log); q_log = NULL; } }

static void q_close(void);
static void pidfile_path(char *p, size_t n);

/* ---------- commands ---------- */
static void q_run(const char *cmd)
{
	if (q_dryrun) { fprintf(stderr, "milux-home: quick: would run: %s\n", cmd); return; }
	pid_t p = fork();
	if (p != 0) return;
	child_reset();
	setsid();
	int nul = open("/dev/null", O_RDWR);
	dup2(nul, 0); dup2(nul, 1); dup2(nul, 2);
	if (fork() == 0) { execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127); }
	_exit(0);
}

/* long-lived programs belong to sway, not to us (cmd must not contain quotes or ';') */
static void q_run_sway(const char *cmd)
{
	char b[600];
	if (getenv("SWAYSOCK") && !strpbrk(cmd, "'\";,")) snprintf(b, sizeof b, "swaymsg -q -- exec '%s' || %s", cmd, cmd);
	else snprintf(b, sizeof b, "%s", cmd);
	q_run(b);
}

/* async probes and throttled setters: stdout of `sh -c cmd` read through a pipe */
enum { QK_NET, QK_AUDIO, QK_SETB, QK_SETV, QJN };
static struct { int fd; char buf[1024]; int len; } qj[QJN] = { { -1, "", 0 }, { -1, "", 0 }, { -1, "", 0 }, { -1, "", 0 } };

static void q_spawn(int k, const char *cmd)
{
	if (qj[k].fd >= 0) return;
	if (q_dryrun && (k == QK_SETB || k == QK_SETV)) fprintf(stderr, "milux-home: quick: %s\n", cmd);
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) < 0) return;
	pid_t p = fork();
	if (p < 0) { close(pfd[0]); close(pfd[1]); return; }
	if (p == 0) {
		child_reset();
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0); dup2(pfd[1], 1); dup2(nul, 2);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	qj[k].fd = pfd[0];
	qj[k].len = 0;
}

static void q_set_brightness(void)
{
	if (!Q.bl_name[0] || Q.bmax <= 0 || qj[QK_SETB].fd >= 0 || Q.set_b_want == Q.set_b_sent) return;
	char c[512];
	int v = Q.set_b_want;
	snprintf(c, sizeof c, "busctl --system call org.freedesktop.login1 /org/freedesktop/login1/session/auto "
		"org.freedesktop.login1.Session SetBrightness ssu backlight %s %d >/dev/null 2>&1 || "
		"brightnessctl -q -d %s s %d", Q.bl_name, v, Q.bl_name, v);
	Q.set_b_sent = v;
	q_spawn(QK_SETB, c);
}

static void q_set_volume(void)
{
	if (qj[QK_SETV].fd >= 0 || Q.set_v_want == Q.set_v_sent) return;
	char c[256];
	int v = Q.set_v_want;
	char fmc[64];
	if (Q.fm && milux_conf("MILUX_FM_CMD", fmc, sizeof fmc)) snprintf(c, sizeof c, "sudo -n %s vol %d >/dev/null", fmc, v * 255 / 100);
	else snprintf(c, sizeof c, "pactl set-sink-volume @DEFAULT_SINK@ %d%%%s", v, Q.muted ? "; pactl set-sink-mute @DEFAULT_SINK@ 0" : "");
	Q.muted = 0;
	Q.set_v_sent = v;
	q_spawn(QK_SETV, c);
}

/* ---------- state ---------- */
/* MILUX_BACKLIGHT from device.conf, else the first backlight */
static void q_find_backlight(void)
{
	char d[PATH_MAX];
	Q.bl_name[0] = 0;
	if (milux_sysfs_dev("backlight", "MILUX_BACKLIGHT", NULL, NULL, d, sizeof d))
		snprintf(Q.bl_name, sizeof Q.bl_name, "%s", strrchr(d, '/') + 1);
}

static int rfkill_on(const char *type)        /* 1 on, 0 soft/hard blocked, -1 no such radio */
{
	DIR *d = opendir("/sys/class/rfkill");
	struct dirent *e;
	int r = -1;
	char p[PATH_MAX], b[32];
	if (!d) return -1;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		snprintf(p, sizeof p, "/sys/class/rfkill/%s/type", e->d_name);
		if (read_small(p, b, sizeof b) <= 0 || strncmp(b, type, strlen(type))) continue;
		snprintf(p, sizeof p, "/sys/class/rfkill/%s", e->d_name);
		r = !sysfs_int(p, "soft", 0) && !sysfs_int(p, "hard", 0);
		break;
	}
	closedir(d);
	return r;
}

/* ---------- EasyEye (night light): milux-easyeye holds the warm gamma ramp while it runs ---------- */
static const int ee_levels[] = { 4500, 3500, 2700 };
static const char *const ee_names[] = { "Warm", "Warmer", "Warmest" };

static void ee_path(char *p, size_t n)
{
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (cfg && *cfg) snprintf(p, n, "%s/milux/easyeye", cfg);
	else snprintf(p, n, "%s/.config/milux/easyeye", home ? home : "");
}

static int ee_level(int k)               /* the nearest of ee_levels */
{
	int best = 1;
	for (int i = 0; i < 3; i++) if (abs(ee_levels[i] - k) < abs(ee_levels[best] - k)) best = i;
	return best;
}

static int ee_read_k(void)
{
	char p[PATH_MAX], b[64], st[8];
	int k = 0;
	ee_path(p, sizeof p);
	if (read_small(p, b, sizeof b) <= 0 || sscanf(b, "%7s %d", st, &k) != 2) k = 0;
	return k > 0 ? k : ee_levels[1];
}

static void ee_write(int on, int k)      /* "on|off KELVIN", also read by milux-easyeye and the start hook */
{
	char p[PATH_MAX];
	ee_path(p, sizeof p);
	char *sl = strrchr(p, '/');
	if (sl) { *sl = 0; mkdir(p, 0755); *sl = '/'; }
	FILE *f = fopen(p, "we");
	if (!f) return;
	fprintf(f, "%s %d\n", on ? "on" : "off", k);
	fclose(f);
}

static int ee_running(void)
{
	DIR *d = opendir("/proc");
	struct dirent *de;
	int found = 0;
	if (!d) return 0;
	while (!found && (de = readdir(d))) {
		char p[64], b[32];
		if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
		snprintf(p, sizeof p, "/proc/%s/comm", de->d_name);
		if (read_small(p, b, sizeof b) > 0 && !strncmp(b, "milux-easyeye", 13)) found = 1;
	}
	closedir(d);
	return found;
}

/* ---------- reading mode: milux-reading-mode keeps ~/.config/milux/reading-state while it is on ---------- */
static int rd_running(void)
{
	char p[PATH_MAX];
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (cfg && *cfg) snprintf(p, sizeof p, "%s/milux/reading-state", cfg);
	else snprintf(p, sizeof p, "%s/.config/milux/reading-state", home ? home : "");
	return access(p, F_OK) == 0;
}

/* ---------- sensors off: milux-sensors keeps ~/.config/milux/sensors-off while the sensors are off ---------- */
static int se_running(void)
{
	char p[PATH_MAX];
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (cfg && *cfg) snprintf(p, sizeof p, "%s/milux/sensors-off", cfg);
	else snprintf(p, sizeof p, "%s/.config/milux/sensors-off", home ? home : "");
	return access(p, F_OK) == 0;
}

static void q_read_state(void)
{
	char p[PATH_MAX];
	if (!Q.bl_name[0]) q_find_backlight();
	if (Q.bl_name[0]) {
		snprintf(p, sizeof p, "/sys/class/backlight/%s", Q.bl_name);
		Q.bmax = sysfs_int(p, "max_brightness", 0);
		int b = sysfs_int(p, "brightness", 0);
		Q.bright = Q.bmax > 1 ? (b - 1) * 1000 / (Q.bmax - 1) : 0;
		if (Q.bright < 0) Q.bright = 0;
		Q.set_b_want = Q.set_b_sent = b;
	}
	int bt = rfkill_on("bluetooth");
	Q.bt_known = bt >= 0;
	Q.bt = bt > 0;
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/sxmo_jobs/autorotate", rd ? rd : "/tmp");
	Q.rot_locked = access(p, F_OK) != 0;
	Q.fm = Q.fm_playing = fm_running();
	Q.ee_on = ee_running();
	Q.ee_k = ee_read_k();
	Q.rd_on = rd_running();
	Q.se_on = se_running();
	if (Q.fm) {
		char b[32];
		snprintf(p, sizeof p, "%s/vol", fm_rundir());
		Q.vol = read_small(p, b, sizeof b) > 0 ? atoi(b) * 100 / 255 : 100;
		Q.vol_known = 1;
		Q.muted = 0;
	} else {
		Q.vol_known = 0;
		q_spawn(QK_AUDIO, "pactl get-sink-volume @DEFAULT_SINK@ | head -n1; pactl get-sink-mute @DEFAULT_SINK@");
	}
	Q.set_v_want = Q.set_v_sent = Q.vol;
	Q.wifi_known = 0;
	q_spawn(QK_NET, "nmcli -t -f WIFI radio; nmcli -t -f NAME,TYPE connection show --active");
}

static void q_job_done(int k)
{
	char *b = qj[k].buf;
	b[qj[k].len] = 0;
	if (k == QK_NET) {
		Q.wifi_known = !strncmp(b, "enabled", 7) || !strncmp(b, "disabled", 8);
		Q.wifi = !strncmp(b, "enabled", 7);
		Q.ssid[0] = 0;
		for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) {
			char *t = strstr(l, ":802-11-wireless");
			if (!t || t[16]) continue;
			int n = 0;
			for (char *s = l; s < t && n < (int)sizeof Q.ssid - 1; s++) {
				if (*s == '\\' && s + 1 < t) s++;     /* nmcli -t escapes ':' and '\' */
				Q.ssid[n++] = *s;
			}
			Q.ssid[n] = 0;
			break;
		}
		Q.dirty[QE_T0 + T_WIFI] = 1;
	} else if (k == QK_AUDIO) {
		char *pc = strchr(b, '%');
		if (pc) {
			char *s = pc;
			while (s > b && isdigit((unsigned char)s[-1])) s--;
			Q.vol = atoi(s);
			if (Q.vol > 100) Q.vol = 100;
			Q.vol_known = 1;
			Q.set_v_want = Q.set_v_sent = Q.vol;
		}
		Q.muted = strstr(b, "Mute: yes") != NULL;
		Q.dirty[QE_VOL] = 1;
	} else if (k == QK_SETB) q_set_brightness();
	else if (k == QK_SETV) q_set_volume();
}

static void q_job_read(int k)
{
	for (;;) {
		int room = (int)sizeof qj[k].buf - 1 - qj[k].len;
		char tmp[256];
		ssize_t r = read(qj[k].fd, room > 0 ? qj[k].buf + qj[k].len : tmp, room > 0 ? (size_t)room : sizeof tmp);
		if (r > 0) { if (room > 0) qj[k].len += (int)r; continue; }
		if (r < 0 && errno == EAGAIN) return;
		close(qj[k].fd);
		qj[k].fd = -1;
		q_job_done(k);
		return;
	}
}

/* ---------- icons: Adwaita symbolic SVGs rendered once by rsvg-convert into the icon cache, used as masks ---------- */
static int q_icon_svg(const char *name, char *out, size_t n)
{
	static const char *const cats[] = { "status", "devices", "actions", "mimetypes", "legacy", "apps", "places", "ui",
		"emblems", "categories" };       /* emblems: emblem-system (the Settings tile) */
	const char *xdh = getenv("XDG_DATA_DIRS");
	char bases[10][PATH_MAX];
	int nb = 0;
	if (!xdh || !*xdh) xdh = "/usr/local/share:/usr/share";
	for (int t = 0; t < 2; t++) {                 /* Papirus' symbolic icons first (they match its app icons), then Adwaita's */
		const char *th = t ? "Adwaita" : "Papirus";
		snprintf(bases[nb++], PATH_MAX, "%s/.local/share/icons/%s/symbolic", homedir, th);
		for (const char *d = xdh; *d && nb < 8;) {
			size_t l = strcspn(d, ":");
			if (l) snprintf(bases[nb++], PATH_MAX, "%.*s/icons/%s/symbolic", (int)l, d, th);
			d += l + (d[l] ? 1 : 0);
		}
	}
	for (int b = 0; b < nb; b++)
		for (unsigned c = 0; c < sizeof cats / sizeof cats[0]; c++) {
			snprintf(out, n, "%s/%s/%s-symbolic.svg", bases[b], cats[c], name);
			if (!access(out, R_OK)) return 1;
		}
	return 0;
}

static void q_icon_cache(int i, int px, char *out, size_t n)
{
	snprintf(out, n, "%s/qp-%s-%d.png", cachedir, q_icon_name[i], px);   /* qp: rendered from Papirus symbolic */
}

/* renders every missing icon in one niced background shell; returns 1 if some were missing */
static int q_prewarm(int px)
{
	if (!have_rsvg) return 0;
	char *cmd = malloc(16384), svg[PATH_MAX], png[PATH_MAX];
	if (!cmd) return 0;
	int len = snprintf(cmd, 16384, "exec nice -n 10 sh -c '");
	int missing = 0;
	for (int i = 0; i < I_N; i++) {
		q_icon_cache(i, px, png, sizeof png);
		if (!access(png, R_OK) || !q_icon_svg(q_icon_name[i], svg, sizeof svg) || strchr(svg, '\'') || strchr(png, '\'')) continue;
		len += snprintf(cmd + len, 16384 - len, "rsvg-convert -w %d -h %d -f png -o \"%s.tmp\" \"%s\" && mv \"%s.tmp\" \"%s\"; ",
			px, px, png, svg, png, png);
		missing = 1;
		if (len > 15000) break;
	}
	if (missing) {
		snprintf(cmd + len, 16384 - len, "'");
		int dr = q_dryrun;
		q_dryrun = 0;
		q_run(cmd);
		q_dryrun = dr;
	}
	free(cmd);
	return missing;
}

static void q_load_icons(void)
{
	char png[PATH_MAX];
	int px = Q.icon_px;
	for (int i = 0; i < I_N; i++) {
		free(Q.icon[i]); Q.icon[i] = NULL;
		q_icon_cache(i, px, png, sizeof png);
		int w, h, n;
		uint8_t *img = stbi_load(png, &w, &h, &n, 4);
		if (!img) continue;
		if (w == px && h == px && (Q.icon[i] = malloc((size_t)px * px)))
			for (int k = 0; k < px * px; k++) Q.icon[i][k] = img[k * 4 + 3];
		stbi_image_free(img);
	}
}

/* ---------- drawing ---------- */
#define QU(v) ((v) * Q.S)

static rect q_px(rect r) { return (rect){ QU(r.x), QU(r.y), QU(r.w), QU(r.h) }; }

static void q_layout(void)
{
	int W = Q.cw, inner = W - 32 < Q_COLW ? W - 32 : Q_COLW, y = 14;
	if (W <= 0) inner = Q_COLW;                       /* not configured yet: only the height matters */
	int pad = (W - inner) / 2;
	q_r[QE_HDR] = (rect){ pad, y, inner, 64 }; y += 64 + 10;
	q_r[QE_BRIGHT] = (rect){ pad, y, inner, 56 }; y += 56 + 10;
	q_r[QE_VOL] = (rect){ pad, y, inner, 56 }; y += 56 + 14;
	int tw = (inner - 3 * 10) / 4, th = 72;
	for (int i = 0; i < QT_N; i++)
		q_r[QE_T0 + i] = (rect){ pad + (i % 4) * (tw + 10), y + (i / 4) * (th + 10), tw, th };
	y += QT_ROWS * th + (QT_ROWS - 1) * 10 + 14;
	int pw = (inner - 3 * 10) / 4;
	for (int i = 0; i < 4; i++) q_r[QE_P0 + i] = (rect){ pad + i * (pw + 10), y, pw, 56 };
	y += 56 + 12;
	q_r[QE_HANDLE] = (rect){ W / 2 - 22, y, 44, 5 }; y += 5 + 9;
	Q.cb = y;
	Q.ch = y + QSH;
}

/* Glass: the card is a translucent tint (~77 % over the blurred wallpaper, ~88 % over apps), opaque along the
 * top where Sxmo's bar is under it, then fading to the glass alpha: the bar never shows through. */
static uint32_t q_card_px(int j)        /* premultiplied card colour of buffer row j */
{
	int y = j / Q.S, ca = Q.blur ? TH.card_a : TH.card_a_apps;
	int a = y < 24 ? 255 : y < 60 ? 255 - (255 - ca) * (y - 24) / 36 : ca;
	return (uint32_t)a << 24 | mul8(C_CARD >> 16 & 255, a) << 16 | mul8(C_CARD >> 8 & 255, a) << 8 | mul8(C_CARD & 255, a);
}

static void q_bg(rect r)                 /* repaint the card background under an element */
{
	int x0 = r.x < 0 ? 0 : r.x, x1 = r.x + r.w > cvw ? cvw : r.x + r.w;
	int y0 = r.y < 0 ? 0 : r.y, y1 = r.y + r.h > cvh ? cvh : r.y + r.h;
	for (int j = y0; j < y1; j++) {
		uint32_t c = q_card_px(j);
		for (int i = x0; i < x1; i++) cv[j * cvw + i] = c;
	}
}

static void q_icon(int i, int x, int cy, uint32_t rgb)
{
	int px = Q.icon_px;
	if (i >= 0 && Q.icon[i]) { draw_mask(Q.icon[i], px, px, x, cy - px / 2, rgb, 255); return; }
	round_rect(x + px / 4, cy - px / 4, px / 2, px / 2, px / 4, rgb, 200);   /* missing icon: a dot */
}

static void q_text(const char *s, int x, int cy, int px, uint32_t rgb, int maxw)
{
	char t[256];
	fit_text(s, px, maxw, t, sizeof t);
	draw_text(t, x, cy, px, rgb);
}

static void q_draw_header(void)
{
	rect r = q_px(q_r[QE_HDR]);
	q_bg(r);
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char tb[16], db[64], pb[16], sb[96] = "";
	int hr = tm.tm_hour;
	if (cfg.clock12) { hr %= 12; if (!hr) hr = 12; }
	snprintf(tb, sizeof tb, cfg.clock12 ? "%d:%02d" : "%02d:%02d", hr, tm.tm_min);
	snprintf(db, sizeof db, "%.3s, %d %s", wd[tm.tm_wday], tm.tm_mday, mon[tm.tm_mon]);
	draw_text(tb, r.x + QU(4), r.y + QU(20), QU(40), C_TEXT);
	draw_text(db, r.x + QU(5), r.y + QU(52), QU(15), C_DIM);

	int charging, pct = battery(&charging);
	if (pct < 0) return;
	snprintf(pb, sizeof pb, "%d%%", pct);
	battery_status(sb, sizeof sb);
	int right = r.x + r.w - QU(4), ppx = QU(24), pw = text_width(pb, ppx);
	draw_text(pb, right - pw, r.y + QU(20), ppx, C_TEXT);
	/* battery glyph */
	int bw = QU(26), bh = QU(13), t1 = QU(1) + (Q.S > 1), bx = right - pw - QU(10) - bw - QU(3), by = r.y + QU(20) - bh / 2;
	uint32_t c = pct <= 15 && !charging ? C_LOW : C_DIM;
	fill_rect(bx, by, bw, t1, c, 230); fill_rect(bx, by + bh - t1, bw, t1, c, 230);
	fill_rect(bx, by + t1, t1, bh - 2 * t1, c, 230); fill_rect(bx + bw - t1, by + t1, t1, bh - 2 * t1, c, 230);
	fill_rect(bx + bw, by + bh / 3, QU(2) + 1, bh - 2 * (bh / 3), c, 230);
	int iw = (bw - 4 * t1) * pct / 100;
	fill_rect(bx + 2 * t1, by + 2 * t1, iw < 1 ? 1 : iw, bh - 4 * t1, charging ? C_ACCENT : c, 255);
	int spx = QU(14);
	q_text(sb, right - (text_width(sb, spx) < r.w / 2 ? text_width(sb, spx) : r.w / 2), r.y + QU(52), spx, C_DIM, r.w / 2);
}

static void q_draw_slider(int e)
{
	rect r = q_px(q_r[e]);
	q_bg(r);
	int v, known = 1, ic;
	const char *label;
	if (e == QE_BRIGHT) { v = Q.bright; ic = I_BRIGHT; label = "Brightness"; known = Q.bmax > 0; }
	else { v = Q.vol * 10; ic = Q.muted ? I_MUTE : I_VOL; label = Q.fm ? "Radio volume" : "Volume"; known = Q.vol_known; }
	int h = r.h, rad = h / 2;
	round_rect(r.x, r.y, r.w, h, rad, C_QTILE, A_QTILE);
	if (known) {
		int fw = h + (int)((long long)(r.w - h) * v / 1000);
		round_rect(r.x, r.y, fw, h, rad, C_ACCENT, 255);
		if (Q.slider == e) round_rect(r.x, r.y, fw, h, rad, TH.on_accent, 20);     /* pressed state layer */
		/* handle */
		fill_rect(r.x + fw - QU(14), r.y + QU(14), QU(4), h - QU(28), TH.on_accent, 230);
	}
	q_icon(ic, r.x + (h - Q.icon_px) / 2 + QU(2), r.y + h / 2, known ? TH.on_accent : C_TEXT);   /* on the fill */
	draw_text(label, r.x + h + QU(4), r.y + h / 2, QU(16), C_TEXT);
	char pb[16];
	if (known) snprintf(pb, sizeof pb, "%d%%", (v + 5) / 10); else snprintf(pb, sizeof pb, "…");
	int px = QU(15);
	draw_text(pb, r.x + r.w - QU(22) - text_width(pb, px), r.y + h / 2, px, C_TEXT);
}

static void q_draw_tile(int i)
{
	int e = QE_T0 + i;
	rect r = q_px(q_r[e]);
	q_bg(r);
	int on = 0, ic = 0;
	const char *title = "", *sub = "";
	switch (i) {
	case T_WIFI:
		title = "Wi-Fi"; on = Q.wifi_known && Q.wifi; ic = on || !Q.wifi_known ? I_WIFI : I_WIFI_OFF;
		sub = !Q.wifi_known ? "…" : !Q.wifi ? "Off" : Q.ssid[0] ? Q.ssid : "Not connected";
		break;
	case T_BT:
		title = "Bluetooth"; on = Q.bt; ic = on ? I_BT : I_BT_OFF; sub = !Q.bt_known ? "Unavailable" : on ? "On" : "Off"; break;
	case T_ROT:
		title = "Rotation"; on = Q.rot_locked; ic = on ? I_ROTLOCK : I_ROT; sub = on ? "Locked" : "Auto-rotate"; break;
	case T_KBD: title = "Keyboard"; ic = I_KBD; sub = "Show"; break;
	case T_RADIO: title = "FM Radio"; ic = I_RADIO; on = Q.fm_playing; sub = Q.fm_playing ? "Playing" : "Open"; break;
	case T_SHOT: title = "Screenshot"; ic = I_SHOT; sub = "Capture"; break;
	case T_THEME:
		title = "Appearance";
		ic = th_mode == 2 ? I_AUTO : TH.light ? I_SUN : I_SLEEP;
		sub = th_mode == 2 ? (TH.light ? "Auto · light" : "Auto · dark") : TH.light ? "Light" : "Dark";
		break;
	case T_SETTINGS: title = "Settings"; ic = I_SETTINGS; sub = "Open"; break;
	case T_EYE: title = "EasyEye"; on = Q.ee_on; ic = I_AUTO; sub = on ? ee_names[ee_level(Q.ee_k)] : "Off"; break;
	case T_READ: title = "Reading"; on = Q.rd_on; ic = I_READ; sub = on ? "On" : "Off"; break;
	case T_SENS: title = "Sensors off"; on = Q.se_on; ic = I_SENS; sub = on ? "On" : "Off"; break;
	}
	round_rect(r.x, r.y, r.w, r.h, QU(16), on ? C_ACCENT : C_QTILE, on ? 255 : A_QTILE);      /* M3 large shape */
	if (Q.elem == e && !Q.drag) round_rect(r.x, r.y, r.w, r.h, QU(16), on ? TH.on_accent : TH.state, 31);   /* 12 % state layer */
	q_icon(ic, r.x + QU(14), r.y + r.h / 2, on ? TH.on_accent : C_DIM);
	int tx = r.x + QU(14) + Q.icon_px + QU(10), maxw = r.x + r.w - QU(8) - tx;
	q_text(title, tx, r.y + QU(26), QU(15), on ? TH.on_accent : C_TEXT, maxw);
	q_text(sub, tx, r.y + QU(48), QU(13), on ? TH.on_accent : C_DIM, maxw);
}

static void q_draw_power(int i)
{
	int e = QE_P0 + i;
	rect r = q_px(q_r[e]);
	q_bg(r);
	static const char *const lbl[] = { "Lock", "Sleep", "Restart", "Power off" };
	static const int ics[] = { I_LOCK, I_SLEEP, I_REBOOT, I_OFF };
	int conf = Q.confirm == e;
	round_rect(r.x, r.y, r.w, r.h, r.h / 2, conf ? C_LOW : C_QTILE, conf ? 255 : A_QTILE);
	uint32_t fg = conf ? 0xffffff : C_TEXT;
	if (Q.elem == e && !Q.drag) round_rect(r.x, r.y, r.w, r.h, r.h / 2, TH.state, 31);
	static const char *const ask[] = { "", "", "Restart?", "Power off?" };
	const char *s = conf ? ask[i] : lbl[i];
	int px = QU(15), tw = text_width(s, px), ip = Q.icon_px, gap = QU(8), cw = ip + gap + tw;
	if (cw > r.w - QU(16)) { cw = tw; ip = 0; gap = 0; }       /* too narrow: label only */
	int x = r.x + (r.w - cw) / 2;
	if (ip) q_icon(ics[i], x, r.y + r.h / 2, fg);
	draw_text(s, x + ip + gap, r.y + r.h / 2, px, fg);
}

static void q_draw_elem(int e)
{
	if (e == QE_HDR) q_draw_header();
	else if (e == QE_BRIGHT || e == QE_VOL) q_draw_slider(e);
	else if (e >= QE_T0 && e < QE_P0) q_draw_tile(e - QE_T0);
	else if (e >= QE_P0 && e < QE_N) q_draw_power(e - QE_P0);
	else if (e == QE_HANDLE) { rect r = q_px(q_r[e]); q_bg(r); round_rect(r.x, r.y, r.w, r.h, r.h / 2, C_DIM, 110); }
}

/* the card with rounded bottom corners, a 1 px light edge along them and a soft shadow below (the band
 * under the card is outside its input region: a tap there reaches the backdrop and closes) */
static void q_draw_card(void)
{
	memset(Q.pix, 0, Q.size);
	int W = Q.bw, cb = QU(Q.cb), rad = QU(28), ew = Q.S, sh = Q.bh - cb;
	for (int j = 0; j < Q.bh; j++) {
		uint32_t c = j < cb ? q_card_px(j) : 0, *row = Q.pix + (size_t)j * W;
		for (int i = 0; i < W; i++) {
			/* distance outside the rounded rect (negative inside), only the bottom corners are round */
			float dx = i < rad ? rad - i - 0.5f : i >= W - rad ? i - (W - rad) + 0.5f : 0, dy = j >= cb - rad ? j - (cb - rad) + 0.5f : 0;
			float d = (dx > 0 && dy > 0 ? sqrtf(dx * dx + dy * dy) - rad : j + 0.5f - cb);
			if (d < 0.5f && j < cb) {
				float cov = d < -0.5f ? 1 : 0.5f - d;
				uint32_t p = c;
				if (cov < 1) p = mul8(p >> 24, (int)(cov * 255)) << 24 | mul8(p >> 16 & 255, (int)(cov * 255)) << 16 |
					mul8(p >> 8 & 255, (int)(cov * 255)) << 8 | mul8(p & 255, (int)(cov * 255));
				row[i] = p;
				float e = d > -ew ? (d < -ew + 1 ? d + ew : 1) : 0;      /* the edge ring, antialiased inside */
				if (e > 0 && j > rad) px_over(&row[i], TH.edge, (int)(TH.edge_a * e * cov));
			} else if (d > 0) {                                   /* shadow */
				float t = d / sh;
				if (t < 1) px_over(&row[i], 0x000000, (int)(TH.drop_a * (1 - t) * (1 - t)));
			}
		}
	}
	for (int e = 0; e < QE_ALL; e++) q_draw_elem(e);
}

/* ---------- surfaces ---------- */
static void q_buf_release(void *d, struct wl_buffer *b) { (void)d; if (b == Q.buf) { Q.busy = 0; QLOG("buffer released"); } }
static const struct wl_buffer_listener q_buf_l = { q_buf_release };
static void q_frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); Q.frame_pending = 0; QLOG("frame done"); }
static const struct wl_callback_listener q_frame_l = { q_frame_done };

static void q_flag(int on)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-quick.open", rd && *rd ? rd : "/tmp");
	if (on) { int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
	else unlink(p);
}

static void q_destroy(void)
{
	if (Q.vp) { wp_viewport_destroy(Q.vp); Q.vp = NULL; }
	if (Q.card_ls) { zwlr_layer_surface_v1_destroy(Q.card_ls); Q.card_ls = NULL; }
	if (Q.card) { wl_surface_destroy(Q.card); Q.card = NULL; }
	if (Q.scrim_ls) { zwlr_layer_surface_v1_destroy(Q.scrim_ls); Q.scrim_ls = NULL; }
	if (Q.scrim) { wl_surface_destroy(Q.scrim); Q.scrim = NULL; }
	if (Q.scrim_buf) { wl_buffer_destroy(Q.scrim_buf); Q.scrim_buf = NULL; }
	if (Q.buf) { wl_buffer_destroy(Q.buf); Q.buf = NULL; munmap(Q.pix, Q.size); Q.pix = NULL; }
	for (int i = 0; i < I_N; i++) { free(Q.icon[i]); Q.icon[i] = NULL; }
	if (Q.open) quiet_until = now_ms() + QUIET_MS;      /* the closing touch must not reach the grid */
	Q.open = Q.closing = Q.anim = Q.busy = Q.configured = Q.frame_pending = Q.pulling = 0;
	Q.scrim_w = Q.scrim_h = 0;   /* a new scrim surface: no buffer before its first configure (protocol error) */
	Q.down = 0; Q.elem = Q.slider = Q.confirm = -1; Q.drag = 0;
	q_flag(0);
	fonts_drop();
	wl_display_flush(dpy);
	q_log_close();
}

/* The backdrop is attached once per open (and on rotation), at full strength: changing it every frame to fade
 * it would make sway repaint the whole 1536x2048 screen per frame (~30 ms on this GPU: a 30 fps slide), while
 * the card's slide only damages the card. */
static void q_scrim_attach(void)
{
	if (!Q.scrim || !Q.scrim_w || !Q.scrim_h) return;
	int a = Q.scrim_hold ? 0 : 255, blur = Q.blur && wall_small && vporter && (wsm_w > wsm_h) == (Q.scrim_w > Q.scrim_h);
	int w = blur ? wsm_w : vporter ? 1 : Q.scrim_w, h = blur ? wsm_h : vporter ? 1 : Q.scrim_h;
	uint32_t *px;
	struct wl_buffer *old = Q.scrim_buf;
	/* the blurred wallpaper at full strength is opaque: as XRGB sway knows it, and skips everything under it (wallpaper,
	 * home, bar, bar clock) when it composites a frame of the slide; only the backdrop and the card are drawn */
	uint32_t fmt = blur && a == 255 ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888;
	if (memfd_buffer("milux-quick-scrim", w, h, fmt, &px, &Q.scrim_buf) < 0) { Q.scrim_buf = old; return; }
	if (blur) {
		int m = mul8(D_BLUR, a);
		for (size_t i = 0; i < (size_t)w * h; i++) {
			uint32_t p = wall_small[i];
			px[i] = (uint32_t)a << 24 | mul8(p >> 16 & 255, m) << 16 | mul8(p >> 8 & 255, m) << 8 | mul8(p & 255, m);
		}
	} else {
		uint32_t c = mul8(A_SCRIM, a) << 24;
		for (size_t i = 0; i < (size_t)w * h; i++) px[i] = c;
	}
	munmap(px, (size_t)w * h * 4);
	if (Q.vp) wp_viewport_set_destination(Q.vp, Q.scrim_w, Q.scrim_h);
	wl_surface_attach(Q.scrim, Q.scrim_buf, 0, 0);
	wl_surface_damage_buffer(Q.scrim, 0, 0, w, h);
	wl_surface_commit(Q.scrim);
	if (old) wl_buffer_destroy(old);                     /* sway has its own copy (shm) */
}

/* is the focused sway workspace empty, i.e. is the home screen what the panel covers? (sway IPC GET_WORKSPACES) */
static int q_ws_parse(char *b)
{
	char *o = b;
	int str = 0, depth = 0;
	for (char *p = b; *p; p++) {                        /* drop whitespace outside strings */
		if (str) { *o++ = *p; if (*p == '\\' && p[1]) *o++ = *++p; else if (*p == '"') str = 0; continue; }
		if (*p == '"') str = 1;
		if (!isspace((unsigned char)*p)) *o++ = *p;
	}
	*o = 0;
	char *start = NULL;
	str = 0;
	for (char *p = b; *p; p++) {                        /* each workspace = an object at depth 1 */
		if (str) { if (*p == '\\' && p[1]) p++; else if (*p == '"') str = 0; continue; }
		if (*p == '"') str = 1;
		else if (*p == '{') { if (++depth == 1) start = p; }
		else if (*p == '}' && --depth == 0 && start) {
			char c = p[1];
			p[1] = 0;
			int f = strstr(start, "\"focused\":true") != NULL;
			int e = strstr(start, "\"focus\":[]") != NULL;   /* children, tiled and floating */
			p[1] = c;
			if (f) return e;
		}
	}
	return 0;
}

static int read_full(int fd, void *b, size_t n)
{
	for (size_t got = 0; got < n;) {
		ssize_t r = read(fd, (char *)b + got, n - got);
		if (r <= 0) return 0;
		got += r;
	}
	return 1;
}

static int q_ws_empty(void)
{
	const char *sock = getenv("SWAYSOCK");
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!sock || !*sock || strlen(sock) >= sizeof sa.sun_path) return 0;
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return 0;
	struct timeval tv = { 0, 300000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	char hdr[14] = "i3-ipc", *buf = NULL;
	uint32_t v[2] = { 0, 1 };                          /* payload length, GET_WORKSPACES */
	memcpy(hdr + 6, v, 8);
	int empty = 0;
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0 && write(fd, hdr, 14) == 14 && read_full(fd, hdr, 14) &&
	    !memcmp(hdr, "i3-ipc", 6)) {
		memcpy(v, hdr + 6, 8);
		if (v[0] < 1u << 20 && (buf = malloc(v[0] + 1)) && read_full(fd, buf, v[0])) { buf[v[0]] = 0; empty = q_ws_parse(buf); }
	}
	free(buf);
	close(fd);
	return empty;
}

static void q_ls_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (ls == Q.scrim_ls) {
		/* sway repeats the configure for every layer commit (each frame of the slide): nothing to do then */
		if ((int)w == Q.scrim_w && (int)h == Q.scrim_h && Q.scrim_buf) return;
		Q.scrim_w = w; Q.scrim_h = h;
		if (Q.scrim_buf) { wl_buffer_destroy(Q.scrim_buf); Q.scrim_buf = NULL; }   /* rotated: rebuild */
		q_scrim_attach();
		return;
	}
	if (ls != Q.card_ls) return;
	int bw = (int)w * Q.S, bh = (int)h * Q.S;
	if (Q.configured && (int)w == Q.cw && Q.buf && bw == Q.bw && bh == Q.bh) return;   /* repeated (every frame) */
	QLOG("configure card %ux%u", w, h);
	if ((int)w != Q.cw && w > 0) { Q.cw = w; q_layout(); }    /* full width: follows rotation */
	if (!Q.buf || bw != Q.bw || bh != Q.bh) {
		if (Q.buf) { wl_buffer_destroy(Q.buf); munmap(Q.pix, Q.size); Q.buf = NULL; }
		Q.bw = bw; Q.bh = bh; Q.size = (size_t)bw * bh * 4;
		if (memfd_buffer("milux-quick", bw, bh, WL_SHM_FORMAT_ARGB8888, &Q.pix, &Q.buf) < 0) { Q.buf = NULL; q_destroy(); return; }
		wl_buffer_add_listener(Q.buf, &q_buf_l, NULL);
		Q.busy = 0;
		Q.dirty[QE_ALL] = 1;
	}
	struct wl_region *rg = wl_compositor_create_region(comp);      /* not the shadow band */
	wl_region_add(rg, 0, 0, w, Q.cb);
	wl_surface_set_input_region(Q.card, rg);
	wl_region_destroy(rg);
	Q.configured = 1;
}
static void q_ls_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; q_destroy(); }
static const struct zwlr_layer_surface_v1_listener q_ls_l = { q_ls_configure, q_ls_closed };

/* the clock starts at the first animation frame (a_t0 = 0), so the time the first draw takes is not skipped;
 * ease: QZ_DECEL entering, QZ_ACCEL leaving (Material 3 emphasized), QZ_SPRING after a finger lets go */
enum { QZ_DECEL, QZ_ACCEL, QZ_SPRING };
static void q_animate(float to, int ms, int ease)
{
	Q.a_from = Q.off; Q.a_to = to; Q.a_t0 = 0; Q.a_ms = ms * slow; Q.a_ease = ease; Q.anim = 1; Q.frames = 0; Q.a_v0 = 0;
}
static void q_spring(float to, float v0)      /* v0: the finger's velocity along off (px/ms) */
{
	q_animate(to, 600, QZ_SPRING);
	Q.a_v0 = v0 > 3 ? 3 : v0 < -3 ? -3 : v0;
}

/* the backdrop surface, created before the card (layer surfaces stack in creation order) */
static void q_scrim_create(void)
{
	uint32_t all = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
	Q.scrim = wl_compositor_create_surface(comp);
	if (vporter) Q.vp = wp_viewporter_get_viewport(vporter, Q.scrim);
	Q.scrim_ls = zwlr_layer_shell_v1_get_layer_surface(lshell, Q.scrim, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-quick-scrim");
	zwlr_layer_surface_v1_set_anchor(Q.scrim_ls, all);
	zwlr_layer_surface_v1_set_exclusive_zone(Q.scrim_ls, -1);
	zwlr_layer_surface_v1_set_size(Q.scrim_ls, 0, 0);
	zwlr_layer_surface_v1_add_listener(Q.scrim_ls, &q_ls_l, NULL);
	wl_surface_commit(Q.scrim);
}

static void q_open_at(int pull)
{
	ui_boost();       /* GPU, CPU and memory clocks up before the first frame: at the idle clock a finger pull ran at ~30 fps */
	if (Q.open) {
		if (pull) { Q.closing = 0; Q.anim = 0; Q.pulling = 1; }
		else if (Q.closing) { Q.closing = 0; q_animate(0, 280, QZ_DECEL); }
		return;
	}
	if (!lshell || !comp || !shm) return;
	q_log_open(pull);
	if (down) cancel();                                  /* a finger on the grid when the panel comes: not a tap */
	Q.S = cfg.quick_scale ? cfg.quick_scale : out_scale;
	Q.icon_px = 24 * Q.S;
	if (q_prewarm(Q.icon_px)) { /* first use at this scale: icons appear from the next open */ }
	q_load_icons();
	Q.cw = 0;                                          /* the configure brings the output width */
	q_layout();
	Q.blur = q_ws_empty();
	if (debug) fprintf(stderr, "milux-home: quick: empty workspace %d, blurred wallpaper %dx%d\n", Q.blur, wsm_w, wsm_h);
	Q.elem = Q.slider = Q.confirm = -1;
	Q.down = Q.drag = 0;
	q_read_state();
	Q.scrim_hold = pull;                        /* a pull shows it once the finger moves (a tap on the bar: never) */
	q_scrim_create();
	Q.card = wl_compositor_create_surface(comp);
	Q.card_ls = zwlr_layer_shell_v1_get_layer_surface(lshell, Q.card, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-quick");
	zwlr_layer_surface_v1_set_anchor(Q.card_ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(Q.card_ls, -1);
	zwlr_layer_surface_v1_set_size(Q.card_ls, 0, Q.ch);
	/* 1 px shows: sway uploads the card's texture (~90 ms) before the slide starts, not on its first frame */
	Q.off = Q.ch - 1;
	zwlr_layer_surface_v1_set_margin(Q.card_ls, -(Q.ch - 1), 0, 0, 0);
	zwlr_layer_surface_v1_set_keyboard_interactivity(Q.card_ls, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	zwlr_layer_surface_v1_add_listener(Q.card_ls, &q_ls_l, NULL);
	wl_surface_commit(Q.card);
	Q.open = 1; Q.closing = 0;
	Q.margin = -(Q.ch - 1);
	if (pull) { Q.pulling = 1; Q.anim = 0; }
	else q_animate(0, 320, QZ_DECEL);
	q_flag(1);
	QLOG("set up (blurred backdrop %d, card %d px high)", Q.blur, Q.ch);
}

static void q_open(void) { q_open_at(0); }

static void q_close(void)
{
	if (!Q.open || Q.closing) return;
	Q.closing = 1;
	Q.confirm = -1;
	q_animate(Q.ch, 200, QZ_ACCEL);
}

static void q_toggle(int action)   /* 0 toggle, 1 open, 2 close */
{
	if (action == 1 || (action == 0 && (!Q.open || Q.closing))) q_open();
	else q_close();
}

/* called by the main loop: animation step + redraw of dirty elements, one commit */
static void q_flush(void)
{
	if (!Q.open || !Q.card || !Q.configured) return;
	if (Q.frame_pending && now_ms() - Q.frame_at > 40) Q.frame_pending = 0;   /* off screen: no callbacks */
	int any = 0, commit = 0, full = 0, drew = 0;
	for (int e = 0; e <= QE_ALL; e++) any |= Q.dirty[e];
	if (any && !Q.busy && Q.buf && (!Q.frame_pending || !Q.down)) {
		long long d0 = q_log ? now_us() : 0;
		target(Q.pix, Q.bw, Q.bh);
		if (Q.dirty[QE_ALL]) {
			full = 1;
			q_draw_card();
			wl_surface_damage_buffer(Q.card, 0, 0, Q.bw, Q.bh);
		} else
			for (int e = 0; e < QE_ALL; e++)
				if (Q.dirty[e]) { q_draw_elem(e); rect r = q_px(q_r[e]); wl_surface_damage_buffer(Q.card, r.x, r.y, r.w, r.h); }
		QLOG("drew %s in %.1f ms", full ? "the card" : "elements", (now_us() - d0) / 1000.0);
		drew = 1;
		memset(Q.dirty, 0, sizeof Q.dirty);
		wl_surface_set_buffer_scale(Q.card, Q.S);
		wl_surface_attach(Q.card, Q.buf, 0, 0);
		Q.busy = 1;
		commit = 1;
	}
	if (Q.anim && !Q.frame_pending && !(full && !Q.a_t0)) {   /* a fresh card is uploaded first (~90 ms) */
		long long now = now_ms();
		if (!Q.a_t0) Q.a_t0 = now - 16;              /* the first frame moves already: a still one gets no callback */
		float t = (now - Q.a_t0) / (float)Q.a_ms;
		if (t >= 1) t = 1;
		if (Q.a_ease == QZ_SPRING) {
			float tt = (now - Q.a_t0) / (float)slow, x = spring(Q.a_from - Q.a_to, Q.a_v0, tt);
			Q.off = Q.a_to + x;
			t = tt > 40 && fabsf(x) < 0.5f ? 1 : t;
			if (t >= 1) Q.off = Q.a_to;
		} else Q.off = Q.a_from + (Q.a_to - Q.a_from) * (Q.a_ease == QZ_ACCEL ? EZ_ACCEL(t) : EZ_DECEL(t));
		if (Q.off < 0) Q.off = 0;
		if (Q.off > Q.ch) Q.off = Q.ch;
		if (Q.closing && Q.off >= Q.ch - 1) t = 1;    /* gone from the screen (no more callbacks): done */
		Q.frames++;
		if (t >= 1) {
			Q.anim = 0;
			if (debug) fprintf(stderr, "milux-home: quick slide %s: %d frames in %lld ms\n", Q.closing ? "out" : "in", Q.frames, now - Q.a_t0);
			QLOG("slide %s done: %d frames in %lld ms", Q.closing ? "out" : "in", Q.frames, now - Q.a_t0);
			if (Q.closing) { q_destroy(); return; }
		}
		zwlr_layer_surface_v1_set_margin(Q.card_ls, -(int)(Q.off + 0.5f), 0, 0, 0);
		Q.margin = -(int)(Q.off + 0.5f);
		commit = 1;
	}
	if (Q.pulling && !Q.anim && !Q.frame_pending) {        /* follow the finger, one margin per frame */
		int m = -(int)(Q.off + 0.5f);
		if (m != Q.margin) {
			zwlr_layer_surface_v1_set_margin(Q.card_ls, m, 0, 0, 0); Q.margin = m; commit = 1;
			if (debug) { long long n = now_ms(); if (Q.pf_last && n - Q.pf_last > Q.pf_max) Q.pf_max = n - Q.pf_last; Q.pf_last = n; Q.pf_n++; }
		}
	}
	if (!commit) return;
	QLOG("commit: margin %d%s", Q.margin, drew ? ", new pixels" : "");
	if (Q.anim || Q.down || Q.pulling) {
		struct wl_callback *cb = wl_surface_frame(Q.card);
		wl_callback_add_listener(cb, &q_frame_l, NULL);
		Q.frame_pending = 1;
		Q.frame_at = now_ms();
	}
	wl_surface_commit(Q.card);
}

static int q_timeout(void)          /* ms until the panel needs the loop again, -1 = never */
{
	if (!Q.open) return -1;
	long long t = now_ms();
	int to = -1;
	if (Q.anim) to = Q.frame_pending ? 40 : 0;
	if (Q.pulling && Q.frame_pending) to = 40;
	if (Q.confirm >= 0) { int c = Q.confirm_until > t ? (int)(Q.confirm_until - t) : 0; if (to < 0 || c < to) to = c; }
	if (Q.reprobe_at) { int c = Q.reprobe_at > t ? (int)(Q.reprobe_at - t) : 0; if (to < 0 || c < to) to = c; }
	return to;
}

static void q_tick(void)            /* after poll: timers */
{
	if (!Q.open) return;
	long long t = now_ms();
	if (Q.confirm >= 0 && t >= Q.confirm_until) { Q.dirty[Q.confirm] = 1; Q.confirm = -1; }
	if (Q.reprobe_at && t >= Q.reprobe_at) {
		Q.reprobe_at = 0;
		if (Q.rd_reprobe && Q.slider < 0) {
			Q.rd_reprobe = 0;
			q_read_state();
			Q.dirty[QE_BRIGHT] = 1;
			for (int i = 0; i < QT_N; i++) Q.dirty[QE_T0 + i] = 1;
		} else q_spawn(QK_NET, "nmcli -t -f WIFI radio; nmcli -t -f NAME,TYPE connection show --active");
	}
}

static void q_minute(void) { if (Q.open) Q.dirty[QE_HDR] = 1; }

/* the scheme changed: everything is repainted, the backdrop too */
static void q_theme(void)
{
	if (!Q.open) return;
	Q.dirty[QE_ALL] = 1;
	if (Q.scrim_buf) { wl_buffer_destroy(Q.scrim_buf); Q.scrim_buf = NULL; }
	q_scrim_attach();
}

static void q_mode(void) { if (Q.open) Q.dirty[QE_T0 + T_THEME] = 1; }

/* ---------- actions ---------- */
static void q_launch_radio(void)
{
	for (int i = 0; i < napps; i++)
		if (!strcmp(apps[i].id, "mocha-radio.desktop")) { if (q_dryrun) fprintf(stderr, "milux-home: quick: would launch %s\n", apps[i].path); else launch_app(&apps[i]); return; }
	q_run_sway("mocha-radio");
}

static void q_activate(int e, int longpress)
{
	char c[1024];
	if (e >= QE_P0 && e < QE_N && (e == QE_P0 + P_REBOOT || e == QE_P0 + P_OFF) && Q.confirm != e) {
		if (Q.confirm >= 0) Q.dirty[Q.confirm] = 1;
		Q.confirm = e; Q.confirm_until = now_ms() + 4000; Q.dirty[e] = 1;
		return;
	}
	if (Q.confirm >= 0 && Q.confirm != e) { Q.dirty[Q.confirm] = 1; Q.confirm = -1; }
	switch (e) {
	case QE_T0 + T_WIFI:
		if (longpress && in_path("sxmo_networks.sh")) { q_close(); q_run_sway("sxmo_networks.sh"); break; }
		if (!Q.wifi_known) break;
		Q.wifi = !Q.wifi;
		if (!Q.wifi) Q.ssid[0] = 0;
		q_run(Q.wifi ? "nmcli radio wifi on" : "nmcli radio wifi off");
		Q.reprobe_at = now_ms() + (Q.wifi ? 6000 : 1500);
		break;
	case QE_T0 + T_BT:
		if (!Q.bt_known) break;
		Q.bt = !Q.bt;
		q_run(Q.bt ? "rfkill unblock bluetooth; sxmo_hook_statusbar.sh bluetooth" : "rfkill block bluetooth; sxmo_hook_statusbar.sh bluetooth");
		break;
	case QE_T0 + T_ROT:
		Q.rot_locked = !Q.rot_locked;
		if (Q.rot_locked) q_run("sxmo_jobs.sh stop autorotate");
		else q_run_sway("sxmo_jobs.sh start autorotate sxmo_autorotate.sh");
		break;
	case QE_T0 + T_KBD: q_close(); q_run("\"$HOME/.local/bin/milux-kbd\" show || pkill -USR2 -x wvkbd-mobintl"); break;
	case QE_T0 + T_RADIO: q_close(); q_launch_radio(); break;
	case QE_T0 + T_THEME:
		if (longpress) { q_close(); q_run_sway("milux-settings display"); break; }
		q_run("milux-theme cycle");             /* dark -> light -> auto; the scheme file brings it back */
		break;
	case QE_T0 + T_SETTINGS: q_close(); q_run_sway("milux-settings"); break;
	case QE_T0 + T_EYE:
		if (longpress) {                     /* next warmth, and on */
			Q.ee_k = ee_levels[(ee_level(Q.ee_k) + 1) % 3];
			ee_write(1, Q.ee_k);
			if (Q.ee_on) q_run("pkill -USR1 -x milux-easyeye");
			else q_run_sway("milux-easyeye");
			Q.ee_on = 1;
			break;
		}
		Q.ee_on = !Q.ee_on;
		ee_write(Q.ee_on, Q.ee_k);
		if (Q.ee_on) q_run_sway("milux-easyeye");
		else q_run("pkill -x milux-easyeye");
		break;
	case QE_T0 + T_READ:
		/* backlight, tint, airplane mode, power profile, 30 Hz, no auto-rotation; long press: Settings */
		if (longpress) { q_close(); q_run_sway("milux-settings battery"); break; }
		Q.rd_on = !Q.rd_on;
		q_run(Q.rd_on ? "\"$HOME/.local/bin/milux-reading-mode\" on" : "\"$HOME/.local/bin/milux-reading-mode\" off");
		/* what it changes (brightness, EasyEye, radios, rotation) shows once its commands have run */
		Q.reprobe_at = now_ms() + 3000;
		Q.rd_reprobe = 1;
		break;
	case QE_T0 + T_SENS:
		/* cameras, microphone, location, auto-rotate, auto-brightness (+ radios with full privacy); long press: Settings */
		if (longpress) { q_close(); q_run_sway("milux-settings privacy"); break; }
		/* the state file decides, unless a run of ours is still in flight (a second tap then undoes the first) */
		Q.se_on = now_ms() < Q.se_until ? !Q.se_on : !se_running();
		q_run(Q.se_on ? "milux-sensors off" : "milux-sensors on");
		/* full privacy also switches the radios: everything is read again once it has run (up to ~5 s) */
		Q.se_until = now_ms() + 8000;
		Q.reprobe_at = Q.se_until;
		Q.rd_reprobe = 1;
		break;
	case QE_T0 + T_SHOT:
		q_close();
		snprintf(c, sizeof c, "sleep 0.6; d=\"$HOME/Pictures/Screenshots\"; mkdir -p \"$d\"; f=\"$d/$(date +%%Y%%m%%d-%%H%%M%%S).jpg\"; "
			"grim -t jpeg \"$f\" && { command -v notify-send >/dev/null && notify-send -t 3000 Screenshot \"$f\"; }");
		q_run(c);
		break;
	case QE_P0 + P_LOCK: q_close(); q_run(MN_LOCK_CMD); break;
	case QE_P0 + P_SLEEP:
		q_close();
		/* logind refuses (the device package sets AllowSuspend=no): suspend directly, running the system-sleep hooks */
		q_run("sleep 0.4; systemctl suspend 2>/dev/null || sudo -n sh -c 'for h in /usr/lib/systemd/system-sleep/*; do [ -x \"$h\" ] && \"$h\" pre suspend; done; "
			"echo mem > /sys/power/state; for h in /usr/lib/systemd/system-sleep/*; do [ -x \"$h\" ] && \"$h\" post suspend; done'");
		break;
	case QE_P0 + P_REBOOT: q_close(); q_run("systemctl reboot || sudo -n systemctl reboot"); break;
	case QE_P0 + P_OFF: q_close(); q_run("systemctl poweroff || sudo -n systemctl poweroff"); break;
	}
	Q.confirm = Q.confirm == e ? -1 : Q.confirm;
	Q.dirty[e] = 1;
}

/* ---------- input ---------- */
static int q_owns(struct wl_surface *s) { return s && (s == Q.card || s == Q.scrim) && Q.open; }

static int q_hit(float x, float y)
{
	for (int e = 0; e < QE_N; e++) {
		rect r = q_r[e];
		if (x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h) return e;
	}
	return -1;
}

static void q_slider_set(int e, float x)
{
	rect r = q_r[e];
	float h = r.h, v = (x - r.x - h / 2) / (r.w - h);
	if (v < 0) v = 0;
	if (v > 1) v = 1;
	if (e == QE_BRIGHT) {
		Q.bright = (int)(v * 1000 + 0.5f);
		if (Q.bmax > 0) { Q.set_b_want = 1 + (Q.bmax - 1) * Q.bright / 1000; q_set_brightness(); }
	} else {
		if (!Q.vol_known) return;
		Q.vol = (int)(v * 100 + 0.5f);
		Q.set_v_want = Q.vol;
		q_set_volume();
	}
	Q.dirty[e] = 1;
}

static void q_press(struct wl_surface *s, float x, float y)
{
	if (Q.closing) return;
	Q.down = 1; Q.drag = 0; Q.slider = -1;
	Q.on_scrim = s == Q.scrim;
	Q.dx = x; Q.dy = Q.ly = y - (Q.on_scrim ? 0 : Q.off);    /* screen-ish y: the card moves while dragged */
	Q.lt = Q.down_t = now_ms(); Q.vel = 0;
	Q.elem = Q.on_scrim ? -1 : q_hit(x, y);
	if (Q.elem == QE_BRIGHT || Q.elem == QE_VOL) { Q.slider = Q.elem; q_slider_set(Q.elem, x); }
	else if (Q.elem >= 0) Q.dirty[Q.elem] = 1;
}

static void q_motion(float x, float y)
{
	if (!Q.down) return;
	if (Q.slider >= 0) { q_slider_set(Q.slider, x); return; }
	if (Q.on_scrim) return;
	float sy = y - Q.off;
	long long t = now_ms();
	if (!Q.drag && fabsf(sy - Q.dy) > 12) {
		Q.drag = 1;
		if (Q.elem >= 0) { Q.dirty[Q.elem] = 1; Q.elem = -1; }
	}
	if (Q.drag) {
		float dt = t - Q.lt;
		if (dt > 0) { float v = (Q.ly - sy) / dt; Q.vel = dt > 40 ? v : Q.vel * 0.4f + v * 0.6f; }
		float off = Q.dy - sy;
		if (off < 0) off = 0;
		if (off > Q.ch) off = Q.ch;
		Q.off = off;
		zwlr_layer_surface_v1_set_margin(Q.card_ls, -(int)(off + 0.5f), 0, 0, 0);
		if (!Q.frame_pending) {
			struct wl_callback *cb = wl_surface_frame(Q.card);
			wl_callback_add_listener(cb, &q_frame_l, NULL);
			Q.frame_pending = 1; Q.frame_at = t;
		}
		wl_surface_commit(Q.card);
	} else if (Q.elem >= 0 && q_hit(x, y) != Q.elem) { Q.dirty[Q.elem] = 1; Q.elem = -1; }
	Q.ly = sy; Q.lt = t;
}

static void q_release(void)
{
	if (!Q.down) return;
	Q.down = 0;
	if (Q.on_scrim) { q_close(); return; }
	if (Q.slider >= 0) {
		int e = Q.slider;
		Q.slider = -1; Q.dirty[e] = 1;
		if (e == QE_VOL && !Q.fm) q_run("sxmo_hook_statusbar.sh volume");
		return;
	}
	if (Q.drag) {
		Q.drag = 0;
		if (now_ms() - Q.lt > 80) Q.vel = 0;
		if (Q.off > Q.ch / 4.0f || Q.vel > 0.5f) { Q.closing = 1; Q.confirm = -1; q_spring(Q.ch, Q.vel); }
		else q_spring(0, Q.vel);
		return;
	}
	int e = Q.elem;
	Q.elem = -1;
	if (e >= 0) q_activate(e, now_ms() - Q.down_t >= 500);
}

static void q_cancel(void)
{
	if (Q.elem >= 0) Q.dirty[Q.elem] = 1;
	Q.down = 0; Q.elem = Q.slider = -1;
	if (Q.drag) { Q.drag = 0; q_spring(0, 0); }
}

/* keyboard: only Escape / Back (evdev codes) close the panel; no keymap needed */
static void k_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t sz) { (void)d; (void)k; (void)f; (void)sz; close(fd); }
static void k_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) { (void)d; (void)k; (void)s; (void)sf; (void)keys; }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)d; (void)k; (void)s; (void)sf; }
static void k_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t state)
{
	(void)d; (void)k; (void)s; (void)t;
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
	if (mn_key(key) || rv_key(key)) return;
	if (Q.open && (key == 1 || key == 158 || key == 172)) q_close();
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) { (void)d; (void)k; (void)s; (void)a; (void)b; (void)c; (void)g; }
static void k_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) { (void)d; (void)k; (void)r; (void)dl; }
static const struct wl_keyboard_listener kbd_l = { k_keymap, k_enter, k_leave, k_key, k_mods, k_repeat };

/* ---------- pull-down: the panel follows the finger ----------
 * A thin transparent strip on the OVERLAY layer over Sxmo's bar (a 1x1 buffer stretched by wp_viewporter,
 * nothing else allocated) takes the touches that start at the top edge: once the finger has moved down a
 * little the panel is created and its top margin follows the finger 1:1; on release it opens past 30 % or
 * with a downward fling, otherwise it springs back. Sxmo's downtopedge gesture leaves the panel to us while
 * $XDG_RUNTIME_DIR/milux-pull exists. The session lock covers the strip like everything else. */
#define PULL_H 22
static struct {
	struct wl_surface *s;
	struct zwlr_layer_surface_v1 *ls;
	struct wp_viewport *vp;
	struct wl_buffer *b;
	int w, h, down, active;
	float y0, ly, vel;
	long long lt;
} P;

static void pull_flag(int on)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-pull", rd && *rd ? rd : "/tmp");
	if (on) { int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
	else unlink(p);
}

static void pull_strip_destroy(void)
{
	if (P.vp) wp_viewport_destroy(P.vp);
	if (P.ls) zwlr_layer_surface_v1_destroy(P.ls);
	if (P.s) wl_surface_destroy(P.s);
	if (P.b) wl_buffer_destroy(P.b);
	memset(&P, 0, sizeof P);
	pull_flag(0);
}

static void pull_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if ((int)w == P.w && (int)h == P.h && P.b) { wl_surface_commit(P.s); return; }
	P.w = w; P.h = h;
	if (!P.b) {
		uint32_t *px;
		if (memfd_buffer("milux-pull", 1, 1, WL_SHM_FORMAT_ARGB8888, &px, &P.b) < 0) return;
		*px = 0;                                  /* fully transparent */
		munmap(px, 4);
		wl_surface_attach(P.s, P.b, 0, 0);
		wl_surface_damage_buffer(P.s, 0, 0, 1, 1);
	}
	wp_viewport_set_destination(P.vp, P.w, P.h);
	wl_surface_commit(P.s);
	pull_flag(1);
}
static void pull_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; pull_strip_destroy(); }
static const struct zwlr_layer_surface_v1_listener pull_ls_l = { pull_configure, pull_closed };

static void pull_strip_create(void)
{
	if (!lshell || !comp || !vporter || P.s) return;
	P.s = wl_compositor_create_surface(comp);
	P.vp = wp_viewporter_get_viewport(vporter, P.s);
	P.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, P.s, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-pull");
	zwlr_layer_surface_v1_set_anchor(P.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_size(P.ls, 0, PULL_H);
	zwlr_layer_surface_v1_set_exclusive_zone(P.ls, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(P.ls, 0);
	zwlr_layer_surface_v1_add_listener(P.ls, &pull_ls_l, NULL);
	wl_surface_commit(P.s);
}

static int pull_owns(struct wl_surface *s) { return s && s == P.s; }

static void pull_press(float y)
{
	P.down = 1; P.active = 0;
	P.y0 = P.ly = y; P.lt = now_ms(); P.vel = 0;
	if (!Q.open) q_open_at(1);                 /* prepare the card now: its texture is uploaded before the pull */
}

static void pull_motion(float y)
{
	if (!P.down) return;
	long long t = now_ms();
	float dt = t - P.lt;
	if (dt > 0) { float v = (y - P.ly) / dt; P.vel = dt > 40 ? v : P.vel * 0.4f + v * 0.6f; }
	P.ly = y; P.lt = t;
	if (!P.active) {
		if (y - P.y0 < 8) return;               /* a tap or a sideways touch on the bar: nothing */
		if (!Q.open || Q.closing) q_open_at(1);
		else if (!Q.pulling) { P.down = 0; return; }   /* already open (the card is on top anyway) */
		if (!Q.open) { P.down = 0; return; }
		if (Q.scrim_hold) {                     /* now the backdrop */
			Q.scrim_hold = 0;
			if (Q.scrim_buf) { wl_buffer_destroy(Q.scrim_buf); Q.scrim_buf = NULL; }
			q_scrim_attach();
		}
		P.active = 1;
		P.y0 = y - (Q.ch - Q.off);              /* a closing panel is caught where it is */
		QLOG("finger moved: the pull starts");
	}
	float off = Q.ch - (y - P.y0);
	Q.off = off < 0 ? 0 : off > Q.ch ? Q.ch : off;
}

static void pull_release(void)
{
	if (!P.down) return;
	P.down = 0;
	if (!P.active) { if (Q.open && Q.pulling) q_destroy(); return; }   /* only prepared: a tap */
	if (debug) fprintf(stderr, "milux-home: pull: %d frames, longest gap %lld ms, released at %.0f/%d px, %.2f px/ms\n", Q.pf_n, Q.pf_max, Q.ch - Q.off, Q.ch, P.vel);
	QLOG("finger up at %.0f/%d px, %.2f px/ms", Q.ch - Q.off, Q.ch, P.vel);
	Q.pf_n = 0; Q.pf_max = Q.pf_last = 0;
	if (!Q.open) return;
	P.active = 0;
	Q.pulling = 0;
	if (now_ms() - P.lt > 80) P.vel = 0;
	if (P.vel < -0.4f) { Q.closing = 1; q_spring(Q.ch, -P.vel); }           /* flung back up */
	else if (Q.ch - Q.off > Q.ch * 0.3f || P.vel > 0.4f) q_spring(0, -P.vel);
	else { Q.closing = 1; q_spring(Q.ch, -P.vel); }
}

static void pull_cancel(void)
{
	if (P.active && Q.open) { Q.pulling = 0; Q.closing = 1; q_spring(Q.ch, 0); }
	else if (P.down && Q.open && Q.pulling) q_destroy();          /* prepared on touch-down, never pulled */
	P.down = P.active = 0;
}

/* `milux-home --quick [open|close|toggle]` */
static int home_signal(int action);
static int quick_main(const char *arg)
{
	int action = !arg || !strcmp(arg, "toggle") ? 0 : !strcmp(arg, "open") ? 1 : !strcmp(arg, "close") ? 2 : -1;
	if (action < 0) { fprintf(stderr, "usage: milux-home --quick [open|close|toggle]\n"); return 2; }
	return home_signal(action);
}

/* SIGUSR1 to the running milux-home, the action as its value (0..2 quick panel, 10 + transform: rotation cover) */
static int home_signal(int action)
{
	char p[PATH_MAX], b[32];
	pidfile_path(p, sizeof p);
	if (read_small(p, b, sizeof b) <= 0 || atoi(b) <= 0) return 1;
	int pid = atoi(b);
	char c[32];
	snprintf(p, sizeof p, "/proc/%d/comm", pid);            /* a stale pid file must not signal a stranger */
	if (read_small(p, c, sizeof c) <= 0 || strncmp(c, "milux-home", 10)) return 1;
	union sigval v = { .sival_int = action };
	if (sigqueue(pid, SIGUSR1, v) < 0) return 1;
	return 0;
}
