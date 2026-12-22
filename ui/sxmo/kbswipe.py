# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
import sys
f = sys.argv[1]; s = open(f).read()
old_up = '''	"upbottomedge")
		if [ -n "$SXMO_NO_VIRTUAL_KEYBOARD" ]; then
			sxmo_terminal.sh
		else
			sxmo_keyboard.sh open'''
new_up = '''	"upbottomedge")
		if [ -n "$SXMO_NO_VIRTUAL_KEYBOARD" ]; then
			sxmo_terminal.sh
		else
			# mocha: the keyboard runs hidden (--auto); USR2 shows it, or start it
			"$HOME/.local/bin/milux-kbd" show || { pkill -USR2 -x wvkbd-mobintl || sxmo_keyboard.sh open; }'''
old_dn = '''	"downbottomedge")
		if [ -n "$SXMO_NO_VIRTUAL_KEYBOARD" ]; then
			sxmo_killwindow.sh
		else
			sxmo_keyboard.sh close'''
new_dn = '''	"downbottomedge")
		if [ -n "$SXMO_NO_VIRTUAL_KEYBOARD" ]; then
			sxmo_killwindow.sh
		else
			# mocha: hide it but keep it running for --auto
			pkill -USR1 -x wvkbd-mobintl'''
for a, b in ((old_up, new_up), (old_dn, new_dn)):
    if b in s: continue
    assert s.count(a) == 1, a[:20]; s = s.replace(a, b)
open(f, 'w').write(s)
