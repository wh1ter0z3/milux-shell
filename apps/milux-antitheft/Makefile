# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr

all:

install:
	install -Dm755 milux-findmy $(DESTDIR)$(PREFIX)/bin/milux-findmy
	install -Dm755 milux-lostmode $(DESTDIR)$(PREFIX)/bin/milux-lostmode
	install -Dm644 milux-findmy.service $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-findmy.service
	install -Dm644 milux-findmy-on.service $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-findmy-on.service
	install -Dm644 milux-findmy-off.service $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-findmy-off.service
	install -Dm644 50-milux-findmy.rules $(DESTDIR)$(PREFIX)/share/polkit-1/rules.d/50-milux-findmy.rules
	install -Dm644 milux-lostmode.service $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-lostmode.service
	install -Dm644 milux-lostmode.timer $(DESTDIR)$(PREFIX)/lib/systemd/system/milux-lostmode.timer
	install -Dm644 antitheft.conf.example $(DESTDIR)$(PREFIX)/share/milux-antitheft/antitheft.conf.example
	install -Dm755 milux-antitheft-owner $(DESTDIR)$(PREFIX)/share/milux-antitheft/milux-antitheft-owner
	install -Dm644 README.md $(DESTDIR)$(PREFIX)/share/doc/milux-antitheft/README.md

.PHONY: all install
