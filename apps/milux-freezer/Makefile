# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
CC ?= cc
CFLAGS ?= -Os -pipe
override CFLAGS += -std=gnu99 -Wall -Wextra -Wno-sign-compare -Wno-format-truncation

all: milux-freezer

milux-freezer: milux-freezer.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ milux-freezer.c $(LDFLAGS)

install: milux-freezer
	install -Dm755 milux-freezer -t $(DESTDIR)$(PREFIX)/bin/
	install -Dm644 milux-freezer.service -t $(DESTDIR)$(PREFIX)/lib/systemd/user/
	install -d $(DESTDIR)$(PREFIX)/lib/systemd/user/graphical-session.target.wants
	ln -sf ../milux-freezer.service $(DESTDIR)$(PREFIX)/lib/systemd/user/graphical-session.target.wants/milux-freezer.service
	install -Dm644 freezer.conf.example -t $(DESTDIR)$(PREFIX)/share/doc/milux-freezer/

clean:
	rm -f milux-freezer
