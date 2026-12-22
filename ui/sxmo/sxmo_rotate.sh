#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# MiLux: sxmo_autorotate.sh runs sxmo_rotate.sh through PATH, where this one (in ~/.config/sxmo/hooks) comes first.
# Before a rotation milux-home fades its cover in (120 ms) so the turn and the apps' re-layout are not seen, then the
# real script turns the output; milux-home fades the cover out once everything has redrawn.
case "$1" in
rotnormal|rotright|rotinvert|rotleft) milux-home --rotate-cover "$1" 2>/dev/null && sleep 0.13 ;;
esac
for d in /usr/sbin /usr/bin; do [ -x "$d/sxmo_rotate.sh" ] && exec "$d/sxmo_rotate.sh" "$@"; done
exit 1
