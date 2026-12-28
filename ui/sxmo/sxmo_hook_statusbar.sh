#!/bin/sh
# configversion: 882a45dbda5dbc6c8882aaf34783abcf
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors

# we disable shellcheck SC2154 (unreferenced variable used)
# shellcheck disable=SC2154

# include common definitions
# shellcheck source=configs/default_hooks/sxmo_hook_icons.sh
. sxmo_hook_icons.sh
# shellcheck source=scripts/core/sxmo_common.sh
. sxmo_common.sh

# You can modify the statusbar ordering and feel here.
# Note that order number runs from 0 (far left) to 100 (far
# right). Our preference is to have "static" icons on the
# right and "variable" icons (that come and go) on the left.

set_time() {
	# MiLux: milux-home draws the clock on the left of the bar while milux-clock-left names a running
	# milux-home; otherwise (not installed, stopped, crashed) the clock stays here on the right
	if read -r clkpid < "$XDG_RUNTIME_DIR/milux-clock-left" 2>/dev/null &&
		[ "$(cat "/proc/$clkpid/comm" 2>/dev/null)" = milux-home ]; then
		sxmobar -d time
	elif pidof peanutbutter > /dev/null; then
		#peanutbutter already features a clock, no need for one in the icon bar
		sxmobar -d time
	else
		date "+${SXMO_STATUS_DATE_FORMAT:-%H:%M}" | while read -r date; do
			sxmobar -a time 99 "$date"
		done
	fi
}

set_state() {
	# MiLux: no lock-state circle next to the clock; the MiLux lock screen shows the state itself
	sxmobar -d state
	return
	if [ ! -f "$SXMO_STATE" ]; then
		return
	fi

	if sxmo_jobs.sh running proximity_lock -q; then
		sxmobar -a -e bold -f orange state 90 "$icon_state_proximity" # circle with dot
		return
	fi

	if command -v peanutbutter > /dev/null; then
		# no need for a state icon in this (default) scenario, the state will be obvious, either peanutbutter is on or it isn't
		sxmobar -d state
		return
	fi

	case "$(sxmo_state.sh get)" in
		screenoff)
			sxmobar -a -e bold -f red state 90 "$icon_state_screenoff" # filled circle
			;;
		lock)
			sxmobar -a -e bold -f red state 90 "$icon_state_lock" # open circle with slash
			;;
		unlock)
			sxmobar -a -e bold state 90 "$icon_state_unlock" # open circle
			;;
	esac
}

# from right to left: indicate signal, technologies, mm state
set_modem() {
	# Skip this if we never detected any modem
	if [ ! -r "$XDG_RUNTIME_DIR"/sxmo.seen_modem ]; then
		return
	fi

	MMCLI="$(mmcli -m any -J 2>/dev/null)"

	bgcolor=default
	fgcolor=default
	style=normal

	if [ -z "$MMCLI" ]; then
		MODEMSTATE="nomodem"
	else
		MODEMSTATE="$(printf %s "$MMCLI" | jq -r .modem.generic.state)"
	fi

	case "$MODEMSTATE" in
		nomodem)
			fgcolor=red
			MODEMSTATECMP="$icon_modem_nomodem"
			;;
		locked)
			fgcolor=red
			MODEMSTATECMP="$icon_modem_locked"
			;;
		initializing)
			fgcolor=red
			MODEMSTATECMP="$icon_modem_initializing"
			;;
		disabled) # low power state
			fgcolor=red
			MODEMSTATECMP="$icon_modem_disabled"
			;;
		disabling)
			fgcolor=red
			MODEMSTATECMP="$icon_modem_disabling"
			;;
		enabling) # modem enabled but neither registered (cell) nor connected (data)
			fgcolor=red
			MODEMSTATECMP="$icon_modem_enabling"
			;;
		enabled)
			fgcolor=red
			MODEMSTATECMP="$icon_modem_enabled"
			;;
		searching) # i.e. registering
			fgcolor=red
			MODEMSTATECMP="$icon_modem_searching"
			;;
		registered) # i.e. phone but no data
			fgcolor=orange
			MODEMSTATECMP="$icon_modem_registered"
			;;
		connecting)
			fgcolor=orange
			MODEMSTATECMP="$icon_modem_connecting"
			;;
		disconnecting) # i.e., going back to registered state
			fgcolor=orange
			MODEMSTATECMP="$icon_modem_disconnecting"
			;;
		connected)
			MODEMSTATECMP="$icon_modem_connected"
			;;
		*)
			# FAILED, UNKNOWN
			# see https://www.freedesktop.org/software/ModemManager/doc/latest/ModemManager/ModemManager-Flags-and-Enumerations.html#MMModemState
			fgcolor=red
			MODEMSTATECMP="$icon_modem_failed" # cell with !
			sxmo_log "WARNING: MODEMSTATE: $MODEMSTATE"
			;;
	esac

	sxmobar -a -f "$fgcolor" -b "$bgcolor" -t "$style" \
		modem-state 10 "$MODEMSTATECMP"

	if [ "$MODEMSTATE" = nomodem ]; then
		sxmobar -d modem-tech
		sxmobar -d modem-signal
		return
	fi

	MODEMTECHCMP="$icon_modem_notech"
	bgcolor=default
	fgcolor=default
	style=normal

	# see https://www.freedesktop.org/software/ModemManager/api/latest/ModemManager-Flags-and-Enumerations.html#MMModemAccessTechnology
	USEDTECHS="$(printf %s "$MMCLI" | jq -r '.modem.generic."access-technologies"[]')"
		case "$USEDTECHS" in
			*5gnr*)
				MODEMTECHCMP="$icon_modem_fiveg"
				;;
			*lte*) # lte, lte_nb_iot, lte_cat_m
				MODEMTECHCMP="$icon_modem_fourg"
				;;
			*umts*|*hsupa*|*hsdpa*|*1xrtt*|*evdo*)
				MODEMTECHCMP="$icon_modem_threeg"
				;;
			*hspa_plus*)
				MODEMTECHCMP="$icon_modem_hspa_plus" # 3g
				;;
			*hspa*)
				MODEMTECHCMP="$icon_modem_hspa" # 3g
				;;
			*edge*)
				MODEMTECHCMP="E" # 2G+
				;;
			*pots*)
				MODEMTECHCMP="P" # 0G
				;;
			*gsm*) # gsm, gsm_compact
				MODEMTECHCMP="$icon_modem_twog"
				;;
			*gprs*)
				MODEMTECHCMP="G" # 2G
				;;
			*)
				sxmo_log "WARNING: USEDTECHS: $USEDTECHS"
				fgcolor=red
				;;
		esac

	if [ "$MODEMSTATE" != failed ] && [ "$MODEMSTATE" != unknown ]; then
		sxmobar -a -f "$fgcolor" -b "$bgcolor" -t "$style" \
		modem-tech 11 "$MODEMTECHCMP"
	fi

	MODEMSIGNALCMP="$icon_modem_signal_0"
	bgcolor=default
	fgcolor=default
	style=normal

	case "$MODEMSTATE" in
		registered|connected|connecting|disconnecting)
			MODEMSIGNAL="$(printf %s "$MMCLI" | jq -r '.modem.generic."signal-quality".value')"
			if [ "$MODEMSIGNAL" -lt 33 ]; then
				MODEMSIGNALCMP="$icon_modem_signal_1"
			elif [ "$MODEMSIGNAL" -lt 66 ]; then
				MODEMSIGNALCMP="$icon_modem_signal_2"
			else
				MODEMSIGNALCMP="$icon_modem_signal_3"
			fi
		;;
	esac

	if [ "$MODEMSTATE" != failed ] && [ "$MODEMSTATE" != unknown ]; then
		sxmobar -a -f "$fgcolor" -b "$bgcolor" -t "$style" \
		modem-signal 12 "$MODEMSIGNALCMP"
	fi
}

# $1 = type (wifi, tun)
# $2 = interface name (wlan0, tun0)
set_wifi() {
	if rfkill list wifi | grep -q "yes"; then
		sxmobar -d wifi-status
		return
	fi

	CONN="$(nmcli -t con show --active)"

	if ! printf %b "$CONN" | cut -d':' -f3 | grep -q wireless; then
		sxmobar -a -f red wifi-status 30 "$icon_wifi_disconnected"
		return
	fi

	# we simply assume Hotspot as first bit of name
	# for hotspot as this is what we create.
	if printf %b "$CONN" | grep -q ^Hotspot; then
		sxmobar -a wifi-status 30 "$icon_wfh"
		return
	fi

	# if they have a vpn nmcli c shown --active should also list:
	# tun0              ef5fcce9-fdae-4ffe-a540-b16fc7b42852  tun   tun0
	if printf %b "$CONN" | cut -d':' -f3 | grep -q -E "^tun$|^wireguard$"; then
		wifivpn=1
	else
		wifivpn=0
	fi

	# MiLux: bars from the link's dBm like phones do (>= -67 dBm full: the link is excellent there),
	# not NetworkManager's scan percentage in 20 % steps, which showed 3 bars next to the hotspot
	wifi_signal="$(iw dev "${2:-wlan0}" link 2>/dev/null | awk '/signal:/ { d = $2
		print (d >= -67) ? 90 : (d >= -75) ? 70 : (d >= -82) ? 50 : (d >= -88) ? 30 : 10 }')"
	if [ -z "$wifi_signal" ]; then
		icon_wif="$icon_wifi_signal_exclam"
	elif [ "$wifi_signal" -lt 20 ]; then
		if [ "$wifivpn" -eq 1 ]; then
			icon_wif="$icon_wifi_key_signal_0"
		else
			icon_wif="$icon_wifi_signal_0"
		fi
	elif [ "$wifi_signal" -lt 40 ]; then
		if [ "$wifivpn" -eq 1 ]; then
			icon_wif="$icon_wifi_key_signal_1"
		else
			icon_wif="$icon_wifi_signal_1"
		fi
	elif [ "$wifi_signal" -lt 60 ]; then
		if [ "$wifivpn" -eq 1 ]; then
			icon_wif="$icon_wifi_key_signal_2"
		else
			icon_wif="$icon_wifi_signal_2"
		fi
	elif [ "$wifi_signal" -lt 80 ]; then
		if [ "$wifivpn" -eq 1 ]; then
			icon_wif="$icon_wifi_key_signal_3"
		else
			icon_wif="$icon_wifi_signal_3"
		fi
	else
		if [ "$wifivpn" -eq 1 ]; then
			icon_wif="$icon_wifi_key_signal_4"
		else
			icon_wif="$icon_wifi_signal_4"
		fi
	fi

	sxmobar -a wifi-status 30 "$icon_wif"
}

# $1 = type (wifi, tun)
# $2 = interface name (wlan0, tun0)
set_ethernet() {
	# MiLux: no cable partner, no icon (the USB network's shared profile stays up while only charging)
	if [ "$(cat /sys/class/net/"$2"/carrier 2>/dev/null)" != 1 ]; then
		sxmobar -d network-status-"$2" 30
		return
	fi
	conname="$(nmcli -t device show "$2" | grep ^GENERAL.CONNECTION | cut -d: -f2-)"
	if [ "$conname" = "--" ]; then
		# not used device
		sxmobar -d network-status-"$2" 30
		return
	fi

	if nmcli -t connection show "$conname" | grep ^ipv4.method | grep -q :shared; then
		sxmobar -a network-status-"$2" 30 "$icon_lnk"
		return
	fi

	if nmcli -g GENERAL.STATE device show "$2" | grep -q connected; then
		sxmobar -a network-status-"$2" 30 "$icon_modem_eth"
	else
		sxmobar -a -f red network-status-"$2" 30 "$icon_modem_eth"
	fi
}

# $1: type (reported by nmcli, e.g., wifi, tun)
# $2: interface name (reported by nmcli, e.g., wlan0, tun0)
set_network() {
	case "$1" in
		wifi|tun) set_wifi "$@" ;;
		ethernet) set_ethernet "$@" ;;
		unknown)
			# probably a removed device
			sxmobar -d network-status-"$2" 30
			;;
	esac
}

set_battery() {
	name="$1"
	state="$2"
	percentage="$3"

	fgcolor=default
	bgcolor=default
	style=normal
	BATCMP=

	# MiLux: plugged in shows the charging icon, steadily. UPower's state flips between charging and discharging when
	# the tablet uses more than the source gives (gaming on a computer's USB port); then the icon turns orange.
	plugged=0; draw=0
	for ps in /sys/class/power_supply/*; do
		case "$(cat "$ps/type" 2>/dev/null)" in
			Mains|USB) [ "$(cat "$ps/online" 2>/dev/null)" = 1 ] && plugged=1 ;;
			Battery) draw=$(cat "$ps/current_now" 2>/dev/null || echo 0) ;;
		esac
	done
	if [ "$plugged" = 1 ] && [ "$state" != fully-charged ]; then
		state=charging
	elif [ "$plugged" = 0 ] && [ "$state" = charging ]; then
		state=discharging
	fi

	case "$state" in
		fully-charged)
				BATCMP="$icon_bat_c_full"
				;;
		charging)
			if [ "$percentage" -lt 10 ]; then
				BATCMP="$icon_bat_c_0"
			elif [ "$percentage" -lt 20 ]; then
				BATCMP="$icon_bat_c_10"
			elif [ "$percentage" -lt 30 ]; then
				BATCMP="$icon_bat_c_20"
			elif [ "$percentage" -lt 40 ]; then
				BATCMP="$icon_bat_c_30"
			elif [ "$percentage" -lt 50 ]; then
				BATCMP="$icon_bat_c_40"
			elif [ "$percentage" -lt 60 ]; then
				BATCMP="$icon_bat_c_50"
			elif [ "$percentage" -lt 70 ]; then
				BATCMP="$icon_bat_c_60"
			elif [ "$percentage" -lt 80 ]; then
				BATCMP="$icon_bat_c_70"
			elif [ "$percentage" -lt 90 ]; then
				BATCMP="$icon_bat_c_80"
			elif [ "$percentage" -lt 95 ]; then
				BATCMP="$icon_bat_c_90"
			else
				# Treat 'Full' status as same as 'fully-charged'
				fgcolor=green
				BATCMP="$icon_bat_c_full"
			fi
			;;
		discharging)
			if [ "$percentage" -lt 10 ]; then
				fgcolor=red
				BATCMP="$icon_bat_warning"
			elif [ "$percentage" -lt 20 ]; then
				fgcolor=red
				BATCMP="$icon_bat_10"
			elif [ "$percentage" -lt 30 ]; then
				fgcolor=orange
				BATCMP="$icon_bat_20"
			elif [ "$percentage" -lt 40 ]; then
				fgcolor=orange
				BATCMP="$icon_bat_30"
			elif [ "$percentage" -lt 50 ]; then
				fgcolor=orange
				BATCMP="$icon_bat_40"
			elif [ "$percentage" -lt 60 ]; then
				BATCMP="$icon_bat_50"
			elif [ "$percentage" -lt 70 ]; then
				BATCMP="$icon_bat_60"
			elif [ "$percentage" -lt 80 ]; then
				BATCMP="$icon_bat_70"
			elif [ "$percentage" -lt 90 ]; then
				BATCMP="$icon_bat_80"
			elif [ "$percentage" -lt 95 ]; then
				BATCMP="$icon_bat_90"
			else
				# Treat 'Full' status as same as 'fully-charged'
				BATCMP="$icon_bat_full"
			fi
			;;
	esac
	[ "$state" = charging ] && [ "${draw:-0}" -lt -50000 ] 2>/dev/null && fgcolor=orange  # plugged, still draining

	sxmobar -a -t "$style" -b "$bgcolor" -f "$fgcolor" \
		"battery-icon-$name" 40 "$BATCMP"

	if [ -z "$SXMO_BAR_SHOW_BAT_PER" ]; then
		sxmobar -d "battery-status-$name"
	else
		sxmobar -a "battery-status-$name" 41 "$percentage%"
	fi
}

set_notifications() {
	[ -z "$SXMO_DISABLE_LEDS" ] && return
	NNOTIFICATIONS="$(find "$SXMO_NOTIFDIR" -type f | wc -l)"
	if [ "$NNOTIFICATIONS" = 0 ]; then
		sxmobar -d notifs
	else
		sxmobar -a -f red notifs 5 "!: $NNOTIFICATIONS"
	fi
}

set_volume() {
	VOLCMP=""

	# MiLux: one icon per accessory. A headset is both the input and the output, so it shows once (instead
	# of a headset-mic icon plus a headphones icon); the built-in mic only shows when it is muted.
	headset=""
	if sxmo_audio.sh mic ismuted; then
		VOLCMP="$icon_mmc"
	else
		device="$(sxmo_audio.sh device getinput 2>/dev/null)"
		port="$(printf "%b\n" "$device" | jq -r .active_port | sed 's/\[In] //')"
		case "$port" in
			*Headset*) headset=1 ;;
		esac
	fi

	if sxmo_audio.sh vol ismuted; then
		VOLCMP="$VOLCMP $icon_mut"
	else
		device="$(sxmo_audio.sh device get 2>/dev/null)"
		port="$(printf "%b\n" "$device" | jq -r .active_port | sed 's/\[Out] //')"
		icon="$(printf "%b\n" "$device" | jq -r '.properties["device.icon_name"]')"
		case "$icon" in
			audio-speakers-bluetooth)
				VOLCMP="$VOLCMP $icon_spkbt"
				;;
			*)
				case "$port" in
					*Speaker*|"")
						# nothing for default or pulse devices
						;;
					*Headphone*)
						if [ -n "$headset" ]; then
							VOLCMP="$VOLCMP $icon_hst"
						else
							VOLCMP="$VOLCMP $icon_hdp"
						fi
						;;
					*Earpiece*)
						VOLCMP="$VOLCMP $icon_ear"
						;;
				esac
				;;
		esac
		VOL="$(sxmo_audio.sh vol get)"
		if [ "$VOL" -gt 66 ]; then
			VOLCMP="$VOLCMP $icon_spk"
		elif [ "$VOL" -gt 33 ]; then
			VOLCMP="$VOLCMP $icon_spm"
		elif [ "$VOL" -ge 0 ]; then
			VOLCMP="$VOLCMP $icon_spl"
		fi
	fi
	# MiLux: one extra space after the volume glyphs; the full-volume speaker is wider and touched the state circle
	# the gaps between components come from /usr/local/bin/sxmo_status.sh (thin space + hair space)
	VOLCMP="${VOLCMP# }"
	sxmobar -a volume 50 "$VOLCMP "
}

# MiLux: software updates found by milux-update-auto.timer (/run/milux-update, written by milux-update): one
# notification per finished check that found some; tapping it opens Settings > Software update
set_updates() {
	[ "$(cat /run/milux-update/state 2>/dev/null)" = available ] || return 0
	checked=$(cat /run/milux-update/checked 2>/dev/null)
	seen="$XDG_RUNTIME_DIR/milux-update.notified"
	[ -n "$checked" ] && [ "$(cat "$seen" 2>/dev/null)" != "$checked" ] || return 0
	echo "$checked" > "$seen"
	n=$(cat /run/milux-update/count 2>/dev/null || echo 0)
	[ "$n" -gt 0 ] 2>/dev/null || return 0
	what="$n updates"; [ "$n" = 1 ] && what="1 update"
	(
		a=$(notify-send -a "Software update" -i system-software-update -A default=Open \
			"$what available" "Tap to see them and install") || exit 0
		[ "$a" = default ] && exec milux-settings update
	) >/dev/null 2>&1 &
}

# MiLux: Bluetooth like Android: nothing while off, the Bluetooth icon while on, the connected icon while a
# device is connected (BlueZ's Powered over D-Bus, ~10 ms; a connection shows up as /sys/class/bluetooth/hci0:N)
set_bluetooth() {
	if [ "$(busctl get-property org.bluez /org/bluez/hci0 org.bluez.Adapter1 Powered 2>/dev/null)" != "b true" ]; then
		sxmobar -d bluetooth-status
		return
	fi
	set -- /sys/class/bluetooth/hci0:*
	if [ -e "$1" ]; then
		sxmobar -a bluetooth-status 31 "󰂱"
	else
		sxmobar -a bluetooth-status 31 "$icon_bth"
	fi
}

set_notch() {
	if [ -n "$SXMO_NOTCH" ] && ! pidof peanutbutter > /dev/null; then
		sxmobar -a notch "${SXMO_NOTCH_PRIO:-29}" "$SXMO_NOTCH"
	else
		sxmobar -d notch
	fi
}

sxmo_debug "$@"
case "$1" in
	network)
		shift
		set_network "$@"
		;;
	battery)
		shift
		set_battery "$@"
		;;
	time|modem|volume|state|notifications|notch|bluetooth)
		set_"$1"
		;;
	periodics|state_change) # 55 s loop and screenlock triggers
		set_time
		set_modem
		set_notch
		set_state
		set_updates
		set_bluetooth
		;;
	all)
		sxmobar -r
		set_bluetooth
		set_time
		set_modem
		if [ -z "$SXMO_NO_AUDIO" ]; then
			set_volume
		fi
		set_state
		set_notifications
		set_notch
		;;
	*)
		exit # swallow it !
		;;
esac
