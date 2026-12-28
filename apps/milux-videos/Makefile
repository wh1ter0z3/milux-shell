# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -O2 -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-function -Wno-sign-compare -Wno-format-truncation -Wno-unused-parameter
PKG_CONFIG ?= pkg-config
WL_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WL_SCANNER := $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
PKGS := wayland-client wayland-egl egl glesv2 xkbcommon gstreamer-1.0 gstreamer-video-1.0 gstreamer-gl-1.0 \
	gstreamer-app-1.0 gstreamer-allocators-1.0
override CFLAGS += $(shell $(PKG_CONFIG) --cflags $(PKGS))
LIBS := $(shell $(PKG_CONFIG) --libs $(PKGS)) -lm
LDFLAGS += -Wl,--export-dynamic-symbol=wl_egl_window_create
PROTOS := $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml $(WL_PROTO)/stable/viewporter/viewporter.xml \
	$(WL_PROTO)/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml \
	$(WL_PROTO)/stable/linux-dmabuf/linux-dmabuf-v1.xml $(WL_PROTO)/staging/single-pixel-buffer/single-pixel-buffer-v1.xml
GEN_H := $(patsubst %.xml,%-client-protocol.h,$(notdir $(PROTOS)))
GEN_C := $(patsubst %.xml,%-protocol.c,$(notdir $(PROTOS)))

all: milux-videos

%-client-protocol.h:
	$(WL_SCANNER) client-header $(filter %/$*.xml,$(PROTOS)) $@
%-protocol.c:
	$(WL_SCANNER) private-code $(filter %/$*.xml,$(PROTOS)) $@

milux-videos: milux-videos.c $(GEN_H) $(GEN_C)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-videos.c $(GEN_C) $(LDFLAGS) $(LIBS)

install: milux-videos
	install -Dm755 milux-videos $(DESTDIR)$(PREFIX)/bin/milux-videos
	install -Dm644 milux-videos.desktop $(DESTDIR)$(PREFIX)/share/applications/milux-videos.desktop
	install -Dm644 milux-videos.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/milux-videos.svg
	install -Dm644 sxmo-mimeapps.list $(DESTDIR)/etc/xdg/sxmo-mimeapps.list

clean:
	rm -f milux-videos $(GEN_H) $(GEN_C)

.PHONY: all install clean
