# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -Os -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-function -Wno-sign-compare -Wno-format-truncation
PKG_CONFIG ?= pkg-config
WL_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WL_SCANNER := $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
LIBS := $(shell $(PKG_CONFIG) --libs wayland-client xkbcommon libsystemd) -lm
XDG := $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
TI := $(WL_PROTO)/unstable/text-input/text-input-unstable-v3.xml
GEN := xdg-shell-client-protocol.h xdg-shell-protocol.c text-input-unstable-v3-client-protocol.h text-input-unstable-v3-protocol.c

all: milux-store

xdg-shell-client-protocol.h:
	$(WL_SCANNER) client-header $(XDG) $@
xdg-shell-protocol.c:
	$(WL_SCANNER) private-code $(XDG) $@
text-input-unstable-v3-client-protocol.h:
	$(WL_SCANNER) client-header $(TI) $@
text-input-unstable-v3-protocol.c:
	$(WL_SCANNER) private-code $(TI) $@

milux-store: milux-store.c $(GEN)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-store.c xdg-shell-protocol.c text-input-unstable-v3-protocol.c $(LDFLAGS) $(LIBS)

install: milux-store
	install -Dm755 milux-store $(DESTDIR)$(PREFIX)/bin/milux-store
	install -Dm755 milux-store-catalog $(DESTDIR)$(PREFIX)/libexec/milux-store-catalog
	install -Dm644 apps.tsv $(DESTDIR)$(PREFIX)/share/milux-store/apps.tsv
	install -Dm644 milux-store.desktop $(DESTDIR)$(PREFIX)/share/applications/milux-store.desktop
	install -Dm644 milux-store.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/milux-store.svg
	install -Dm644 dev.milux.Store.metainfo.xml $(DESTDIR)$(PREFIX)/share/metainfo/dev.milux.Store.metainfo.xml
	install -Dm644 dev.Cogitri.apkPolkit2.service $(DESTDIR)$(PREFIX)/share/dbus-1/system-services/dev.Cogitri.apkPolkit2.service
	install -Dm644 apk-polkit-server-dbus.conf $(DESTDIR)$(PREFIX)/lib/systemd/system/apk-polkit-server.service.d/milux-store.conf
	install -Dm644 80-milux-store.preset $(DESTDIR)$(PREFIX)/lib/systemd/system-preset/80-milux-store.preset

clean:
	rm -f milux-store $(GEN)

.PHONY: all install clean
