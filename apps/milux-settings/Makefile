# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -Os -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-function -Wno-sign-compare -Wno-format-truncation
PKG_CONFIG ?= pkg-config
WL_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WL_SCANNER := $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
LIBS := $(shell $(PKG_CONFIG) --libs wayland-client xkbcommon) -lm
XDG := $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
TI := $(WL_PROTO)/unstable/text-input/text-input-unstable-v3.xml
VP := $(WL_PROTO)/stable/viewporter/viewporter.xml
GEN := xdg-shell-client-protocol.h xdg-shell-protocol.c text-input-unstable-v3-client-protocol.h text-input-unstable-v3-protocol.c \
	viewporter-client-protocol.h viewporter-protocol.c

all: milux-settings

xdg-shell-client-protocol.h:
	$(WL_SCANNER) client-header $(XDG) $@
xdg-shell-protocol.c:
	$(WL_SCANNER) private-code $(XDG) $@
text-input-unstable-v3-client-protocol.h:
	$(WL_SCANNER) client-header $(TI) $@
text-input-unstable-v3-protocol.c:
	$(WL_SCANNER) private-code $(TI) $@
viewporter-client-protocol.h:
	$(WL_SCANNER) client-header $(VP) $@
viewporter-protocol.c:
	$(WL_SCANNER) private-code $(VP) $@

milux-settings: milux-settings.c milux-device.h $(GEN)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-settings.c xdg-shell-protocol.c text-input-unstable-v3-protocol.c viewporter-protocol.c $(LDFLAGS) $(LIBS)

install: milux-settings
	install -Dm755 milux-settings $(DESTDIR)$(PREFIX)/bin/milux-settings
	install -Dm644 milux-settings.desktop $(DESTDIR)$(PREFIX)/share/applications/milux-settings.desktop
	install -Dm644 milux-settings.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/milux-settings.svg
	install -Dm644 milux-logo.png $(DESTDIR)$(PREFIX)/share/milux/milux-logo.png
	install -Dm644 50-milux-timezone.rules $(DESTDIR)$(PREFIX)/share/polkit-1/rules.d/50-milux-timezone.rules
	install -Dm644 50-milux-settings.rules $(DESTDIR)$(PREFIX)/share/polkit-1/rules.d/50-milux-settings.rules
	install -Dm755 milux-update $(DESTDIR)$(PREFIX)/libexec/milux-update
	install -Dm644 90-milux-settings.preset $(DESTDIR)$(PREFIX)/lib/systemd/system-preset/90-milux-settings.preset
	install -Dm755 milux-sensors-root $(DESTDIR)$(PREFIX)/libexec/milux-sensors-root
	install -Dm755 milux-sensors $(DESTDIR)$(PREFIX)/bin/milux-sensors
	install -Dm644 milux-ssh-on.service milux-ssh-off.service milux-update-check.service milux-update-apply.service milux-update-auto.service milux-update-auto.timer milux-bugreport@.service \
		milux-sensors-off.service milux-sensors-full.service milux-sensors-on.service milux-sensors-guard.service \
		-t $(DESTDIR)$(PREFIX)/lib/systemd/system/

clean:
	rm -f milux-settings $(GEN)

.PHONY: all install clean
