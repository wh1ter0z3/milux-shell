# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -Os -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-function -Wno-sign-compare
PKG_CONFIG ?= pkg-config
WL_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WLR_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wlr-protocols)
WL_SCANNER := $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
LIBS := $(shell $(PKG_CONFIG) --libs wayland-client) -lm
LAYER := $(WLR_PROTO)/unstable/wlr-layer-shell-unstable-v1.xml
XDG := $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
VP := $(WL_PROTO)/stable/viewporter/viewporter.xml
GAMMA := $(WLR_PROTO)/unstable/wlr-gamma-control-unstable-v1.xml
SCOPY := $(WLR_PROTO)/unstable/wlr-screencopy-unstable-v1.xml
AMOD := $(WL_PROTO)/staging/alpha-modifier/alpha-modifier-v1.xml
GEN := wlr-layer-shell-unstable-v1-client-protocol.h wlr-layer-shell-unstable-v1-protocol.c xdg-shell-protocol.c \
	viewporter-client-protocol.h viewporter-protocol.c \
	wlr-screencopy-unstable-v1-client-protocol.h wlr-screencopy-unstable-v1-protocol.c \
	alpha-modifier-v1-client-protocol.h alpha-modifier-v1-protocol.c \
	wlr-gamma-control-unstable-v1-client-protocol.h wlr-gamma-control-unstable-v1-protocol.c

all: milux-home milux-easyeye

wlr-layer-shell-unstable-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(LAYER) $@
wlr-layer-shell-unstable-v1-protocol.c:
	$(WL_SCANNER) private-code $(LAYER) $@
xdg-shell-protocol.c:
	$(WL_SCANNER) private-code $(XDG) $@
viewporter-client-protocol.h:
	$(WL_SCANNER) client-header $(VP) $@
viewporter-protocol.c:
	$(WL_SCANNER) private-code $(VP) $@
wlr-screencopy-unstable-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(SCOPY) $@
wlr-screencopy-unstable-v1-protocol.c:
	$(WL_SCANNER) private-code $(SCOPY) $@
alpha-modifier-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(AMOD) $@
alpha-modifier-v1-protocol.c:
	$(WL_SCANNER) private-code $(AMOD) $@
wlr-gamma-control-unstable-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(GAMMA) $@
wlr-gamma-control-unstable-v1-protocol.c:
	$(WL_SCANNER) private-code $(GAMMA) $@

milux-home: milux-home.c quick.c osd.c recents.c menu.c gesture.c barclock.c milux-device.h $(GEN)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-home.c wlr-layer-shell-unstable-v1-protocol.c xdg-shell-protocol.c \
		viewporter-protocol.c wlr-screencopy-unstable-v1-protocol.c alpha-modifier-v1-protocol.c $(LDFLAGS) $(LIBS)

milux-easyeye: milux-easyeye.c wlr-gamma-control-unstable-v1-client-protocol.h wlr-gamma-control-unstable-v1-protocol.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-easyeye.c wlr-gamma-control-unstable-v1-protocol.c $(LDFLAGS) $(LIBS)

install: milux-home milux-easyeye
	install -Dm755 milux-home $(DESTDIR)$(PREFIX)/bin/milux-home
	install -Dm755 milux-theme $(DESTDIR)$(PREFIX)/bin/milux-theme
	install -Dm755 milux-icon-trim $(DESTDIR)$(PREFIX)/libexec/milux-home/milux-icon-trim
	install -Dm755 milux-easyeye $(DESTDIR)$(PREFIX)/bin/milux-easyeye
	install -Dm644 milux_home.service $(DESTDIR)$(PREFIX)/share/superd/services/milux_home.service
	install -Dm644 50-milux-home.conf $(DESTDIR)/etc/sway/config.d/50-milux-home.conf
	install -Dm644 90-milux-boot.conf $(DESTDIR)/etc/sway/config.d/90-milux-boot.conf
	install -Dm644 home.conf.example $(DESTDIR)$(PREFIX)/share/milux/home.conf.example
	for f in wallpapers/*.jpg; do install -Dm644 $$f $(DESTDIR)$(PREFIX)/share/milux/$$f; done

clean:
	rm -rf milux-home milux-easyeye $(GEN)

.PHONY: all install clean
