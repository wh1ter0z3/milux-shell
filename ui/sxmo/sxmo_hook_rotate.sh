#!/bin/sh
# configversion: 70b9e11c69ccd120bda1e1aebcc7f9cd
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors
# Copyright (C) 2026 psigod
# mocha: after a rotation, restart the on-screen keyboard with the layout for the new orientation: floating (over the
# apps, 60 % wide on the right, rounded, slightly see-through) in landscape, docked full width in portrait.
# Landscape: --movable (our wvkbd patch) adds a handle bar on top: drag its middle to move, its ends to resize;
# remembered in ~/.local/state/wvkbd/float-landscape (delete it to go back to the default spot).
# $1 = the new orientation: normal, invert (portrait) or left, right (landscape)

. sxmo_common.sh

# the colours follow the MiLux day/night scheme: milux-theme writes the full argument list here
[ -r "${XDG_CONFIG_HOME:-$HOME/.config}/milux/keyboard.args" ] && SXMO_KEYBOARD_ARGS=$(cat "${XDG_CONFIG_HOME:-$HOME/.config}/milux/keyboard.args")

# a fixed width: started hidden (--auto), wvkbd cannot size itself from --ratio and stays invisible
case "$1" in
	left|right)
		w=$(swaymsg -t get_outputs | jq -r '[.[] | select(.active)][0].rect.width')
		extra="--non-exclusive --dock right --width $(( ${w:-1024} * 6 / 10 )) --corner-radius 18 --bg-alpha 200 --movable" ;;
	*) extra="" ;;
esac
[ "$(cat "$XDG_RUNTIME_DIR/mocha_kbd_layout" 2>/dev/null)" = "$extra" ] && exit 0
echo "$extra" > "$XDG_RUNTIME_DIR/mocha_kbd_layout"

# restart it through milux-kbd (exactly one instance; it reads the layout and the theme's arguments itself)
if [ -x "$HOME/.local/bin/milux-kbd" ]; then exec "$HOME/.local/bin/milux-kbd" restart; fi
pkill -x wvkbd-mobintl
sleep 0.3
setsid -f sh -c "exec ${SXMO_KEYBOARD:-wvkbd-mobintl} $SXMO_KEYBOARD_ARGS $extra" </dev/null >/dev/null 2>&1
