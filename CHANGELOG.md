# Changelog

All notable changes to the MiLux shell. Dates are UTC.

## 0.1 (unreleased)

First version as its own repository, split from the MiLux workbench on 2026-12-22.

### Added
- MiLux Store (`milux-store`, new app): Featured (curated picks with "Works on Mi Pad 1" labels, the MiLux apps),
  categories, search, app pages (install, open, remove with a confirmation, size, version, licence, source) and
  updates (check, list, install all after a confirmation). Packages through apk-polkit-rs on the system bus (started
  on demand by D-Bus activation, not at boot; its polkit rule lets wheel users of the local session change packages
  without a password); app data from the curated `apps.tsv` and Alpine's AppStream catalogue, condensed in the
  background by `milux-store-catalog`. `milux-store updates` opens the Updates page (for Settings > Software update).
- EasyEye night light: `milux-easyeye` (milux-home r17) warms the screen through wlr-gamma-control and fades in
  and out; an EasyEye tile in the quick panel (tap: on/off, long press: Warm, Warmer, Warmest); the start hook
  (milux-shell r2) turns it back on at login. Needs a kernel with display gamma support (milux-kernel r193).
- Licence: our own code is GPL-3.0-or-later (`LICENSE`, SPDX headers on every own source file and script); the
  Sxmo-derived hooks and `milux_soundmonitor.sh` are AGPL-3.0-only with Sxmo's header.
- `milux-camera` package (APKBUILD).
- `milux-shell` package (`ui/APKBUILD`): installs the Sxmo hooks, helper scripts, sway snippets, systemd units and
  the GeoClue config system-wide.
- `milux-shell-setup`: the per-user Sxmo setup (links, hooks, sway config, profile), for a running system or an
  image rootfs (`--rootfs DIR --user NAME`). It also installs Sxmo userscripts a device package ships in
  `/usr/share/milux-shell/userscripts`.
- `/etc/milux-shell/device.conf` with `ui/device.conf.example`: one per-device file for the backlight, battery,
  charger, power meter, panel output, scale, navigation keys, modem, FM radio and cameras; read by the scripts
  (`ui/milux-device.sh`) and the C apps (`milux-device.h`).
- `milux-backlight floor` and a systemd preset enabling milux-boot-orientation and milux-backlight-floor.

### Changed
- No device is hard-coded any more: the Mi Pad 1 values (lcd-backlight, bq27520g4-0, bq24190-charger, DSI-1, the
  maXTouch keys, the INA231 meter, mocha-fm, the IMX179/OV5693/AD5823 cameras) moved to the device package; without
  them the shell auto-detects or leaves the feature out.
- milux-camera: capture nodes, lens, rear flip, still sizes, front crop and sensor mounting come from device.conf,
  with generic defaults (first two capture nodes, largest listed size, mounting 90/270).
- milux-home: the FM radio card only shows when the radio app is installed.
- milux-videos no longer depends on the Tegra-only milux-video.
- `milux-display` (sway IPC, retried power-on) is part of the shell and used by the screen-off, lock and unlock
  hooks; Sxmo's own display control only as a fallback. Before, the release hooks turned the panel off through
  `milux-display` where it existed and on through Sxmo's way, which fails while the keyboard holds the
  output-power object: the screen stayed dark after the power key (milux-shell r4).
- GeoClue: the shell keeps Wi-Fi and IP location; switching off modem and GPS sources is up to the device package.
- milux-boot-orientation and milux-backlight run from `/usr/libexec/milux-shell`.
- APKBUILDs: no email addresses; sha512sums added; milux-home lists its wallpapers with their path.
