#!/bin/sh
# configversion: 113bf453dd3310afff192d841089e5ac
# SPDX-License-Identifier: AGPL-3.0-only
# Copyright 2022 Sxmo Contributors

# This script handles input actions, it is called by lisgd for gestures
# and by dwm for button presses. Gestures are tied to actions in
# sxmo_hook_lisgdstart.sh .

ACTION="$1"

# include common definitions
# shellcheck source=scripts/core/sxmo_common.sh
. sxmo_common.sh

# mocha: Power toggles what you see. A press within 3 s of the previous one does the opposite of what that one
# did (the panel needs a second or two to power up or down, and Sxmo's state file can lag behind); otherwise it
# follows the panel's real power state.
milux_power_toggle() {
	# clocks first: with the screen off the memory clock idles at 12.75 MHz and the CPU at its floor, so the
	# screen-on scripts would crawl (seconds). mocha-powercap's launch boost pins the CPU minimum for a few seconds
	# and the EMC follows the CPU (actmon). Written in the background: a FIFO write blocks if nobody reads it.
	[ -p /run/mocha-powercap.fifo ] && { timeout 1 sh -c 'echo boost > /run/mocha-powercap.fifo' & } 2>/dev/null
	mark="$XDG_RUNTIME_DIR/milux-power.last"
	now=$(date +%s)
	last=""
	if [ -r "$mark" ]; then
		read -r t act < "$mark"
		[ $((now - t)) -lt 3 ] && last="$act"
	fi
	case "$last" in
		off) want=on ;;
		on) want=off ;;
		*) if swaymsg -t get_outputs 2>/dev/null | grep -q '"power": true'; then want=off; else want=on; fi ;;
	esac
	echo "$now $want" > "$mark"
	if [ "$want" = off ]; then sxmo_state.sh set screenoff; else sxmo_state.sh set unlock; fi
}

stop_proximity_lock() {
	sxmo_jobs.sh stop proximity_lock
}

exec 0<<EOF
$(sxmo_wm.sh focusedwindow -r)
EOF
read -r WMCLASS
read -r WMNAME

sxmo_debug "STATE: $(sxmo_state.sh get) ACTION: $ACTION WMCLASS: $WMCLASS WMNAME: $WMNAME"

if sxmo_state.sh is_locked; then
	case "$WMNAME" in # Handle programs
		*"epy"*|*"epr"*)
			case "$ACTION" in
				"voldown_one")
					sxmo_type.sh l
					exit 0
					;;
				"volup_one")
					sxmo_type.sh h
					exit 0
					;;
			esac
			;;
	esac
	case "$ACTION" in
		"powerbutton_one")
			milux_power_toggle
			;;
		"powerbutton_two")
			milux_power_toggle # mocha: one press often arrives as two events
			;;
		"powerbutton_three")
			sxmo_state.sh click 2
			;;
		"voldown_one")
			sxmo_audio.sh vol down 5
			exit
			;;
		"voldown_two")
			sxmo_audio.sh vol down 10
			exit
			;;
		"voldown_three")
			sxmo_audio.sh vol down 15
			exit
			;;
		"volup_one")
			sxmo_audio.sh vol up 5
			exit
			;;
		"volup_two")
			sxmo_audio.sh vol up 10
			exit
			;;
		"volup_three")
			sxmo_audio.sh vol up 15
			exit
			;;
	esac
	#we're locked, don't process the rest of the script
	exit 0
fi

#special context-sensitive handling
case "$WMCLASS" in
	*"mpv"*)
		case "$ACTION" in
			"oneright")
				sxmo_type.sh -k Left
				exit 0
				;;
			"oneleft")
				sxmo_type.sh -k Right
				exit 0
				;;
			"oneup")
				sxmo_type.sh m
				exit 0
				;;
			"onedown")
				sxmo_type.sh p
				exit 0
				;;
		esac
		;;
	*"acme"*)
		case "$ACTION" in
			"volup_one")
				xdotool click 3
				exit 0
				;;
			"voldown_one")
				xdotool click 2
				exit 0
				;;
		esac
		;;
	*"links"*)
		case "$ACTION" in
			# you're probably dragging the scrollbar
			*"uprightedge") exit 0 ;;
			*"downrightedge") exit 0 ;;
			*"onedown")
				sxmo_type.sh -M Ctrl -M Shift -k b
				exit 0
				;;
			*"oneup")
				sxmo_type.sh -M Ctrl -M Shift -k f
				exit 0
				;;
		esac
		;;
	*"netsurf"*)
		case "$ACTION" in
			# you're probably dragging the scrollbar
			*"uprightedge") exit 0 ;;
			*"downrightedge") exit 0 ;;
			*"onedown")
				sxmo_type.sh -k Page_Up
				exit 0
				;;
			*"oneup")
				sxmo_type.sh -k Page_Down
				exit 0
				;;
		esac
		;;
	*"firefox"*|*"librewolf"*)
		case "$ACTION" in
			# you're probably dragging the scrollbar
			*"uprightedge") exit 0 ;;
			*"downrightedge") exit 0 ;;
		esac
		;;
	*"foot"*|*"st"*|*"vte"*|"terminal") # Terminals
		case "$WMCLASS" in # Handle programs without touch support
			*"st"*)
				case "$WMNAME" in
					*"weechat"*|*'gomuks'*)
						case "$ACTION" in
							*"onedown")
								sxmo_type.sh -k Page_Up
								exit 0
								;;
							*"oneup")
								sxmo_type.sh -k Page_Down
								exit 0
								;;
						esac
						;;
					*"less"*|*"amfora"*)
						case "$ACTION" in
							*"onedown")
								sxmo_type.sh u
								exit 0
								;;
							*"oneup")
								sxmo_type.sh d
								exit 0
								;;
						esac
						;;
					*'irssi'*)
						case "$ACTION" in
							"onedown")
								sxmo_type.sh -M Alt p
								exit 0
								;;
							"oneup")
								sxmo_type.sh -M Alt n
								exit 0
								;;
						esac
						;;
					*'epy'*|*'epr'*)
						case "$ACTION" in
							"onedown")
								sxmo_type.sh h
								exit 0
								;;
							"oneup")
								sxmo_type.sh l
								exit 0
								;;
						esac
						;;
					*'nnn'*|'lf')
						case "$ACTION" in
							"onedown")
								sxmo_type.sh -k Down
								exit 0
								;;
							"oneup")
								sxmo_type.sh -k Up
								exit 0
								;;
						esac
						;;
				esac
				;;
		esac

		case "$WMNAME" in # Handle programs
			*"weechat"*)
				case "$ACTION" in
					*"oneleft")
						sxmo_type.sh -M Alt -k a
						exit 0
						;;
					*"oneright")
						sxmo_type.sh -M Alt -k less
						exit 0
						;;
				esac
				;;
			*" sms")
				case "$ACTION" in
					*"upbottomedge")
						number="$(printf %s "$WMNAME" | sed -e 's|^\"||' -e 's|\"$||' | cut -f1 -d' ')"
						sxmo_terminal.sh sxmo_modemtext.sh conversationloop "$number"
						exit 0
						;;
				esac
				;;
			*"tuir"*)
				if [ "$ACTION" = "rightbottomedge" ]; then
					sxmo_type.sh o
					exit 0
				elif [ "$ACTION" = "leftbottomedge" ]; then
					sxmo_type.sh s
					exit 0
				fi
				;;
			*"less"*)
				case "$ACTION" in
					"leftbottomedge")
						sxmo_type.sh q
						exit 0
						;;
					"leftrightedge_short")
						sxmo_type.sh q
						exit 0
						;;
					*"oneleft")
						sxmo_type.sh ":n" -k Return
						exit 0
						;;
					*"oneright")
						sxmo_type.sh ":p" -k Return
						exit 0
						;;
				esac
				;;
			*"amfora"*)
				case "$ACTION" in
					"downright")
						sxmo_type.sh -k Tab
						exit 0
						;;
					"upleft")
						sxmo_type.sh -M Shift -k Tab
						exit 0
						;;
					*"oneright")
						sxmo_type.sh -k Return
						exit 0
						;;
					"upright")
						sxmo_type.sh -M Ctrl t
						exit 0
						;;
					*"oneleft")
						sxmo_type.sh b
						exit 0
						;;
					"downleft")
						sxmo_type.sh -M Ctrl w
						exit 0
						;;
				esac
				;;
			*"epy"*|*"epr"*)
				case "$ACTION" in
					*"left"|"voldown_one")
						sxmo_type.sh l
						exit 0
						;;
					*"right"|"volup_one")
						sxmo_type.sh h
						exit 0
						;;
					"voldown_three"|"twodownbottomedge")
						sxmo_type.sh q
						exit
						;;
				esac
				;;
			*'nnn'*|'lf')
				case "$ACTION" in
					*"left")
						sxmo_type.sh -k Right
						exit 0
						;;
					*"right")
						sxmo_type.sh -k Left
						exit 0
						;;
				esac
				;;
		esac

		case "$WMCLASS" in # Handle general scrolling without touch support
			*"st"*)
				case "$ACTION" in
					*"onedown")
						sxmo_type.sh -M Ctrl -M Shift -k b
						exit 0
						;;
					*"oneup")
						sxmo_type.sh -M Ctrl -M Shift -k f
						exit 0
						;;
				esac
				;;
			"org.gnome.vte.application"|"terminal")
				case "$ACTION" in
					# For VTE, fallback to doing nothing,
					# you're probably dragging the scrollbar
					*"uprightedge") exit 0 ;;
					*"downrightedge") exit 0 ;;
				esac
				;;
		esac
		;;
esac

#standard handling
case "$ACTION" in
	"powerbutton_one")
		if echo "$WMCLASS" | grep -i "megapixels"; then
			sxmo_type.sh -k space
		else
			milux_power_toggle
		fi
		exit 0
		;;
	"powerbutton_two")
		milux_power_toggle # mocha: one press often arrives as two events
		exit 0
		;;
	"powerbutton_three")
		# MiLux: the power menu. milux-navkeys normally owns the Power key (hold = this menu); this is Sxmo's
		# multikey binding while it is not running (three presses or a held key)
		milux-home --power open
		exit 0
		;;
	"voldown_one")
		"$HOME"/.local/bin/mocha_vol.sh down 5	# mocha: volume keys change the volume (or the FM radio volume)
		exit
		;;
	"voldown_two")
		"$HOME"/.local/bin/mocha_vol.sh down 10	# mocha: volume keys change the volume (or the FM radio volume)
		exit
		;;
	"voldown_three")
		"$HOME"/.local/bin/mocha_vol.sh down 15	# mocha: volume keys change the volume (or the FM radio volume)
		exit
		;;
	"volup_one")
		"$HOME"/.local/bin/mocha_vol.sh up 5	# mocha: volume keys change the volume (or the FM radio volume)
		exit
		;;
	"volup_two")
		"$HOME"/.local/bin/mocha_vol.sh up 10	# mocha: volume keys change the volume (or the FM radio volume)
		exit
		;;
	"volup_three")
		"$HOME"/.local/bin/mocha_vol.sh up 15	# mocha: volume keys change the volume (or the FM radio volume)
		exit
		;;
	"rightleftedge")
		# MiLux edge gestures (home.conf edge_gestures=1, milux-home keeps the flag): side edges = Back
		# without them nothing: a side swipe must not jump to another workspace (an app or an empty home)
		[ -e "$XDG_RUNTIME_DIR/milux-gestures" ] && exec "$HOME"/.local/bin/mocha_back.sh back
		exit 0
		;;
	"leftrightedge")
		[ -e "$XDG_RUNTIME_DIR/milux-gestures" ] && exec "$HOME"/.local/bin/mocha_back.sh back
		exit 0
		;;
	"twoleft"|"tworight")
		# MiLux: no moving the app to another workspace (it seemed to vanish); Recents moves between apps
		exit 0
		;;
	# mocha: three-finger swipes = previous/next app (every app has its own workspace; sway skips empty ones)
	"threeleft")
		sxmo_wm.sh nextworkspace
		exit 0
		;;
	"threeright")
		sxmo_wm.sh previousworkspace
		exit 0
		;;
	"threeup")
		~/.local/bin/mocha_recents.sh
		exit 0
		;;
	"threedown")
		~/.local/bin/mocha_home.sh
		exit 0
		;;
	"righttopedge")
		# mocha: edge-swipe brightness/volume removed (accidental changes); use the quick panel or keys
		exit 0
		;;
	"lefttopedge")
		# mocha: edge-swipe brightness/volume removed (accidental changes); use the quick panel or keys
		exit 0
		;;
	"upleftedge")
		# mocha: edge-swipe brightness/volume removed (accidental changes); use the quick panel or keys
		exit 0
		;;
	"downleftedge")
		# mocha: edge-swipe brightness/volume removed (accidental changes); use the quick panel or keys
		exit 0
		;;
	"upbottomedge")
		# MiLux edge gestures: milux-home's bottom strip owns this edge (home / Recents, following the finger)
		[ -e "$XDG_RUNTIME_DIR/milux-gestures" ] && exit 0
		if [ -n "$SXMO_NO_VIRTUAL_KEYBOARD" ]; then
			sxmo_terminal.sh
		else
			# mocha: the keyboard runs hidden (--auto); USR2 shows it, or start it
			"$HOME/.local/bin/milux-kbd" show || { pkill -USR2 -x wvkbd-mobintl || sxmo_keyboard.sh open; }
		fi
		exit 0
		;;
	"downbottomedge")
		if [ -n "$SXMO_NO_VIRTUAL_KEYBOARD" ]; then
			sxmo_killwindow.sh
		else
			# mocha: hide it but keep it running for --auto
			pkill -USR1 -x wvkbd-mobintl
		fi
		exit 0
		;;
	"downtopedge")
		# MiLux: milux-home's top-edge strip pulls the panel down with the finger (it exists while the flag does);
		# else the quick settings panel at the end of the swipe (no Sxmo menu)
		[ -e "$XDG_RUNTIME_DIR/milux-pull" ] && exit 0
		milux-home --quick open
		exit 0
		;;
	"twodowntopedge")
		milux-home --quick open # MiLux: the quick settings, not Sxmo's quick-actions menu
		exit 0
		;;
	"uptopedge")
		[ -e "$XDG_RUNTIME_DIR/milux-quick.open" ] && milux-home --quick close
		sxmo_dmenu.sh close
		dunstctl close-all
		exit 0
		;;
	"twodownbottomedge")
		sxmo_killwindow.sh
		exit 0
		;;
	"uprightedge")
		sxmo_type.sh -k Up
		exit 0
		;;
	"downrightedge")
		sxmo_type.sh -k Down
		exit 0
		;;
	"leftrightedge_short")
		sxmo_type.sh -k Left
		exit 0
		;;
	"rightrightedge_short")
		sxmo_type.sh -k Right
		exit 0
		;;
	"rightbottomedge")
		sxmo_type.sh -k Return
		exit 0
		;;
	"leftbottomedge")
		sxmo_type.sh -k BackSpace
		exit 0
		;;
	"topleftcorner"|"toprightcorner")
		# MiLux: no Sxmo system / scripts menus (the quick settings and Settings have what users need)
		exit 0
		;;
	"bottomleftcorner")
		sxmo_dmenu.sh close
		"$HOME/.local/bin/milux-kbd" hide || sxmo_keyboard.sh close
		if [ -n "$WMCLASS" ]; then
			sxmo_state.sh set lock
		else
			sxmo_state.sh set screenoff
		fi
		exit 0
		;;
	"bottomrightcorner")
		sxmo_rotate.sh
		exit 0
		;;
esac
