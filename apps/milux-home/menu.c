// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* menu.c -- MiLux menus: the power menu (hold Power) and the app menu (hold the left navigation key), replacing
 * Sxmo's bemenu menus. Part of milux-home: #included by milux-home.c after recents.c, shares its statics.
 *
 * `milux-home --power [open|close|toggle]` (SIGUSR1, value 30 + action) and `milux-home --appmenu [...]` (33 +
 * action); milux-navkeys runs them when Power or the left key is held. $XDG_RUNTIME_DIR/milux-menu.open exists while
 * one is open (Back / Home / Power then close it).
 *
 * Screen: one OVERLAY layer surface "milux-menu", full screen, that takes every touch (outside the card = close). Its
 * content is a 1x1 translucent black buffer stretched by wp_viewporter (a light dim, 4 bytes); the card is its
 * sub-surface (empty input region, hit-tested here), rendered once per state (pressed row, "Tap again", busy) into a
 * throwaway buffer that is destroyed as soon as sway has uploaded it (~0.6 MB for a moment). Opening and closing only
 * change the card's viewport (scale 0.92 -> 1) and the alpha multipliers of card and dim (wp_alpha_modifier):
 * nothing is redrawn per frame. Open: MN_IN_MS, M3 emphasized decelerate; close: MN_OUT_MS, emphasized accelerate.
 * Everything is destroyed when it has closed: no RAM, no wakeups while closed.
 *
 * Power: Power off, Restart, Lock. Restart opens the restart card: Restart MiLux, Restart to recovery (MiLux Recovery),
 * Restart to fastboot, Back. The first tap on Power off or a restart row turns that row into "Tap again ..."
 * (MN_CONFIRM_MS), the second runs it and the row says "Powering off…" until the system goes down. The reboot reason
 * (recovery / bootloader) is set through logind's SetRebootParameter (polkit allows the active user), sudo -n as a
 * fallback.
 * App: the focused window's icon and name (one GET_TREE on Recents' sway connection, asked before anything is
 * drawn), Full screen / Exit full screen, Keyboard, Close app. Nothing focused (the home screen): no menu.
 * MILUX_QUICK_DRYRUN=1 prints the commands instead of running them; MILUX_DEBUG=1 logs request -> first frame.
 */

#define MN_MAXI 5
#define MN_W 304                     /* card width, logical px (less on a narrow screen) */
#define MN_ROW 56
#define MN_GAP 8
#define MN_PAD 12
#define MN_HDR 64                    /* app menu: icon + name */
#define MN_IN_MS 200
#define MN_OUT_MS 140
#define MN_CONFIRM_MS 4000
#define MN_DIM 0x5c                  /* the dim behind, alpha /255 */

enum { MN_POWER, MN_APP, MN_RESTART };                /* MN_RESTART: the power menu's restart card */
enum { MA_OFF, MA_RESTART, MA_LOCK, MA_BOOT, MA_FULL, MA_KBD, MA_CLOSE, MA_REBOOT, MA_RECOVERY, MA_BACK };

static struct {
	int open, closing, configured, kind, w, h, frame_pending, frames, dirty, rendered, want_app;
	struct wl_surface *bg, *card;
	struct zwlr_layer_surface_v1 *ls;
	struct wp_viewport *vp, *cvp;
	struct wl_subsurface *csub;
	struct wp_alpha_modifier_surface_v1 *bgam, *cam;
	struct wl_buffer *dim;
	uint32_t bga, ca;
	int n, item[MN_MAXI], cw, ch, hdr;      /* rows, card size (logical px), header height */
	int pressed, confirm, busy, down, hit0;
	float x0, y0;
	long long confirm_until, busy_until, req_at, frame_at;
	ranim k;                                 /* 0 hidden .. 1 shown */
	int px_, py_, vw, vh;                    /* last card position / viewport sent */
	uint8_t *icon[I_N];
	long win; int fs;                        /* app menu: the window (sway con_id), its fullscreen mode */
	char app_id[96], title[160];
} MN = { .pressed = -1, .confirm = -1, .busy = -1 };

static void mn_flag(int on)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-menu.open", rd && *rd ? rd : "/tmp");
	if (on) { int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
	else unlink(p);
}

static void mn_destroy(void)
{
	if (MN.cam) wp_alpha_modifier_surface_v1_destroy(MN.cam);
	if (MN.bgam) wp_alpha_modifier_surface_v1_destroy(MN.bgam);
	if (MN.cvp) wp_viewport_destroy(MN.cvp);
	if (MN.csub) wl_subsurface_destroy(MN.csub);
	if (MN.card) wl_surface_destroy(MN.card);
	if (MN.vp) wp_viewport_destroy(MN.vp);
	if (MN.ls) zwlr_layer_surface_v1_destroy(MN.ls);
	if (MN.bg) wl_surface_destroy(MN.bg);
	if (MN.dim) wl_buffer_destroy(MN.dim);
	for (int i = 0; i < I_N; i++) free(MN.icon[i]);
	if (MN.open) quiet_until = now_ms() + QUIET_MS;        /* the lifting finger must not reach the grid */
	if (debug && MN.open) fprintf(stderr, "milux-home: menu: closed after %lld ms\n", now_ms() - MN.req_at);
	memset(&MN, 0, sizeof MN);
	MN.pressed = MN.confirm = MN.busy = -1;
	mn_flag(0);
	fonts_drop();
	wl_display_flush(dpy);
}

/* ---------- layout (logical px) and rendering ---------- */
static void mn_layout(void)
{
	MN.cw = MN.w > 0 && MN.w - 32 < MN_W ? MN.w - 32 : MN_W;
	MN.hdr = MN.kind == MN_APP ? MN_HDR : 0;
	MN.ch = 2 * MN_PAD + MN.hdr + MN.n * MN_ROW + (MN.n - 1) * MN_GAP;
}

static rect mn_row(int i) { return (rect){ MN_PAD, MN_PAD + MN.hdr + i * (MN_ROW + MN_GAP), MN.cw - 2 * MN_PAD, MN_ROW }; }

static int mn_icon_of(int a)
{
	switch (a) {
	case MA_OFF: return I_OFF;
	case MA_RESTART: case MA_REBOOT: return I_REBOOT;
	case MA_LOCK: return I_LOCK;
	case MA_RECOVERY: return I_RECOVERY;
	case MA_BOOT: return I_FASTBOOT;
	case MA_BACK: return I_BACK;
	case MA_FULL: return MN.fs ? I_UNFULL : I_FULL;
	case MA_KBD: return I_KBD;
	default: return I_CLOSE;
	}
}

static const char *mn_label(int a, int state)    /* state: 0 normal, 1 confirm, 2 busy */
{
	static const char *const l[][3] = {
		{ "Power off", "Tap again to power off", "Powering off…" },
		{ "Restart…", "Restart…", "Restart…" },
		{ "Lock", "Lock", "Lock" },
		{ "Restart to fastboot", "Tap again for fastboot", "Restarting…" },
		{ "Full screen", "Full screen", "Full screen" },
		{ "Keyboard", "Keyboard", "Keyboard" },
		{ "Close app", "Close app", "Close app" },
		{ "Restart MiLux", "Tap again to restart", "Restarting…" },
		{ "Restart to recovery", "Tap again for recovery", "Restarting…" },
		{ "Back", "Back", "Back" } };
	if (a == MA_FULL && MN.fs) return "Exit full screen";
	return l[a][state];
}

static void mn_load_icons(void)
{
	int px = 24 * S;
	for (int i = 0; i < MN.n; i++) {
		int ic = mn_icon_of(MN.item[i]);
		if (MN.icon[ic]) continue;
		char png[PATH_MAX];
		int w, h, nc;
		q_icon_cache(ic, px, png, sizeof png);
		uint8_t *img = stbi_load(png, &w, &h, &nc, 4);
		if (!img) continue;
		if (w == px && h == px && (MN.icon[ic] = malloc((size_t)px * px)))
			for (int k = 0; k < px * px; k++) MN.icon[ic][k] = img[k * 4 + 3];
		stbi_image_free(img);
	}
}

static void mn_render(void)
{
	int W = MN.cw * S, H = MN.ch * S;
	long long t0 = debug ? now_ms() : 0;
	uint32_t *px, *sv = cv; int s0 = cvw, s1 = cvh, s2 = cx0, s3 = cy0, s4 = cx1, s5 = cy1;
	struct wl_buffer *b = rv_buffer(W, H, &px);
	if (!b) return;
	memset(px, 0, (size_t)W * H * 4);
	target(px, W, H);
	uint32_t card = rv_card_color(), on = rv_on();
	uint32_t row = M3.valid ? M3.secondary_container : TH.qtile, onrow = M3.valid ? M3.on_secondary_container : TH.text;
	uint32_t err = M3.valid ? M3.error : C_LOW, onerr = M3.valid && !TH.light ? 0x5f1412 : 0xffffff;
	round_rect(0, 0, W, H, 28 * S, card, 255);                         /* M3 extra-large shape */
	if (MN.hdr) {                                                       /* the app: icon + name */
		app *a = rv_app(MN.app_id, MN.title);
		const char *name = a ? a->name : MN.app_id[0] ? MN.app_id : MN.title[0] ? MN.title : "App";
		int ip = 36 * S, x = (MN_PAD + 10) * S, cy = (MN_PAD + MN.hdr / 2 - 2) * S;
		uint32_t *ic = rv_icon(a, name, ip);
		if (ic) { blit_pm(ic, ip, ip, x, cy - ip / 2); free(ic); }
		char tt[256];
		int tx = x + ip + 14 * S, maxw = W - tx - 16 * S;
		fit_text(name, 17 * S, maxw, tt, sizeof tt);
		draw_text(tt, tx, cy, 17 * S, on);
	}
	for (int i = 0; i < MN.n; i++) {
		int a = MN.item[i], st = MN.busy == i ? 2 : MN.confirm == i ? 1 : 0;
		rect r = mn_row(i);
		r = (rect){ r.x * S, r.y * S, r.w * S, r.h * S };
		uint32_t bgc = st ? err : row, fg = st ? onerr : onrow;
		round_rect(r.x, r.y, r.w, r.h, r.h / 2, bgc, 255);
		if (MN.pressed == i) round_rect(r.x, r.y, r.w, r.h, r.h / 2, fg, 31);   /* 12 % state layer */
		int ic = mn_icon_of(a), ipx = 24 * S, ix = r.x + 20 * S;
		if (MN.icon[ic]) draw_mask(MN.icon[ic], ipx, ipx, ix, r.y + (r.h - ipx) / 2, fg, 255);
		char tt[128];
		int tx = ix + ipx + 16 * S;
		fit_text(mn_label(a, st), 16 * S, r.x + r.w - 16 * S - tx, tt, sizeof tt);
		draw_text(tt, tx, r.y + r.h / 2, 16 * S, fg);
	}
	cv = sv; cvw = s0; cvh = s1; cx0 = s2; cy0 = s3; cx1 = s4; cy1 = s5;
	rv_attach(MN.card, b, px, W, H, S);
	MN.vw = MN.vh = 0;                                                  /* the viewport goes with it */
	MN.rendered = 1;
	if (debug) fprintf(stderr, "milux-home: menu: card rendered in %lld ms\n", now_ms() - t0);
}

/* ---------- surfaces ---------- */
static void mn_ls_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (!w || !h) return;
	int resized = (int)w != MN.w || (int)h != MN.h;
	if (resized) {
		int ocw = MN.cw;
		MN.w = w; MN.h = h;
		mn_layout();
		if (MN.cw != ocw) MN.rendered = 0;
	}
	if (!MN.dim) {
		uint32_t *px;
		if (memfd_buffer("milux-menu-dim", 1, 1, WL_SHM_FORMAT_ARGB8888, &px, &MN.dim) < 0) { MN.dim = NULL; return; }
		*px = (uint32_t)MN_DIM << 24;
		munmap(px, 4);
		wl_surface_attach(MN.bg, MN.dim, 0, 0);
		wl_surface_damage_buffer(MN.bg, 0, 0, 1, 1);
	}
	if (resized || !MN.configured) { wp_viewport_set_destination(MN.vp, MN.w, MN.h); MN.px_ = MN.py_ = INT_MIN; }
	MN.configured = 1;
	MN.dirty = 1;
}
static void mn_ls_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; mn_destroy(); }
static const struct zwlr_layer_surface_v1_listener mn_ls_l = { mn_ls_configure, mn_ls_closed };
static void mn_frame_done(void *d, struct wl_callback *cb, uint32_t t)
{
	(void)d; (void)t; wl_callback_destroy(cb);
	if (!MN.open) return;                        /* a callback of a menu already destroyed */
	MN.frame_pending = 0;
	if (debug && !MN.frames) fprintf(stderr, "milux-home: menu: first frame %lld ms after the request (at %lld)\n", now_ms() - MN.req_at, now_ms());
	MN.frames++;
}
static const struct wl_callback_listener mn_frame_l = { mn_frame_done };

static void mn_show(int kind)
{
	if (!lshell || !comp || !shm || !subcomp || !vporter) return;
	if (MN.open) {
		if (MN.kind == kind && MN.closing) { MN.closing = 0; ranim_go(&MN.k, 1, MN_IN_MS, RE_DECEL, 0); mn_flag(1); MN.dirty = 1; return; }
		if (MN.kind == kind) return;
		long long req = MN.req_at;
		mn_destroy();
		MN.req_at = req;
	}
	if (Q.open) q_close();
	if (RV.open || RV.want) rv_toggle(2);
	if (down) cancel();
	MN.kind = kind;
	MN.n = 0;
	if (kind == MN_POWER) {
		MN.item[MN.n++] = MA_OFF;
		MN.item[MN.n++] = MA_RESTART;
		MN.item[MN.n++] = MA_LOCK;
	} else if (kind == MN_RESTART) {
		MN.item[MN.n++] = MA_REBOOT;
		MN.item[MN.n++] = MA_RECOVERY;
		MN.item[MN.n++] = MA_BOOT;
		MN.item[MN.n++] = MA_BACK;
	} else {
		MN.item[MN.n++] = MA_FULL;
		MN.item[MN.n++] = MA_KBD;
		MN.item[MN.n++] = MA_CLOSE;
	}
	mn_load_icons();
	uint32_t all = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
	MN.bg = wl_compositor_create_surface(comp);
	MN.vp = wp_viewporter_get_viewport(vporter, MN.bg);
	MN.bgam = amod ? wp_alpha_modifier_v1_get_surface(amod, MN.bg) : NULL;
	MN.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, MN.bg, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-menu");
	zwlr_layer_surface_v1_set_anchor(MN.ls, all);
	zwlr_layer_surface_v1_set_exclusive_zone(MN.ls, -1);
	zwlr_layer_surface_v1_set_size(MN.ls, 0, 0);
	zwlr_layer_surface_v1_set_keyboard_interactivity(MN.ls, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	zwlr_layer_surface_v1_add_listener(MN.ls, &mn_ls_l, NULL);
	MN.card = wl_compositor_create_surface(comp);
	struct wl_region *empty = wl_compositor_create_region(comp);
	wl_surface_set_input_region(MN.card, empty);                 /* every touch goes to the backdrop */
	wl_region_destroy(empty);
	MN.csub = wl_subcompositor_get_subsurface(subcomp, MN.card, MN.bg);
	MN.cvp = wp_viewporter_get_viewport(vporter, MN.card);
	MN.cam = amod ? wp_alpha_modifier_v1_get_surface(amod, MN.card) : NULL;
	MN.bga = MN.ca = 0xffffffffu;
	MN.px_ = MN.py_ = INT_MIN;
	MN.cw = 0;
	wl_surface_commit(MN.bg);
	wl_display_flush(dpy);                       /* the configure comes back while the card renders */
	if (ui_w && ui_h) { MN.w = ui_w; MN.h = ui_h; mn_layout(); mn_render(); }   /* the home surface's size: the output's */
	MN.open = 1;
	MN.k.v = 0;
	ranim_go(&MN.k, 1, MN_IN_MS, RE_DECEL, 0);
	mn_flag(1);
	wl_display_flush(dpy);
	if (debug) fprintf(stderr, "milux-home: menu: %s, surfaces asked %lld ms after the request\n", kind == MN_APP ? "app" : kind == MN_RESTART ? "restart" : "power", now_ms() - MN.req_at);
}

static void mn_close(void)
{
	MN.want_app = 0;
	if (!MN.open || MN.closing) return;
	MN.closing = 1;
	MN.pressed = -1; MN.down = 0;
	ranim_go(&MN.k, 0, MN_OUT_MS, RE_ACCEL, 0);
	MN.dirty = 1;
	mn_flag(0);
}

/* the app menu's GET_TREE came back (recents.c): the focused window, or nothing on the home screen */
static void mn_got_tree(const rwin *w, int n)
{
	if (!MN.want_app) return;
	MN.want_app = 0;
	const rwin *f = NULL;
	for (int i = 0; i < n && !f; i++) if (w[i].focused && w[i].visible) f = &w[i];
	if (!f) { if (debug) fprintf(stderr, "milux-home: menu: no focused app, no app menu\n"); return; }
	MN.win = f->id; MN.fs = f->fs;
	snprintf(MN.app_id, sizeof MN.app_id, "%s", f->app_id);
	snprintf(MN.title, sizeof MN.title, "%s", f->title);
	long win = MN.win; int fs = MN.fs; char aid[96], tt[160];
	memcpy(aid, MN.app_id, sizeof aid); memcpy(tt, MN.title, sizeof tt);
	long long req = MN.req_at;
	if (MN.open) mn_destroy();                    /* (the power menu) */
	MN.win = win; MN.fs = fs; MN.req_at = req;
	memcpy(MN.app_id, aid, sizeof aid); memcpy(MN.title, tt, sizeof tt);
	mn_show(MN_APP);
}
static void mn_tree_failed(void) { if (MN.want_app && debug) fprintf(stderr, "milux-home: menu: no answer from sway\n"); MN.want_app = 0; }

/* `action`: 0 toggle, 1 open, 2 close */
static void mn_toggle(int kind, int action)
{
	int cur = MN.kind == MN_RESTART ? MN_POWER : MN.kind;      /* the restart card is part of the power menu */
	int shown = MN.open && !MN.closing && cur == kind;
	if (action == 2 || (action == 0 && (shown || (kind == MN_APP && MN.want_app)))) {
		if (kind == MN_APP) MN.want_app = 0;
		if (MN.open && cur == kind) mn_close();
		return;
	}
	if (shown) return;
	MN.req_at = now_ms();
	if (debug) fprintf(stderr, "milux-home: menu: %s requested (at %lld)\n", kind == MN_POWER ? "power" : "app", MN.req_at);
	if (kind == MN_POWER) { MN.want_app = 0; mn_show(MN_POWER); return; }
	MN.want_app = 1;
	si_connect();
	if (!si_tree(TQ_MENU)) mn_tree_failed();
}

/* ---------- per frame ---------- */
static void mn_bg_alpha(float a)
{
	if (!MN.bgam) return;
	uint32_t v = a >= 1 ? 0xffffffffu : a <= 0 ? 0 : (uint32_t)(a * 4294967295.0f);
	if (v != MN.bga) { wp_alpha_modifier_surface_v1_set_multiplier(MN.bgam, v); MN.bga = v; }
}

static void mn_place(void)
{
	float k = MN.k.v, s = 0.92f + 0.08f * k;
	int vw = (int)lroundf(MN.cw * s), vh = (int)lroundf(MN.ch * s);
	int x = (MN.w - vw) / 2, y = (MN.h - vh) / 2 + (int)lroundf((1 - k) * 12);
	int commit = 0;
	if (vw != MN.vw || vh != MN.vh) { wp_viewport_set_destination(MN.cvp, vw, vh); MN.vw = vw; MN.vh = vh; commit = 1; }
	if (x != MN.px_ || y != MN.py_) { wl_subsurface_set_position(MN.csub, x, y); MN.px_ = x; MN.py_ = y; }
	if (MN.cam) {
		uint32_t v = k >= 1 ? 0xffffffffu : k <= 0 ? 0 : (uint32_t)(k * 4294967295.0f);
		if (v != MN.ca) { wp_alpha_modifier_surface_v1_set_multiplier(MN.cam, v); MN.ca = v; commit = 1; }
	}
	if (commit) wl_surface_commit(MN.card);                      /* synchronised: shown with the parent's commit */
	mn_bg_alpha(k);
}

static void mn_flush(void)
{
	if (!MN.open || !MN.configured || !MN.bg) return;
	long long now = now_ms();
	if (MN.frame_pending && now - MN.frame_at > 40) MN.frame_pending = 0;   /* not shown: no callbacks */
	if (MN.frame_pending) return;
	int anim = ranim_step(&MN.k, now);
	if (MN.closing && !MN.k.on) { mn_destroy(); return; }
	if (!anim && !MN.dirty) return;
	MN.dirty = 0;
	if (!MN.rendered) mn_render();
	mn_place();
	struct wl_callback *cb = wl_surface_frame(MN.bg);
	wl_callback_add_listener(cb, &mn_frame_l, NULL);
	MN.frame_pending = 1;
	MN.frame_at = now;
	wl_surface_commit(MN.bg);
}

static int mn_timeout(void)
{
	if (!MN.open) return -1;
	if (MN.configured && (MN.k.on || MN.dirty)) return MN.frame_pending ? 40 : 0;
	long long t = now_ms(), w = -1;
	if (MN.confirm >= 0) w = MN.confirm_until - t;
	if (MN.busy >= 0 && (w < 0 || MN.busy_until - t < w)) w = MN.busy_until - t;
	return w < 0 ? (MN.confirm >= 0 || MN.busy >= 0 ? 0 : -1) : (int)w;
}

static void mn_tick(void)
{
	if (!MN.open || MN.closing) return;
	long long t = now_ms();
	if (MN.confirm >= 0 && t >= MN.confirm_until) { MN.confirm = -1; MN.rendered = 0; MN.dirty = 1; }
	if (MN.busy >= 0 && t >= MN.busy_until) { MN.busy = -1; mn_close(); }    /* it did not go down */
}

/* ---------- actions ---------- */
/* the reboot reason through logind (polkit: yes for the active session); `systemctl reboot --reboot-argument` as a
 * user writes /run/systemd/reboot-param itself and fails with EACCES (systemd 263). The reason stays until the next
 * reboot, so Restart MiLux clears it: a recovery/fastboot restart that did not happen must not take a later one there */
#define MN_REASON(r) "busctl call org.freedesktop.login1 /org/freedesktop/login1 " \
	"org.freedesktop.login1.Manager SetRebootParameter s " r

static void mn_switch(int kind)                  /* power menu <-> restart card: a new card, opened like the first */
{
	long long req = now_ms();
	mn_destroy();
	MN.req_at = req;
	mn_show(kind);
}

static void mn_activate(int i)
{
	if (i < 0 || i >= MN.n || MN.busy >= 0) return;
	int a = MN.item[i];
	char c[160];
	if (a == MA_RESTART) { mn_switch(MN_RESTART); return; }
	if (a == MA_BACK) { mn_switch(MN_POWER); return; }
	if ((a == MA_OFF || a == MA_REBOOT || a == MA_RECOVERY || a == MA_BOOT) && MN.confirm != i) {
		MN.confirm = i; MN.confirm_until = now_ms() + MN_CONFIRM_MS;
		MN.rendered = 0; MN.dirty = 1;
		return;
	}
	MN.confirm = -1;
	fprintf(stderr, "milux-home: menu: %s\n", mn_label(a, 0));
	switch (a) {
	case MA_OFF: case MA_REBOOT: case MA_RECOVERY: case MA_BOOT:
		MN.busy = i; MN.busy_until = now_ms() + 15000;
		MN.rendered = 0; MN.dirty = 1;
		q_run(a == MA_OFF ? "sleep 0.2; systemctl poweroff || sudo -n systemctl poweroff" :
			a == MA_REBOOT ? "sleep 0.2; " MN_REASON("''") "; systemctl reboot || sudo -n systemctl reboot" :
			a == MA_RECOVERY ? "sleep 0.2; " MN_REASON("recovery") " && systemctl reboot || "
				"sudo -n systemctl reboot --reboot-argument=recovery" :
			"sleep 0.2; " MN_REASON("bootloader") " && systemctl reboot || "
				"sudo -n systemctl reboot --reboot-argument=bootloader");
		break;
	case MA_LOCK: mn_close(); q_run(MN_LOCK_CMD); break;
	case MA_FULL: mn_close(); snprintf(c, sizeof c, "[con_id=%ld] fullscreen toggle", MN.win); si_cmd(c); break;
	case MA_KBD: mn_close(); q_run("sleep 0.15; \"$HOME/.local/bin/milux-kbd\" show || pkill -USR2 -x wvkbd-mobintl"); break;
	case MA_CLOSE: mn_close(); snprintf(c, sizeof c, "[con_id=%ld] kill", MN.win); si_cmd(c); break;
	}
}

/* ---------- input (every touch lands on the backdrop) ---------- */
static int mn_owns(struct wl_surface *s) { return s && MN.open && s == MN.bg; }

static int mn_hit(float x, float y)              /* row, -1 the card elsewhere, -2 outside */
{
	float cx = (MN.w - MN.cw) / 2.0f, cy = (MN.h - MN.ch) / 2.0f;
	x -= cx; y -= cy;
	if (x < 0 || y < 0 || x >= MN.cw || y >= MN.ch) return -2;
	for (int i = 0; i < MN.n; i++) { rect r = mn_row(i); if (x >= r.x && y >= r.y - MN_GAP / 2 && x < r.x + r.w && y < r.y + r.h + MN_GAP / 2) return i; }
	return -1;
}

static void mn_press(float x, float y)
{
	if (!MN.open || MN.closing) return;
	MN.down = 1; MN.x0 = x; MN.y0 = y;
	MN.hit0 = mn_hit(x, y);
	if (MN.hit0 >= 0 && MN.busy < 0) { MN.pressed = MN.hit0; MN.rendered = 0; MN.dirty = 1; }
}

static void mn_motion(float x, float y)
{
	if (!MN.down || MN.pressed < 0) return;
	if (hypotf(x - MN.x0, y - MN.y0) > 14 || mn_hit(x, y) != MN.pressed) { MN.pressed = -1; MN.rendered = 0; MN.dirty = 1; }
}

static void mn_release(void)
{
	if (!MN.down) return;
	MN.down = 0;
	int p = MN.pressed;
	if (p >= 0) { MN.pressed = -1; MN.rendered = 0; MN.dirty = 1; mn_activate(p); }
	else if (MN.hit0 == -2 && MN.busy < 0) mn_close();          /* outside the card: back */
}

static void mn_cancel(void)
{
	if (!MN.down) return;
	MN.down = 0;
	if (MN.pressed >= 0) { MN.pressed = -1; MN.rendered = 0; MN.dirty = 1; }
}

static int mn_key(uint32_t key)                  /* Escape / Back while the menu has the keyboard */
{
	if (!MN.open || MN.closing || !(key == 1 || key == 158)) return 0;
	if (MN.busy < 0) mn_close();
	return 1;
}

/* `milux-home --power|--appmenu [open|close|toggle]` */
static int menu_main(int kind, const char *arg)
{
	int action = !arg || !strcmp(arg, "toggle") ? 0 : !strcmp(arg, "open") ? 1 : !strcmp(arg, "close") ? 2 : -1;
	if (action < 0) { fprintf(stderr, "usage: milux-home %s [open|close|toggle]\n", kind == MN_POWER ? "--power" : "--appmenu"); return 2; }
	if (getenv("MILUX_DEBUG") && *getenv("MILUX_DEBUG")) fprintf(stderr, "milux-home: menu: signal sent at %lld\n", now_ms());
	return home_signal(30 + 3 * kind + action);
}
