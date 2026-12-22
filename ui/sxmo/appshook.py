# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
add = '''
# mocha: our own apps (Sxmo's list is hard-coded, it doesn't read .desktop files)
write_line_app mocha-radio "$icon_mus FM Radio" "mocha-radio"
write_line_app milux-videos "$icon_mvi Videos" "milux-videos"
write_line_app mocha-top "$icon_cpu Mocha Top" "sxmo_terminal.sh mocha-top"
'''
# put ours first in the list: right after the write_line_app() definition
key = '\n[ -n "$PLAN9" ]'
assert key in s
s = s.replace(key, add + key, 1)
open(dst, 'w').write(s)
