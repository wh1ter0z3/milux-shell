// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* recents.c -- MiLux Recents: the recent apps screen, Android style. Part of milux-home: #included by
 * milux-home.c after osd.c, shares its statics (drawing primitives, text, icons, M3 colours, buffers).
 *
 * Opened and closed with `milux-home --recents [open|close|toggle]` (SIGUSR1, value 20 + action): the left
 * navigation key and the three-finger swipe up run mocha_recents.sh; Back closes, Home closes and goes home.
 *
 * Windows: a persistent sway IPC connection subscribed to `window` events (no polling: it only wakes on window
 * changes) keeps the focus order (most recent first) and removes the thumbnails of closed windows. Opening asks
 * sway for its tree asynchronously (GET_TREE on the same socket), so the main loop never waits for sway. The
 * connection is retried with a back-off if it breaks.
 *
 * Screen: one OVERLAY layer surface "milux-recents" (full screen, exclusive keyboard for Escape), its content a
 * small opaque tinted copy of the blurred wallpaper stretched by wp_viewporter (~90 KB). Every card is two
 * sub-surfaces of it: the header (icon + app name) and the body (the window's thumbnail, or the app icon big on
 * a surface tinted with the icon's colour, with the window title). Cards are rendered once into throwaway
 * buffers that are destroyed as soon as sway has uploaded them (as the wallpaper), and only while they are on
 * or next to the screen; scrolling, swiping and the open / close / launch animations only move sub-surfaces
 * (and scale one with its viewport), nothing is redrawn per frame. Everything exists only while Recents is
 * open: closed, it costs the IPC socket, the focus list and a few KB of state.
 *
 * Gestures: drag sideways = scroll (follows the finger, momentum, snaps to a card); drag a card up = close
 * that app (sway `kill`; the card flies off, the others slide in; an app that ignores the kill simply shows up
 * again next time); tap a card = switch to it (sway focuses it at once under the cover, the card grows into the
 * window's place, then Recents is gone); tap outside the cards = close. "Clear all" at the far end kills every
 * window and goes to an empty workspace.
 *
 * Thumbnails (home.conf recents_thumbnails=1, the default): when Recents opens, the windows visible on the
 * screen are captured once (wlr-screencopy of the output, before our surface maps), downscaled to at most
 * RV_THUMB px (RGB565, ~230 KB each) and kept as files in $XDG_RUNTIME_DIR/milux-recents (tmpfs, at most
 * RV_KEEP, deleted when their window closes). The capture buffer (12.6 MB on the Mi Pad) lives only during it.
 */

#define RV_MAX 24                    /* cards */
#define RV_THUMB 400                 /* thumbnail long side, px */
#define RV_KEEP 12                   /* thumbnails kept */
#define RV_PILL -2                   /* hit: the Clear all button */

/* ---------- a tiny JSON parser (sway's IPC replies): nodes in one array, strings unescaped in place ---------- */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct { int t, first, next; const char *key, *s; double n; } jnode;
static jnode *jnd;
static int jn_n, jn_cap;
static char *jp;

static int j_new(void)
{
	if (jn_n == jn_cap) {
		int nc = jn_cap ? jn_cap * 2 : 256;
		jnode *n = realloc(jnd, sizeof *jnd * nc);
		if (!n) return -1;
		jnd = n; jn_cap = nc;
	}
	jnd[jn_n] = (jnode){ J_NULL, -1, -1, NULL, NULL, 0 };
	return jn_n++;
}

static void j_ws(void) { while (*jp == ' ' || *jp == '\n' || *jp == '\t' || *jp == '\r') jp++; }

static char *j_str(void)             /* jp on the opening quote */
{
	char *o = ++jp, *start = o;
	while (*jp && *jp != '"') {
		if (*jp != '\\') { *o++ = *jp++; continue; }
		jp++;
		switch (*jp) {
		case 'n': *o++ = '\n'; break;
		case 't': *o++ = '\t'; break;
		case 'r': case 'b': case 'f': *o++ = ' '; break;
		case 'u': {
			unsigned c = 0;
			for (int k = 1; k <= 4 && isxdigit((unsigned char)jp[k]); k++) c = c * 16 + (isdigit((unsigned char)jp[k]) ? jp[k] - '0' : (tolower((unsigned char)jp[k]) - 'a' + 10));
			jp += 4;
			if (c >= 0xd800 && c < 0xdc00 && jp[1] == '\\' && jp[2] == 'u') {           /* surrogate pair */
				unsigned d = 0;
				for (int k = 3; k <= 6 && isxdigit((unsigned char)jp[k]); k++) d = d * 16 + (isdigit((unsigned char)jp[k]) ? jp[k] - '0' : (tolower((unsigned char)jp[k]) - 'a' + 10));
				if (d >= 0xdc00 && d < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00); jp += 6; }
			}
			if (c < 0x80) *o++ = c ? c : ' ';
			else if (c < 0x800) { *o++ = 0xc0 | c >> 6; *o++ = 0x80 | (c & 63); }
			else if (c < 0x10000) { *o++ = 0xe0 | c >> 12; *o++ = 0x80 | (c >> 6 & 63); *o++ = 0x80 | (c & 63); }
			else { *o++ = 0xf0 | c >> 18; *o++ = 0x80 | (c >> 12 & 63); *o++ = 0x80 | (c >> 6 & 63); *o++ = 0x80 | (c & 63); }
			break;
		}
		case 0: *o = 0; return start;
		default: *o++ = *jp; break;
		}
		jp++;
	}
	if (*jp == '"') jp++;
	*o = 0;
	return start;
}

static int j_val(int depth)
{
	j_ws();
	if (depth > 96) return -1;
	int i = j_new();
	if (i < 0) return -1;
	char c = *jp;
	if (c == '{' || c == '[') {
		int obj = c == '{', last = -1;
		jnd[i].t = obj ? J_OBJ : J_ARR;
		jp++;
		for (;;) {
			j_ws();
			if (*jp == '}' || *jp == ']') { jp++; break; }
			if (!*jp) return -1;
			const char *k = NULL;
			if (obj) {
				if (*jp != '"') return -1;
				k = j_str();
				j_ws();
				if (*jp == ':') jp++;
			}
			int ch = j_val(depth + 1);
			if (ch < 0) return -1;
			jnd[ch].key = k;
			if (last < 0) jnd[i].first = ch; else jnd[last].next = ch;
			last = ch;
			j_ws();
			if (*jp == ',') jp++;
		}
	} else if (c == '"') { jnd[i].t = J_STR; jnd[i].s = j_str(); }
	else if (c == 't' || c == 'f' || c == 'n') { jnd[i].t = c == 'n' ? J_NULL : J_BOOL; jnd[i].n = c == 't'; while (isalpha((unsigned char)*jp)) jp++; }
	else {
		char *e;
		jnd[i].t = J_NUM; jnd[i].n = strtod(jp, &e);
		if (e == jp) return -1;
		jp = e;
	}
	return i;
}

static int j_parse(char *s) { jn_n = 0; jp = s; return j_val(0); }
static void j_free(void) { if (jn_cap > 4096) { free(jnd); jnd = NULL; jn_cap = 0; } jn_n = 0; }   /* keep a small one */
static int j_get(int o, const char *k)
{
	if (o < 0 || jnd[o].t != J_OBJ) return -1;
	for (int c = jnd[o].first; c >= 0; c = jnd[c].next) if (jnd[c].key && !strcmp(jnd[c].key, k)) return c;
	return -1;
}
static const char *j_s(int o, const char *k) { int c = j_get(o, k); return c >= 0 && jnd[c].t == J_STR ? jnd[c].s : ""; }
static double j_n(int o, const char *k, double def) { int c = j_get(o, k); return c >= 0 && (jnd[c].t == J_NUM || jnd[c].t == J_BOOL) ? jnd[c].n : def; }

/* ---------- motion values: a tween (ms > 0, M3 easing) or a critically damped spring (ms = 0) ---------- */
typedef struct { float v, to, x0, v0; long long t0; int ms, ease, on; } ranim;
enum { RE_DECEL, RE_ACCEL, RE_STD };

static void ranim_go(ranim *a, float to, int ms, int ease, float v0)
{
	a->x0 = a->v - to; a->to = to; a->ms = ms * slow; a->ease = ease; a->v0 = v0; a->t0 = 0;
	a->on = fabsf(a->x0) > 0.01f || fabsf(v0) > 0.001f;
	if (!a->on) a->v = to;
}

static int ranim_step(ranim *a, long long now)       /* 1 while it moves */
{
	if (!a->on) return 0;
	if (!a->t0) a->t0 = now - 16;                    /* the first frame moves already */
	if (now < a->t0) return 1;                       /* delayed start */
	float tt = (now - a->t0) / (float)slow;
	if (a->ms > 0) {
		float k = (now - a->t0) / (float)a->ms;
		if (k >= 1) { a->v = a->to; a->on = 0; return 1; }
		float e = a->ease == RE_ACCEL ? EZ_ACCEL(k) : a->ease == RE_STD ? EZ_STD(k) : EZ_DECEL(k);
		a->v = a->to + a->x0 * (1 - e);
	} else {
		float x = spring(a->x0, a->v0, tt);
		a->v = a->to + x;
		if (tt > 40 && fabsf(x) < 0.5f) { a->v = a->to; a->on = 0; }
	}
	return 1;
}

/* ---------- state ---------- */
typedef struct {
	long id;
	int pid, ws, visible, focused, fs;          /* fs: sway's fullscreen_mode */
	rect wr;                                   /* the window, logical output coordinates */
	char app_id[96], title[160];
} rwin;

typedef struct {
	rwin w;
	char did[128];                             /* its .desktop id, "" if none matched */
	struct wl_surface *body, *hdr;
	struct wl_subsurface *bsub, *hsub;
	struct wp_viewport *bvp;
	struct wp_alpha_modifier_surface_v1 *bam, *ham;
	int shown, gone, bx, by, hx, hy, vw, vh;    /* shown: its buffers are attached; last positions / viewport sent */
	uint32_t ba, ha;                           /* alpha multipliers sent */
	ranim ox, dy;                              /* reflow offset (x), swipe offset (y) */
} rcard;

static struct zwlr_screencopy_manager_v1 *scm;
static struct wp_alpha_modifier_v1 *amod;

static struct {
	int want, waiting, capturing, open, closing, clearing, configured, w, h, bg_stale, dirty;
	struct wl_surface *bg, *pill, *empty, *top;
	struct zwlr_layer_surface_v1 *ls;
	struct wp_viewport *vp;
	struct wp_alpha_modifier_surface_v1 *bgam, *pam;
	struct wl_subsurface *psub, *esub;
	int pill_shown, pill_pressed, empty_shown, ppx, ppy, epx, epy;
	uint32_t bga, pa;
	rcard c[RV_MAX];
	int n;
	int cw, ch, hh, pitch, cx, by, hy, pw, ph, ew, eh;    /* layout, logical px */
	float smax;
	ranim scroll, enter, exk;
	int ex;                                    /* the card growing into its window (a tap), -1 */
	int frame_pending;
	long long frame_at, req_at, shown_at;
	/* the bottom-edge gesture (gesture.c): the entrance follows the finger; a flick goes home instead */
	int pull, home_pending;
	float pullp;
	/* touch */
	int down, mode, hit, caught;
	float x0, y0, lx, ly, v, s0;
	long long t0, lt;
} RV = { .ex = -1, .hit = -1 };

static void rv_destroy(void);
static void rv_home_from(const rwin *w, int n);
static void rv_show(void);
static void rv_got_windows(rwin *w, int n, int refresh);
static void rv_window_closed(long id);
static void rv_window_title(long id, const char *title);
static void rv_thumbs_clear(void);
static void rv_thumb_del(long id);
static void mn_got_tree(const rwin *w, int n);   /* menu.c: the app menu's window */
static void mn_tree_failed(void);
static int bc_ipc(uint32_t type, int root);        /* barclock.c: the bar's config, the workspace area */

/* ---------- sway IPC ---------- */
enum { TQ_SEED, TQ_OPEN, TQ_REFRESH, TQ_MENU };
static struct { int fd; char *b; size_t len, cap; int q[16], qn, backoff; long long retry_at; } SI = { .fd = -1 };
static long mru[64];
static int nmru;

static void mru_del(long id)
{
	for (int i = 0; i < nmru; i++) if (mru[i] == id) { memmove(mru + i, mru + i + 1, sizeof *mru * (nmru - i - 1)); nmru--; return; }
}
static void mru_front(long id)
{
	mru_del(id);
	if (nmru == 64) nmru--;
	memmove(mru + 1, mru, sizeof *mru * nmru);
	mru[0] = id; nmru++;
}
static void mru_back(long id)                    /* seeding: windows not seen yet go after the known ones */
{
	for (int i = 0; i < nmru; i++) if (mru[i] == id) return;
	if (nmru < 64) mru[nmru++] = id;
}
static int mru_pos(long id) { for (int i = 0; i < nmru; i++) if (mru[i] == id) return i; return 1000; }

/* $SWAYSOCK, or the newest live sway-ipc.<uid>.<pid>.sock in $XDG_RUNTIME_DIR (superd may not pass it on) */
static int si_path(char *out, size_t n)
{
	const char *s = getenv("SWAYSOCK");
	if (s && *s && !access(s, F_OK)) { snprintf(out, n, "%s", s); return 1; }
	const char *rd = getenv("XDG_RUNTIME_DIR");
	DIR *d = rd ? opendir(rd) : NULL;
	struct dirent *e;
	int found = 0, best = 0;
	if (!d) return 0;
	while ((e = readdir(d))) {
		unsigned uid; int pid;
		char p[64];
		if (sscanf(e->d_name, "sway-ipc.%u.%d.sock", &uid, &pid) != 2 || uid != getuid()) continue;
		snprintf(p, sizeof p, "/proc/%d", pid);
		if (access(p, F_OK) || pid < best) continue;
		best = pid; found = 1;
		snprintf(out, n, "%s/%s", rd, e->d_name);
	}
	closedir(d);
	return found;
}

static void rv_tree_failed(void);
static void si_fail(void)
{
	if (SI.fd >= 0) { close(SI.fd); if (debug) fprintf(stderr, "milux-home: recents: sway IPC closed\n"); }
	SI.fd = -1; SI.len = 0;
	int open_pending = 0, menu_pending = 0;
	for (int i = 0; i < SI.qn; i++) { open_pending |= SI.q[i] == TQ_OPEN; menu_pending |= SI.q[i] == TQ_MENU; }
	SI.qn = 0;
	SI.backoff = SI.backoff ? (SI.backoff * 2 > 30000 ? 30000 : SI.backoff * 2) : 1000;
	SI.retry_at = now_ms() + SI.backoff;
	if (open_pending) rv_tree_failed();
	if (menu_pending) mn_tree_failed();
}

static int si_send(uint32_t type, const char *payload)
{
	if (SI.fd < 0) return 0;
	size_t n = strlen(payload);
	char hdr[14] = "i3-ipc";
	uint32_t v[2] = { (uint32_t)n, type };
	memcpy(hdr + 6, v, 8);
	struct iovec iov[2] = { { hdr, 14 }, { (void *)payload, n } };
	struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2 };
	ssize_t w = sendmsg(SI.fd, &m, MSG_NOSIGNAL);
	if (w != (ssize_t)(14 + n)) { si_fail(); return 0; }       /* tiny messages: all or nothing */
	return 1;
}

static int si_tree(int why)
{
	if (SI.qn == 16 || !si_send(4, "")) return 0;
	SI.q[SI.qn++] = why;
	return 1;
}

static void si_cmd(const char *cmd)
{
	if (debug) fprintf(stderr, "milux-home: recents: sway: %s\n", cmd);
	if (q_dryrun) return;
	if (!si_send(0, cmd)) {                                   /* no connection: through swaymsg */
		char b[1200];
		if (strchr(cmd, '\'')) return;
		snprintf(b, sizeof b, "swaymsg -q -- '%s'", cmd);
		q_run(b);
	}
}

static void si_connect(void)
{
	if (SI.fd >= 0) return;
	SI.retry_at = 0;
	char p[PATH_MAX];
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	if (!si_path(p, sizeof p) || strlen(p) >= sizeof sa.sun_path) { si_fail(); return; }
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", p);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) { si_fail(); return; }
	if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { close(fd); si_fail(); return; }
	fcntl(fd, F_SETFL, O_NONBLOCK);
	SI.fd = fd; SI.len = 0; SI.qn = 0;
	rv_thumbs_clear();                                        /* (another) sway session: old ids mean nothing */
	if (si_send(2, "[\"window\",\"barconfig_update\",\"workspace\",\"output\"]") && si_tree(TQ_SEED) &&
		si_send(6, "bar-0")) SI.backoff = 0;                  /* the bar clock: the bar's look (barclock.c) */
	if (debug && SI.fd >= 0) fprintf(stderr, "milux-home: recents: sway IPC connected (%s)\n", p);
}

/* the leaf windows of a tree in focus order (each container's "focus" list: most recent child first) */
static void tree_walk(int node, int ws, int vis, rwin *out, int *n, int depth)
{
	if (node < 0 || depth > 40) return;
	const char *type = j_s(node, "type");
	if (!strcmp(type, "workspace")) {
		const char *name = j_s(node, "name");
		ws = (int)j_n(node, "num", -1);
		vis = strcmp(name, "__i3_scratch") != 0;
	}
	int nodes = j_get(node, "nodes"), fl = j_get(node, "floating_nodes"), foc = j_get(node, "focus");
	int kids = (nodes >= 0 && jnd[nodes].first >= 0) || (fl >= 0 && jnd[fl].first >= 0);
	if (!kids && j_get(node, "pid") >= 0 && (!strcmp(type, "con") || !strcmp(type, "floating_con"))) {
		if (*n >= RV_MAX) return;
		rwin *w = &out[(*n)++];
		memset(w, 0, sizeof *w);
		w->id = (long)j_n(node, "id", 0);
		w->pid = (int)j_n(node, "pid", 0);
		w->ws = ws;
		w->focused = j_n(node, "focused", 0) != 0;
		w->fs = (int)j_n(node, "fullscreen_mode", 0);
		w->visible = vis && (j_get(node, "visible") < 0 || j_n(node, "visible", 0) != 0);
		int r = j_get(node, "rect");
		w->wr = (rect){ (int)j_n(r, "x", 0), (int)j_n(r, "y", 0), (int)j_n(r, "width", 0), (int)j_n(r, "height", 0) };
		const char *a = j_s(node, "app_id");
		if (!*a) a = j_s(j_get(node, "window_properties"), "class");
		snprintf(w->app_id, sizeof w->app_id, "%s", a);
		snprintf(w->title, sizeof w->title, "%s", j_s(node, "name"));
		return;
	}
	/* children in focus order, then any the focus list does not name */
	int done[128], nd = 0;
	for (int f = foc >= 0 ? jnd[foc].first : -1; f >= 0 && nd < 128; f = jnd[f].next) {
		long id = (long)jnd[f].n;
		for (int pass = 0; pass < 2; pass++) {
			int arr = pass ? fl : nodes;
			if (arr < 0) continue;
			for (int c = jnd[arr].first; c >= 0; c = jnd[c].next)
				if ((long)j_n(c, "id", -1) == id && nd < 128) { done[nd++] = c; tree_walk(c, ws, vis, out, n, depth + 1); }
		}
	}
	for (int pass = 0; pass < 2; pass++) {
		int arr = pass ? fl : nodes;
		if (arr < 0) continue;
		for (int c = jnd[arr].first; c >= 0; c = jnd[c].next) {
			int seen = 0;
			for (int k = 0; k < nd; k++) seen |= done[k] == c;
			if (!seen) tree_walk(c, ws, vis, out, n, depth + 1);
		}
	}
}

static void si_message(uint32_t type, char *payload)
{
	int root = j_parse(payload);
	if (root < 0) { j_free(); return; }
	if (bc_ipc(type, root)) { j_free(); return; }
	if (type == 0x80000003u) {                                /* window event */
		const char *ch = j_s(root, "change");
		int con = j_get(root, "container");
		long id = (long)j_n(con, "id", 0);
		if (!strcmp(ch, "focus")) mru_front(id);
		else if (!strcmp(ch, "new")) { mru_front(id); if (RV.open && !RV.closing) si_tree(TQ_REFRESH); }
		else if (!strcmp(ch, "close")) { mru_del(id); rv_thumb_del(id); rv_window_closed(id); }
		else if (!strcmp(ch, "title")) rv_window_title(id, j_s(con, "name"));
	} else if (type == 4 && SI.qn > 0) {                      /* GET_TREE */
		int why = SI.q[0];
		memmove(SI.q, SI.q + 1, sizeof *SI.q * --SI.qn);
		rwin w[RV_MAX];
		int n = 0;
		tree_walk(root, -1, 0, w, &n, 0);
		if (why == TQ_SEED) { for (int i = 0; i < n; i++) mru_back(w[i].id); }
		else if (why == TQ_MENU) mn_got_tree(w, n);
		else {
			for (int i = 0; i < n; i++) mru_back(w[i].id);
			for (int i = 0; i < nmru; i++) {                  /* forget windows that are gone */
				int alive = 0;
				for (int k = 0; k < n; k++) alive |= w[k].id == mru[i];
				if (!alive && n < RV_MAX) { mru_del(mru[i]); i--; }
			}
			rv_got_windows(w, n, why == TQ_REFRESH);
		}
	}
	j_free();
}

static void si_read(void)
{
	for (;;) {
		if (SI.cap - SI.len < 4096) {
			size_t nc = SI.cap ? SI.cap * 2 : 16384;
			if (nc > (8u << 20)) { si_fail(); return; }
			char *nb = realloc(SI.b, nc);
			if (!nb) { si_fail(); return; }
			SI.b = nb; SI.cap = nc;
		}
		ssize_t r = read(SI.fd, SI.b + SI.len, SI.cap - SI.len - 1);
		if (r > 0) { SI.len += r; continue; }
		if (r < 0 && errno == EINTR) continue;
		if (r < 0 && errno == EAGAIN) break;
		si_fail();                                            /* EOF: sway went away */
		return;
	}
	size_t off = 0;
	while (SI.len - off >= 14) {
		uint32_t v[2];
		memcpy(v, SI.b + off + 6, 8);
		if (memcmp(SI.b + off, "i3-ipc", 6) || v[0] > (8u << 20)) { si_fail(); return; }
		if (SI.len - off - 14 < v[0]) {                       /* incomplete: room for all of it */
			if (14 + v[0] + 1 > SI.cap) {
				char *nb = realloc(SI.b, 14 + v[0] + 4096);
				if (!nb) { si_fail(); return; }
				SI.b = nb; SI.cap = 14 + v[0] + 4096;
			}
			break;
		}
		char *pl = SI.b + off + 14, keep = pl[v[0]];
		pl[v[0]] = 0;
		si_message(v[1], pl);
		if (SI.fd < 0) return;                                /* failed while handling it */
		pl[v[0]] = keep;
		off += 14 + v[0];
	}
	if (off) { memmove(SI.b, SI.b + off, SI.len - off); SI.len -= off; }
	if (SI.cap > 65536 && SI.len < 16384) {                   /* a big tree came: give the buffer back */
		char *nb = realloc(SI.b, 16384);
		if (nb) { SI.b = nb; SI.cap = 16384; }
	}
}

/* ---------- thumbnails ($XDG_RUNTIME_DIR/milux-recents/<con_id>.t: "MRT1", u16 w, u16 h, RGB565) ---------- */
static void rv_tdir(char *out, size_t n)
{
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(out, n, "%s/milux-recents", rd && *rd ? rd : "/tmp");
}
static void rv_tpath(long id, char *out, size_t n)
{
	char d[PATH_MAX];
	rv_tdir(d, sizeof d);
	snprintf(out, n, "%s/%ld.t", d, id);
}
static void rv_thumb_del(long id) { char p[PATH_MAX]; rv_tpath(id, p, sizeof p); unlink(p); }
static void rv_thumbs_clear(void)
{
	char d[PATH_MAX], p[PATH_MAX];
	rv_tdir(d, sizeof d);
	DIR *dd = opendir(d);
	struct dirent *e;
	if (!dd) return;
	while ((e = readdir(dd))) if (e->d_name[0] != '.') { snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); }
	closedir(dd);
}

static void rv_thumbs_trim(void)                  /* at most RV_KEEP: the oldest go */
{
	char d[PATH_MAX], p[PATH_MAX];
	rv_tdir(d, sizeof d);
	for (;;) {
		DIR *dd = opendir(d);
		struct dirent *e;
		int cnt = 0;
		time_t old = 0;
		char oldp[PATH_MAX] = "";
		if (!dd) return;
		while ((e = readdir(dd))) {
			struct stat sb;
			if (e->d_name[0] == '.') continue;
			snprintf(p, sizeof p, "%s/%s", d, e->d_name);
			if (stat(p, &sb)) continue;
			cnt++;
			if (!oldp[0] || sb.st_mtime < old) { old = sb.st_mtime; snprintf(oldp, sizeof oldp, "%s", p); }
		}
		closedir(dd);
		if (cnt <= RV_KEEP || !oldp[0]) return;
		unlink(oldp);
	}
}

static uint16_t *rv_thumb_load(long id, int *w, int *h)
{
	char p[PATH_MAX];
	rv_tpath(id, p, sizeof p);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return NULL;
	uint8_t hd[8];
	uint16_t *px = NULL;
	if (read(fd, hd, 8) == 8 && !memcmp(hd, "MRT1", 4)) {
		*w = hd[4] | hd[5] << 8; *h = hd[6] | hd[7] << 8;
		size_t n = (size_t)*w * *h * 2;
		if (*w > 0 && *h > 0 && *w <= 2048 && *h <= 2048 && (px = malloc(n)) && !read_full(fd, px, n)) { free(px); px = NULL; }
	}
	close(fd);
	return px;
}

/* ---------- screen capture (wlr-screencopy), once per open, before our surface maps ---------- */
static struct {
	struct zwlr_screencopy_frame_v1 *f;
	struct wl_buffer *b;
	uint32_t *pix;
	size_t size;
	int w, h, stride, fmt, have, yinv, copied;
	long long t0;
} SCP;

static void sc_free(void)
{
	if (SCP.f) zwlr_screencopy_frame_v1_destroy(SCP.f);
	if (SCP.b) wl_buffer_destroy(SCP.b);
	if (SCP.pix) munmap(SCP.pix, SCP.size);
	memset(&SCP, 0, sizeof SCP);
	RV.capturing = 0;
}

static void sc_copy(void)
{
	if (SCP.copied || !SCP.have) return;
	SCP.size = (size_t)SCP.stride * SCP.h;
	int fd = memfd_create("milux-recents-capture", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, SCP.size) < 0) { if (fd >= 0) close(fd); sc_free(); rv_show(); return; }
	SCP.pix = mmap(NULL, SCP.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (SCP.pix == MAP_FAILED) { SCP.pix = NULL; close(fd); sc_free(); rv_show(); return; }
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, SCP.size);
	SCP.b = wl_shm_pool_create_buffer(pool, 0, SCP.w, SCP.h, SCP.stride, SCP.fmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	zwlr_screencopy_frame_v1_copy(SCP.f, SCP.b);
	SCP.copied = 1;
}

static void sc_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride)
{
	(void)d; (void)f;
	if (SCP.have || (fmt != WL_SHM_FORMAT_XRGB8888 && fmt != WL_SHM_FORMAT_ARGB8888)) return;
	SCP.fmt = fmt; SCP.w = w; SCP.h = h; SCP.stride = stride; SCP.have = 1;
	if (zwlr_screencopy_manager_v1_get_version(scm) < 3) sc_copy();
}
static void sc_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl) { (void)d; (void)f; SCP.yinv = fl & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT; }
static void sc_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c);
static void sc_failed(void *d, struct zwlr_screencopy_frame_v1 *f)
{
	(void)d; (void)f;
	if (debug) fprintf(stderr, "milux-home: recents: screen capture failed\n");
	sc_free();
	rv_show();
}
static void sc_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)d; (void)f; (void)x; (void)y; (void)w; (void)h; }
static void sc_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h) { (void)d; (void)f; (void)fmt; (void)w; (void)h; }
static void sc_bdone(void *d, struct zwlr_screencopy_frame_v1 *f)
{
	(void)d; (void)f;
	if (!SCP.have) { sc_failed(NULL, NULL); return; }
	sc_copy();
}
static const struct zwlr_screencopy_frame_v1_listener sc_l = { sc_buffer, sc_flags, sc_ready, sc_failed, sc_damage, sc_dmabuf, sc_bdone };

/* a logical point (in px of the output scale) -> the captured buffer, which has the output's own orientation */
static inline const uint32_t *sc_at(int lx, int ly, int Wt, int Ht)
{
	int bx, by;
	switch (out_transform & 3) {
	case 1: bx = ly; by = Wt - 1 - lx; break;                 /* 90 */
	case 2: bx = Wt - 1 - lx; by = Ht - 1 - ly; break;        /* 180 */
	case 3: bx = Ht - 1 - ly; by = lx; break;                 /* 270 */
	default: bx = lx; by = ly; break;
	}
	if (SCP.yinv) by = SCP.h - 1 - by;
	if (bx < 0) bx = 0;
	if (by < 0) by = 0;
	if (bx >= SCP.w) bx = SCP.w - 1;
	if (by >= SCP.h) by = SCP.h - 1;
	return (const uint32_t *)((const char *)SCP.pix + (size_t)by * SCP.stride) + bx;
}

static void sc_thumb(const rwin *w)
{
	int s = out_scale, Wt = bg_w * s, Ht = bg_h * s;
	int x0 = w->wr.x * s, y0 = w->wr.y * s, x1 = (w->wr.x + w->wr.w) * s, y1 = (w->wr.y + w->wr.h) * s;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > Wt) x1 = Wt;
	if (y1 > Ht) y1 = Ht;
	int sw = x1 - x0, sh = y1 - y0;
	if (sw < 16 || sh < 16) return;
	int tw = sw, th = sh;
	if (tw > RV_THUMB || th > RV_THUMB) {
		if (sw >= sh) { tw = RV_THUMB; th = (int)((long long)sh * RV_THUMB / sw); }
		else { th = RV_THUMB; tw = (int)((long long)sw * RV_THUMB / sh); }
	}
	if (tw < 1 || th < 1) return;
	uint16_t *t = malloc((size_t)tw * th * 2 + 8);
	if (!t) return;
	uint8_t *hd = (uint8_t *)t;
	memcpy(hd, "MRT1", 4); hd[4] = tw & 255; hd[5] = tw >> 8; hd[6] = th & 255; hd[7] = th >> 8;
	uint16_t *o = t + 4;
	for (int j = 0; j < th; j++) {                              /* 3x3 samples per pixel of the block */
		int sy0 = y0 + (int)((long long)j * sh / th), sy1 = y0 + (int)((long long)(j + 1) * sh / th);
		for (int i = 0; i < tw; i++) {
			int sx0 = x0 + (int)((long long)i * sw / tw), sx1 = x0 + (int)((long long)(i + 1) * sw / tw);
			unsigned r = 0, g = 0, b = 0;
			for (int a = 0; a < 3; a++)
				for (int c = 0; c < 3; c++) {
					uint32_t p = *sc_at(sx0 + (sx1 - sx0) * (2 * c + 1) / 6, sy0 + (sy1 - sy0) * (2 * a + 1) / 6, Wt, Ht);
					r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255;
				}
			r /= 9; g /= 9; b /= 9;
			o[(size_t)j * tw + i] = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
		}
	}
	char p[PATH_MAX], tmp[PATH_MAX + 8], d[PATH_MAX];
	rv_tdir(d, sizeof d);
	mkdir(d, 0700);
	rv_tpath(w->id, p, sizeof p);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd >= 0) {
		size_t n = (size_t)tw * th * 2 + 8, off = 0;
		while (off < n) { ssize_t r = write(fd, (char *)t + off, n - off); if (r <= 0) break; off += r; }
		close(fd);
		if (off == n) rename(tmp, p); else unlink(tmp);
	}
	free(t);
}

static void sc_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c)
{
	(void)d; (void)f; (void)a; (void)b; (void)c;
	long long t1 = now_ms();
	int nt = 0;
	for (int i = 0; i < RV.n; i++) if (RV.c[i].w.visible) { sc_thumb(&RV.c[i].w); nt++; }
	if (debug) fprintf(stderr, "milux-home: recents: capture %dx%d in %lld ms, %d thumbnail(s) in %lld ms\n",
		SCP.w, SCP.h, t1 - SCP.t0, nt, now_ms() - t1);
	sc_free();
	rv_thumbs_trim();
	rv_show();
}

static int sc_start(void)
{
	if (!scm || !output || !shm) return 0;
	SCP.f = zwlr_screencopy_manager_v1_capture_output(scm, 0, output);
	if (!SCP.f) return 0;
	zwlr_screencopy_frame_v1_add_listener(SCP.f, &sc_l, NULL);
	SCP.t0 = now_ms();
	RV.capturing = 1;
	return 1;
}

/* ---------- apps and colours ---------- */
static app *rv_app(const char *aid, const char *title)
{
	if (!*aid) return NULL;
	char want[160];
	snprintf(want, sizeof want, "%s.desktop", aid);
	for (int i = 0; i < napps; i++) if (!strcasecmp(apps[i].id, want)) return &apps[i];
	for (int i = 0; i < napps; i++) if (apps[i].wm[0] && !strcasecmp(apps[i].wm, aid)) return &apps[i];
	for (int i = 0; i < napps; i++) {                         /* org.foo.Bar.desktop vs "bar" */
		const char *d = strrchr(apps[i].id, '.');
		size_t l = d ? (size_t)(d - apps[i].id) : strlen(apps[i].id);
		const char *last = apps[i].id;
		for (const char *q = apps[i].id; q < apps[i].id + l; q++) if (*q == '.') last = q + 1;
		size_t ll = apps[i].id + l - last;
		if (ll == strlen(aid) && !strncasecmp(last, aid, ll)) return &apps[i];
	}
	for (int i = 0; i < napps; i++) if (apps[i].bin[0] && !strcasecmp(apps[i].bin, aid)) return &apps[i];
	for (int i = 0; i < napps; i++) if (!strcasecmp(apps[i].icon, aid) || !strcasecmp(apps[i].name, aid)) return &apps[i];
	(void)title;
	return NULL;
}

static uint32_t rv_bg_color(void)  { return M3.valid ? (TH.light ? M3.surface_container_highest : M3.surface) : TH.light ? 0xe4e5ea : 0x121318; }
static uint32_t rv_card_color(void){ return M3.valid ? (TH.light ? M3.surface_container_low : M3.surface_container_high) : TH.light ? 0xf6f7fa : 0x2a2b33; }
static uint32_t rv_on(void)        { return M3.valid ? M3.on_surface : TH.text; }
static uint32_t rv_onv(void)       { return M3.valid ? M3.on_surface_variant : TH.dim; }

static uint32_t rv_avg(const uint32_t *ic, size_t n)
{
	uint64_t sr = 0, sg = 0, sb = 0, sa = 0;
	for (size_t i = 0; i < n; i++) { uint32_t p = ic[i]; sr += p >> 16 & 255; sg += p >> 8 & 255; sb += p & 255; sa += p >> 24; }
	if (!sa) return 0x808080;
	return (uint32_t)(sr * 255 / sa) << 16 | (uint32_t)(sg * 255 / sa) << 8 | (uint32_t)(sb * 255 / sa);
}

/* the app's icon at px x px (premultiplied, malloc'd): from its file when known (crisp), else scaled */
static uint32_t *rv_icon(const app *a, const char *name, int px)
{
	uint32_t *ic = NULL;
	if (a && a->ipath[0]) ic = icon_load(a->ipath, px);
	if (!ic && a && a->ic && (ic = calloc((size_t)px * px, 4))) {
		uint32_t *sv = cv; int sw = cvw, sh = cvh, c0 = cx0, c1 = cy0, c2 = cx1, c3 = cy1;
		target(ic, px, px);
		blit_scaled_pm(a->ic, icon_px, icon_px, 0, 0, px, px, 255);
		cv = sv; cvw = sw; cvh = sh; cx0 = c0; cy0 = c1; cx1 = c2; cy1 = c3;
	}
	if (!ic) {
		int sv = icon_px;
		icon_px = px;
		ic = letter_icon(name && *name ? name : "?");
		icon_px = sv;
		squircle_mask();                                    /* back to the grid's size */
	}
	return ic;
}

static const char *rv_name(const rcard *c, const app *a)
{
	if (a) return a->name;
	if (c->w.app_id[0]) return c->w.app_id;
	return c->w.title[0] ? c->w.title : "Window";
}

/* ---------- layout (logical px) ---------- */
static void rv_layout(void)
{
	int W = RV.w, H = RV.h, land = W > H;
	RV.ch = H * (land ? 58 : 54) / 100;
	RV.cw = RV.ch * W / H;
	if (RV.cw > W * 64 / 100) { RV.cw = W * 64 / 100; RV.ch = RV.cw * H / W; }
	RV.hh = 40;
	RV.pitch = RV.cw + (land ? 36 : 28);
	RV.cx = (W - RV.cw) / 2;
	RV.by = (H - RV.ch) / 2 + RV.hh / 2 + 6;
	RV.hy = RV.by - RV.hh - 6;
	RV.pw = 204; RV.ph = 68;
	RV.ew = 360; RV.eh = 160;
	RV.smax = RV.n ? (RV.n - 1) * RV.pitch + RV.cw / 2 + 56 + RV.pw / 2 : 0;
}

static float rv_xf(int i) { return RV.cx - i * RV.pitch + RV.scroll.v + RV.c[i].ox.v; }
static float rv_enter_dy(void) { return (1 - RV.enter.v) * 72; }

/* ---------- rendering (throwaway buffers: sway keeps the texture, we keep nothing) ---------- */
static void rv_buf_release(void *d, struct wl_buffer *b) { (void)d; wl_buffer_destroy(b); }
static const struct wl_buffer_listener rv_buf_l = { rv_buf_release };

static void rv_corners(uint32_t *px, int w, int h, int r)
{
	if (r * 2 > w) r = w / 2;
	if (r * 2 > h) r = h / 2;
	for (int j = 0; j < r; j++)
		for (int i = 0; i < r; i++) {
			float dx = r - i - 0.5f, dy = r - j - 0.5f, cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
			if (cov >= 1) continue;
			int a = cov <= 0 ? 0 : (int)(cov * 255);
			uint32_t *p[4] = { &px[j * w + i], &px[j * w + w - 1 - i], &px[(h - 1 - j) * w + i], &px[(h - 1 - j) * w + w - 1 - i] };
			for (int k = 0; k < 4; k++) {
				uint32_t c = *p[k];
				*p[k] = mul8(c >> 24, a) << 24 | mul8(c >> 16 & 255, a) << 16 | mul8(c >> 8 & 255, a) << 8 | mul8(c & 255, a);
			}
		}
}

/* bilinear, cover-fit (aligned to the top: app headers stay), RGB565 -> opaque ARGB */
static void rv_draw_thumb(uint32_t *px, int W, int H, const uint16_t *t, int tw, int th)
{
	float s = fmaxf((float)W / tw, (float)H / th), ox = (tw - W / s) / 2, oy = 0, inv = 1 / s;
	for (int y = 0; y < H; y++) {
		float v = oy + (y + 0.5f) * inv - 0.5f;
		if (v < 0) v = 0;
		if (v > th - 1) v = th - 1;
		int y0 = (int)v, y1 = y0 + 1 < th ? y0 + 1 : y0, fy = (int)((v - y0) * 256);
		const uint16_t *r0 = t + (size_t)y0 * tw, *r1 = t + (size_t)y1 * tw;
		uint32_t *o = px + (size_t)y * W;
		for (int x = 0; x < W; x++) {
			float u = ox + (x + 0.5f) * inv - 0.5f;
			if (u < 0) u = 0;
			if (u > tw - 1) u = tw - 1;
			int x0 = (int)u, x1 = x0 + 1 < tw ? x0 + 1 : x0, fx = (int)((u - x0) * 256);
			uint16_t a = r0[x0], b = r0[x1], c = r1[x0], e = r1[x1];
			int ch[3];
			for (int k = 0; k < 3; k++) {
				int sh = k == 0 ? 11 : k == 1 ? 5 : 0, m = k == 1 ? 63 : 31;
				int va = (a >> sh) & m, vb = (b >> sh) & m, vc = (c >> sh) & m, ve = (e >> sh) & m;
				int top = va * (256 - fx) + vb * fx, bot = vc * (256 - fx) + ve * fx;
				int val = (top * (256 - fy) + bot * fy) >> 8;           /* x 256 */
				ch[k] = val * 255 / (m * 256);
			}
			o[x] = 0xff000000u | (uint32_t)ch[0] << 16 | (uint32_t)ch[1] << 8 | (uint32_t)ch[2];
		}
	}
}

static struct wl_buffer *rv_buffer(int w, int h, uint32_t **px)
{
	struct wl_buffer *b;
	if (memfd_buffer("milux-recents", w, h, WL_SHM_FORMAT_ARGB8888, px, &b) < 0) return NULL;
	wl_buffer_add_listener(b, &rv_buf_l, NULL);
	return b;
}

static void rv_attach(struct wl_surface *s, struct wl_buffer *b, uint32_t *px, int w, int h, int scale)
{
	munmap(px, (size_t)w * h * 4);                       /* sway has its own mapping until it uploads */
	wl_surface_set_buffer_scale(s, scale);
	wl_surface_attach(s, b, 0, 0);
	wl_surface_damage_buffer(s, 0, 0, w, h);
}

static void rv_render_card(int i)
{
	rcard *c = &RV.c[i];
	app *a = c->did[0] ? find_app(c->did) : NULL;
	if (!a) { a = rv_app(c->w.app_id, c->w.title); if (a) snprintf(c->did, sizeof c->did, "%s", a->id); }
	const char *name = rv_name(c, a);
	uint32_t *sv = cv; int s0 = cvw, s1 = cvh, s2 = cx0, s3 = cy0, s4 = cx1, s5 = cy1;
	long long t0 = debug ? now_ms() : 0;
	/* body */
	int bw = RV.cw * S, bh = RV.ch * S;
	uint32_t *px;
	struct wl_buffer *b = rv_buffer(bw, bh, &px);
	if (b) {
		int tw = 0, th = 0;
		uint16_t *t = cfg.recents_thumbs ? rv_thumb_load(c->w.id, &tw, &th) : NULL;
		target(px, bw, bh);
		if (t) { rv_draw_thumb(px, bw, bh, t + 4, tw, th); free(t); }
		else {
			/* no thumbnail: the app icon, big, on a surface tinted with its colour, the window title below */
			int ip = (RV.cw < RV.ch ? RV.cw : RV.ch) * 30 / 100 * S;
			uint32_t *ic = rv_icon(a, name, ip);
			uint32_t col = rv_card_color();
			if (ic) col = mix(col, rv_avg(ic, (size_t)ip * ip), TH.light ? 40 : 52);
			for (size_t k = 0; k < (size_t)bw * bh; k++) px[k] = 0xff000000u | col;
			int iy = bh / 2 - ip / 2 - 22 * S;
			if (ic) { blit_pm(ic, ip, ip, (bw - ip) / 2, iy); free(ic); }
			char tt[256];
			int tpx = 15 * S;
			fit_text(c->w.title[0] ? c->w.title : name, tpx, bw - 48 * S, tt, sizeof tt);
			draw_text(tt, (bw - text_width(tt, tpx)) / 2, iy + ip + 30 * S, tpx, rv_onv());
		}
		rv_corners(px, bw, bh, 26 * S);                      /* M3 extra-large shape */
		rv_attach(c->body, b, px, bw, bh, S);
		if (c->bvp) { wp_viewport_set_destination(c->bvp, RV.cw, RV.ch); c->vw = RV.cw; c->vh = RV.ch; }
		wl_surface_commit(c->body);
	}
	/* header: icon + name, centred over the card */
	int hw = RV.cw * S, hh = RV.hh * S;
	b = rv_buffer(hw, hh, &px);
	if (b) {
		memset(px, 0, (size_t)hw * hh * 4);
		target(px, hw, hh);
		int ip = 28 * S, tpx = 15 * S, gap = 10 * S;
		uint32_t *ic = rv_icon(a, name, ip);
		char tt[256];
		fit_text(name, tpx, hw - ip - gap - 24 * S, tt, sizeof tt);
		int tw = text_width(tt, tpx), x = (hw - (ip + gap + tw)) / 2;
		if (ic) { blit_pm(ic, ip, ip, x, (hh - ip) / 2); free(ic); }
		draw_text(tt, x + ip + gap, hh / 2, tpx, rv_on());
		rv_attach(c->hdr, b, px, hw, hh, S);
		wl_surface_commit(c->hdr);
	}
	cv = sv; cvw = s0; cvh = s1; cx0 = s2; cy0 = s3; cx1 = s4; cy1 = s5;
	c->shown = 1;
	if (debug) fprintf(stderr, "milux-home: recents: card %ld (%s) rendered in %lld ms\n", c->w.id, c->w.app_id, now_ms() - t0);
}

static void rv_unrender(rcard *c)
{
	if (!c->shown) return;
	wl_surface_attach(c->body, NULL, 0, 0); wl_surface_commit(c->body);
	wl_surface_attach(c->hdr, NULL, 0, 0); wl_surface_commit(c->hdr);
	c->shown = 0;
}

/* "1.1 GB free of 1.9 GB": MemAvailable (what apps can still get, page cache included) of MemTotal */
static void rv_ram_text(char *out, size_t n)
{
	FILE *f = fopen("/proc/meminfo", "re");
	long tot = 0, av = 0;
	char ln[128];
	out[0] = 0;
	if (!f) return;
	while (fgets(ln, sizeof ln, f)) {
		if (!strncmp(ln, "MemTotal:", 9)) tot = atol(ln + 9);
		else if (!strncmp(ln, "MemAvailable:", 13)) av = atol(ln + 13);
	}
	fclose(f);
	if (tot <= 0) return;
	if (av >= 1024 * 1024) snprintf(out, n, "%.1f GB free of %.1f GB", av / 1048576.0, tot / 1048576.0);
	else snprintf(out, n, "%ld MB free of %.1f GB", av / 1024, tot / 1048576.0);
}

static void rv_render_pill(void)
{
	int w = RV.pw * S, h = RV.ph * S;
	uint32_t *px, *sv = cv; int s0 = cvw, s1 = cvh, s2 = cx0, s3 = cy0, s4 = cx1, s5 = cy1;
	struct wl_buffer *b = rv_buffer(w, h, &px);
	if (!b) return;
	memset(px, 0, (size_t)w * h * 4);
	target(px, w, h);
	uint32_t bgc = M3.valid ? M3.secondary_container : TH.qtile, fg = M3.valid ? M3.on_secondary_container : TH.text;
	round_rect(0, 0, w, h, h / 2, bgc, 255);
	if (RV.pill_pressed) round_rect(0, 0, w, h, h / 2, fg, 31);          /* 12 % state layer */
	int tpx = 16 * S, spx = 12 * S;
	char ram[64];
	rv_ram_text(ram, sizeof ram);
	if (ram[0]) {
		draw_text("Clear all", (w - text_width("Clear all", tpx)) / 2, h * 38 / 100, tpx, fg);
		draw_text(ram, (w - text_width(ram, spx)) / 2, h * 70 / 100, spx, fg);
	} else draw_text("Clear all", (w - text_width("Clear all", tpx)) / 2, h / 2, tpx, fg);
	cv = sv; cvw = s0; cvh = s1; cx0 = s2; cy0 = s3; cx1 = s4; cy1 = s5;
	rv_attach(RV.pill, b, px, w, h, S);
	wl_surface_commit(RV.pill);
	RV.pill_shown = 1;
}

static void rv_render_empty(void)
{
	int w = RV.ew * S, h = RV.eh * S;
	uint32_t *px, *sv = cv; int s0 = cvw, s1 = cvh, s2 = cx0, s3 = cy0, s4 = cx1, s5 = cy1;
	struct wl_buffer *b = rv_buffer(w, h, &px);
	if (!b) return;
	memset(px, 0, (size_t)w * h * 4);
	target(px, w, h);
	int r = 30 * S, cy = 40 * S;                         /* a quiet stack of two cards */
	round_rect(w / 2 - r - 6 * S, cy - r + 6 * S, 2 * r, 2 * r - 4 * S, 10 * S, rv_onv(), 60);
	round_rect(w / 2 - r + 6 * S, cy - r - 2 * S, 2 * r, 2 * r - 4 * S, 10 * S, rv_onv(), 120);
	int tpx = 20 * S;
	draw_text("No recent apps", (w - text_width("No recent apps", tpx)) / 2, 112 * S, tpx, rv_onv());
	cv = sv; cvw = s0; cvh = s1; cx0 = s2; cy0 = s3; cx1 = s4; cy1 = s5;
	rv_attach(RV.empty, b, px, w, h, S);
	wl_surface_commit(RV.empty);
	RV.empty_shown = 1;
}

/* the backdrop: the blurred wallpaper deep in the scheme's surface colour, opaque (sway skips what is below) */
static void rv_render_bg(void)
{
	int blur = wall_small && (wsm_w > wsm_h) == (RV.w > RV.h);
	int w = blur ? wsm_w : 1, h = blur ? wsm_h : 1;
	uint32_t *px, base = rv_bg_color();
	struct wl_buffer *b = rv_buffer(w, h, &px);
	if (!b) return;
	for (int i = 0; i < w * h; i++) px[i] = 0xff000000u | (blur ? mix(wall_small[i], base, TH.light ? 150 : 170) : base);
	rv_attach(RV.bg, b, px, w, h, 1);
	wp_viewport_set_destination(RV.vp, RV.w, RV.h);
	RV.bg_stale = 0;
}

/* ---------- surfaces ---------- */
static struct wl_subsurface *rv_sub(struct wl_surface **s, struct wp_alpha_modifier_surface_v1 **am)
{
	*s = wl_compositor_create_surface(comp);
	struct wl_region *empty = wl_compositor_create_region(comp);
	wl_surface_set_input_region(*s, empty);                 /* every touch goes to the backdrop */
	wl_region_destroy(empty);
	struct wl_subsurface *sub = wl_subcompositor_get_subsurface(subcomp, *s, RV.bg);
	if (am) *am = amod ? wp_alpha_modifier_v1_get_surface(amod, *s) : NULL;
	RV.top = *s;
	return sub;
}

static void rv_card_surfaces(rcard *c)
{
	c->hsub = rv_sub(&c->hdr, &c->ham);
	c->bsub = rv_sub(&c->body, &c->bam);
	c->bvp = wp_viewporter_get_viewport(vporter, c->body);
	c->bx = c->by = c->hx = c->hy = INT_MIN;
	c->ba = c->ha = 0xffffffffu;
	c->shown = 0;
}

static void rv_card_free(rcard *c)
{
	if (c->bam) wp_alpha_modifier_surface_v1_destroy(c->bam);
	if (c->ham) wp_alpha_modifier_surface_v1_destroy(c->ham);
	if (c->bvp) wp_viewport_destroy(c->bvp);
	if (c->bsub) wl_subsurface_destroy(c->bsub);
	if (c->hsub) wl_subsurface_destroy(c->hsub);
	if (c->body) wl_surface_destroy(c->body);
	if (c->hdr) wl_surface_destroy(c->hdr);
	c->bam = c->ham = NULL; c->bvp = NULL; c->bsub = c->hsub = NULL; c->body = c->hdr = NULL;
}

static void rv_flag(int on)
{
	char p[PATH_MAX];
	const char *rd = getenv("XDG_RUNTIME_DIR");
	snprintf(p, sizeof p, "%s/milux-recents.open", rd && *rd ? rd : "/tmp");
	if (on) { int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
	else unlink(p);
}

static void rv_destroy(void)
{
	if (RV.capturing) sc_free();
	for (int i = 0; i < RV.n; i++) rv_card_free(&RV.c[i]);
	if (RV.pam) wp_alpha_modifier_surface_v1_destroy(RV.pam);
	if (RV.psub) wl_subsurface_destroy(RV.psub);
	if (RV.pill) wl_surface_destroy(RV.pill);
	if (RV.esub) wl_subsurface_destroy(RV.esub);
	if (RV.empty) wl_surface_destroy(RV.empty);
	if (RV.bgam) wp_alpha_modifier_surface_v1_destroy(RV.bgam);
	if (RV.vp) wp_viewport_destroy(RV.vp);
	if (RV.ls) zwlr_layer_surface_v1_destroy(RV.ls);
	if (RV.bg) wl_surface_destroy(RV.bg);
	if (RV.open) quiet_until = now_ms() + QUIET_MS;        /* the lifting finger must not reach the grid */
	if (debug && RV.open) fprintf(stderr, "milux-home: recents: closed after %lld ms\n", now_ms() - RV.shown_at);
	memset(&RV, 0, sizeof RV);
	RV.ex = RV.hit = -1;
	rv_flag(0);
	fonts_drop();
	wl_display_flush(dpy);
}

static void rv_ls_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h)
{
	(void)d;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (!w || !h) return;
	if ((int)w != RV.w || (int)h != RV.h) {
		int old = RV.pitch;
		RV.w = w; RV.h = h;
		rv_layout();
		if (old > 0 && RV.configured) {                      /* rotated: the same card stays in the middle */
			int k = (int)floorf(RV.scroll.v / old + 0.5f);
			RV.scroll.on = 0;
			RV.scroll.v = RV.scroll.v > (RV.n - 1) * old + old / 2 ? RV.smax : k * RV.pitch;
			for (int i = 0; i < RV.n; i++) { RV.c[i].shown = 0; RV.c[i].ox.on = 0; RV.c[i].ox.v = 0; }
			RV.pill_shown = RV.empty_shown = 0;
		}
		RV.bg_stale = 1;
	}
	RV.configured = 1;
	RV.dirty = 1;
}
static void rv_ls_closed(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d; (void)ls; rv_destroy(); }
static const struct zwlr_layer_surface_v1_listener rv_ls_l = { rv_ls_configure, rv_ls_closed };
static void rv_frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)d; (void)t; wl_callback_destroy(cb); RV.frame_pending = 0; }
static const struct wl_callback_listener rv_frame_l = { rv_frame_done };

static void rv_show(void)
{
	RV.waiting = 0;
	if (!RV.want || RV.open) return;
	if (RV.home_pending) {
		rwin w[RV_MAX];
		for (int i = 0; i < RV.n; i++) w[i] = RV.c[i].w;
		RV.home_pending = 0; RV.want = 0; rv_flag(0);
		rv_home_from(w, RV.n);
		return;
	}
	if (!lshell || !comp || !shm || !subcomp || !vporter) { RV.want = 0; rv_flag(0); return; }
	if (Q.open) q_close();
	if (down) cancel();
	uint32_t all = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
	RV.bg = wl_compositor_create_surface(comp);
	RV.vp = wp_viewporter_get_viewport(vporter, RV.bg);
	RV.bgam = amod ? wp_alpha_modifier_v1_get_surface(amod, RV.bg) : NULL;
	RV.ls = zwlr_layer_shell_v1_get_layer_surface(lshell, RV.bg, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "milux-recents");
	zwlr_layer_surface_v1_set_anchor(RV.ls, all);
	zwlr_layer_surface_v1_set_exclusive_zone(RV.ls, -1);
	zwlr_layer_surface_v1_set_size(RV.ls, 0, 0);
	zwlr_layer_surface_v1_set_keyboard_interactivity(RV.ls, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	zwlr_layer_surface_v1_add_listener(RV.ls, &rv_ls_l, NULL);
	for (int i = 0; i < RV.n; i++) rv_card_surfaces(&RV.c[i]);
	RV.psub = rv_sub(&RV.pill, &RV.pam);
	RV.esub = rv_sub(&RV.empty, NULL);
	RV.pa = RV.bga = 0xffffffffu;
	RV.ppx = RV.ppy = RV.epx = RV.epy = INT_MIN;
	wl_surface_commit(RV.bg);
	RV.open = 1;
	RV.enter.v = 0;
	ranim_go(&RV.enter, 1, 220, RE_DECEL, 0);
	RV.scroll.v = 0; RV.scroll.on = 0;
	RV.shown_at = now_ms();
	if (debug) fprintf(stderr, "milux-home: recents: %d window(s), shown %lld ms after the request\n", RV.n, RV.shown_at - RV.req_at);
}

/* ---------- the list ---------- */
static int rv_find(long id) { for (int i = 0; i < RV.n; i++) if (RV.c[i].w.id == id) return i; return -1; }

static int rwin_cmp(const void *a, const void *b)
{
	const rwin *x = a, *y = b;
	int px = mru_pos(x->id), py = mru_pos(y->id);
	return px != py ? px - py : 0;
}

/* After the list changed: every card keeps its place on the screen and glides to its new slot */
static void rv_reflow(const long *ids, const float *xs, int n, long anchor)
{
	rv_layout();
	if (anchor && rv_find(anchor) >= 0) {
		int na = rv_find(anchor);
		float old_x = 0;
		for (int k = 0; k < n; k++) if (ids[k] == anchor) old_x = xs[k];
		RV.scroll.on = 0;
		RV.scroll.v = old_x - RV.cx + na * RV.pitch;                /* the anchor card stays where it is */
	}
	for (int i = 0; i < RV.n; i++) {
		rcard *c = &RV.c[i];
		int found = 0;
		for (int k = 0; k < n; k++)
			if (ids[k] == c->w.id) {
				c->ox.v = xs[k] - (RV.cx - i * RV.pitch + RV.scroll.v);
				ranim_go(&c->ox, 0, 0, 0, 0);
				found = 1;
			}
		if (!found) { c->ox.v = 0; c->ox.on = 0; c->dy.v = 90; ranim_go(&c->dy, 0, 260, RE_DECEL, 0); }   /* new: rises */
	}
	if (RV.scroll.v > RV.smax || RV.scroll.v < 0 || RV.scroll.on) {
		float to = RV.scroll.on ? RV.scroll.to : RV.scroll.v;
		if (to > RV.smax) to = RV.smax;
		if (to < 0) to = 0;
		if (RV.n && to > (RV.n - 1) * RV.pitch && to < RV.smax) to = RV.smax;
		ranim_go(&RV.scroll, to, 0, 0, 0);
	}
	RV.dirty = 1;
}

static void rv_snapshot(long *ids, float *xs, int *n)
{
	*n = RV.n;
	for (int i = 0; i < RV.n; i++) { ids[i] = RV.c[i].w.id; xs[i] = rv_xf(i); }
}

static void rv_remove(int i)
{
	long ids[RV_MAX];
	float xs[RV_MAX];
	int n;
	rv_snapshot(ids, xs, &n);
	rv_card_free(&RV.c[i]);
	memmove(&RV.c[i], &RV.c[i + 1], sizeof *RV.c * (RV.n - i - 1));
	RV.n--;
	rv_reflow(ids, xs, n, 0);
	if (!RV.n && RV.clearing) { RV.closing = 1; ranim_go(&RV.enter, 0, 160, RE_ACCEL, 0); }
}

static void rv_got_windows(rwin *w, int n, int refresh)
{
	qsort(w, n, sizeof *w, rwin_cmp);
	if (!refresh) {
		if (!RV.want || RV.open) return;
		if (RV.home_pending) {                                /* the gesture was a flick: home, never shown */
			RV.home_pending = 0;
			rv_home_from(w, n);
			RV.want = RV.waiting = 0;
			rv_flag(0);
			return;
		}
		RV.n = 0;
		for (int i = 0; i < n; i++) { memset(&RV.c[RV.n], 0, sizeof RV.c[0]); RV.c[RV.n++].w = w[i]; }
		int vis = 0;
		for (int i = 0; i < n; i++) vis |= w[i].visible;
		char st[32] = "", p[PATH_MAX];
		const char *rd = getenv("XDG_RUNTIME_DIR");
		snprintf(p, sizeof p, "%s/sxmo.state", rd ? rd : "/tmp");
		read_small(p, st, sizeof st);
		if (cfg.recents_thumbs && vis && strncmp(st, "screenoff", 9) && strncmp(st, "lock", 4) && sc_start()) return;   /* rv_show() after the capture */
		rv_show();
		return;
	}
	if (!RV.open || RV.closing) return;
	/* refresh while open: new windows join (and rise), vanished ones leave, titles update */
	long ids[RV_MAX];
	float xs[RV_MAX];
	int on, changed = 0;
	rv_snapshot(ids, xs, &on);
	long anchor = 0;
	float best = 1e9f;
	for (int i = 0; i < RV.n; i++) { float d = fabsf(xs[i] - RV.cx); if (d < best) { best = d; anchor = ids[i]; } }
	for (int i = RV.n - 1; i >= 0; i--) {
		int alive = 0;
		for (int k = 0; k < n; k++) if (w[k].id == RV.c[i].w.id) alive = 1;
		if (!alive && !RV.c[i].gone) { rv_card_free(&RV.c[i]); memmove(&RV.c[i], &RV.c[i + 1], sizeof *RV.c * (RV.n - i - 1)); RV.n--; changed = 1; }
	}
	rcard nc[RV_MAX];
	int nn = 0;
	for (int k = 0; k < n && nn < RV_MAX; k++) {             /* the new order: sway's, the swiped-away cards where they were */
		int i = rv_find(w[k].id);
		if (i >= 0) { nc[nn] = RV.c[i]; snprintf(nc[nn].w.title, sizeof nc[nn].w.title, "%s", w[k].title); nc[nn].w.wr = w[k].wr; nn++; }
		else { memset(&nc[nn], 0, sizeof nc[nn]); nc[nn].w = w[k]; rv_card_surfaces(&nc[nn]); nn++; changed = 1; }
	}
	for (int i = 0; i < RV.n && nn < RV_MAX; i++) {
		int in = 0;
		for (int k = 0; k < nn; k++) in |= nc[k].w.id == RV.c[i].w.id;
		if (!in) nc[nn++] = RV.c[i];                          /* gone (flying off): keep until its animation ends */
	}
	if (!changed) return;
	memcpy(RV.c, nc, sizeof *nc * nn);
	RV.n = nn;
	if (RV.empty_shown && RV.n) { wl_surface_attach(RV.empty, NULL, 0, 0); wl_surface_commit(RV.empty); RV.empty_shown = 0; }
	rv_reflow(ids, xs, on, anchor);
}

static void rv_window_closed(long id)
{
	int i = rv_find(id);
	if (!RV.open || i < 0 || RV.c[i].gone) return;
	if (RV.ex == i) return;
	rv_remove(i);
}

static void rv_window_title(long id, const char *title)
{
	int i = rv_find(id);
	if (!RV.open || i < 0) return;
	snprintf(RV.c[i].w.title, sizeof RV.c[i].w.title, "%s", title);
	if (RV.c[i].shown) { RV.c[i].shown = 0; RV.dirty = 1; }    /* re-rendered in place */
}

static void rv_tree_failed(void)
{
	if (!RV.want || RV.open) return;
	RV.n = 0;
	rv_show();                                              /* "No recent apps" rather than nothing */
}

/* home: the first empty workspace (the app keeps running on its own); nothing if no window is visible */
static void rv_home_from(const rwin *w, int n)
{
	int used[64] = { 0 }, vis = 0;
	for (int i = 0; i < n; i++) { if (w[i].ws >= 1 && w[i].ws < 64) used[w[i].ws] = 1; vis |= w[i].visible; }
	if (!vis) return;
	int ws = 1;
	while (ws < 63 && used[ws]) ws++;
	char cmd[48];
	snprintf(cmd, sizeof cmd, "workspace number %d", ws);
	si_cmd(cmd);
}

/* ---------- actions ---------- */
static void rv_close(void);
static void rv_pull(float p)
{
	RV.pull = 1;
	RV.pullp = p;
	RV.dirty = 1;
}

static void rv_pull_end(int what)        /* 0 cancel, 1 stay open, 2 home */
{
	RV.pull = 0;
	if (what == 1) {
		if (RV.open && !RV.closing) ranim_go(&RV.enter, 1, 200, RE_DECEL, 0);
		RV.dirty = 1;
	} else if (what == 2) {
		if (RV.open) {
			rwin w[RV_MAX];
			for (int i = 0; i < RV.n; i++) w[i] = RV.c[i].w;
			rv_home_from(w, RV.n);
			rv_close();
		} else if (RV.want) RV.home_pending = 1;           /* decided when sway's answer comes */
	} else rv_close();
}

static void rv_close(void)
{
	if (!RV.want && !RV.open) return;
	if (!RV.open) {                                         /* still asking sway / capturing: never show */
		if (RV.capturing) sc_free();
		RV.want = RV.waiting = 0;
		rv_flag(0);
		return;
	}
	if (RV.closing || RV.ex >= 0) return;
	RV.closing = 1;
	RV.down = 0;
	ranim_go(&RV.enter, 0, 160, RE_ACCEL, 0);
}

static void rv_open(void)
{
	ui_boost();       /* same for Recents (also when opened from the edge gesture, not a key) */
	if (RV.want) return;
	RV.want = 1; RV.waiting = 1;
	RV.req_at = now_ms();
	rv_flag(1);
	si_connect();
	if (!si_tree(TQ_OPEN)) rv_tree_failed();
}

static void rv_toggle(int action)        /* 0 toggle, 1 open, 2 close */
{
	if (action == 1 || (action == 0 && !RV.want)) rv_open();
	else rv_close();
}

/* tap: sway switches to the window at once (under our cover), the card grows into its place, then we go */
static void rv_launch(int i)
{
	rcard *c = &RV.c[i];
	char cmd[64];
	snprintf(cmd, sizeof cmd, "[con_id=%ld] focus", c->w.id);
	si_cmd(cmd);
	fprintf(stderr, "milux-home: recents: switch to %s (%ld)\n", c->w.app_id, c->w.id);
	RV.ex = i;
	RV.exk.v = 0;
	ranim_go(&RV.exk, 1, 240, RE_DECEL, 0);
	if (RV.top && RV.top != c->body) { wl_subsurface_place_above(c->bsub, RV.top); RV.top = c->body; }
	if (!c->ham) { wl_surface_attach(c->hdr, NULL, 0, 0); wl_surface_commit(c->hdr); }
	RV.dirty = 1;
}

static void rv_dismiss(int i, float v)
{
	rcard *c = &RV.c[i];
	if (c->gone) return;
	c->gone = 1;
	float to = -(RV.by + RV.ch + 24 + rv_enter_dy());
	float dist = c->dy.v - to;
	int ms = v < -0.3f ? (int)(dist / -v) : 220;
	ms = ms < 110 ? 110 : ms > 220 ? 220 : ms;
	ranim_go(&c->dy, to, ms, RE_STD, 0);
	char cmd[64];
	app_thaw(c->w.pid);                        /* a frozen app (milux-freezer) could not answer the close */
	snprintf(cmd, sizeof cmd, "[con_id=%ld] kill", c->w.id);
	si_cmd(cmd);
	fprintf(stderr, "milux-home: recents: close %s (%ld)\n", c->w.app_id, c->w.id);
}

static void rv_clear_all(void)
{
	if (!RV.n || RV.clearing) return;
	char cmd[2048];
	int len = 0, used[64] = { 0 };
	for (int i = 0; i < RV.n; i++) {
		rcard *c = &RV.c[i];
		if (c->w.ws >= 1 && c->w.ws < 64) used[c->w.ws] = 1;
		if (c->gone) continue;
		app_thaw(c->w.pid);
		len += snprintf(cmd + len, sizeof cmd - len, "%s[con_id=%ld] kill", len ? "; " : "", c->w.id);
		if (len > (int)sizeof cmd - 64) break;
	}
	int ws = 1;
	while (ws < 63 && used[ws]) ws++;
	snprintf(cmd + len, sizeof cmd - len, "%sworkspace number %d", len ? "; " : "", ws);     /* home: an empty workspace */
	si_cmd(cmd);
	fprintf(stderr, "milux-home: recents: clear all (%d)\n", RV.n);
	RV.clearing = 1;
	long long now = now_ms();
	/* the cards fly up one after another, nearest the middle first */
	for (int i = 0; i < RV.n; i++) {
		rcard *c = &RV.c[i];
		if (c->gone) continue;
		c->gone = 1;
		ranim_go(&c->dy, -(RV.by + RV.ch + 24 + rv_enter_dy()), 200, RE_ACCEL, 0);
		float d = fabsf(rv_xf(i) - RV.cx) / RV.pitch;
		c->dy.t0 = now + (long long)(d * 40 * slow);
	}
	RV.dirty = 1;
}

/* ---------- per frame ---------- */
static int rv_step(long long now)
{
	if (RV.pull && !RV.closing) { RV.enter.on = 0; RV.enter.v = RV.pullp > 1 ? 1 : RV.pullp; }
	int any = ranim_step(&RV.enter, now);
	if (RV.closing && !RV.enter.on) { rv_destroy(); return 0; }
	if (RV.ex >= 0) {
		any |= ranim_step(&RV.exk, now);
		if (!RV.exk.on) { rv_destroy(); return 0; }
	}
	any |= ranim_step(&RV.scroll, now);
	for (int i = RV.n - 1; i >= 0; i--) {
		rcard *c = &RV.c[i];
		any |= ranim_step(&c->ox, now);
		any |= ranim_step(&c->dy, now);
		if (c->gone && !c->dy.on && !(RV.down && RV.mode == 2 && RV.hit == i)) { rv_remove(i); any = 1; if (!RV.open) return 0; }
	}
	return any;
}

static void rv_alpha(struct wp_alpha_modifier_surface_v1 *am, uint32_t *sent, float a, struct wl_surface *s)
{
	if (!am) return;
	uint32_t v = a >= 1 ? 0xffffffffu : a <= 0 ? 0 : (uint32_t)(a * 4294967295.0f);
	if (v == *sent) return;
	wp_alpha_modifier_surface_v1_set_multiplier(am, v);
	*sent = v;
	wl_surface_commit(s);
}

static void rv_place(void)
{
	int W = RV.w;
	float ed = rv_enter_dy(), ea = RV.enter.v, exk = RV.ex >= 0 ? RV.exk.v : 0;
	if (RV.bg_stale) rv_render_bg();
	rv_alpha(RV.bgam, &RV.bga, RV.closing ? fminf(1, ea * 1.6f) : fminf(1, ea * 2), RV.bg);
	for (int i = 0; i < RV.n; i++) {
		rcard *c = &RV.c[i];
		float xf = rv_xf(i);
		int x = (int)lroundf(xf);
		int near = xf + RV.cw > -RV.cw / 2 && xf < W + RV.cw / 2;
		int far = xf + RV.cw < -2 * RV.pitch || xf > W + 2 * RV.pitch;
		if (near && !c->shown) rv_render_card(i);
		else if (far && c->shown) rv_unrender(c);
		int by = (int)lroundf(RV.by + c->dy.v + ed), hy = (int)lroundf(RV.hy + c->dy.v + ed);
		float a = ea, ha = ea;
		if (c->gone) { float k = -c->dy.v / (RV.by + RV.ch); a = 1 - (k > 1 ? 1 : k < 0 ? 0 : k) * 0.6f; ha = a; a *= ea; ha *= ea; }
		if (RV.ex >= 0) {
			if (i == RV.ex) {                                   /* grows into the window's place */
				rect t = c->w.wr;
				if (t.w <= 0 || t.h <= 0 || t.x + t.w > RV.w + 1 || t.y + t.h > RV.h + 1) t = (rect){ 0, 0, RV.w, RV.h };
				int vw = (int)lroundf(RV.cw + (t.w - RV.cw) * exk), vh = (int)lroundf(RV.ch + (t.h - RV.ch) * exk);
				x = (int)lroundf(xf + (t.x - xf) * exk); by = (int)lroundf(by + (t.y - by) * exk);
				if (c->bvp && (vw != c->vw || vh != c->vh)) { wp_viewport_set_destination(c->bvp, vw, vh); c->vw = vw; c->vh = vh; wl_surface_commit(c->body); }
				ha = 1 - exk * 2.5f; if (ha < 0) ha = 0;
			} else a = ha = 1 - exk;
		}
		if (x != c->bx || by != c->by) { wl_subsurface_set_position(c->bsub, x, by); c->bx = x; c->by = by; }
		if (x != c->hx || hy != c->hy) { wl_subsurface_set_position(c->hsub, x, hy); c->hx = x; c->hy = hy; }
		rv_alpha(c->bam, &c->ba, a, c->body);
		rv_alpha(c->ham, &c->ha, ha, c->hdr);
	}
	/* Clear all, at the far (oldest) end */
	if (RV.n) {
		float pcx = W / 2.0f - RV.smax + RV.scroll.v;
		int px = (int)lroundf(pcx - RV.pw / 2.0f), py = (int)lroundf(RV.by + RV.ch / 2.0f - RV.ph / 2.0f + ed);
		if (!RV.pill_shown) rv_render_pill();
		if (px != RV.ppx || py != RV.ppy) { wl_subsurface_set_position(RV.psub, px, py); RV.ppx = px; RV.ppy = py; }
		rv_alpha(RV.pam, &RV.pa, RV.clearing ? 0 : ea * (1 - exk), RV.pill);
	} else if (RV.pill_shown) { wl_surface_attach(RV.pill, NULL, 0, 0); wl_surface_commit(RV.pill); RV.pill_shown = 0; }
	if (!RV.n && !RV.clearing) {
		if (!RV.empty_shown) rv_render_empty();
		int ex = (RV.w - RV.ew) / 2, ey = (int)lroundf((RV.h - RV.eh) / 2.0f + ed);
		if (ex != RV.epx || ey != RV.epy) { wl_subsurface_set_position(RV.esub, ex, ey); RV.epx = ex; RV.epy = ey; }
	}
}

/* called by the main loop before poll */
static void rv_flush(void)
{
	if (!RV.open || !RV.configured || !RV.bg) return;
	long long now = now_ms();
	if (RV.frame_pending && now - RV.frame_at > 40) RV.frame_pending = 0;   /* not shown: no callbacks */
	if (RV.frame_pending) return;
	int anim = rv_step(now);
	if (!RV.open) return;
	if (!anim && !RV.dirty) return;
	RV.dirty = 0;
	rv_place();
	struct wl_callback *cb = wl_surface_frame(RV.bg);
	wl_callback_add_listener(cb, &rv_frame_l, NULL);
	RV.frame_pending = 1;
	RV.frame_at = now;
	wl_surface_commit(RV.bg);
}

static int rv_busy(void)
{
	if (RV.enter.on || RV.exk.on || RV.scroll.on || RV.dirty) return 1;
	for (int i = 0; i < RV.n; i++) if (RV.c[i].ox.on || RV.c[i].dy.on || (RV.c[i].gone && !RV.down)) return 1;
	return 0;
}

static int rv_timeout(void)              /* ms until Recents needs the loop again, -1 = never */
{
	long long t = now_ms();
	int to = -1;
	if (RV.open && RV.configured && rv_busy()) to = RV.frame_pending ? 40 : 0;
	if (RV.capturing) { long long w = SCP.t0 + 800 - t; int c = w > 0 ? (int)w : 0; if (to < 0 || c < to) to = c; }
	if (RV.want && RV.waiting && !RV.capturing && !RV.open) { long long w = RV.req_at + 700 - t; int c = w > 0 ? (int)w : 0; if (to < 0 || c < to) to = c; }
	if (SI.fd < 0 && SI.retry_at) { long long w = SI.retry_at - t; int c = w > 0 ? (int)w : 0; if (to < 0 || c < to) to = c; }
	return to;
}

static void rv_tick(void)                /* after poll: timers */
{
	long long t = now_ms();
	if (SI.fd < 0 && SI.retry_at && t >= SI.retry_at) si_connect();
	if (RV.capturing && t - SCP.t0 >= 800) {
		if (debug) fprintf(stderr, "milux-home: recents: screen capture timed out\n");
		sc_free();
		rv_show();
	}
	if (RV.want && RV.waiting && !RV.capturing && !RV.open && t - RV.req_at >= 700) {
		if (debug) fprintf(stderr, "milux-home: recents: no answer from sway\n");
		rv_tree_failed();
	}
}

/* ---------- input (every touch lands on the backdrop: the cards have empty input regions) ---------- */
static int rv_owns(struct wl_surface *s) { return s && RV.open && s == RV.bg; }

static int rv_hit(float x, float y)
{
	for (int i = 0; i < RV.n; i++) {
		rcard *c = &RV.c[i];
		if (c->gone) continue;
		float cx = rv_xf(i);
		if (x >= cx && x < cx + RV.cw && y >= RV.hy + c->dy.v && y < RV.by + RV.ch + c->dy.v) return i;
	}
	if (RV.n && RV.ppx != INT_MIN && x >= RV.ppx - 8 && x < RV.ppx + RV.pw + 8 && y >= RV.ppy - 8 && y < RV.ppy + RV.ph + 8) return RV_PILL;
	return -1;
}

static void rv_press(float x, float y)
{
	if (!RV.open || RV.closing || RV.ex >= 0) return;
	long long t = now_ms();
	RV.down = 1; RV.mode = 0;
	RV.x0 = RV.lx = x; RV.y0 = RV.ly = y; RV.t0 = RV.lt = t; RV.v = 0;
	RV.caught = RV.scroll.on && fabsf(RV.scroll.v - RV.scroll.to) > 6;   /* a touch stops a moving carousel: not a tap */
	RV.scroll.on = 0;
	RV.s0 = RV.scroll.v;
	RV.hit = rv_hit(x, y);
	if (RV.hit == RV_PILL && !RV.clearing) { RV.pill_pressed = 1; rv_render_pill(); RV.dirty = 1; }
}

static void rv_motion(float x, float y)
{
	if (!RV.down) return;
	float dx = x - RV.x0, dy = y - RV.y0;
	long long t = now_ms();
	if (!RV.mode && hypotf(dx, dy) > 10) {
		if (fabsf(dx) >= fabsf(dy) || RV.hit < 0) RV.mode = 1;              /* scroll */
		else if (dy < 0 && !RV.c[RV.hit].gone && !RV.clearing) { RV.mode = 2; RV.c[RV.hit].dy.on = 0; }   /* swipe the card away */
		else RV.mode = 3;                                                  /* down on a card: nothing */
		if (RV.pill_pressed) { RV.pill_pressed = 0; rv_render_pill(); }
	}
	float dt = t - RV.lt;
	if (RV.mode == 1) {
		if (dt > 0) { float v = (x - RV.lx) / dt; RV.v = dt > 40 ? v : RV.v * 0.4f + v * 0.6f; }
		float s = RV.s0 + dx;
		if (s < 0) s /= 3;                                                /* rubber band at the ends */
		if (s > RV.smax) s = RV.smax + (s - RV.smax) / 3;
		RV.scroll.v = s;
		RV.dirty = 1;
	} else if (RV.mode == 2) {
		if (dt > 0) { float v = (y - RV.ly) / dt; RV.v = dt > 40 ? v : RV.v * 0.4f + v * 0.6f; }
		RV.c[RV.hit].dy.v = dy < 0 ? dy : dy / 4;
		RV.dirty = 1;
	}
	RV.lx = x; RV.ly = y; RV.lt = t;
}

static void rv_snap(float v)
{
	float proj = RV.scroll.v + v * 160, to = 0;
	if (RV.n) {
		int k = (int)floorf(proj / RV.pitch + 0.5f);
		if (k < 0) k = 0;
		if (k > RV.n - 1) k = RV.n - 1;
		to = k * RV.pitch;
		if (proj > (RV.n - 1) * RV.pitch + RV.pitch * 0.45f) to = RV.smax;
	}
	ranim_go(&RV.scroll, to, 0, 0, v > 4 ? 4 : v < -4 ? -4 : v);
	RV.dirty = 1;
}

static void rv_release(void)
{
	if (!RV.down) return;
	RV.down = 0;
	long long t = now_ms();
	if (t - RV.lt > 80) RV.v = 0;
	if (RV.pill_pressed) { RV.pill_pressed = 0; rv_render_pill(); }
	if (RV.mode == 1) rv_snap(RV.v);
	else if (RV.mode == 2 && RV.hit >= 0 && RV.hit < RV.n) {
		rcard *c = &RV.c[RV.hit];
		if (-c->dy.v > RV.ch * 0.3f || RV.v < -0.7f) rv_dismiss(RV.hit, RV.v);
		else ranim_go(&c->dy, 0, 0, 0, RV.v);
	} else if (RV.mode == 0 && t - RV.t0 < 600 && !RV.caught) {
		if (RV.hit >= 0) rv_launch(RV.hit);
		else if (RV.hit == RV_PILL) rv_clear_all();
		else rv_close();                                               /* outside the cards: back */
	} else if (RV.mode == 0) rv_snap(0);
	RV.dirty = 1;
}

static void rv_cancel(void)
{
	if (!RV.down) return;
	RV.down = 0;
	if (RV.pill_pressed) { RV.pill_pressed = 0; rv_render_pill(); }
	if (RV.mode == 2 && RV.hit >= 0 && RV.hit < RV.n) ranim_go(&RV.c[RV.hit].dy, 0, 0, 0, 0);
	rv_snap(0);
}

static int rv_key(uint32_t key)          /* Escape / Back while Recents has the keyboard */
{
	if (!RV.open || !(key == 1 || key == 158)) return 0;
	rv_close();
	return 1;
}

/* `milux-home --recents [open|close|toggle]` */
static int recents_main(const char *arg)
{
	int action = !arg || !strcmp(arg, "toggle") ? 0 : !strcmp(arg, "open") ? 1 : !strcmp(arg, "close") ? 2 : -1;
	if (action < 0) { fprintf(stderr, "usage: milux-home --recents [open|close|toggle]\n"); return 2; }
	return home_signal(20 + action);
}
