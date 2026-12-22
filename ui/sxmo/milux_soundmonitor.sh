#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors
# Copyright (C) 2026 psigod
# milux_soundmonitor.sh: Sxmo's sxmo_soundmonitor.sh, except that volume changes made from the MiLux quick panel
# (its slider shows the level itself; $XDG_RUNTIME_DIR/milux-quick.open exists while it is open) only update the
# status bar and skip the wob bar / notification. Started by the superd service milux_soundmonitor (sxmo_hook_start.sh starts it instead of sxmo_soundmonitor).
. sxmo_common.sh

quick_open() { [ -e "$XDG_RUNTIME_DIR/milux-quick.open" ]; }

notify_volume_change() {
	vol="$(sxmo_audio.sh vol get)"
	if [ "$vol" != "$lastvol" ]; then
		sxmo_hook_statusbar.sh volume
		quick_open || sxmo_audio.sh notify
	fi
	lastvol="$vol"
}

notify_mic_volume_change() {
	micvol="$(sxmo_audio.sh mic volget)"
	if [ "$micvol" != "$lastmicvol" ]; then
		sxmo_hook_statusbar.sh volume
		quick_open || sxmo_audio.sh micnotify
	fi
	lastmicvol="$micvol"
}

# start from the current levels: the first change events at login (sink/card setup) must not pop up the bar
lastvol="$(sxmo_audio.sh vol get)"
lastmicvol="$(sxmo_audio.sh mic volget)"

pactl subscribe | while read -r line; do
	case "$line" in
		"Event 'change' on sink "*) notify_volume_change ;;
		"Event 'change' on source "*) notify_mic_volume_change ;;
		"Event 'new' on card "*|"Event 'remove' on card "*) notify_volume_change; notify_mic_volume_change ;;
	esac
done
