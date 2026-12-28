#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# MiLux: Sxmo's notification count hook. Unread Sxmo notifications light the LED (blue breathing) only while the
# screen is off; Sxmo's own version kept the green LED on solid whenever any existed.
if [ "$1" -gt 0 ] 2>/dev/null; then
	/usr/share/milux-shell/sxmo/milux-notify-led
fi
sxmo_hook_statusbar.sh notifications
