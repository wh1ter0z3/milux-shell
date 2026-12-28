#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors
# MiLux version of Sxmo's sxmo_autorotate.sh (milux-shell-setup links it into ~/.config/sxmo/hooks, which comes
# first in PATH, so `sxmo_jobs.sh start autorotate sxmo_autorotate.sh` and the quick panel toggle run this one).
# Two changes: a new orientation only turns the screen once it has held for MILUX_ROTATE_SETTLE seconds (0.6),
# so a brief tilt that comes back does nothing; and "undefined" (lying flat) keeps the current orientation
# instead of turning to normal, which flipped the screen whenever the tablet was put down on a table.

# include common definitions
# shellcheck source=scripts/core/sxmo_common.sh
. sxmo_common.sh

SETTLE=${MILUX_ROTATE_SETTLE:-0.6}

cleanly_quit() {
	kill "$BGPROC" 2>/dev/null
}

dbus-send --system --dest=net.hadess.SensorProxy --print-reply=literal \
	/net/hadess/SensorProxy org.freedesktop.DBus.Properties.Get \
	string:net.hadess.SensorProxy string:HasAccelerometer | grep -q 'true' || exit

trap 'cleanly_quit' INT TERM EXIT

# orientation word -> sxmo_rotate.sh action ("" for flat / unknown)
action() {
	case "$1" in
		*bottom-up*) echo rotinvert ;;
		*left-up*) echo rotleft ;;
		*right-up*) echo rotright ;;
		*normal*) echo rotnormal ;;
		*) echo "" ;;
	esac
}

monitor-sensor --accel | {
	cur=""; pending=""
	while :; do
		if [ -n "$pending" ]; then
			# a new orientation is waiting: take it once nothing else arrives for SETTLE seconds
			read -r -t "$SETTLE" line
			r=$?
			if [ $r -ne 0 ]; then
				[ $r -gt 128 ] || break                  # not a timeout: the sensor monitor ended
				[ "$pending" != "$cur" ] && sxmo_rotate.sh "$pending" && cur=$pending
				pending=""
				continue
			fi
		else
			read -r line || break
		fi
		case "$line" in
			*Waiting*|*appeared*) continue ;;
			*"orientation: "*) o=${line#*orientation: }; o=${o%%,*} ;;     # the initial state
			*"orientation changed: "*) o=${line#*orientation changed: } ;;
			*) continue ;;
		esac
		a=$(action "$o")
		[ -n "$a" ] || { pending=""; continue; }                  # flat: keep what is on screen
		pending=$a                                               # (re)starts the settle time
	done
} &
BGPROC=$!
wait
