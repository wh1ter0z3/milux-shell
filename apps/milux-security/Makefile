# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
PREFIX ?= /usr
SD := $(DESTDIR)$(PREFIX)/lib/systemd/system

all:

install:
	install -Dm755 milux-security $(DESTDIR)$(PREFIX)/libexec/milux/milux-security
	install -Dm644 05_milux.nft $(DESTDIR)/etc/nftables.d/05_milux.nft
	install -Dm600 40-milux.conf $(DESTDIR)/etc/ssh/sshd_config.d/40-milux.conf
	install -Dm644 sshd-milux.conf $(SD)/sshd.service.d/50-milux.conf
	install -Dm644 nftables-milux.conf $(SD)/nftables.service.d/50-milux.conf
	install -Dm644 unudhcpd-milux.conf $(SD)/unudhcpd@usb0.service.d/50-milux.conf
	install -Dm644 milux-usbnet.service milux-usbnet-on.service milux-usbnet-off.service milux-ssh-password.service -t $(SD)/
	install -Dm644 50-milux-security.rules $(DESTDIR)$(PREFIX)/share/polkit-1/rules.d/50-milux-security.rules
	install -Dm644 90-milux-security.preset $(DESTDIR)$(PREFIX)/lib/systemd/system-preset/90-milux-security.preset

.PHONY: all install
