# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# milux-device.sh: the per-device settings of the MiLux shell, for its shell scripts.
# Installed as /usr/share/milux-shell/device.sh; scripts source it:
#     . /usr/share/milux-shell/device.sh
# It sources $MILUX_DEVICE_CONF (default /etc/milux-shell/device.conf, installed by the device package; see
# device.conf.example) and offers lookups with auto-detection fallbacks. Every lookup prints nothing (and
# returns 1) when the item is absent, so callers can skip the feature. Values already in the environment win
# over the file. The C apps read the same file (milux-device.h).
# shellcheck shell=sh

milux_conf_file=${MILUX_DEVICE_CONF:-/etc/milux-shell/device.conf}
if [ -r "$milux_conf_file" ]; then
	# values already in the environment win (one-line values)
	milux_env=$(env | grep '^MILUX_')
	. "$milux_conf_file"
	while IFS= read -r milux_l; do
		[ -n "$milux_l" ] && export "${milux_l%%=*}=${milux_l#*=}"
	done <<EOF
$milux_env
EOF
	unset milux_env milux_l
fi

# milux_sysfs_dev CLASS NAME [TYPE...]: /sys/class/CLASS/NAME when NAME is set and exists, else the first
# entry (sorted) whose "type" is one of TYPE (any entry without TYPE)
milux_sysfs_dev() {
	_c=$1 _n=$2
	shift 2
	if [ -n "$_n" ] && [ -e "/sys/class/$_c/$_n" ]; then
		echo "/sys/class/$_c/$_n"
		return 0
	fi
	for _d in /sys/class/"$_c"/*; do
		[ -e "$_d" ] || continue
		if [ $# -gt 0 ]; then
			_t=$(cat "$_d/type" 2>/dev/null)
			_ok=
			for _w in "$@"; do [ "$_t" = "$_w" ] && _ok=1; done
			[ -n "$_ok" ] || continue
		fi
		echo "$_d"
		return 0
	done
	return 1
}

# the backlight directory (MILUX_BACKLIGHT, else the first backlight)
milux_backlight() { milux_sysfs_dev backlight "${MILUX_BACKLIGHT:-}"; }
# the battery (MILUX_BATTERY, else the first power supply of type Battery)
milux_battery() { milux_sysfs_dev power_supply "${MILUX_BATTERY:-}" Battery; }
# the charger (MILUX_CHARGER, else the first power supply of type USB or Mains)
milux_charger() { milux_sysfs_dev power_supply "${MILUX_CHARGER:-}" USB Mains; }

# the built-in panel's output name for sway (MILUX_OUTPUT, else the first connected built-in DRM connector:
# DSI, eDP or LVDS; prints nothing when none is found)
milux_output() {
	if [ -n "${MILUX_OUTPUT:-}" ]; then
		echo "$MILUX_OUTPUT"
		return 0
	fi
	for _d in /sys/class/drm/card*-DSI-* /sys/class/drm/card*-eDP-* /sys/class/drm/card*-LVDS-*; do
		[ -e "$_d/status" ] || continue
		[ "$(cat "$_d/status" 2>/dev/null)" = connected ] || continue
		_d=${_d##*/}
		echo "${_d#card*-}"
		return 0
	done
	return 1
}

# true when the device has a modem the Sxmo modem daemons should serve (MILUX_MODEM=1/0; unset or "auto":
# when ModemManager is running)
milux_has_modem() {
	case "${MILUX_MODEM:-auto}" in
		1|yes|true) return 0 ;;
		0|no|false) return 1 ;;
	esac
	systemctl -q is-active ModemManager 2>/dev/null
}

# true while the FM radio plays (MILUX_FM_RUNDIR/hold.pid names a live process); false without FM radio
milux_fm_playing() {
	[ -n "${MILUX_FM_RUNDIR:-}" ] && [ -n "${MILUX_FM_CMD:-}" ] || return 1
	_p=$(cat "$MILUX_FM_RUNDIR/hold.pid" 2>/dev/null)
	[ -n "$_p" ] && [ -d "/proc/$_p" ]
}
