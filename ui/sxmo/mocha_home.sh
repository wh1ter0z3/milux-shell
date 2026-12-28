#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# Fallback when milux-navkeys is not running (it handles the keys itself); also the Home gesture (no argument).
# mocha_home.sh press|release: the Home key, Android style.
#   tap:  closes an open menu or the quick settings; leaves fullscreen; otherwise keeps the current app running on its workspace and goes
#         to the first empty workspace ("home screen": just the wallpaper)
#   hold (>= 0.5 s): fullscreen on/off for the current app
# a mild haptic tick on each key press
buzz() { SXMO_VIBRATE_DEV=${SXMO_VIBRATE_DEV:-/dev/input/by-path/platform-7000c000.i2c-event} sxmo_vibrate 25 >/dev/null 2>&1 & }
T="$XDG_RUNTIME_DIR/mocha_home.t"
now() { read -r u _ < /proc/uptime; echo "${u%.*}${u#*.}"; }   # centiseconds (no exec)
home() {
	[ -e "$XDG_RUNTIME_DIR/milux-recents.open" ] && milux-home --recents close   # then home as usual
	if [ -e "$XDG_RUNTIME_DIR/milux-menu.open" ]; then milux-home --power close; milux-home --appmenu close; return; fi
	if [ -e "$XDG_RUNTIME_DIR/milux-quick.open" ]; then milux-home --quick close; return; fi
	if pgrep -x bemenu >/dev/null; then pkill -x bemenu; return; fi
	c=$(swaymsg -t get_tree | jq -r -f /usr/share/milux-shell/sxmo/home.jq) && [ -n "$c" ] && swaymsg -q -- "$c"   # one jq run
}
case $1 in
press) buzz; now > "$T" ;;
release)
	t0=$(cat "$T" 2>/dev/null || now); rm -f "$T"
	d=$(( $(now) - t0 )); if [ $d -ge 50 ] && [ $d -lt 300 ]; then swaymsg -q fullscreen toggle; else home; fi ;;
*) home ;;
esac
