# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -Os -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-function -Wno-sign-compare -Wno-format-truncation
PKG_CONFIG ?= pkg-config
WL_PROTO := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
WL_SCANNER := $(shell $(PKG_CONFIG) --variable=wayland_scanner wayland-scanner)
LIBS := $(shell $(PKG_CONFIG) --libs wayland-client xkbcommon) -lpam -lm
LOCK := $(WL_PROTO)/staging/ext-session-lock/ext-session-lock-v1.xml
GEN := ext-session-lock-v1-client-protocol.h ext-session-lock-v1-protocol.c

all: milux-lock milux-pinctl milux-ext4-encrypt

ext-session-lock-v1-client-protocol.h:
	$(WL_SCANNER) client-header $(LOCK) $@
ext-session-lock-v1-protocol.c:
	$(WL_SCANNER) private-code $(LOCK) $@

milux-lock: milux-lock.c $(GEN)
	$(CC) $(CFLAGS) $(CPPFLAGS) -I. -o $@ milux-lock.c ext-session-lock-v1-protocol.c $(LDFLAGS) $(LIBS)

milux-pinctl: milux-pinctl.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ milux-pinctl.c $(LDFLAGS) -lpam -lcrypt

milux-ext4-encrypt: milux-ext4-encrypt.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ milux-ext4-encrypt.c $(LDFLAGS)

install: all
	install -Dm755 milux-lock $(DESTDIR)$(PREFIX)/bin/milux-lock
	install -Dm755 milux-lockctl $(DESTDIR)$(PREFIX)/bin/milux-lockctl
	install -Dm755 milux-pinctl $(DESTDIR)$(PREFIX)/libexec/milux/milux-pinctl
	install -Dm755 milux-fscrypt-unlock $(DESTDIR)$(PREFIX)/libexec/milux/milux-fscrypt-unlock
	install -Dm755 milux-encrypt-home $(DESTDIR)$(PREFIX)/sbin/milux-encrypt-home
	install -Dm755 milux-encrypt-files $(DESTDIR)$(PREFIX)/sbin/milux-encrypt-files
	install -Dm755 milux-ext4-encrypt $(DESTDIR)$(PREFIX)/sbin/milux-ext4-encrypt
	install -Dm644 milux-lock.pam $(DESTDIR)/etc/pam.d/milux-lock
	install -Dm644 greetd.pam $(DESTDIR)$(PREFIX)/share/milux/pam/greetd
	install -Dm644 greetd.toml $(DESTDIR)/etc/milux/greetd.toml
	install -Dm644 greeter.sway $(DESTDIR)/etc/milux/greeter.sway
	install -Dm644 greeter.conf $(DESTDIR)/etc/milux/greeter.conf
	install -Dm644 greetd-milux.conf $(DESTDIR)$(PREFIX)/lib/systemd/system/greetd.service.d/zz-milux.conf
	install -Dm644 milux-pinctl.socket $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-pinctl.socket
	install -Dm644 milux-pinctl@.service $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-pinctl@.service
	install -Dm644 milux-files-lock.service $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-files-lock.service
	install -Dm644 90-milux-lock.preset $(DESTDIR)$(PREFIX)/lib/systemd/system-preset/90-milux-lock.preset

clean:
	rm -f milux-lock milux-pinctl milux-ext4-encrypt $(GEN)

.PHONY: all install clean
