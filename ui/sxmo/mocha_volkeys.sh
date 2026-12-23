#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# mocha_volkeys.sh: holding a volume key changes the volume smoothly. Sxmo binds the keys --no-repeat to bonsai
# (one/two/three presses = 5/10/15 %), so a held key moved the volume once. Rebind them with key repeat: one
# small step per repeat. Run after sxmo_swayinitconf.sh (it sets the bonsai bindings).
STEP=${MILUX_VOL_STEP:-3}
for dev in $SXMO_VOLUME_BUTTON; do
	swaymsg -q -- input "$dev" repeat_delay 350
	swaymsg -q -- input "$dev" repeat_rate 12
done
swaymsg -q -- unbindsym --locked --release XF86AudioRaiseVolume
swaymsg -q -- unbindsym --locked --release XF86AudioLowerVolume
swaymsg -q -- bindsym --locked XF86AudioRaiseVolume exec ~/.local/bin/mocha_vol.sh up "$STEP"
swaymsg -q -- bindsym --locked XF86AudioLowerVolume exec ~/.local/bin/mocha_vol.sh down "$STEP"
