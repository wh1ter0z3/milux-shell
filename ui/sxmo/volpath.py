# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
import sys, re, os
f = sys.argv[1]; s = open(f).read()
s, n = re.subn(r'(?<![/\w])mocha_vol\.sh (up|down)', os.path.expanduser('~') + r'/.local/bin/mocha_vol.sh \1', s)
print(n); open(f, 'w').write(s)
