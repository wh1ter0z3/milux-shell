#!/bin/sh
# mocha_vol.sh up|down STEP: the volume keys. While the FM radio plays (its audio goes from the radio chip
# straight to the codec, past PulseAudio) they set the radio volume; otherwise the PulseAudio volume.
pid=$(cat /run/mocha-fm/hold.pid 2>/dev/null)
if [ -n "$pid" ] && [ -d /proc/$pid ]; then
	v=$(sudo -n mocha-fm vol "$1") && printf '%s\n' $((v * 100 / 255)) > "$XDG_RUNTIME_DIR"/sxmo.obsock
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
