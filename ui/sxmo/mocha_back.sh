#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# Fallback when milux-navkeys is not running (it handles the keys itself); also the side-edge Back gesture ("back").
# mocha_back.sh press|release: the Back key. Short press = the app's back (passed on as XF86Back; closes an open
# menu or the MiLux quick settings, or hides the on-screen keyboard if it is showing - wvkbd (our fork) keeps
# $XDG_RUNTIME_DIR/wvkbd.visible up to date); long press (>= 0.5 s) = close the app, like Android.
# a mild haptic tick on each key press
buzz() { SXMO_VIBRATE_DEV=${SXMO_VIBRATE_DEV:-/dev/input/by-path/platform-7000c000.i2c-event} sxmo_vibrate 25 >/dev/null 2>&1 & }
T="$XDG_RUNTIME_DIR/mocha_back.t"
now() { read -r u _ < /proc/uptime; echo "${u%.*}${u#*.}"; }   # centiseconds (no exec)
# "back" (the side-edge swipe with edge_gestures=1): the short press
case $1 in
press) buzz; now > "$T" ;;
release|back)
	if [ "$1" = back ]; then t0=$(now); else t0=$(cat "$T" 2>/dev/null || now); rm -f "$T"; fi
	if [ -e "$XDG_RUNTIME_DIR/milux-menu.open" ]; then milux-home --power close; milux-home --appmenu close
	elif pgrep -x bemenu >/dev/null; then pkill -x bemenu
	elif [ -e "$XDG_RUNTIME_DIR/milux-recents.open" ]; then milux-home --recents close
	elif [ -e "$XDG_RUNTIME_DIR/milux-quick.open" ]; then milux-home --quick close
	elif d=$(( $(now) - t0 )); [ $d -ge 50 ] && [ $d -lt 300 ]; then sxmo_killwindow.sh
	elif [ "$(cat "$XDG_RUNTIME_DIR/wvkbd.visible" 2>/dev/null)" = 1 ] && pkill -USR1 -x wvkbd-mobintl; then :
	else wtype -k XF86Back
	fi ;;
esac
