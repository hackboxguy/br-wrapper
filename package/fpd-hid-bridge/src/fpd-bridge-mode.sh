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
# One switch at a time (the web page and the Stream Deck key can both start one). In /run, not
# /tmp: no sticky-directory rules for root there.
LOCK=${FPD_MODE_LOCK:-/run/fpd-bridge-mode.lock}
USB_UNITS="fpd-usb-bridge.service fpd-hid-bridge.service"

# FPD_SERVICE_PORT: 1 (default, the owner's decision of 2026-11-27) = offer the service profile
# (control + network, no touch) in Pi mode; 0 = no gadget in Pi mode.
service_port() {
	v=1
	for f in /etc/default/fpd-hid-bridge /var/lib/micropanel/fpd-hid-bridge.conf; do
		[ -r "$f" ] || continue
		x=$(sed -n 's/^[[:space:]]*FPD_SERVICE_PORT=["'"'"']*\([01]\).*/\1/p' "$f" | tail -n 1)
		[ -n "$x" ] && v=$x
	done
	echo "$v"
}

usb_wanted() { [ "$(get_mode)" = external ] || [ "$(service_port)" = 1 ]; }

profile() {
	if [ "$(get_mode)" = external ]; then echo pc-source
	elif [ "$(service_port)" = 1 ]; then echo service
	else echo none; fi
}

get_mode() {
	m=$(cat "$STATE" 2>/dev/null | tr -d '[:space:]')
	case "$m" in
	external) echo external ;;
	*) echo pi ;;
	esac
}

LAUNCHER=qt-demo-launcher.service

# Stop the launcher for external mode and leave it inactive, not failed. Qt 5's linuxfb VT handler
# catches SIGTERM and ends the process with _exit(1) (qfbvthandler.cpp, handleInt), so this stop
# always ends with "Result: exit-code", status 1. Clear only that case, and only for a launcher
# this stop took down from active: a launcher that had already failed (a crash, a start-limit hit)
# keeps its failed state. SuccessExitStatus=1 in the unit would hide the launcher's own exit 1
# (bad arguments) too.
stop_launcher() {
	was=$(systemctl show -p ActiveState --value "$LAUNCHER" 2>/dev/null)
	systemctl stop "$LAUNCHER" 2>/dev/null
	[ "$was" = active ] || return 0
	if [ "$(systemctl show -p Result --value "$LAUNCHER" 2>/dev/null)" = exit-code ] &&
		[ "$(systemctl show -p ExecMainStatus --value "$LAUNCHER" 2>/dev/null)" = 1 ]; then
		systemctl reset-failed "$LAUNCHER" 2>/dev/null
	fi
	return 0
}

# The USB units come down first and up last: the profile follows the mode. For external the
# launcher stops before the gadget takes the touch device; for pi it starts after.
apply() {
	# shellcheck disable=SC2086
	systemctl stop fpd-hid-bridge.service fpd-usb-bridge.service 2>/dev/null
	case "$1" in
	external) stop_launcher ;;
	pi) systemctl start qt-demo-launcher.service ;;
	esac
	if usb_wanted; then
		# shellcheck disable=SC2086
		systemctl start $USB_UNITS
	fi
}

set_mode() {
	case "$1" in
	pi | external) ;;
	*) echo "usage: $0 set pi|external" >&2; exit 2 ;;
	esac
	exec 8>"$LOCK"
	if ! flock -w 60 8; then
		echo "fpd-bridge-mode: another switch is still running" >&2
		exit 1
	fi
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
usb-wanted) usb_wanted ;;
profile) profile ;;
*) echo "usage: $0 get|set pi|external|toggle|is-pi|is-external|usb-wanted|profile" >&2; exit 2 ;;
esac
