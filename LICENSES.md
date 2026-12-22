# Licences

This repository has no single licence. Each component keeps the licence it had in the workbench it came from;
nothing was relicensed. Where the licence is not clear, it is listed under [Open questions](#open-questions)
instead of guessed.

## Known

| Component | Licence | Source of the information |
|---|---|---|
| `ui/sxmo/sxmo_hook_inputhandler.sh`, `sxmo_hook_screenoff.sh`, `sxmo_hook_start.sh`, `sxmo_hook_statusbar.sh`, `sxmo_hook_unlock.sh` | AGPL-3.0-only (Copyright 2022 Sxmo Contributors) | SPDX headers in the files (keep them) |
| Hooks written at setup time by `appshook.py`, `rotpause.py`, `volhook.py`, `volhook2.py`, `volpath.py`, `kbswipe.py` | AGPL-3.0-only | they are modified copies of Sxmo's default hooks |
| `apps/milux-home` | MIT | `license=` in its APKBUILD |
| `apps/milux-lock` | MIT | `license=` in its APKBUILD |
| `apps/milux-settings` | MIT | `license=` in its APKBUILD |
| `apps/milux-videos` (including `wip-online-tab/`) | MIT | `license=` in its APKBUILD |
| `apps/wvkbd` (APKBUILD, our patches, `keyboard.conf`) | GPL-3.0-or-later | wvkbd upstream, `license=` in its APKBUILD |
| `apps/milux-home/wallpapers/*.jpg` | CC0 | `gen-wallpapers.py` ("original abstract artwork, CC0") |

## Open questions

1. **`ui/` scripts other than the Sxmo hooks** (`mocha_*.sh`, `milux-kbd`, `milux-backlight`, `milux-devmode`,
   `milux-powermenu`, `mocha-touchbar`, `sxmo_hook_rotate.sh`, `sxmo_rotate.sh`, `sxmo_wm.sh`, the sway snippets,
   the Python patch scripts themselves, `boot-orientation/`, `geoclue/`, `milux-device.sh`, `milux-shell-setup`,
   `device.conf.example`): no licence header and no APKBUILD in the workbench. The new `ui/APKBUILD` says
   `AGPL-3.0-only AND LicenseRef-MiLux-TBD` until this is decided.
2. **`ui/sxmo/milux_soundmonitor.sh`** is a modified copy of Sxmo's `sxmo_soundmonitor.sh` (AGPL-3.0-only) but has no
   SPDX header. It should probably carry Sxmo's header; please confirm.
3. **`ui/sxmo/sxmo_hook_rotate.sh`** has a Sxmo `configversion` line, so it may start from Sxmo's default rotate hook;
   if so it is AGPL-3.0-only too. Please confirm.
4. **`apps/milux-camera`**: no licence header, no APKBUILD, no `license=` anywhere. Which licence?
5. **MIT apps without a licence text**: milux-home, milux-lock, milux-settings and milux-videos say MIT only in their
   APKBUILDs. MIT needs the licence text with a copyright line (`Copyright (c) <year> <holder>`). Which holder name
   should it carry?
6. **`apps/milux-settings/milux-logo.png`, `milux-settings.svg`, `apps/milux-videos/milux-videos.svg`**: origin and
   licence of the artwork are not recorded.
7. **`apps/milux-home/milux-device.h`** (and its copies), new in this repository: same question as 1 for the C apps;
   it follows the app it is in until decided.
