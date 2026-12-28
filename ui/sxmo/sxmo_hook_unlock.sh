#!/bin/sh
# configversion: 5697e0579ea20a4a6b8dc05f5814d0c6
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors

# include common definitions
# shellcheck source=scripts/core/sxmo_common.sh
. sxmo_common.sh

# MiLux PIN lock: lock before the screen turns on when it was off long enough
milux-lockctl wake

# This hook is called when the system becomes unlocked again

command -v milux-led >/dev/null && milux-led notify off &  # MiLux: seen now

# MiLux: power the panel through sway (milux-display); Sxmo's own way only as a fallback. Panel first, then the
# backlight: the panel's power-up takes ~0.3 s (datasheet sequence), so lighting it first shows a black screen
~/.local/bin/milux-display on || sxmo_wm.sh display on
~/.local/bin/milux-backlight on
sxmo_wm.sh inputevent touchscreen on

sxmo_jobs.sh stop periodic_blink
sxmo_jobs.sh stop periodic_wakelock_check

# Go to the next idle state after 120 seconds of inactivity
# MiLux: reading mode (milux-reading-mode) sets its own timeout in $XDG_RUNTIME_DIR/milux-reading-idle, 0 = none
idle_s="${SXMO_UNLOCK_IDLE_TIME:-120}"
[ -r "$XDG_RUNTIME_DIR/milux-reading-idle" ] && idle_s="$(cat "$XDG_RUNTIME_DIR/milux-reading-idle")"
if [ -e "$XDG_CACHE_HOME/sxmo/sxmo.noidle" ] || [ "$idle_s" = 0 ]; then
	sxmo_jobs.sh stop idle_locker
else
	case "$SXMO_WM" in
		river)
			sxmo_jobs.sh start idle_locker sxmo_idle.sh -w \
				timeout "$idle_s" 'sh -c "
					exec sxmo_state.sh idle
				"'
			;;
		sway)
			sxmo_jobs.sh start idle_locker sxmo_idle.sh -w \
				timeout "$idle_s" 'sh -c "
					swaymsg mode default;
					exec sxmo_state.sh idle
				"'
			;;
		i3)
			# Idle fails to trigger if formatted like sway
			sxmo_jobs.sh start idle_locker sxmo_idle.sh -w \
				timeout "$idle_s" \
					'sh -c "i3-msg mode default; exec sxmo_state.sh idle"'
			;;
		dwm)
			sxmo_jobs.sh start idle_locker sxmo_idle.sh -w \
				timeout "$idle_s" "sxmo_state.sh idle"
			;;
	esac
fi

wait
