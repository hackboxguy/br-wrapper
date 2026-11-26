#!/bin/sh
# fpd-bridge-mode.sh: choose who feeds the 983's DP input.
#
#   pi        (default) the Pi's HDMI, through the HDMI-to-DP adapter; the Pi
#             runs its own UI (qt-demo-launcher) on the remote display
#   external  a PC's DP output; the Pi runs no UI and turns its USB-C port into
#             a USB HID bridge: the remote display's touch and control go to
#             the PC (fpd-usb-bridge + fpd-hid-bridge services)
#
#   fpd-bridge-mode.sh get                 print the mode
#   fpd-bridge-mode.sh set pi|external     store it and switch now
#   fpd-bridge-mode.sh toggle              switch to the other mode
#   fpd-bridge-mode.sh is-pi|is-external   exit 0 when the mode matches
#                                          (systemd ExecCondition)
#
# The mode lives on the persistent data partition, so it survives reboots and
# A/B updates. A missing or unreadable file means "pi": an image that never
# had this setting behaves exactly as before.
set -u

STATE=${FPD_VIDEO_SOURCE_FILE:-/var/lib/micropanel/video-source}

get_mode() {
	m=$(cat "$STATE" 2>/dev/null | tr -d '[:space:]')
	case "$m" in
	external) echo external ;;
	*) echo pi ;;
	esac
}

apply() {
	case "$1" in
	external)
		systemctl stop qt-demo-launcher.service 2>/dev/null
		systemctl start fpd-usb-bridge.service fpd-hid-bridge.service
		;;
	pi)
		systemctl stop fpd-hid-bridge.service fpd-usb-bridge.service 2>/dev/null
		systemctl start qt-demo-launcher.service
		;;
	esac
}

set_mode() {
	case "$1" in
	pi | external) ;;
	*) echo "usage: $0 set pi|external" >&2; exit 2 ;;
	esac
	mkdir -p "$(dirname "$STATE")"
	tmp="$STATE.tmp.$$"
	echo "$1" >"$tmp" && sync "$tmp" 2>/dev/null; mv -f "$tmp" "$STATE"
	sync "$(dirname "$STATE")" 2>/dev/null
	apply "$1"
	echo "$1"
}

case "${1:-get}" in
get) get_mode ;;
set) set_mode "${2:-}" ;;
toggle)
	if [ "$(get_mode)" = external ]; then set_mode pi; else set_mode external; fi
	;;
is-pi) [ "$(get_mode)" = pi ] ;;
is-external) [ "$(get_mode)" = external ] ;;
*) echo "usage: $0 get|set pi|external|toggle|is-pi|is-external" >&2; exit 2 ;;
esac
