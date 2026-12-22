#!/bin/sh
# mocha: "Toggle bar" hides only Sxmo's status bar (bar-0); the touch bar stays, so the menu is always reachable
if [ "$1" = togglebar ] && [ "$SXMO_WM" = sway ]; then
	exec swaymsg bar bar-0 mode toggle >/dev/null
fi
exec /usr/bin/sxmo_wm.sh "$@"
