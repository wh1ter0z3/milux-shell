# Sxmo setup of the MiLux shell (user config)

`milux-shell-setup` (from the milux-shell package, see `../APKBUILD`) does all of the per-user steps below. Device
specifics (backlight, battery, panel output, navigation-key input, modem, FM radio, cameras) come from
`/etc/milux-shell/device.conf` (`../device.conf.example`), read by the scripts through `../milux-device.sh`. The
notes below were written on the Mi Pad 1 (mocha); its device profile, FM radio menu and device.conf are in
milux-pmaports (device-xiaomi-mocha).

- (optional, no longer used) `mocha-touchbar` + `touchbar.sway`: a bottom tap bar. Replaced by the navigation keys. Bottom bar with 8 tap buttons: Menu, Apps, Keys, Vol −/+, Radio, Books, Close. It resizes on rotation.
- Gestures (lisgd): the user must be in the `input` group (`sudo addgroup $USER input`, then log in again).
  - Swipe down from the top edge (one or two fingers): the MiLux quick settings panel (`milux-home --quick open`). Swipe up from the top edge closes it. The corner swipes no longer open Sxmo's system / scripts menus.
- Keys (`milux-navkeys`, one resident shell): Power tap = screen off/on (at once on release), Power hold = the MiLux power menu (`milux-home --power`: power off, restart, lock; restart to bootloader with developer options on); left key hold = the MiLux app menu (`milux-home --appmenu`: full screen, keyboard, close app). No Sxmo (bemenu) menu is reachable from keys or gestures.
  - Swipe up from the bottom edge: keyboard.
  - Swipe from the left or right edges: switch workspace.
  - Slide along the right edge: volume.
- `sxmo_hook_start.sh` → `~/.config/sxmo/hooks/`: the modem, MMS and voicemail daemons start only on devices with a modem (`MILUX_MODEM`; default: when ModemManager is running). The Mi Pad has no modem.
- `radio` (FM menu for `mocha-fm`): Mi Pad only, in device-xiaomi-mocha (milux-pmaports).
- No screen sleep: `touch ~/.cache/sxmo/sxmo.noidle`.
- Screenshots: `grim -t jpeg file.jpg`. grim's PNG writer fails on this setup.
- Device profile: Sxmo's `sxmo_deviceprofile_<device>.sh` must be on the system PATH. The Mi Pad's (`1:1:gpio-keys` power and volume keys, scale 2, no modem) is in device-xiaomi-mocha (milux-pmaports).
- Volume keys change the volume. To get this, run `python3 volhook.py ~/.config/sxmo/hooks/sxmo_hook_inputhandler.sh` on a copy of the default hook. Volume up: 1/2/3 presses = +5/10/15 %. Volume down works the same way. Inside menus the keys still scroll. Menu and keyboard are on the touch bar.
- Day/night scheme: `milux-theme` (milux-home package) writes `~/.config/milux/keyboard.args` with the colours of the scheme; the rotate hook and the profile (`[ -r ~/.config/milux/keyboard.args ] && SXMO_KEYBOARD_ARGS=$(cat ~/.config/milux/keyboard.args)` after the default) use it.
- `milux-kbd` (in `~/.local/bin/`): the only launcher of wvkbd (one instance under a lock; start/restart/show/hide/toggle); the start, rotate and input hooks, the touchbar, the quick panel and milux-theme use it.
- Keyboard choices from Settings > Language & keyboard (height, extra layouts): `~/.config/milux/keyboard.user`, extra wvkbd arguments that `milux-kbd` appends after `keyboard.args` (the last value of an option wins).
- Settings > Remote access > Stay reachable: `~/.config/milux/reachable`; `sxmo_hook_start.sh` takes the `milux_reachable` wakelock at login when it exists.
- Keyboard style: `keyboard.args`, put in `~/.config/sxmo/profile` as `export SXMO_KEYBOARD_ARGS='...'` (wvkbd 0.21 has no --double-space-period).
- `sxmo_wm.sh` goes in `~/.config/sxmo/hooks/` (ahead on PATH). With it, "Toggle bar" hides only the status bar, never the touch bar.
- Keyboard: `--hidden --auto` in SXMO_KEYBOARD_ARGS, started at login from the start hook. It shows itself on text fields (input-method-v2); the Keys button toggles it with SIGRTMIN.
- Navigation keys (only when `MILUX_NAVKEYS_INPUT` names the touch-key input): append `set $navkeys --input-device=<MILUX_NAVKEYS_INPUT> --no-repeat` and `navkeys.sway` to `~/.config/sxmo/sway`; put `mocha_*.sh` in `~/.local/bin/`. Home goes to the home screen (first empty workspace) and opens the launcher. The left key shows recent apps (window switcher). Back: short press is the app's back (sent on with wtype), long press (0.5 s) closes the app (mocha_back.sh), and it closes an open menu.
- No touch bar: everything is on the navigation keys (left: menu / hold recents, Home: home / hold fullscreen, Back: back / hold close) and gestures (swipe up from the bottom edge: keyboard, down: hide it). `kbswipe.py` patches the input hook so the swipes show/hide the always-running keyboard.
- `sxmo_hook_rotate.sh` goes in `~/.config/sxmo/hooks/`. On rotation it restarts the keyboard: floating in landscape (non-exclusive, docked right at 60 %, rounded, translucent), docked full width in portrait.
- Our helper scripts (`mocha_home.sh`, `mocha_left.sh`, `mocha_back.sh`, `mocha_recents.sh`, `mocha_vol.sh`) go in `~/.local/bin/`, NOT in `~/.config/sxmo/hooks/`: Sxmo's migration renames every file there to `sxmo_hook_*.sh` at login, which breaks the bindings. The sway bindings and the input hook call them by full path (`volpath.py` patches the hook).
- Rotation: `sxmo_rotate.sh` here wraps Sxmo's so milux-home can fade a cover in before the output turns. It must come before `/usr/sbin` in PATH: NOT `~/.config/sxmo/hooks` (Sxmo renames files there to `sxmo_hook_*.sh` at login, which disabled it) and not `~/.local/bin` (last in PATH); `/usr/local/bin` works. Not installed at the moment.
- Volume / brightness OSD: milux-home reads wob's FIFO (`$XDG_RUNTIME_DIR/sxmo.obsock`) and draws its own pill; `sxmo_hook_start.sh` starts `sxmo_wob` only when milux-home is not installed. The quick panel follows the finger from the top edge (milux-home's strip); `downtopedge` does nothing while `$XDG_RUNTIME_DIR/milux-pull` exists.
- `milux_soundmonitor.sh` (in `~/.local/bin/`) replaces Sxmo's sound monitor: same status-bar updates, but no wob bar/notification while the quick panel is open (`$XDG_RUNTIME_DIR/milux-quick.open`). Its superd unit `milux_soundmonitor.service` goes in `~/.config/services/` (superd's user dir); `sxmo_hook_start.sh` starts it instead of `sxmo_soundmonitor`.
- Apps menu: Sxmo hard-codes its app list and ignores .desktop files. `appshook.py` copies the default `sxmo_hook_apps.sh` into `~/.config/sxmo/hooks/` (same configversion), with FM Radio, Videos and Mocha Top added at the top.
- Autorotate pause: `python3 rotpause.py /usr/share/sxmo/default_hooks ~/.config/sxmo/hooks` copies the default lock/screenoff/unlock hooks and stops `monitor-sensor` (the accelerometer) while the screen is off or locked, restarting it on unlock if it was running. Redo after a Sxmo upgrade changes those hooks.
- `sxmo_hook_inputhandler.sh` → `~/.config/sxmo/hooks/`: our current input hook (the default plus `volhook.py`, `volpath.py`, `kbswipe.py`), with "downtopedge" opening the MiLux quick settings and "uptopedge" closing them. `mocha_back.sh` (Back) and `mocha_home.sh` (Home) close the panel first when it is open (`$XDG_RUNTIME_DIR/milux-quick.open` exists).
