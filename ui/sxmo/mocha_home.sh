#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# mocha_home.sh press|release: the Home key, Android style.
#   tap:  closes an open menu or the quick settings; leaves fullscreen; otherwise keeps the current app running on its workspace and goes
#         to the first empty workspace ("home screen": just the wallpaper)
#   hold (>= 0.5 s): fullscreen on/off for the current app
# a mild haptic tick on each key press
buzz() { SXMO_VIBRATE_DEV=${SXMO_VIBRATE_DEV:-/dev/input/by-path/platform-7000c000.i2c-event} sxmo_vibrate 25 >/dev/null 2>&1 & }
T="$XDG_RUNTIME_DIR/mocha_home.t"
now() { cut -d' ' -f1 /proc/uptime | tr -d '.'; }   # centiseconds
home() {
	[ -e "$XDG_RUNTIME_DIR/milux-recents.open" ] && milux-home --recents close   # then home as usual
	if [ -e "$XDG_RUNTIME_DIR/milux-quick.open" ]; then milux-home --quick close; return; fi
	if pgrep -x bemenu >/dev/null; then pkill -x bemenu; return; fi
	if swaymsg -t get_tree | jq -e '[.. | objects | select(.focused? == true and .fullscreen_mode? == 1)] | length > 0' >/dev/null; then
		swaymsg -q fullscreen disable; return
	fi
	tree=$(swaymsg -t get_tree)
	cur=$(swaymsg -t get_workspaces | jq -r '.[] | select(.focused) | .num')
	count() { printf '%s' "$tree" | jq --argjson n "$1" '[.. | objects | select(.type? == "workspace" and .num == $n) | .. | objects | select(.pid?)] | length'; }
	if [ "$(count "$cur")" -gt 0 ]; then
		n=1
		while [ $n -le 9 ] && [ "$(count $n)" -gt 0 ]; do n=$((n + 1)); done
		swaymsg -q workspace number $n
	fi
}
case $1 in
press) buzz; now > "$T" ;;
release)
	t0=$(cat "$T" 2>/dev/null || now); rm -f "$T"
	if [ $(( $(now) - t0 )) -ge 50 ]; then swaymsg -q fullscreen toggle; else home; fi ;;
*) home ;;
esac
