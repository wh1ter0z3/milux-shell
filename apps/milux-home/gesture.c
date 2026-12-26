// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* gesture.c -- the bottom-edge gesture, Android/iPad style (home.conf edge_gestures=1; off by default). Part of
 * milux-home: #included after recents.c, shares its statics.
 *
 * A thin transparent strip on the OVERLAY layer along the bottom edge (a 1x1 buffer stretched by wp_viewporter,
 * like the pull-down strip at the top) takes the touches that start there:
 *   swipe up and let go (a flick)       -> home (an empty workspace; the app keeps running)
 *   swipe up and hold, or drag past 50 % -> Recents
 *   a short drag back down              -> nothing
 * Recents is requested as soon as the finger has moved 10 px; once it is on screen its entrance follows the
 * finger 1:1 (the backdrop fades and the cards rise with it) and settles with an ease-out after release.
 * While the strip exists $XDG_RUNTIME_DIR/milux-gestures does, and Sxmo's lisgd hook leaves the bottom edge to
 * us and turns the side-edge swipes into Back (mocha_back.sh, the same as the Back key). The strip is hidden while
 * the on-screen keyboard shows (it would cover its bottom row): sway lays the keyboard out above it otherwise.
 */
#define GEST_H 12                    /* logical px */
static struct {
	struct wl_surface *s;
	struct zwlr_layer_surface_v1 *ls;
	struct wp_viewport *vp;
	struct wl_buffer *b;
	int w, h, down, active;
	float y0, ly, vel, p;
	long long lt, still_at;
} G;

static void g_flag(int on)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-gestures", rd && *rd ? rd : "/tmp");
	if (on) { int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
	else unlink(p);
}

static void g_strip_destroy(void)
{
	if (G.vp) wp_viewport_destroy(G.vp);
	if (G.ls) zwlr_layer_surface_v1_destroy(G.ls);
	if (G.s) wl_surface_destroy(G.s);
	if (G.b) wl_buffer_destroy(G.b);
	memset(&G, 0, sizeof G);
	g_flag(0);
}

static void g_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if ((int)w == G.w && (int)h == G.h && G.b) { wl_surface_commit(G.s); return; }
	G.w = w; G.h = h;
	if (!G.b) {
		uint32_t *px;
		if (memfd_buffer("milux-gesture", 1, 1, WL_SHM_FORMAT_ARGB8888, &px, &G.b) < 0) return;
		*px = 0;
		munmap(px, 4);
		wl_surface_attach(G.s, G.b, 0, 0);
		wl_surface_damage_buffer(G.s, 0, 0, 1, 1);
	}
	wp_viewport_set_destination(G.vp, G.w, G.h);
	wl_surface_commit(G.s);
	g_flag(1);
}
static void g_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; g_strip_destroy(); }
static const struct zwlr_layer_surface_v1_listener g_ls_l = { g_configure, g_closed };

static void g_strip_create(void)
{
	if (!cfg.edge_gestures || !lshell || !comp || !vporter || G.s) return;
	G.s = wl_compositor_create_surface(comp);
	G.vp = wp_viewporter_get_viewport(vporter, G.s);
	G.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, G.s, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-gesture");
	zwlr_layer_surface_v1_set_anchor(G.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_size(G.ls, 0, GEST_H);
	zwlr_layer_surface_v1_set_exclusive_zone(G.ls, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(G.ls, 0);
	zwlr_layer_surface_v1_add_listener(G.ls, &g_ls_l, NULL);
	wl_surface_commit(G.s);
}

/* the on-screen keyboard (our wvkbd keeps $XDG_RUNTIME_DIR/wvkbd.visible): no strip over its bottom row */
static void g_keyboard_check(void)
{
	if (!cfg.edge_gestures) { if (G.s) g_strip_destroy(); return; }
	char p[PATH_MAX], b[8] = "";
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/wvkbd.visible", rd && *rd ? rd : "/tmp");
	int kbd = read_small(p, b, sizeof b) > 0 && b[0] == '1';
	if (kbd && G.s && !G.down) g_strip_destroy();
	else if (!kbd && !G.s) g_strip_create();
}

static int g_owns(struct wl_surface *s) { return s && s == G.s; }

static void g_press(float y)
{
	G.down = 1; G.active = 0; G.p = 0;
	G.y0 = G.ly = y; G.lt = G.still_at = now_ms(); G.vel = 0;
}

static void g_motion(float y)
{
	if (!G.down) return;
	long long t = now_ms();
	float dt = t - G.lt;
	if (dt > 0) { float v = (y - G.ly) / dt; G.vel = dt > 40 ? v : G.vel * 0.4f + v * 0.6f; }
	if (fabsf(y - G.ly) > 1.5f * dt / 16.0f + 1) G.still_at = t;   /* still = under ~0.1 px/ms */
	G.ly = y; G.lt = t;
	float up = G.y0 - y;
	if (!G.active) {
		if (up < 10) return;
		G.active = 1;
		if (Q.open) q_close();
		rv_open();
	}
	float range = (RV.h ? RV.h : ui_h ? ui_h : 1000) * 0.3f;
	G.p = up / range;
	if (G.p < 0) G.p = 0;
	if (G.p > 1) G.p = 1 + (G.p - 1) / 4;                 /* a little rubber band past the end */
	rv_pull(G.p);
}

static void g_release(void)
{
	if (!G.down) return;
	G.down = 0;
	if (!G.active) return;                                 /* a tap on the strip */
	G.active = 0;
	long long t = now_ms();
	if (t - G.lt > 80) G.vel = 0;
	int held = t - G.still_at >= 180 && G.p >= 0.2f;
	if (debug) fprintf(stderr, "milux-home: gesture: up %.0f %%, %.2f px/ms, held %d\n", G.p * 100, G.vel, held);
	if (!held && G.vel < -0.5f && G.p < 0.9f) rv_pull_end(2);          /* flick: home */
	else if (held || G.p >= 0.5f || G.vel < -0.5f) rv_pull_end(1);     /* Recents */
	else rv_pull_end(0);                                               /* back down: nothing */
	g_keyboard_check();
}

static void g_cancel(void)
{
	if (G.active) rv_pull_end(0);
	G.down = G.active = 0;
}
