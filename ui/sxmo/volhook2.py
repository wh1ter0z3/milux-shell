# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
import sys, re
f = sys.argv[1]; s = open(f).read()
s, n = re.subn(r'sxmo_audio\.sh vol (up|down) (\d+)(\s*# mocha: volume keys change the volume)', r'mocha_vol.sh \1 \2\3 (or the FM radio volume)', s)
print(n); open(f, 'w').write(s)
