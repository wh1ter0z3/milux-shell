# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
import sys, re
f = sys.argv[1]; s = open(f).read()
acts = {
    'voldown_one': 'sxmo_audio.sh vol down 5', 'voldown_two': 'sxmo_audio.sh vol down 10',
    'voldown_three': 'sxmo_audio.sh vol down 15', 'volup_one': 'sxmo_audio.sh vol up 5',
    'volup_two': 'sxmo_audio.sh vol up 10', 'volup_three': 'sxmo_audio.sh vol up 15',
}
# only the top-level (one tab) unlocked-state cases, which open menus / toggle the keyboard by default
for name, cmd in acts.items():
    pat = re.compile(r'(\n\t"%s"\)\n)(.*?)(\n\t\t;;)' % name, re.S)
    m = [x for x in pat.finditer(s) if 'sxmo_audio' not in x.group(2)]
    assert len(m) == 1, (name, len(m))
    x = m[0]
    s = s[:x.start()] + x.group(1) + '\t\t%s\t# mocha: volume keys change the volume\n\t\texit' % cmd + x.group(3) + s[x.end():]
open(f, 'w').write(s)
