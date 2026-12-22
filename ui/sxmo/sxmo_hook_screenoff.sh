#!/bin/sh
# configversion: 6d7aa21dbfa5160e0dcc622d68f18c80
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors
#
# See man 7 sxmo.states.
#
# This will:
# - turn screen off
# - turn input off
# - launch a demon to blink purple led every 2s
# - check wakelocks and if none suspend after 3s hold

# include common definitions
# shellcheck source=scripts/core/sxmo_common.sh
. sxmo_common.sh

# This hook is called when the system reaches a off state (screen off)

sxmo_led.sh blink red blue &

case "$SXMO_WM" in
	sway)
		swaymsg mode default -q
		;;
	river)
		riverctl enter-mode normal
		;;
	i3)
		i3-msg mode default -q
		;;
esac

# MiLux: milux-display powers the panel through sway IPC (on the Mi Pad 1 wlopm fails, wvkbd holds the
# output-power object); without it, Sxmo's own way
if [ -x ~/.local/bin/milux-display ]; then ~/.local/bin/milux-display off; else sxmo_wm.sh display off; fi
~/.local/bin/milux-backlight off # MiLux: a panel that doesn't power off is at least dark
sxmo_wm.sh inputevent touchscreen off
if [ ! -e "$XDG_CACHE_HOME"/sxmo/sxmo.nosuspend ]; then
	sxmo_jobs.sh start periodic_blink \
		sxmo_run_periodically.sh -w 2 -- sxmo_led.sh blink red blue
fi


case "$SXMO_WM" in
	dwm|i3)
		# dmenu will grab input focus (i.e. power button) so kill it before going to
		# screenoff unless proximity lock is running (i.e. there's a phone call).
		if ! sxmo_jobs.sh running proximity_lock -q; then
			sxmo_dmenu.sh close
		fi
		;;
esac

sxmo_jobs.sh stop idle_locker

wait

case "$SXMO_WM" in
	sway)
		if command -v peanutbutter > /dev/null; then
			peanutbutter --font Sxmo --statuscommand sxmo_hook_lockstatusbar.sh && sxmo_hook_statusbar.sh state_change &
		fi
		;;
esac

# MiLux PIN lock: ask the PIN once the screen has been off for the grace period
milux-lockctl screenoff
