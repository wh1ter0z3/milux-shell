// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* barclock.c -- the status bar clock on the left of the top bar (Android / iPadOS style). Part of milux-home:
 * #included by milux-home.c after gesture.c, shares its statics (text, blending, buffers, the sway IPC socket).
 *
 * swaybar right-aligns its whole status line, so the clock is our own: a small transparent layer surface on the
 * TOP layer, anchored top-left over swaybar (BOTTOM layer), exclusive zone -1 (it sits on the bar, not under
 * it), an empty input region (taps reach the bar and the pull-down strip). In sway's scene TOP is below
 * fullscreen windows (they hide it as they hide the bar); the session lock and our OVERLAY panels cover it too.
 *
 * Its look follows the bar, read from sway IPC (GET_BAR_CONFIG, then barconfig_update events: milux-theme
 * recolours the bar that way): the statusline colour, the font size (the face is ours, Adwaita Sans, which is
 * what "Sxmo" resolves to), status_edge_padding as the left margin (mirrors the right one). The bar height comes
 * from the workspace area (GET_WORKSPACES: rect.y of the visible workspace), asked again on output / workspace
 * events; the digits are centred in it, as swaybar's are. Shown only for a docked bar at the top.
 *
 * Text: strftime of SXMO_STATUS_DATE_FORMAT (the environment, else Sxmo's profile), default %H:%M, as the status
 * hook did; redrawn on the minute timer (aligned to the minute). The glyphs are scaled to the em size pango uses
 * (pt * 96 / 72 * scale), vertically snapped so the digit height is whole pixels (as hintslight does).
 *
 * The status hook (sxmo_hook_statusbar.sh) drops its right-side `time` component while
 * $XDG_RUNTIME_DIR/milux-clock-left holds the pid of a running milux-home; we write it while the clock is up,
 * remove it when it goes (and at exit) and run the hook's `time` action either way. Cost: ~15 KB buffer. */

static struct {
	int have_cfg, dock_top, bar_h;           /* from IPC; bar_h logical px, 0 = unknown / no bar */
	int pad, pt10;                           /* status_edge_padding (logical), font size in 1/10 pt */
	uint32_t fg; int fg_a;
	int S, w, h, bw, bh, configured, waiting, busy, dirty, flag;
	char fmt[64], text[64];
	long long ask_at;                        /* GET_WORKSPACES again then (after the bar / output settles) */
	struct wl_surface *s;
	struct zwlr_layer_surface_v1 *ls;
	struct wl_buffer *buf;
	uint32_t *pix;
} BC = { .pad = 3, .pt10 = 110, .fg = 0xffffff, .fg_a = 255 };

static void bc_flag(int on)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-clock-left", rd && *rd ? rd : "/tmp");
	if (on) {
		int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (fd >= 0) { char b[24]; int n = snprintf(b, sizeof b, "%d\n", (int)getpid()); if (write(fd, b, n) < 0) { /* ignore */ } close(fd); }
	} else unlink(p);
}

static void bc_set_flag(int on, int run_hook)  /* the right-side time goes / comes back */
{
	if (on == BC.flag) return;
	BC.flag = on;
	bc_flag(on);
	if (run_hook) q_run_sway("sxmo_hook_statusbar.sh time");
}

static void bc_load_format(void)
{
	const char *e = getenv("SXMO_STATUS_DATE_FORMAT");
	snprintf(BC.fmt, sizeof BC.fmt, "%s", e && *e ? e : "");
	if (!BC.fmt[0]) {                        /* Sxmo's profile: export SXMO_STATUS_DATE_FORMAT="..." */
		char p[PATH_MAX], line[256];
		const char *x = getenv("XDG_CONFIG_HOME");
		if (x && *x) snprintf(p, sizeof p, "%s/sxmo/profile", x);
		else snprintf(p, sizeof p, "%s/.config/sxmo/profile", homedir);
		FILE *f = fopen(p, "r");
		while (f && fgets(line, sizeof line, f)) {
			char *k = strstr(line, "SXMO_STATUS_DATE_FORMAT="), *v;
			if (!k || (strchr(line, '#') && strchr(line, '#') < k)) continue;
			v = k + 24;
			char q = *v == '"' || *v == '\'' ? *v++ : 0;
			size_t n = q ? (size_t)(strchr(v, q) ? strchr(v, q) - v : 0) : strcspn(v, " \t\n");
			if (n && n < sizeof BC.fmt) { memcpy(BC.fmt, v, n); BC.fmt[n] = 0; }
		}
		if (f) fclose(f);
	}
	if (!BC.fmt[0]) snprintf(BC.fmt, sizeof BC.fmt, "%%H:%%M");
}

static int bc_format(char *out, size_t n)
{
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	if (!BC.fmt[0]) bc_load_format();
	if (!strftime(out, n, BC.fmt, &tm)) out[0] = 0;
	return out[0] != 0;
}

/* ---------- glyphs at pango's em size ---------- */
static float bc_em(void) { return BC.pt10 / 10.f * 96.f / 72.f * BC.S; }

static float bc_advance(const char *s, float sc)
{
	float w = 0;
	int prev = 0, adv, lsb;
	while (*s) {
		int g = stbtt_FindGlyphIndex(&font, utf8(&s));
		if (prev) w += sc * stbtt_GetGlyphKernAdvance(&font, prev, g);
		stbtt_GetGlyphHMetrics(&font, g, &adv, &lsb);
		w += sc * adv;
		prev = g;
	}
	return w;
}

/* the widest the text gets: every digit as the widest digit (the surface keeps one size all day) */
static int bc_text_w(const char *s, float sc)
{
	char t[64];
	int wd = '0', best = -1, adv, lsb;
	for (int c = '0'; c <= '9'; c++) { stbtt_GetCodepointHMetrics(&font, c, &adv, &lsb); if (adv > best) { best = adv; wd = c; } }
	snprintf(t, sizeof t, "%s", s);
	for (char *p = t; *p; p++) if (*p >= '0' && *p <= '9') *p = (char)wd;
	return (int)ceilf(bc_advance(t, sc));
}

static void bc_draw(void)
{
	memset(BC.pix, 0, (size_t)BC.bw * BC.bh * 4);
	uint8_t *m = calloc((size_t)BC.bw * BC.bh, 1);
	if (!m) return;
	float sx = stbtt_ScaleForMappingEmToPixels(&font, bc_em());
	int x0, y0, x1, y1;
	stbtt_GetCodepointBox(&font, '1', &x0, &y0, &x1, &y1);
	int dh = (int)ceilf(y1 * sx - 0.3f);                       /* digit height, whole px (rounded up, as hintslight does) */
	float sy = y1 > 0 && dh > 0 ? (float)dh / y1 : sx;
	int base = (BC.bh + dh) / 2;                                /* digits centred in the bar */
	float pen = BC.pad * BC.S;
	int prev = 0;
	for (const char *s = BC.text; *s;) {
		int g = stbtt_FindGlyphIndex(&font, utf8(&s)), adv, lsb;
		if (prev) pen += sx * stbtt_GetGlyphKernAdvance(&font, prev, g);
		stbtt_GetGlyphHMetrics(&font, g, &adv, &lsb);
		float fx = pen - floorf(pen);
		stbtt_GetGlyphBitmapBoxSubpixel(&font, g, sx, sy, fx, 0, &x0, &y0, &x1, &y1);
		int gw = x1 - x0, gh = y1 - y0;
		if (gw > 0 && gh > 0 && gw <= 400 && gh <= 400) {
			stbtt_MakeGlyphBitmapSubpixel(&font, gbm, gw, gh, gw, sx, sy, fx, 0, g);
			int ox = (int)floorf(pen) + x0, oy = base + y0;
			for (int j = 0; j < gh; j++)
				for (int i = 0; i < gw; i++) {
					int xx = ox + i, yy = oy + j;
					uint8_t v = gbm[j * gw + i];
					if (v && xx >= 0 && yy >= 0 && xx < BC.bw && yy < BC.bh && v > m[yy * BC.bw + xx]) m[yy * BC.bw + xx] = v;
				}
		}
		pen += sx * adv;
		prev = g;
	}
	uint32_t *sv = cv; int sw = cvw, sh = cvh, a0 = cx0, b0 = cy0, c0 = cx1, d0 = cy1;
	target(BC.pix, BC.bw, BC.bh);
	draw_mask(m, BC.bw, BC.bh, 0, 0, BC.fg, BC.fg_a);
	cv = sv; cvw = sw; cvh = sh; cx0 = a0; cy0 = b0; cx1 = c0; cy1 = d0;
	free(m);
}

/* ---------- the surface ---------- */
static void bc_destroy(void)
{
	if (BC.ls) zwlr_layer_surface_v1_destroy(BC.ls);
	if (BC.s) wl_surface_destroy(BC.s);
	if (BC.buf) { wl_buffer_destroy(BC.buf); munmap(BC.pix, (size_t)BC.bw * BC.bh * 4); }
	BC.ls = NULL; BC.s = NULL; BC.buf = NULL; BC.pix = NULL;
	BC.configured = BC.waiting = BC.busy = 0; BC.w = BC.h = 0;
}

static void bc_buf_release(void *d, struct wl_buffer *b) { (void)d; if (b == BC.buf) BC.busy = 0; else wl_buffer_destroy(b); }
static const struct wl_buffer_listener bc_buf_l = { bc_buf_release };

static void bc_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d; (void)w; (void)h;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	/* sway sends every layer surface the same configure again whenever any of them commits layer state, i.e. on
	 * every frame of the quick panel's slide (its margin): a redraw + commit here each time cost every frame */
	if (BC.configured && !BC.waiting) return;
	BC.configured = 1; BC.waiting = 0;
	BC.dirty = 1;
}
static void bc_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; bc_destroy(); BC.dirty = 1; }
static const struct zwlr_layer_surface_v1_listener bc_ls_l = { bc_configure, bc_closed };

static void bc_hide(void)
{
	if (BC.s) bc_destroy();
	bc_set_flag(0, 1);
}

/* main loop: (re)create, resize, redraw, one commit */
static void bc_flush(void)
{
	if (!BC.dirty) return;
	if (!BC.have_cfg || !BC.dock_top || BC.bar_h <= 0 || !lshell || !comp || !shm) { bc_hide(); BC.dirty = 0; return; }
	if (!bc_format(BC.text, sizeof BC.text)) { bc_hide(); BC.dirty = 0; return; }
	if (BC.s && BC.S != out_scale) bc_destroy();
	BC.S = out_scale;
	int w = (bc_text_w(BC.text, stbtt_ScaleForMappingEmToPixels(&font, bc_em())) + BC.S - 1) / BC.S + 2 * BC.pad, h = BC.bar_h;
	if (!BC.s) {
		BC.s = wl_compositor_create_surface(comp);
		struct wl_region *empty = wl_compositor_create_region(comp);
		wl_surface_set_input_region(BC.s, empty);               /* taps go through to the bar */
		wl_region_destroy(empty);
		BC.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, BC.s, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "milux-barclock");
		zwlr_layer_surface_v1_set_anchor(BC.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
		zwlr_layer_surface_v1_set_exclusive_zone(BC.ls, -1);
		zwlr_layer_surface_v1_set_keyboard_interactivity(BC.ls, 0);
		zwlr_layer_surface_v1_add_listener(BC.ls, &bc_ls_l, NULL);
	}
	if (w != BC.w || h != BC.h) {
		zwlr_layer_surface_v1_set_size(BC.ls, w, h);
		BC.w = w; BC.h = h;
		if (!BC.buf || BC.bw != w * BC.S || BC.bh != h * BC.S) {
			if (BC.buf) {                                       /* sway may still hold it: freed on release */
				munmap(BC.pix, (size_t)BC.bw * BC.bh * 4);
				if (!BC.busy) wl_buffer_destroy(BC.buf);
				BC.buf = NULL; BC.pix = NULL; BC.busy = 0;
			}
			BC.bw = w * BC.S; BC.bh = h * BC.S;
			if (memfd_buffer("milux-barclock", BC.bw, BC.bh, WL_SHM_FORMAT_ARGB8888, &BC.pix, &BC.buf) < 0) { BC.buf = NULL; bc_hide(); BC.dirty = 0; return; }
			wl_buffer_add_listener(BC.buf, &bc_buf_l, NULL);
		}
		BC.configured = 0;                                  /* the new size first, then draw */
	}
	if (!BC.configured) { if (!BC.waiting) { wl_surface_commit(BC.s); BC.waiting = 1; } return; }   /* configure wakes us */
	if (BC.busy) return;                                      /* the release wakes us */
	bc_draw();
	wl_surface_set_buffer_scale(BC.s, BC.S);
	wl_surface_attach(BC.s, BC.buf, 0, 0);
	wl_surface_damage_buffer(BC.s, 0, 0, BC.bw, BC.bh);
	wl_surface_commit(BC.s);
	BC.busy = 1;
	BC.dirty = 0;
	bc_set_flag(1, 1);
}

/* ---------- sway IPC (on Recents' socket, see si_connect / si_message) ---------- */
static void bc_ask(void) { si_send(1, ""); }                  /* GET_WORKSPACES */

static void bc_bar_config(int root)
{
	const char *id = j_s(root, "id");
	if (*id && strcmp(id, "bar-0")) return;
	BC.have_cfg = 1;
	BC.dock_top = !strcmp(j_s(root, "mode"), "dock") && !strcmp(j_s(root, "position"), "top");
	BC.pad = (int)j_n(root, "status_edge_padding", 3);
	const char *f = j_s(root, "font"), *sp = strrchr(f, ' ');
	float pt = sp ? strtof(sp + 1, NULL) : 0;
	if (sp && strstr(sp, "px")) pt = pt * 72.f / 96.f;
	BC.pt10 = pt >= 4 && pt <= 72 ? (int)lrintf(pt * 10) : 110;
	const char *c = j_s(j_get(root, "colors"), "statusline");
	unsigned v = 0;
	if (*c == '#' && strlen(c) >= 7 && sscanf(c + 1, "%6x", &v) == 1) {
		BC.fg = v;
		unsigned a = 255;
		BC.fg_a = strlen(c) >= 9 && sscanf(c + 7, "%2x", &a) == 1 ? (int)a : 255;
	}
	BC.dirty = 1;
	bc_ask();
	BC.ask_at = now_ms() + 600;                               /* the bar re-lays out after this: ask again */
}

static void bc_workspaces(int root)
{
	int h = 0;
	for (int w = root >= 0 && jnd[root].t == J_ARR ? jnd[root].first : -1; w >= 0; w = jnd[w].next)
		if (j_n(w, "visible", 0) != 0) { h = (int)j_n(j_get(w, "rect"), "y", 0); break; }
	if (h > 64) h = 0;                                        /* not a bar */
	if (h != BC.bar_h) { BC.bar_h = h; BC.dirty = 1; }
}

/* called by si_message for the replies / events this file asked for; 1 if handled */
static int bc_ipc(uint32_t type, int root)
{
	if (type == 6 || type == 0x80000004u) { bc_bar_config(root); return 1; }   /* GET_BAR_CONFIG, barconfig_update */
	if (type == 1) { bc_workspaces(root); return 1; }
	if (type == 0x80000000u || type == 0x80000001u) { bc_ask(); if (type == 0x80000001u) BC.ask_at = now_ms() + 600; return 1; }   /* workspace, output */
	return 0;
}

static void bc_minute(void) { BC.dirty = 1; }
static void bc_tick(void) { if (BC.ask_at && now_ms() >= BC.ask_at) { BC.ask_at = 0; bc_ask(); } }
static int bc_timeout(void)
{
	if (!BC.ask_at) return -1;
	long long w = BC.ask_at - now_ms();
	return w > 0 ? (int)w : 0;
}
static void bc_exit(void) { bc_set_flag(0, 1); }
