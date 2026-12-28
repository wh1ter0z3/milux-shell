#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# MiLux: sxmo_autorotate.sh runs sxmo_rotate.sh through PATH, where this one (in ~/.config/sxmo/hooks) comes first.
# Before a rotation milux-home captures the screen and covers it with that picture (it says so through
# $XDG_RUNTIME_DIR/milux-rotate-ready, at most 250 ms here), then the real script turns the output; milux-home turns
# the picture upright with it and fades it out once the apps have redrawn.
case "$1" in
rotnormal|rotright|rotinvert|rotleft)
	f="$XDG_RUNTIME_DIR/milux-rotate-ready"; rm -f "$f"
	if milux-home --rotate-cover "$1" 2>/dev/null; then
		i=0
		while [ ! -e "$f" ] && [ $i -lt 23 ]; do sleep 0.01; i=$((i + 1)); done
	fi ;;
esac
for d in /usr/sbin /usr/bin; do [ -x "$d/sxmo_rotate.sh" ] && exec "$d/sxmo_rotate.sh" "$@"; done
exit 1
