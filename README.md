# MiLux shell, built on Sxmo

The MiLux shell is a touch user interface for mainline-Linux phones and tablets. It is a layer on top of
[Sxmo](https://sxmo.org) on the sway compositor: Sxmo's hooks, menus and gestures stay, and MiLux adds a home
screen with widgets and quick settings, a PIN lock screen and login greeter, a settings app, a video player, a
camera app and an improved on-screen keyboard. Everything is plain C on wayland-client or POSIX shell, so it stays
usable on devices with 1–2 GB of RAM.

It was written on the Xiaomi Mi Pad 1 (mocha, Tegra K1) for the MiLux distribution; that device's package
recipes live in the separate `milux-pmaports` repository. Nothing in this repository is specific to one device:
device details come from one configuration file (see [Device configuration](#device-configuration)).

## Contents

| Directory | Package | What it is |
|---|---|---|
| `ui/` | `milux-shell` | Sxmo hooks, helper scripts, sway snippets, boot orientation, GeoClue config, `milux-shell-setup` |
| `apps/milux-home/` | `milux-home` | home screen (wallpaper, clock, battery and radio cards, app grid, dock), quick settings panel, volume/brightness OSD, day/night theme (`milux-theme`) |
| `apps/milux-lock/` | `milux-lock` | PIN lock screen, greetd greeter, PIN changes, fscrypt home encryption |
| `apps/milux-security/` | `milux-security` | network defaults: key-only SSH firewalled unless Remote access is on, USB networking only in developer mode, the 10-minute password window |
| `apps/milux-settings/` | `milux-settings` | settings: wallpaper, display, Wi-Fi, Bluetooth, sound, battery, PIN and encryption, about |
| `apps/milux-store/` | `milux-store` | MiLux Store: browse (Featured, categories, search), install, open, remove and update apps from Alpine, postmarketOS and the MiLux repository through apk-polkit-rs; "Works on Mi Pad 1" labels |
| `apps/milux-videos/` | `milux-videos` | touch video library and player (GStreamer); `wip-online-tab/` is a parked online tab, reference only |
| `apps/milux-camera/` | `milux-camera` | V4L2 camera app for devices whose capture nodes deliver YUV420 (hardware ISP) |
| `apps/wvkbd/` | `wvkbd` | the wvkbd on-screen keyboard with MiLux patches: movable floating keyboard, per-app auto show/hide, a hide key |

## Built on Sxmo

The hooks in `ui/sxmo/sxmo_hook_*.sh` and `ui/sxmo/milux_soundmonitor.sh` are modified copies of Sxmo's files. They
stay under Sxmo's licence, **AGPL-3.0-only**, and keep their `SPDX-License-Identifier` and copyright headers. The
patch scripts (`appshook.py`, `rotpause.py`, `volhook*.py`, `volpath.py`, `kbswipe.py`) are ours, but the hooks
they write at setup time are modified Sxmo hooks and so AGPL-3.0-only as well.

## Licence

Our own code (the apps, the `ui/` scripts, the C headers, the build files) is **GPL-3.0-or-later**, see
[LICENSE](LICENSE) and the SPDX header in each file. The Sxmo-derived files are AGPL-3.0-only (above) and the wvkbd
fork keeps wvkbd's GPL-3.0-or-later. [LICENSES.md](LICENSES.md) lists every component and what is still open.

## Install on postmarketOS

The shell targets postmarketOS edge with the `sxmo-de-sway` UI and systemd.

1. Build the packages with pmbootstrap: copy `ui/` (as `milux-shell`) and the `apps/*` directories into your
   pmaports checkout (for example under `temp/`), then
   `pmbootstrap build milux-shell milux-home milux-lock milux-settings milux-videos milux-camera wvkbd --arch <arch>`.
2. Install them on the device, e.g. `pmbootstrap install --add milux-shell,milux-home,milux-lock,milux-settings,milux-videos,milux-camera,wvkbd-mobintl`,
   or `apk add` them on a running system.
3. Describe the device: copy `/usr/share/milux-shell/device.conf.example` to `/etc/milux-shell/device.conf` and set
   what auto-detection gets wrong (a device package can ship this file; the Mi Pad 1's is in milux-pmaports).
4. As the desktop user, run `milux-shell-setup`, then log out and in again (or reboot). It links the helper
   scripts into `~/.local/bin`, installs the hooks and the sound monitor, and writes `~/.config/sxmo/sway` and
   `~/.config/sxmo/profile` from Sxmo's templates. Run it again after a Sxmo upgrade that changes the default hooks.
5. Optional: the PIN lock (`milux-lockctl`, see `apps/milux-lock/`) and gestures (the user must be in the `input`
   group for lisgd).

`ui/sxmo/README.md` explains every hook and script.

## Device configuration

`/etc/milux-shell/device.conf` is a shell-sourceable `KEY=value` file. Scripts read it through
`/usr/share/milux-shell/device.sh` (`ui/milux-device.sh`), the C apps through `milux-device.h` (the same copy in each
app that needs it). An environment variable of the same name overrides the file. Every key is optional: unset, the
shell auto-detects (first backlight, first battery-type power supply, first connected DSI/eDP/LVDS panel, first two
capture nodes, ModemManager running) or leaves the feature out (navigation keys, FM radio, power meter, autofocus).

| Keys | Used by |
|---|---|
| `MILUX_BACKLIGHT`, `MILUX_BACKLIGHT_FLOOR` | milux-backlight, milux-backlight-floor.service, milux-home, milux-settings |
| `MILUX_OUTPUT`, `MILUX_SCALE` | milux-boot-orientation, milux-shell-setup |
| `MILUX_NAVKEYS_INPUT` | milux-shell-setup (`navkeys.sway`) |
| `MILUX_BATTERY`, `MILUX_CHARGER`, `MILUX_POWER_METER` | milux-home, milux-settings |
| `MILUX_MODEM` | the start hook (Sxmo modem, MMS and voicemail daemons) |
| `MILUX_FM_CMD`, `MILUX_FM_RUNDIR` | volume keys, quick settings, home-screen radio card |
| `MILUX_CAMERA_*` | milux-camera |

The full list with defaults is in `ui/device.conf.example`.

## Design rules

The shell must stay usable on devices with 1–2 GB of RAM.

1. **Idle-RAM budget per always-running component** (PSS with the session idle at the home screen). The numbers are
   still to be measured on the device; each one becomes a hard limit once measured.

   | Component | Budget |
   |---|---|
   | sway (compositor) | TODO: measure |
   | wvkbd (keyboard, hidden) | TODO: measure |
   | milux-home (home screen, quick settings, OSD) | TODO: measure |
   | notifications (Sxmo notification monitor) | TODO: measure |
   | everything else always running, together | TODO: measure |

2. **Only the compositor, the keyboard, the home screen and notifications run all the time.** Apps start on demand
   and exit when closed: closing the window ends the process (the FM radio is the exception: closing the app
   leaves the radio playing). Today Sxmo still runs a few small helper loops (status bar, battery, network and sound
   monitors, gestures); folding them into the components above is TODO.
3. **No Electron, WebKit or Python daemons in always-running parts.** Python is fine for one-shot setup scripts.
4. **A 1 GB "lite" profile** (planned, not implemented yet): zram swap on by default, no animations (no rotation
   cover fade, no panel slide), smaller wallpaper decode.

## Contact

Matrix: `@psigod:tchncs.de`
