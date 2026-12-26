// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-freezer -- pause background apps instead of closing them (Android's cached apps), sized by RAM.
 *
 * Apps started from the MiLux home screen run in their own systemd user scope (app.slice/app-milux-<id>-<n>.scope,
 * milux-home does that while ~/.config/milux/freezer.conf exists). This daemon follows sway's windows over IPC
 * (events only, no polling while nothing is in the background) and:
 *  - freezes a scope (cgroup v2 cgroup.freeze) once none of its windows has been visible for `delay` seconds and it
 *    is not doing anything: no PulseAudio stream (sink input or source output, muted or not), no logind inhibitor,
 *    no idle inhibitor in sway, not urgent, not in the `never` list (radio, camera, clocks with alarms, maps,
 *    recorders), and quiet: less than 3 % of a core and 64 KB/s of read/write (downloads, exports) over the delay;
 *  - thaws it the moment one of its windows shows up in a sway event (focus, workspace switch, a new window):
 *    sway keeps showing the app's last frame, so switching back is instant and the app catches up in a few ms;
 *  - keeps at most `max_frozen` apps frozen (by RAM: 3 with 2 GB, 5 with 3 GB, 8 with 4 GB and more) and, on
 *    memory pressure (PSI trigger on /proc/pressure/memory) or when MemAvailable falls under `min_avail_pct`,
 *    closes the app that was used longest ago first: thawed and asked to close (sway kill, like the close button).
 *    An app that does not close within 5 s (it is asking about unsaved changes) is left running and not frozen
 *    again until it was shown; force_kill=1 kills it instead (cgroup.kill).
 * Apps started any other way (Sxmo menus, a terminal, D-Bus activation) are not in such a scope and are never
 * touched. Without freezer.conf the service does not start (systemd condition) and nothing changes.
 *
 * Config ~/.config/milux/freezer.conf (key=value, re-read on SIGHUP): delay=8  max_frozen=auto  min_avail_pct=10
 * psi_us=150000  force_kill=0  never=<app ids separated by spaces or ;>  debug=0.  State: $XDG_RUNTIME_DIR/milux-freezer.state
 * (one line per app), `milux-freezer --status` prints it.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAXAPP 48
#define CG "/sys/fs/cgroup"

static struct {
	int delay, max_frozen, min_avail_pct, psi_us, debug, force_kill;
	char never[1024];
} cfg;

typedef struct {
	char cg[300];                 /* cgroup path below /sys/fs/cgroup */
	char app_id[96];
	int used, seen, visible, inhibit, urgent, frozen, evicting, keep_awake, pid;
	long long hidden_since, last_vis, frozen_at, evict_at;
	unsigned long long cpu0, io0;  /* at hidden_since / last sample */
	long long sample_at;
} app;

static app A[MAXAPP];
static int dbg;

static long long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

#define LOG(...) do { fprintf(stderr, "milux-freezer: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define DBG(...) do { if (dbg) LOG(__VA_ARGS__); } while (0)

static int read_file(const char *p, char *b, size_t n)
{
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t r = read(fd, b, n - 1);
	close(fd);
	if (r < 0) return -1;
	b[r] = 0;
	return (int)r;
}

static int write_file(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t r = write(fd, s, strlen(s));
	close(fd);
	return r == (ssize_t)strlen(s) ? 0 : -1;
}

/* ---------- config ---------- */
static long mem_total_mb(void)
{
	char b[2048];
	if (read_file("/proc/meminfo", b, sizeof b) <= 0) return 2048;
	char *m = strstr(b, "MemTotal:");
	return m ? atol(m + 9) / 1024 : 2048;
}
static long mem_avail_mb(void)
{
	char b[2048];
	if (read_file("/proc/meminfo", b, sizeof b) <= 0) return -1;
	char *m = strstr(b, "MemAvailable:");
	return m ? atol(m + 13) / 1024 : -1;
}

static void load_cfg(void)
{
	cfg.delay = 8; cfg.max_frozen = -1; cfg.min_avail_pct = 10; cfg.psi_us = 150000; cfg.debug = 0; cfg.force_kill = 0;
	snprintf(cfg.never, sizeof cfg.never, " mocha-radio milux-camera org.gnome.clocks org.gnome.Maps pure-maps navit "
		"org.gnome.SoundRecorder milux-freezer ");
	char p[PATH_MAX], b[4096];
	const char *h = getenv("HOME");
	snprintf(p, sizeof p, "%s/.config/milux/freezer.conf", h ? h : "");
	if (read_file(p, b, sizeof b) > 0) {
		for (char *save = NULL, *l = strtok_r(b, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
			while (isspace((unsigned char)*l)) l++;
			if (*l == '#') continue;
			char *eq = strchr(l, '=');
			if (!eq) continue;
			*eq = 0;
			const char *v = eq + 1;
			if (!strcmp(l, "delay")) cfg.delay = atoi(v) > 0 ? atoi(v) : 8;
			else if (!strcmp(l, "max_frozen")) cfg.max_frozen = strcmp(v, "auto") ? atoi(v) : -1;
			else if (!strcmp(l, "min_avail_pct")) cfg.min_avail_pct = atoi(v);
			else if (!strcmp(l, "psi_us")) cfg.psi_us = atoi(v);
			else if (!strcmp(l, "debug")) cfg.debug = atoi(v);
			else if (!strcmp(l, "force_kill")) cfg.force_kill = atoi(v);
			else if (!strcmp(l, "never")) {
				size_t n = strlen(cfg.never);
				snprintf(cfg.never + n, sizeof cfg.never - n, "%s ", v);
			}
		}
	}
	for (char *c = cfg.never; *c; c++) if (*c == ';' || *c == ',') *c = ' ';
	if (cfg.max_frozen < 0) {
		long t = mem_total_mb();
		cfg.max_frozen = t <= 2300 ? 3 : t <= 3300 ? 5 : 8;
	}
	dbg = cfg.debug || getenv("MILUX_DEBUG");
	LOG("delay %d s, keep %d frozen, min available %d %%, PSI %d us/2 s", cfg.delay, cfg.max_frozen, cfg.min_avail_pct, cfg.psi_us);
}

static int never_freeze(const app *a)
{
	char k[110];
	snprintf(k, sizeof k, " %s ", a->app_id);
	return a->app_id[0] && strcasestr(cfg.never, k) != NULL;
}

/* ---------- cgroups ---------- */
static int cgroup_of(int pid, char *out, size_t n)   /* 1: a MiLux app scope */
{
	char p[64], b[1024];
	snprintf(p, sizeof p, "/proc/%d/cgroup", pid);
	if (read_file(p, b, sizeof b) <= 0) return 0;
	char *l = strstr(b, "0::");
	if (!l) return 0;
	l += 3;
	char *e = strchr(l, '\n');
	if (e) *e = 0;
	if (!strstr(l, "/app.slice/app-milux-") || !strstr(l, ".scope")) return 0;
	/* the scope itself, not a sub-cgroup an app made inside it */
	char *s = strstr(l, ".scope");
	s[6] = 0;
	snprintf(out, n, "%s", l);
	return 1;
}

static app *find_app(const char *cg, int create)
{
	for (int i = 0; i < MAXAPP; i++) if (A[i].used && !strcmp(A[i].cg, cg)) return &A[i];
	if (!create) return NULL;
	for (int i = 0; i < MAXAPP; i++) if (!A[i].used) {
		memset(&A[i], 0, sizeof A[i]);
		A[i].used = 1;
		snprintf(A[i].cg, sizeof A[i].cg, "%s", cg);
		A[i].last_vis = now_ms();
		return &A[i];
	}
	return NULL;
}

static int cg_write(const app *a, const char *file, const char *v)
{
	char p[400];
	snprintf(p, sizeof p, CG "%s/%s", a->cg, file);
	return write_file(p, v);
}

static void write_state(void);

static void freeze(app *a, int on)
{
	if (a->frozen == on) return;
	if (cg_write(a, "cgroup.freeze", on ? "1" : "0") < 0) { LOG("%s %s: %s", on ? "freeze" : "thaw", a->cg, strerror(errno)); if (on) return; }
	a->frozen = on;
	if (on) a->frozen_at = now_ms();
	LOG("%s %s (%s)", on ? "froze" : "thawed", a->app_id[0] ? a->app_id : "?", strrchr(a->cg, '/') + 1);
	write_state();
}

static unsigned long long cg_cpu_us(const app *a)
{
	char p[400], b[512];
	snprintf(p, sizeof p, CG "%s/cpu.stat", a->cg);
	if (read_file(p, b, sizeof b) <= 0) return 0;
	char *u = strstr(b, "usage_usec ");
	return u ? strtoull(u + 11, NULL, 10) : 0;
}

/* rchar + wchar of every process in the scope: file and socket traffic (a download reads its socket) */
static unsigned long long cg_io(const app *a)
{
	char p[400], b[8192];
	snprintf(p, sizeof p, CG "%s/cgroup.procs", a->cg);
	if (read_file(p, b, sizeof b) <= 0) return 0;
	unsigned long long sum = 0;
	for (char *save = NULL, *l = strtok_r(b, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char q[64], io[1024];
		snprintf(q, sizeof q, "/proc/%s/io", l);
		if (read_file(q, io, sizeof io) <= 0) continue;
		char *r = strstr(io, "rchar: "), *w = strstr(io, "wchar: ");
		if (r) sum += strtoull(r + 7, NULL, 10);
		if (w) sum += strtoull(w + 7, NULL, 10);
	}
	return sum;
}

static int cg_alive(const app *a)
{
	char p[400], b[64];
	snprintf(p, sizeof p, CG "%s/cgroup.procs", a->cg);
	return read_file(p, b, sizeof b) > 0;
}

/* ---------- sway IPC ---------- */
static int ipc_connect(void)
{
	const char *s = getenv("SWAYSOCK");
	char found[PATH_MAX];
	if (!s || access(s, F_OK)) {
		glob_t g;
		char pat[PATH_MAX];
		snprintf(pat, sizeof pat, "/run/user/%d/sway-ipc.*.sock", (int)getuid());
		if (glob(pat, 0, NULL, &g) || !g.gl_pathc) { globfree(&g); return -1; }
		snprintf(found, sizeof found, "%s", g.gl_pathv[g.gl_pathc - 1]);
		globfree(&g);
		s = found;
	}
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", s);
	if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { if (fd >= 0) close(fd); return -1; }
	return fd;
}

static int ipc_send(int fd, uint32_t type, const char *payload)
{
	size_t n = strlen(payload);
	char hdr[14] = "i3-ipc";
	uint32_t v[2] = { (uint32_t)n, type };
	memcpy(hdr + 6, v, 8);
	if (send(fd, hdr, 14, MSG_NOSIGNAL) != 14) return -1;
	if (n && send(fd, payload, n, MSG_NOSIGNAL) != (ssize_t)n) return -1;
	return 0;
}

static int read_all(int fd, void *b, size_t n)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(fd, (char *)b + got, n - got);
		if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
		got += r;
	}
	return 0;
}

static char *ipc_recv(int fd, uint32_t *type)      /* malloc'ed payload */
{
	char hdr[14];
	if (read_all(fd, hdr, 14) < 0 || memcmp(hdr, "i3-ipc", 6)) return NULL;
	uint32_t v[2];
	memcpy(v, hdr + 6, 8);
	if (v[0] > 16 << 20) return NULL;
	char *b = malloc(v[0] + 1);
	if (!b) return NULL;
	if (read_all(fd, b, v[0]) < 0) { free(b); return NULL; }
	b[v[0]] = 0;
	if (type) *type = v[1];
	return b;
}

static int cmd_fd = -1;
static char *ipc_request(uint32_t type, const char *payload)
{
	for (int tries = 0; tries < 2; tries++) {
		if (cmd_fd < 0) cmd_fd = ipc_connect();
		if (cmd_fd < 0) return NULL;
		uint32_t t;
		char *r = NULL;
		if (ipc_send(cmd_fd, type, payload) == 0 && (r = ipc_recv(cmd_fd, &t))) return r;
		close(cmd_fd); cmd_fd = -1;
	}
	return NULL;
}

/* ---------- a tiny JSON reader for GET_TREE (nodes in one array, strings unescaped in place) ---------- */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct { int t, first, next; const char *key, *s; double n; } jnode;
static jnode *jn;
static int jn_n, jn_cap;
static char *jp;

static int j_new(void)
{
	if (jn_n == jn_cap) {
		int nc = jn_cap ? jn_cap * 2 : 512;
		jnode *n = realloc(jn, sizeof *jn * nc);
		if (!n) return -1;
		jn = n; jn_cap = nc;
	}
	jn[jn_n] = (jnode){ J_NULL, -1, -1, NULL, NULL, 0 };
	return jn_n++;
}
static void j_ws(void) { while (*jp == ' ' || *jp == '\n' || *jp == '\t' || *jp == '\r') jp++; }
static char *j_str(void)
{
	char *o = ++jp, *start = o;
	while (*jp && *jp != '"') {
		if (*jp == '\\' && jp[1]) { jp++; *o++ = *jp == 'n' ? '\n' : *jp; jp++; continue; }   /* \uXXXX kept raw */
		*o++ = *jp++;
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
		jn[i].t = obj ? J_OBJ : J_ARR;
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
			jn[ch].key = k;
			if (last < 0) jn[i].first = ch; else jn[last].next = ch;
			last = ch;
			j_ws();
			if (*jp == ',') jp++;
		}
	} else if (c == '"') { jn[i].t = J_STR; jn[i].s = j_str(); }
	else if (c == 't' || c == 'f' || c == 'n') { jn[i].t = c == 'n' ? J_NULL : J_BOOL; jn[i].n = c == 't'; while (isalpha((unsigned char)*jp)) jp++; }
	else {
		char *e;
		jn[i].t = J_NUM; jn[i].n = strtod(jp, &e);
		if (e == jp) return -1;
		jp = e;
	}
	return i;
}
static int j_get(int o, const char *k)
{
	if (o < 0 || jn[o].t != J_OBJ) return -1;
	for (int c = jn[o].first; c >= 0; c = jn[c].next) if (jn[c].key && !strcmp(jn[c].key, k)) return c;
	return -1;
}
static const char *j_s(int o, const char *k) { int c = j_get(o, k); return c >= 0 && jn[c].t == J_STR ? jn[c].s : ""; }
static double j_n(int o, const char *k, double def) { int c = j_get(o, k); return c >= 0 && (jn[c].t == J_NUM || jn[c].t == J_BOOL) ? jn[c].n : def; }

/* ---------- windows -> apps ---------- */
static void walk(int o)
{
	if (o < 0) return;
	const char *type = j_s(o, "type");
	int pid = (int)j_n(o, "pid", 0);
	if (pid > 0 && (!strcmp(type, "con") || !strcmp(type, "floating_con"))) {
		char cg[300];
		if (cgroup_of(pid, cg, sizeof cg)) {
			app *a = find_app(cg, 1);
			if (a) {
				a->seen = 1;
				a->pid = pid;
				a->visible |= (int)j_n(o, "visible", 0);      /* on a shown workspace (not behind a tab) */
				a->visible |= (int)j_n(o, "focused", 0);
				a->inhibit |= (int)j_n(o, "inhibit_idle", 0);
				a->urgent |= (int)j_n(o, "urgent", 0);
				const char *id = j_s(o, "app_id");
				if (!*id) { int wp = j_get(o, "window_properties"); id = j_s(wp, "class"); }
				if (*id) snprintf(a->app_id, sizeof a->app_id, "%s", id);
			}
		}
	}
	int n = j_get(o, "nodes"), f = j_get(o, "floating_nodes");
	if (n >= 0) for (int c = jn[n].first; c >= 0; c = jn[c].next) walk(c);
	if (f >= 0) for (int c = jn[f].first; c >= 0; c = jn[c].next) walk(c);
}

static void refresh(void)
{
	char *t = ipc_request(4, "");
	if (!t) return;
	jn_n = 0; jp = t;
	int root = j_val(0);
	if (root < 0) { free(t); return; }
	for (int i = 0; i < MAXAPP; i++) if (A[i].used) A[i].seen = A[i].visible = A[i].inhibit = A[i].urgent = 0;
	walk(root);
	free(t);
	if (jn_cap > 8192) { free(jn); jn = NULL; jn_cap = 0; }
	long long now = now_ms();
	for (int i = 0; i < MAXAPP; i++) {
		app *a = &A[i];
		if (!a->used) continue;
		if (!a->seen) {                      /* no window (any more): let it run, forget it */
			if (a->frozen) freeze(a, 0);
			DBG("gone %s", a->app_id);
			a->used = 0;
			continue;
		}
		if (a->visible || a->urgent) {
			if (a->frozen) freeze(a, 0);
			a->hidden_since = 0;
			a->last_vis = now;
			a->keep_awake = 0;
		} else if (!a->hidden_since) {
			a->hidden_since = now;
			a->sample_at = now; a->cpu0 = cg_cpu_us(a); a->io0 = cg_io(a);
			DBG("hidden %s", a->app_id);
		}
	}
	write_state();
}

/* every "pid": N in an event: thaw at once (before GET_TREE): the window is about to show */
static void thaw_pids_in(const char *ev)
{
	const char *cur = strstr(ev, "\"current\":");    /* workspace focus: the new one only ("old" comes first) */
	for (const char *p = cur ? cur : ev; (p = strstr(p, "\"pid\":")); p += 6) {
		int pid = atoi(p + 6 + strspn(p + 6, " "));
		char cg[300];
		if (pid <= 0 || !cgroup_of(pid, cg, sizeof cg)) continue;
		app *a = find_app(cg, 0);
		if (a && a->frozen) freeze(a, 0);
	}
}

/* ---------- what keeps an app awake ---------- */
static int run_capture(const char *const argv[], char *out, size_t n)
{
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0) return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(p[1], 1);
		int nul = open("/dev/null", O_WRONLY); if (nul >= 0) dup2(nul, 2);
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(p[1]);
	size_t got = 0;
	ssize_t r;
	while (got < n - 1 && (r = read(p[0], out + got, n - 1 - got)) > 0) got += r;
	out[got] = 0;
	char sink[512];
	while (read(p[0], sink, sizeof sink) > 0) { }
	close(p[0]);
	int st;
	if (pid > 0) waitpid(pid, &st, 0);
	return (int)got;
}

static void mark_pid(int pid, int *flag_out, const char *why)
{
	char cg[300];
	if (pid <= 0 || !cgroup_of(pid, cg, sizeof cg)) return;
	app *a = find_app(cg, 0);
	if (a) { flag_out[a - A] = 1; DBG("%s: %s (pid %d)", why, a->app_id, pid); }
}

/* busy[i] = 1 for apps with a PulseAudio stream (playing, even into the muted sink, or recording) or an inhibitor */
static void scan_awake(int *busy)
{
	static char b[65536];
	const char *pa_in[] = { "pactl", "list", "sink-inputs", NULL }, *pa_out[] = { "pactl", "list", "source-outputs", NULL };
	const char *const *pa[2] = { pa_in, pa_out };
	for (int k = 0; k < 2; k++) {
		if (run_capture(pa[k], b, sizeof b) <= 0) continue;
		for (char *p = b; (p = strstr(p, "application.process.id = \"")); p += 26) mark_pid(atoi(p + 26), busy, k ? "recording" : "audio");
	}
	/* logind inhibitors: a(ssssuu) n "what" "who" "why" "mode" uid pid ... */
	const char *bl[] = { "busctl", "--system", "call", "org.freedesktop.login1", "/org/freedesktop/login1",
		"org.freedesktop.login1.Manager", "ListInhibitors", NULL };
	if (run_capture(bl, b, sizeof b) > 0) {
		char *p = b;
		int field = -2;                       /* skip the signature and the count */
		while (*p) {
			while (*p == ' ' || *p == '\n') p++;
			if (!*p) break;
			char tok[256]; size_t tn = 0;
			if (*p == '"') { p++; while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; if (tn < sizeof tok - 1) tok[tn++] = *p; p++; } if (*p) p++; }
			else while (*p && *p != ' ' && *p != '\n') { if (tn < sizeof tok - 1) tok[tn++] = *p; p++; }
			tok[tn] = 0;
			if (field >= 0 && field % 6 == 5) mark_pid(atoi(tok), busy, "inhibitor");
			field++;
		}
	}
}

/* ---------- policy ---------- */
static int n_frozen(void) { int n = 0; for (int i = 0; i < MAXAPP; i++) n += A[i].used && A[i].frozen && !A[i].evicting; return n; }

static void evict_oldest(const char *why)
{
	app *o = NULL;
	for (int i = 0; i < MAXAPP; i++)
		if (A[i].used && A[i].frozen && !A[i].evicting && (!o || A[i].last_vis < o->last_vis)) o = &A[i];
	if (!o) return;
	LOG("closing %s (%s): %s", o->app_id, strrchr(o->cg, '/') + 1, why);
	freeze(o, 0);
	o->evicting = 1;
	o->evict_at = now_ms();
	char c[64];
	snprintf(c, sizeof c, "[pid=%d] kill", o->pid);
	free(ipc_request(0, c));
	write_state();
}

static long long last_evict;
static void memory_check(int psi_fired)
{
	long long now = now_ms();
	if (now - last_evict < 3000) return;
	long avail = mem_avail_mb(), total = mem_total_mb();
	if (psi_fired || (avail >= 0 && avail * 100 < total * cfg.min_avail_pct)) {
		if (!n_frozen()) { if (psi_fired) DBG("memory pressure, nothing frozen to close"); return; }
		evict_oldest(psi_fired ? "memory pressure" : "low MemAvailable");
		last_evict = now;
	}
}

static int tick(void)        /* returns ms until the next tick is needed, -1 = none */
{
	long long now = now_ms();
	int next = -1, cand = 0;
	for (int i = 0; i < MAXAPP; i++) {
		app *a = &A[i];
		if (!a->used) continue;
		if (a->evicting) {
			if (!cg_alive(a)) { a->used = 0; continue; }
			if (now - a->evict_at > 5000) {
				if (cfg.force_kill) { LOG("killing %s: it did not close", a->app_id); cg_write(a, "cgroup.kill", "1"); a->evict_at = now; }
				else {                    /* it asks something (unsaved changes?): leave it running, never kill */
					LOG("%s did not close (a question to the user?): left running, not frozen again", a->app_id);
					a->evicting = 0; a->keep_awake = 1;
					continue;
				}
			}
			next = 1000;
			continue;
		}
		if (a->frozen || !a->hidden_since) continue;
		if (now - a->hidden_since >= cfg.delay * 1000LL) cand = 1;
		else { int d = (int)(a->hidden_since + cfg.delay * 1000LL - now); if (next < 0 || d < next) next = d; }
	}
	if (cand) {
		int busy[MAXAPP] = { 0 };
		scan_awake(busy);
		for (int i = 0; i < MAXAPP; i++) {
			app *a = &A[i];
			if (!a->used || a->frozen || a->evicting || !a->hidden_since || now - a->hidden_since < cfg.delay * 1000LL) continue;
			unsigned long long cpu = cg_cpu_us(a), io = cg_io(a);
			double dt = (now - a->sample_at) / 1000.0;
			if (dt < 0.5) dt = 0.5;
			double cpu_pct = (cpu - a->cpu0) / 10000.0 / dt, io_kbs = (io - a->io0) / 1024.0 / dt;
			a->cpu0 = cpu; a->io0 = io; a->sample_at = now;
			const char *why = busy[i] ? "audio/inhibitor" : a->keep_awake ? "did not close" : a->inhibit ? "idle inhibitor" : never_freeze(a) ? "never list" :
				cpu_pct > 3 ? "working (CPU)" : io_kbs > 64 ? "working (I/O)" : NULL;
			if (why) {
				DBG("not freezing %s: %s (cpu %.1f %%, io %.0f KB/s)", a->app_id, why, cpu_pct, io_kbs);
				int d = cfg.delay * 1000;
				if (next < 0 || d < next) next = d;
				continue;
			}
			freeze(a, 1);
		}
		while (n_frozen() > cfg.max_frozen) evict_oldest("more than max_frozen");
	}
	if (n_frozen()) { memory_check(0); if (next < 0 || next > 5000) next = 5000; }
	return next;
}

static void write_state(void)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (!rt) return;
	char p[PATH_MAX], tmp[PATH_MAX];
	snprintf(p, sizeof p, "%s/milux-freezer.state", rt);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	long long now = now_ms();
	for (int i = 0; i < MAXAPP; i++) {
		app *a = &A[i];
		if (!a->used) continue;
		fprintf(f, "%s %s %s hidden=%llds pid=%d %s\n", a->evicting ? "closing" : a->frozen ? "frozen" : a->visible ? "visible" : "background",
			a->app_id[0] ? a->app_id : "?", strrchr(a->cg, '/') + 1, a->hidden_since ? (now - a->hidden_since) / 1000 : 0, a->pid,
			never_freeze(a) ? "never" : "");
	}
	fclose(f);
	rename(tmp, p);
}

static void thaw_all(void) { for (int i = 0; i < MAXAPP; i++) if (A[i].used && A[i].frozen) freeze(&A[i], 0); }

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--status")) {
		char p[PATH_MAX], b[16384];
		const char *rt = getenv("XDG_RUNTIME_DIR");
		snprintf(p, sizeof p, "%s/milux-freezer.state", rt ? rt : "/tmp");
		if (read_file(p, b, sizeof b) < 0) { puts("not running"); return 1; }
		fputs(b, stdout);
		return 0;
	}
	if (argc > 1) { fprintf(stderr, "usage: milux-freezer [--status]\n"); return 2; }
	setvbuf(stderr, NULL, _IOLBF, 0);
	load_cfg();
	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGHUP);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);

	int psi = open("/proc/pressure/memory", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (psi >= 0) {
		char trig[64];
		snprintf(trig, sizeof trig, "some %d 2000000", cfg.psi_us);
		if (write(psi, trig, strlen(trig) + 1) < 0) { LOG("PSI trigger: %s (MemAvailable only)", strerror(errno)); close(psi); psi = -1; }
	}

	int ev = -1;
	long long retry_at = 0, tree_at = 0;
	int tree_dirty = 1;
	for (;;) {
		long long now = now_ms();
		if (ev < 0 && now >= retry_at) {
			ev = ipc_connect();
			if (ev >= 0 && (ipc_send(ev, 2, "[\"window\",\"workspace\"]") < 0)) { close(ev); ev = -1; }
			if (ev >= 0) { char *r = ipc_recv(ev, NULL); free(r); tree_dirty = 1; LOG("connected to sway"); }
			else retry_at = now + 3000;
		}
		if (tree_dirty && ev >= 0 && now >= tree_at) { refresh(); tree_dirty = 0; tree_at = now + 150; }
		int to = tick();
		if (tree_dirty) { int d = (int)(tree_at - now_ms()); if (d < 0) d = 0; if (to < 0 || d < to) to = d; }
		if (ev < 0) { int d = (int)(retry_at - now_ms()); if (d < 0) d = 0; if (to < 0 || d < to) to = d; }
		struct pollfd p[3] = { { sfd, POLLIN, 0 }, { ev, POLLIN, 0 }, { psi, POLLPRI, 0 } };
		if (poll(p, 3, to) < 0 && errno != EINTR) break;
		if (p[0].revents & POLLIN) {
			struct signalfd_siginfo si;
			if (read(sfd, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGHUP) { load_cfg(); tree_dirty = 1; }
				else { thaw_all(); LOG("stopped: everything thawed"); return 0; }
			}
		}
		if (ev >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
			uint32_t t;
			char *m = ipc_recv(ev, &t);
			if (!m) { close(ev); ev = -1; retry_at = now_ms() + 1000; thaw_all(); continue; }
			thaw_pids_in(m);
			free(m);
			tree_dirty = 1;
		}
		if (psi >= 0 && (p[2].revents & POLLPRI)) memory_check(1);
	}
	thaw_all();
	return 1;
}
