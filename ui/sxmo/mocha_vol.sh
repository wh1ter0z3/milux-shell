#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# mocha_vol.sh up|down STEP: the volume keys. While the FM radio plays (on the Mi Pad 1 its audio goes from the
# radio chip straight to the codec, past PulseAudio) they set the radio volume; otherwise the PulseAudio volume.
# FM radio: MILUX_FM_CMD / MILUX_FM_RUNDIR in /etc/milux-shell/device.conf (unset: no FM radio).
. /usr/share/milux-shell/device.sh
if milux_fm_playing; then
	v=$(sudo -n "$MILUX_FM_CMD" vol "$1") && printf '%s\n' $((v * 100 / 255)) > "$XDG_RUNTIME_DIR"/sxmo.obsock
else
	# never above 100 %: PulseAudio boosts in software above that and the speakers clip
	if [ "$1" = up ]; then
		cur=$(pactl get-sink-volume @DEFAULT_SINK@ | grep -o "[0-9]*%" | head -n1 | tr -d %)
		new=$(( ${cur:-0} + ${2:-5} )); [ "$new" -gt 100 ] && new=100
		pactl set-sink-volume @DEFAULT_SINK@ "$new%"
	else
		exec sxmo_audio.sh vol "$1" "$2"
	fi
fi
