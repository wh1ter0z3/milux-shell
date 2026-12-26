#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# mocha_recents.sh: the left key, Android "recent apps": a list of all open windows; a second press closes it
if pgrep -x bemenu >/dev/null; then pkill -x bemenu; exit 0; fi
milux-home --recents toggle 2>/dev/null && exit 0     # MiLux Recents (cards with thumbnails)
exec sxmo_wmmenu.sh windowswitcher
