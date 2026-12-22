// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/*
 * milux-easyeye: the MiLux night light ("EasyEye").
 *
 * Warms the screen to a colour temperature through the compositor's wlr-gamma-control (on the Mi Pad 1
 * the kernel puts the ramp into the display controller's colour unit, so it costs no GPU time). The
 * compositor keeps the ramp only while this client runs, so it stays running while EasyEye is on:
 *   SIGUSR1         re-read the temperature from ~/.config/milux/easyeye and fade to it
 *   SIGTERM/SIGINT  fade back to neutral and exit (the compositor then restores the original ramp)
 * The file holds "on|off KELVIN" (milux-home's quick panel writes it); -t KELVIN overrides the file.
 *
 * Usage: milux-easyeye [-t kelvin] [-f fade_ms]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-gamma-control-unstable-v1-client-protocol.h"

#define K_NEUTRAL 6500
#define K_MIN 1900
#define K_DEFAULT 3500
#define STEP_MS 25

struct out {
	struct wl_output *wl;
	struct zwlr_gamma_control_v1 *gc;
	uint32_t name, size;
	int failed;
	struct out *next;
};

static struct zwlr_gamma_control_manager_v1 *mgr;
static struct out *outs;
static double cur_k = K_NEUTRAL, from_k, to_k;
static long long fade_t0;
static int fade_ms = 400, fading;

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* white point of a black body at k kelvin, scaled so 6500 K is neutral (Tanner Helland's fit) */
static void whitepoint(double k, double rgb[3])
{
	double t = k / 100.0, r, g, b;
	if (t <= 66) r = 255;
	else r = 329.698727446 * pow(t - 60, -0.1332047592);
	if (t <= 66) g = 99.4708025861 * log(t) - 161.1195681661;
	else g = 288.1221695283 * pow(t - 60, -0.0755148492);
	if (t >= 66) b = 255;
	else if (t <= 19) b = 0;
	else b = 138.5177312231 * log(t - 10) - 305.0447927307;
	/* the same fit at 6500 K: 255, 254.1, 250.0 */
	rgb[0] = r / 255.0; rgb[1] = g / 254.1; rgb[2] = b / 250.0;
	for (int i = 0; i < 3; i++) rgb[i] = rgb[i] < 0 ? 0 : rgb[i] > 1 ? 1 : rgb[i];
}

static void apply(struct out *o, double k)
{
	if (!o->gc || o->failed || !o->size) return;
	size_t n = o->size, bytes = 3 * n * sizeof(uint16_t);
	int fd = memfd_create("milux-easyeye", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, bytes) < 0) { if (fd >= 0) close(fd); return; }
	uint16_t *ramp = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ramp == MAP_FAILED) { close(fd); return; }
	double wp[3];
	whitepoint(k, wp);
	for (int c = 0; c < 3; c++)
		for (size_t i = 0; i < n; i++)
			ramp[c * n + i] = (uint16_t)lround(65535.0 * i / (n - 1) * wp[c]);
	munmap(ramp, bytes);
	zwlr_gamma_control_v1_set_gamma(o->gc, fd);
	close(fd);
}

static void apply_all(double k)
{
	for (struct out *o = outs; o; o = o->next) apply(o, k);
}

static void gc_size(void *data, struct zwlr_gamma_control_v1 *gc, uint32_t size)
{
	(void)gc;
	struct out *o = data;
	o->size = size;
	apply(o, cur_k);
}

static void gc_failed(void *data, struct zwlr_gamma_control_v1 *gc)
{
	struct out *o = data;
	fprintf(stderr, "milux-easyeye: gamma control of output %u failed\n", o->name);
	zwlr_gamma_control_v1_destroy(gc);
	o->gc = NULL;
	o->failed = 1;
}

static const struct zwlr_gamma_control_v1_listener gc_listener = { gc_size, gc_failed };

static void control(struct out *o)
{
	if (!mgr || o->gc || o->failed) return;
	o->gc = zwlr_gamma_control_manager_v1_get_gamma_control(mgr, o->wl);
	zwlr_gamma_control_v1_add_listener(o->gc, &gc_listener, o);
}

static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver)
{
	(void)data; (void)ver;
	if (!strcmp(iface, wl_output_interface.name)) {
		struct out *o = calloc(1, sizeof *o);
		if (!o) return;
		o->name = name;
		o->wl = wl_registry_bind(reg, name, &wl_output_interface, 1);
		o->next = outs;
		outs = o;
		control(o);
	} else if (!strcmp(iface, zwlr_gamma_control_manager_v1_interface.name)) {
		mgr = wl_registry_bind(reg, name, &zwlr_gamma_control_manager_v1_interface, 1);
		for (struct out *o = outs; o; o = o->next) control(o);
	}
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg;
	for (struct out **p = &outs; *p; p = &(*p)->next) {
		struct out *o = *p;
		if (o->name != name) continue;
		if (o->gc) zwlr_gamma_control_v1_destroy(o->gc);
		wl_output_destroy(o->wl);
		*p = o->next;
		free(o);
		return;
	}
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

/* the temperature in ~/.config/milux/easyeye, or K_DEFAULT */
static int read_kelvin(void)
{
	char path[512];
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	if (cfg && *cfg) snprintf(path, sizeof path, "%s/milux/easyeye", cfg);
	else snprintf(path, sizeof path, "%s/.config/milux/easyeye", home ? home : "");
	FILE *f = fopen(path, "re");
	int k = 0;
	if (f) {
		char state[8];
		if (fscanf(f, "%7s %d", state, &k) != 2) k = 0;
		fclose(f);
	}
	return k >= K_MIN && k <= K_NEUTRAL ? k : K_DEFAULT;
}

static void fade_to(double k)
{
	from_k = cur_k;
	to_k = k;
	fade_t0 = now_ms();
	fading = 1;
}

/* one fade step; returns the poll timeout */
static int fade_step(void)
{
	if (!fading) return -1;
	long long t = now_ms() - fade_t0;
	double a = fade_ms > 0 && t < fade_ms ? (double)t / fade_ms : 1.0;
	a = a * a * (3 - 2 * a);                      /* smoothstep */
	cur_k = from_k + (to_k - from_k) * a;
	apply_all(cur_k);
	if (a >= 1.0) { fading = 0; return -1; }
	return STEP_MS;
}

int main(int argc, char **argv)
{
	int k_arg = 0, opt;
	while ((opt = getopt(argc, argv, "t:f:h")) != -1) {
		switch (opt) {
		case 't': k_arg = atoi(optarg); break;
		case 'f': fade_ms = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-t kelvin (%d-%d)] [-f fade_ms]\n", argv[0], K_MIN, K_NEUTRAL);
			return opt == 'h' ? 0 : 1;
		}
	}
	if (k_arg && (k_arg < K_MIN || k_arg > K_NEUTRAL)) {
		fprintf(stderr, "milux-easyeye: temperature must be %d-%d K\n", K_MIN, K_NEUTRAL);
		return 1;
	}

	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGHUP);
	sigaddset(&mask, SIGUSR1);
	sigprocmask(SIG_BLOCK, &mask, NULL);
	int sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);

	struct wl_display *d = wl_display_connect(NULL);
	if (!d || sfd < 0) { fprintf(stderr, "milux-easyeye: no Wayland display\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(d);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(d);
	if (!mgr) { fprintf(stderr, "milux-easyeye: the compositor has no wlr-gamma-control\n"); return 1; }
	wl_display_roundtrip(d);

	fade_to(k_arg ? k_arg : read_kelvin());
	int quitting = 0;
	for (;;) {
		int to = fade_step();
		if (quitting && !fading) break;
		while (wl_display_prepare_read(d) != 0)
			if (wl_display_dispatch_pending(d) < 0) return 1;
		if (wl_display_flush(d) < 0 && errno != EAGAIN) { wl_display_cancel_read(d); return 1; }
		struct pollfd p[2] = { { wl_display_get_fd(d), POLLIN, 0 }, { sfd, POLLIN, 0 } };
		if (poll(p, 2, to) < 0 && errno != EINTR) { wl_display_cancel_read(d); return 1; }
		if (p[0].revents & POLLIN) { if (wl_display_read_events(d) < 0) return 1; }
		else wl_display_cancel_read(d);
		if (p[0].revents & (POLLERR | POLLHUP)) return 0;   /* the compositor went away */
		if (wl_display_dispatch_pending(d) < 0) return 1;

		struct signalfd_siginfo si;
		while (read(sfd, &si, sizeof si) == sizeof si) {
			if (si.ssi_signo == SIGUSR1) { if (!quitting) fade_to(k_arg ? k_arg : read_kelvin()); }
			else { quitting = 1; fade_to(K_NEUTRAL); }
		}
		int alive = 0;
		for (struct out *o = outs; o; o = o->next) alive |= !o->failed;
		if (!alive && outs) return 1;
	}
	wl_display_flush(d);
	wl_display_roundtrip(d);
	wl_display_disconnect(d);
	return 0;
}
