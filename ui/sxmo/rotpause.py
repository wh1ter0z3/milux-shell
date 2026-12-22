# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# mocha: pause autorotate (monitor-sensor keeps the accelerometer running) while the screen is off or locked.
# usage: python3 rotpause.py /usr/share/sxmo/default_hooks ~/.config/sxmo/hooks
# Copies the default lock/screenoff/unlock hooks (same configversion, so sxmo_migrate leaves them alone) and adds:
# lock/screenoff stop the autorotate job if it runs (and remember that), unlock starts it again if it was paused.
# The Autorotate toggle in System Menu > Config keeps working: a job the user stopped is never restarted.
import os, sys
src, dst = sys.argv[1], sys.argv[2]
flag = '"$XDG_RUNTIME_DIR"/mocha-autorotate-paused'
pause = f'''
# mocha: no accelerometer polling while the screen is off or locked
if sxmo_jobs.sh running autorotate -q; then
	sxmo_jobs.sh stop autorotate
	touch {flag}
fi
'''
resume = f'''
# mocha: resume autorotate if lock/screenoff paused it
if [ -e {flag} ]; then
	rm -f {flag}
	sxmo_jobs.sh start autorotate sxmo_autorotate.sh &
fi
'''
for name, add in (('lock', pause), ('screenoff', pause), ('unlock', resume)):
    s = open(f'{src}/sxmo_hook_{name}.sh').read()
    key = '\n. sxmo_common.sh\n'
    assert key in s, name
    s = s.replace(key, key + add, 1)
    out = f"{dst}/sxmo_hook_{name}.sh"
    open(out, "w").write(s)
    os.chmod(out, 0o755)
