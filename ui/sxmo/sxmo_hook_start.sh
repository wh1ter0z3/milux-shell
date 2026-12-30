#!/bin/sh
# configversion: 9395f08b3d5e0535b1f63f8fd9d5d50f
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors

# Runs upon system start and starts various background services

# include common definitions
# shellcheck source=scripts/core/sxmo_common.sh
. sxmo_common.sh

# Create xdg user directories, such as ~/Pictures
xdg-user-dirs-update

sxmo_jobs.sh start daemon_manager superd

# let time to superd to start correctly
while ! superctl status > /dev/null 2>&1; do
	sleep 0.5
done

# Not dangerous if "locker" isn't an available state
sxmo_state.sh set locker

# MiLux: start locked, and lock FIRST, before the home screen or anything else is drawn, so the lock screen is the
# first picture after the boot text. With a PIN set (milux-lock enabled: ~/.config/milux/lock.conf) the session comes
# up behind it, so a restarted or stolen tablet never opens unlocked. With file encryption on (files-encrypted) always:
# entering the secret there is what unlocks the encrypted folders.
{ [ -e "$XDG_CONFIG_HOME/milux/lock.conf" ] || [ -e "$XDG_CONFIG_HOME/milux/files-encrypted" ]; } &&
	command -v milux-lockctl >/dev/null && milux-lockctl lock &

if [ -n "$SXMO_ROTATE_START" ]; then
	sxmo_rotate.sh
fi

# Load our sound daemons

if [ -z "$SXMO_NO_AUDIO" ]; then
	if ! [ -d /run/systemd/system ]; then
		if [ "$(command -v pulseaudio)" ]; then
			superctl start pulseaudio
		elif [ "$(command -v pipewire)" ]; then
			# pipewire-pulse will start pipewire
			superctl start pipewire-pulse
			superctl start wireplumber
		fi
	fi

	# monitor for headphone for statusbar
	superctl start milux_soundmonitor
fi

# MiLux: tell systemd the graphical session is up, so xdg-desktop-portal (file pickers, screenshots, dark-mode
# preference for GTK apps and Firefox) can start; it requires graphical-session.target
systemctl --user import-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP SWAYSOCK 2>/dev/null
systemctl --user start milux-session.target 2>/dev/null

# Periodically update some status bar components
sxmo_hook_statusbar.sh all
sxmo_jobs.sh start statusbar_periodics sxmo_run_aligned.sh 60 \
	sxmo_hook_statusbar.sh periodics

# dunst is required for warnings.
# MiLux: the notification popups in the MiLux style (colours from the palette), before dunst starts
[ -x "$HOME/.local/bin/milux-dunstrc" ] && "$HOME/.local/bin/milux-dunstrc"
superctl start dunst

# Sensors off (milux-sensors, Settings / quick settings): the location agent and auto-rotate stay stopped
sensors_off=; [ -e "${XDG_CONFIG_HOME:-$HOME/.config}/milux/sensors-off" ] && sensors_off=1

# GeoClue agent (authorises apps asking for location; Wi-Fi location via BeaconDB, see 90-milux.conf): only when
# Settings > Privacy "Use Wi-Fi location" is on (~/.config/milux/location = on; missing = off) and Sensors off is off
[ -z "$sensors_off" ] && grep -q '^on' "${XDG_CONFIG_HOME:-$HOME/.config}/milux/location" 2>/dev/null &&
	[ -x /usr/libexec/geoclue-2.0/demos/agent ] && setsid -f /usr/libexec/geoclue-2.0/demos/agent >/dev/null 2>&1

# EasyEye night light: back on if it was on (milux-home's quick panel writes the file)
grep -q '^on' "${XDG_CONFIG_HOME:-$HOME/.config}/milux/easyeye" 2>/dev/null && command -v milux-easyeye >/dev/null &&
	setsid -f milux-easyeye >/dev/null 2>&1

# start adaptive brightness at boot
# superctl start sxmo_adaptivebrightness

# load some other little things here too.
case "$SXMO_WM" in
	river)
		superctl start sxmo_wob
		superctl start bonsaid
		superctl start sxmo_riverbar
		;;
	sway)
		# MiLux: milux-home draws the volume / brightness OSD from wob's FIFO itself
		command -v milux-home >/dev/null || superctl start sxmo_wob
		superctl start sxmo_menumode_toggler
		superctl start bonsaid
		# mocha: hold a volume key to change the volume smoothly (after sxmo_swayinitconf.sh's bonsai bindings)
		[ -x "$HOME/.local/bin/mocha_volkeys.sh" ] && (sleep 2; "$HOME/.local/bin/mocha_volkeys.sh") &
		# MiLux: the navigation keys below the screen (MILUX_NAVKEYS_INPUT), one resident handler
		[ -x /usr/libexec/milux-shell/milux-navkeys ] && setsid -f /usr/libexec/milux-shell/milux-navkeys >/dev/null 2>&1
		;;
	dwm|i3)
		superctl start sxmo_xob

		# Auto hide cursor with touchscreen, Show it with a mouse
		if command -v "unclutter-xfixes" > /dev/null; then
			set -- unclutter-xfixes
		else
			set -- unclutter
		fi
		superctl start "$1"

		superctl start autocutsel
		superctl start autocutsel-primary
		superctl start sxmo-x11-status
		superctl start bonsaid
		[ -n "$SXMO_MONITOR" ] && xrandr --output "$SXMO_MONITOR" --primary
		# Set onboard to auto-hide in config first
		if [ "$SXMO_KEYBOARD" = "onboard" ]; then
			onboard "$SXMO_KEYBOARD_ARGS"
		fi
		case "$SXMO_WM" in
			i3)
				xbindkeys -f "$XDG_CONFIG_HOME/sxmo/xbindkeysrc_$SXMO_BINDING_PROVIDER"
				;;
		esac
		;;
esac

# Turn on auto-suspend
if sxmo_wakelock.sh isenabled; then
	sxmo_wakelock.sh lock sxmo_not_suspendable infinite
	superctl start sxmo_autosuspend
fi

# MiLux: development mode keeps the tablet awake (milux-devmode)
[ -e "$XDG_CONFIG_HOME/milux/devmode" ] && sxmo_wakelock.sh lock milux_devmode infinite
# MiLux: Settings > Remote access > Stay reachable when the screen is off no longer keeps the tablet awake: it sleeps
# (LP0) and Wi-Fi stays connected through WoWLAN (mocha-wowlan, armed by the device package), waking it for SSH and
# notifications. Drop a wakelock left by an older version of this hook.
sxmo_wakelock.sh unlock milux_reachable 2>/dev/null

# To setup initial unlock state
sxmo_state.sh set unlock

# Turn on lisgd
if [ ! -e "$XDG_CACHE_HOME"/sxmo/sxmo.nogesture ]; then
	superctl start sxmo_hook_lisgd
fi

# MiLux: modem daemons only on devices with a modem (MILUX_MODEM in /etc/milux-shell/device.conf; default:
# when ModemManager actually runs). The Mi Pad 1 has none.
. /usr/share/milux-shell/device.sh
if milux_has_modem; then
	# Turn on the dbus-monitors for modem-related tasks
	superctl start sxmo_modemmonitor

	# place a wakelock for 120s to allow the modem to fully warm up (eg25 +
	# elogind/systemd would do this for us, but we don't use those.)
	sxmo_wakelock.sh lock sxmo_modem_warming_up 120s
fi

# mocha: the MiLux home screen (milux-home: wallpaper + clock + app grid on the layer shell) replaces
# swaybg and the conky clock; fall back to Sxmo's own when it isn't installed
# MiLux: no workspace numbers or sway mode name in the status bar (apps are switched with Recents); set at runtime
# because sxmo_migrate rewrites ~/.config/sxmo/sway from Sxmo's template (milux-home's 90-milux-boot.conf sets them
# from the start and keeps the bar hidden behind the boot logo). Dock it now, before milux-home starts, so the home
# screen is laid out with the bar from its first frame.
swaymsg -q bar bar-0 workspace_buttons no
swaymsg -q bar bar-0 binding_mode_indicator no
swaymsg -q bar bar-0 mode dock && touch "$XDG_RUNTIME_DIR/milux-bar-docked"

if command -v milux-home >/dev/null; then
	superctl start milux_home
	# first login on a fresh image: the setup steps (Wi-Fi, PIN, look, wallpaper)
	if [ -e "${XDG_CONFIG_HOME:-$HOME/.config}/milux/welcome-pending" ] && command -v milux-settings >/dev/null; then
		(sleep 2; swaymsg -q exec "milux-settings welcome") &
	fi
else
	# Start the desktop wallpaper
	superctl start sxmo_bg

	# Start the desktop widget (e.g. clock)
	superctl start sxmo_conky
fi

# Monitor the battery
superctl start sxmo_battery_monitor

# It watch network changes and update the status bar icon by example
superctl start sxmo_networkmonitor

# The daemon that display notifications popup messages
superctl start sxmo_notificationmonitor

# Play a funky startup tune if you want (disabled by default)
#mpv --quiet --no-video ~/welcome.ogg &

# mmsd and vvmd
if milux_has_modem && command -v mmsdtng > /dev/null; then
	if [ -f "${SXMO_MMS_BASE_DIR:-"$HOME"/.mms/modemmanager}/mms" ]; then
		superctl start mmsd-tng
	fi
fi

if milux_has_modem && command -v vvmd > /dev/null; then
	if [ -f "${SXMO_VVM_BASE_DIR:-"$HOME"/.vvm/modemmanager}/vvm" ]; then
		superctl start vvmd
	fi
fi

# add some warnings if things are not setup correctly
if ! command -v "sxmo_deviceprofile_$SXMO_DEVICE_NAME.sh";  then
	sxmo_notify_user.sh --urgency=critical \
		"No deviceprofile found $SXMO_DEVICE_NAME. See: https://sxmo.org/deviceprofile"
fi

# MiLux: a profile written by milux-shell-setup only changes because Sxmo's template got a new configversion; take
# the new version line instead of letting sxmo_migrate disable it (the settings MiLux needs are also set system-wide
# in /etc/profile.d/milux-sxmo.sh)
_p="$XDG_CONFIG_HOME/sxmo/profile"
if [ -e "$_p.needs-migration" ] && [ ! -e "$_p" ] && grep -q "milux" "$_p.needs-migration"; then
	_v=$(sed -n '2p' /usr/share/sxmo/appcfg/profile_template)
	case "$_v" in "# configversion: "*) sed "2s|.*|$_v|" "$_p.needs-migration" > "$_p" && rm -f "$_p.needs-migration" ;; esac
fi
unset _p _v
sxmo_migrate.sh state || sxmo_notify_user.sh --urgency=critical \
	"Config needs migration" "$? file(s) in your sxmo configuration are out of date and disabled - using defaults until you migrate (run sxmo_migrate.sh)"

# MiLux: xdg-desktop-portal (and its gtk/wlr backends) up before the first app: GTK 4 reads its settings from it when
# it starts, and the first one after boot otherwise waits ~1 s for the activation. Late, so boot and unlock go
# first; the first GTK app would start it anyway (it stays running), so it costs no extra memory in practice.
(sleep 20; systemctl --user start --no-block xdg-desktop-portal.service 2>/dev/null) &

# mocha: rotate the screen with the accelerometer (sensor hub, kernel r102+); toggle in System Menu > Config
[ -z "$sensors_off" ] && sxmo_jobs.sh start autorotate sxmo_autorotate.sh &

# mocha: on-screen keyboard always running hidden; it shows itself on text fields (--auto)
if [ -x "$HOME/.local/bin/milux-kbd" ]; then "$HOME/.local/bin/milux-kbd" start & else sxmo_keyboard.sh open & fi
