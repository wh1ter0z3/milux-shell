# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# home.jq: the Home key's sway command from one `swaymsg -t get_tree` (milux-navkeys, mocha_home.sh), so a tap
# costs one swaymsg + one jq + one swaymsg instead of up to a dozen jq runs. Prints:
#   "fullscreen disable"     when the focused window is fullscreen
#   "workspace number N"     the first empty workspace (1..9, else 10), when the current one has windows
#   ""                       already home (the current workspace is empty)
[.. | objects | select(.type? == "workspace" and (.num // -1) >= 1)] as $ws
| def busy: [.. | objects | select(.pid?)] | length > 0;
if any(.. | objects; .focused? == true and .fullscreen_mode? == 1) then "fullscreen disable"
else ([$ws[] | select(any(.. | objects; .focused? == true))] | first) as $cur
	| if $cur == null or ($cur | busy | not) then ""
	else [$ws[] | select(busy) | .num] as $b
		| "workspace number \(first(range(1; 10) | select(. as $n | $b | any(. == $n) | not)) // 10)"
	end
end
