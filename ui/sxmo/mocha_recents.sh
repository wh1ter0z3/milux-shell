#!/bin/sh
# mocha_recents.sh: the left key, Android "recent apps": a list of all open windows; a second press closes it
if pgrep -x bemenu >/dev/null; then pkill -x bemenu; exit 0; fi
exec sxmo_wmmenu.sh windowswitcher
