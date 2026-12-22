# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -O3 -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-function
PKG_CONFIG ?= pkg-config
WL_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WL_SCANNER := $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
LIBS := $(shell $(PKG_CONFIG) --libs wayland-client) -lm -lpthread

all: milux-camera

xdg-shell-client-protocol.h:
	$(WL_SCANNER) client-header $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml $@
xdg-shell-protocol.c:
	$(WL_SCANNER) private-code $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml $@

linux-dmabuf-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(WL_PROTO)/stable/linux-dmabuf/linux-dmabuf-v1.xml $@
linux-dmabuf-v1-protocol.c:
	$(WL_SCANNER) private-code $(WL_PROTO)/stable/linux-dmabuf/linux-dmabuf-v1.xml $@
viewporter-client-protocol.h:
	$(WL_SCANNER) client-header $(WL_PROTO)/stable/viewporter/viewporter.xml $@
viewporter-protocol.c:
	$(WL_SCANNER) private-code $(WL_PROTO)/stable/viewporter/viewporter.xml $@

idle-inhibit-unstable-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(WL_PROTO)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml $@
idle-inhibit-unstable-v1-protocol.c:
	$(WL_SCANNER) private-code $(WL_PROTO)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml $@

PROTO_H := xdg-shell-client-protocol.h linux-dmabuf-v1-client-protocol.h viewporter-client-protocol.h \
	   idle-inhibit-unstable-v1-client-protocol.h
PROTO_C := xdg-shell-protocol.c linux-dmabuf-v1-protocol.c viewporter-protocol.c \
	   idle-inhibit-unstable-v1-protocol.c

milux-camera: milux-camera.c milux-device.h $(PROTO_H) $(PROTO_C)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-camera.c $(PROTO_C) $(LDFLAGS) $(LIBS)

install: milux-camera
	install -Dm755 milux-camera $(DESTDIR)$(PREFIX)/bin/milux-camera
	install -Dm644 milux-camera.desktop $(DESTDIR)$(PREFIX)/share/applications/milux-camera.desktop

clean:
	rm -f milux-camera $(PROTO_H) $(PROTO_C)

.PHONY: all install clean
