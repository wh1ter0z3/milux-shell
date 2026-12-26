# SPDX-License-Identifier: GPL-3.0-or-later
# MiLux: toolkit defaults for ordinary Linux apps on the MiLux shell (sway, touch)
# Qt 5 apps: native Wayland (Qt 6 picks it by itself), X11 only as the fallback
[ -n "${QT_QPA_PLATFORM:-}" ] || export QT_QPA_PLATFORM="wayland;xcb"
# sway tiles the windows: no Qt client-side title bars
[ -n "${QT_WAYLAND_DISABLE_WINDOWDECORATION:-}" ] || export QT_WAYLAND_DISABLE_WINDOWDECORATION=1
# browser for scripts that read $BROWSER (Sxmo's init defaults it to firefox, which MiLux does not ship): Badwolf when
# Firefox is not installed
if [ -z "${BROWSER:-}" ] && ! command -v firefox >/dev/null 2>&1 && command -v badwolf >/dev/null 2>&1; then
	export BROWSER=badwolf
fi
