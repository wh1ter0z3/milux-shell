#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# Fallback when milux-navkeys is not running (it handles the keys itself).
# mocha_left.sh press|release: the left key. Short press = Recents (open apps, like Android), long press (>= 0.5 s) = the app menu
# Either closes an open menu.
# a mild haptic tick on each key press
buzz() { SXMO_VIBRATE_DEV=${SXMO_VIBRATE_DEV:-/dev/input/by-path/platform-7000c000.i2c-event} sxmo_vibrate 25 >/dev/null 2>&1 & }
T="$XDG_RUNTIME_DIR/mocha_left.t"
now() { read -r u _ < /proc/uptime; echo "${u%.*}${u#*.}"; }   # centiseconds (no exec)
case $1 in
press) buzz; now > "$T" ;;
release)
	t0=$(cat "$T" 2>/dev/null || now); rm -f "$T"
	if pgrep -x bemenu >/dev/null; then pkill -x bemenu
	elif d=$(( $(now) - t0 )); [ $d -ge 50 ] && [ $d -lt 300 ]; then exec sxmo_appmenu.sh applications   # hold: Sxmo's app menu
	else exec ~/.local/bin/mocha_recents.sh                                   # tap: Recents, like Android
	fi ;;
esac
