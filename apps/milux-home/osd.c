/* osd.c -- the MiLux volume / brightness OSD, replacing Sxmo's wob bar. Part of milux-home: #included by
 * milux-home.c after quick.c, shares their statics.
 *
 * Feed: wob's protocol, unchanged for the writers. Sxmo's sxmo_audio.sh / sxmo_brightness.sh and our
 * mocha_vol.sh write a level 0..100 per line into $XDG_RUNTIME_DIR/sxmo.obsock. milux-home owns that FIFO:
 * it makes a fresh one at start (as sxmo_ob.sh does, so a wob still running reads nothing), keeps it open
 * read-write (writers never block), re-makes it if it disappears and removes it on exit (writers then just
 * create a plain file). sxmo_hook_start.sh only starts sxmo_wob when milux-home is not installed.
 * The kind is guessed, as the protocol has none: the backlight moved to that level = brightness; else the FM
 * radio's volume while it plays (mocha_vol.sh); else the speaker volume (0 = muted).
 *
 * Look: an iPadOS-style pill on the OVERLAY layer, top centre over the bar, glass in the scheme's colours: an
 * icon, a level bar that glides to the new level, the number. Slides in, stays OSD_MS after the last
 * change, slides out and is destroyed with its buffer (~270 KB while shown, nothing while hidden). Not shown
 * while the quick panel is open (its slider shows the level) nor in the first seconds after start (login). */

#define OSD_W 300
#define OSD_H 56
#define OSD_TOP 8
#define OSD_MS 1500
enum { OK_VOL, OK_BRIGHT, OK_RADIO };

static struct {
	int fd, kind, level, S, bw, bh, configured, busy, frame_pending, phase, drawn_num, drawn_i, drawn_lvl, bl_raw, len;
	float shown, off, a_from;                 /* off: px above the final position */
	long long t0, frame_at, hide_at, ready_at;
	struct wl_surface *s;
	struct zwlr_layer_surface_v1 *ls;
	struct wl_buffer *buf;
	uint32_t *pix;
	uint8_t *icon;
	char path[PATH_MAX], line[64];
	ino_t ino;
} O = { .fd = -1, .drawn_i = -1, .drawn_lvl = -1, .bl_raw = -1 };
enum { OP_HIDDEN, OP_IN, OP_SHOWN, OP_OUT };

/* ---------- the FIFO ---------- */
static void osd_fifo_open(void)
{
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(O.path, sizeof O.path, "%s/sxmo.obsock", rd && *rd ? rd : "/tmp");
	if (O.fd >= 0) close(O.fd);
	unlink(O.path);
	O.fd = -1;
	if (mkfifo(O.path, 0600) < 0) return;
	O.fd = open(O.path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	struct stat sb;
	O.ino = O.fd >= 0 && !fstat(O.fd, &sb) ? sb.st_ino : 0;
	O.len = 0;
}

static void osd_fifo_check(void)             /* someone (an old sxmo_ob.sh exiting) removed it: make it again */
{
	struct stat sb;
	if (O.fd < 0 || stat(O.path, &sb) || sb.st_ino != O.ino || !S_ISFIFO(sb.st_mode)) osd_fifo_open();
}

static void osd_fifo_close(void)
{
	struct stat sb;
	if (O.fd >= 0 && !stat(O.path, &sb) && sb.st_ino == O.ino) unlink(O.path);
	if (O.fd >= 0) close(O.fd);
	O.fd = -1;
}

static int backlight_raw(int *pct)
{
	static char dir[PATH_MAX];
	if (!dir[0]) {
		DIR *d = opendir("/sys/class/backlight");
		struct dirent *e;
		if (!d) return -1;
		while ((e = readdir(d))) if (e->d_name[0] != '.') { snprintf(dir, sizeof dir, "/sys/class/backlight/%s", e->d_name); break; }
		closedir(d);
		if (!dir[0]) return -1;
	}
	int raw = sysfs_int(dir, "brightness", -1), max = sysfs_int(dir, "max_brightness", 0);
	*pct = max > 0 && raw >= 0 ? (raw * 100 + max / 2) / max : -1;
	return raw;
}

/* ---------- the pill ---------- */
static void osd_destroy(void)
{
	if (O.ls) zwlr_layer_surface_v1_destroy(O.ls);
	if (O.s) wl_surface_destroy(O.s);
	if (O.buf) { wl_buffer_destroy(O.buf); munmap(O.pix, (size_t)O.bw * O.bh * 4); }
	free(O.icon);
	O.ls = NULL; O.s = NULL; O.buf = NULL; O.pix = NULL; O.icon = NULL;
	O.configured = O.busy = O.frame_pending = 0;
	O.phase = OP_HIDDEN; O.drawn_i = O.drawn_lvl = O.drawn_num = -1;
}

static void osd_buf_release(void *d, struct wl_buffer *b) { (void)d; if (b == O.buf) O.busy = 0; }
static const struct wl_buffer_listener osd_buf_l = { osd_buf_release };
static void osd_frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); O.frame_pending = 0; }
static const struct wl_callback_listener osd_frame_l = { osd_frame_done };

static void osd_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d; (void)w; (void)h;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (O.buf) return;
	O.bw = OSD_W * O.S; O.bh = OSD_H * O.S;
	if (memfd_buffer("milux-osd", O.bw, O.bh, WL_SHM_FORMAT_ARGB8888, &O.pix, &O.buf) < 0) { O.buf = NULL; osd_destroy(); return; }
	wl_buffer_add_listener(O.buf, &osd_buf_l, NULL);
	O.configured = 1;
}
static void osd_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; osd_destroy(); }
static const struct zwlr_layer_surface_v1_listener osd_ls_l = { osd_configure, osd_closed };

static int osd_icon_for(int kind, int lvl)
{
	if (kind == OK_BRIGHT) return I_BRIGHT;
	if (kind == OK_RADIO) return I_RADIO;
	return lvl <= 0 ? I_MUTE : lvl < 34 ? I_VOL_LO : lvl < 67 ? I_VOL_MID : I_VOL;
}

static void osd_load_icon(int i)
{
	char png[PATH_MAX];
	int px = 24 * O.S, w, h, n;
	free(O.icon); O.icon = NULL;
	q_icon_cache(i, px, png, sizeof png);
	uint8_t *img = stbi_load(png, &w, &h, &n, 4);
	if (!img) return;
	if (w == px && h == px && (O.icon = malloc((size_t)px * px)))
		for (int k = 0; k < px * px; k++) O.icon[k] = img[k * 4 + 3];
	stbi_image_free(img);
}

static void osd_draw(void)
{
	memset(O.pix, 0, (size_t)O.bw * O.bh * 4);
	uint32_t *sv = cv; int sw = cvw, sh = cvh, a0 = cx0, b0 = cy0, c0 = cx1, d0 = cy1;
	target(O.pix, O.bw, O.bh);
	int S2 = O.S, W = O.bw, H = O.bh, px = 24 * S2;
	round_rect(0, 0, W, H, H / 2, TH.edge, TH.light ? 160 : 40);           /* 1 px light rim */
	round_rect(S2, S2, W - 2 * S2, H - 2 * S2, H / 2 - S2, TH.glass == 0xffffff ? TH.card : TH.glass, TH.light ? 236 : 232);
	if (O.icon) draw_mask(O.icon, px, px, 20 * S2, (H - px) / 2, TH.text, 255);
	char b[8];
	snprintf(b, sizeof b, "%d", O.level);
	int tpx = 15 * S2, tw = text_width(b, tpx);
	draw_text(b, W - 22 * S2 - tw, H / 2, tpx, TH.text);
	int x0 = 58 * S2, x1 = W - 60 * S2, bh = 6 * S2, y = H / 2 - bh / 2;
	round_rect(x0, y, x1 - x0, bh, bh / 2, TH.barbg, TH.barbg_a == 255 ? 255 : TH.light ? 40 : 70);
	int fw = (int)((x1 - x0) * (O.shown < 0 ? 0 : O.shown > 100 ? 100 : O.shown) / 100 + 0.5f);
	if (fw > 0) round_rect(x0, y, fw < bh ? bh : fw, bh, bh / 2, O.kind == OK_BRIGHT ? (TH.light ? 0xe8a400 : 0xffd23f) : TH.barfill, 255);
	cv = sv; cvw = sw; cvh = sh; cx0 = a0; cy0 = b0; cx1 = c0; cy1 = d0;
}

static void osd_show(int kind, int lvl)
{
	if (Q.open || now_ms() < O.ready_at || !lshell || !comp || !shm) return;
	if (lvl < 0) lvl = 0;
	if (lvl > 100) lvl = 100;
	if (!O.s || O.kind != kind) O.shown = lvl;                 /* a new pill (or kind) starts at its level */
	O.kind = kind; O.level = lvl;
	O.hide_at = now_ms() + OSD_MS;
	if (!O.s) {
		O.S = out_scale;
		O.s = wl_compositor_create_surface(comp);
		struct wl_region *empty = wl_compositor_create_region(comp);
		wl_surface_set_input_region(O.s, empty);               /* taps go through */
		wl_region_destroy(empty);
		O.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, O.s, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-osd");
		zwlr_layer_surface_v1_set_anchor(O.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
		zwlr_layer_surface_v1_set_size(O.ls, OSD_W, OSD_H);
		zwlr_layer_surface_v1_set_exclusive_zone(O.ls, -1);
		zwlr_layer_surface_v1_set_keyboard_interactivity(O.ls, 0);
		O.off = OSD_H + OSD_TOP + 4;
		zwlr_layer_surface_v1_set_margin(O.ls, OSD_TOP - (int)O.off, 0, 0, 0);
		zwlr_layer_surface_v1_add_listener(O.ls, &osd_ls_l, NULL);
		wl_surface_commit(O.s);
		O.phase = OP_IN; O.t0 = 0; O.a_from = O.off;
	} else if (O.phase == OP_OUT) { O.phase = OP_IN; O.t0 = 0; O.a_from = O.off; }
}

/* the FIFO has data: the last complete number counts */
static void osd_read(void)
{
	char b[512];
	ssize_t r;
	int val = -1;
	while ((r = read(O.fd, b, sizeof b)) > 0)
		for (ssize_t i = 0; i < r; i++) {
			if (b[i] == '\n') {
				O.line[O.len] = 0;
				if (isdigit((unsigned char)O.line[0])) val = atoi(O.line);
				O.len = 0;
			} else if (O.len < (int)sizeof O.line - 1) O.line[O.len++] = b[i];
		}
	if (val < 0) return;
	int pct, raw = backlight_raw(&pct), kind;
	if (raw >= 0 && raw != O.bl_raw && pct >= 0 && abs(pct - val) <= 2) kind = OK_BRIGHT;
	else kind = fm_running() ? OK_RADIO : OK_VOL;
	O.bl_raw = raw;
	if (debug) fprintf(stderr, "milux-home: osd %s %d\n", kind == OK_BRIGHT ? "brightness" : kind == OK_RADIO ? "radio" : "volume", val);
	osd_show(kind, val);
}

/* called by the main loop: animation step + redraw, one commit */
static void osd_flush(void)
{
	if (!O.s) return;
	if (Q.open) { osd_destroy(); return; }
	if (!O.configured) return;
	long long t = now_ms();
	if (O.frame_pending && t - O.frame_at > 40) O.frame_pending = 0;
	if (O.frame_pending) return;
	int commit = 0, moving = 0;
	if (O.phase == OP_SHOWN && t >= O.hide_at) { O.phase = OP_OUT; O.t0 = 0; O.a_from = O.off; }
	if (O.phase == OP_IN || O.phase == OP_OUT) {
		if (!O.t0) O.t0 = t - 16;
		float k = (t - O.t0) / (float)((O.phase == OP_IN ? 280 : 180) * slow), to = O.phase == OP_IN ? 0 : OSD_H + OSD_TOP + 4;
		if (k >= 1) k = 1;
		float e = O.phase == OP_IN ? EZ_DECEL(k) : EZ_ACCEL(k);      /* Material 3 emphasized */
		O.off = O.a_from + (to - O.a_from) * e;
		if (k >= 1) {
			if (O.phase == OP_OUT) { osd_destroy(); return; }
			O.phase = OP_SHOWN;
		}
		zwlr_layer_surface_v1_set_margin(O.ls, OSD_TOP - (int)(O.off + 0.5f), 0, 0, 0);
		commit = moving = 1;
	}
	if (fabsf(O.shown - O.level) > 0.4f) { O.shown += (O.level - O.shown) * 0.35f; moving = 1; }
	else O.shown = O.level;
	int ic = osd_icon_for(O.kind, O.level), lv = (int)(O.shown * 4);
	if (!O.busy && (ic != O.drawn_i || lv != O.drawn_lvl || O.level != O.drawn_num)) {
		if (ic != O.drawn_i) osd_load_icon(ic);
		osd_draw();
		O.drawn_i = ic; O.drawn_lvl = lv; O.drawn_num = O.level;
		wl_surface_set_buffer_scale(O.s, O.S);
		wl_surface_attach(O.s, O.buf, 0, 0);
		wl_surface_damage_buffer(O.s, 0, 0, O.bw, O.bh);
		O.busy = 1;
		commit = 1;
	}
	if (!commit) return;
	if (moving) {
		struct wl_callback *cb = wl_surface_frame(O.s);
		wl_callback_add_listener(cb, &osd_frame_l, NULL);
		O.frame_pending = 1;
		O.frame_at = t;
	}
	wl_surface_commit(O.s);
}

static int osd_timeout(void)
{
	if (!O.s) return -1;
	if (O.phase != OP_SHOWN || fabsf(O.shown - O.level) > 0.4f || O.busy) return O.frame_pending ? 40 : 16;
	long long w = O.hide_at - now_ms();
	return w > 0 ? (int)w : 0;
}
