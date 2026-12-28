# SPDX-License-Identifier: GPL-3.0-or-later
# MiLux: the Sxmo settings MiLux depends on, set system-wide so they survive sxmo_migrate (it disables
# ~/.config/sxmo/profile, and with it these, whenever Sxmo's profile template changes). The user's profile, when
# enabled, sets the same values afterwards; Sxmo itself only fills in defaults for what is still unset.
_mc=${XDG_CONFIG_HOME:-$HOME/.config}/milux
# the MiLux lock (PIN / pattern / password) replaces Sxmo's separate "lock" stage (screen on, touch off)
if [ -z "${SXMO_STATES:-}" ] && { [ -e "$_mc/lock.conf" ] || [ -e "$_mc/files-encrypted" ]; }; then
	export SXMO_STATES="unlock screenoff"
fi
# the device's scale (/etc/milux-shell/device.conf MILUX_SCALE)
if [ -z "${SXMO_SWAY_SCALE:-}" ] && [ -r /etc/milux-shell/device.conf ]; then
	_s=$(sed -n 's/^MILUX_SCALE=//p' /etc/milux-shell/device.conf | tr -d "\"'")
	[ -n "$_s" ] && export SXMO_SWAY_SCALE="$_s"
fi
# the MiLux keyboard look (milux-theme writes the user's day/night colours)
if [ -r "$_mc/keyboard.args" ]; then
	SXMO_KEYBOARD_ARGS="$(cat "$_mc/keyboard.args")"; export SXMO_KEYBOARD_ARGS
elif [ -z "${SXMO_KEYBOARD_ARGS:-}" ] && [ -r /usr/share/milux-shell/sxmo/keyboard.args ]; then
	SXMO_KEYBOARD_ARGS="--hidden --auto $(cat /usr/share/milux-shell/sxmo/keyboard.args)"; export SXMO_KEYBOARD_ARGS
fi
# the status LED is MiLux's (milux-led: charging, low battery, notifications), not Sxmo's blinks
export SXMO_DISABLE_LEDS=1
unset _mc _s
