#!/bin/sh
# fpd-usb-gadget.sh: create / remove the Pi4 USB-C gadget for the remote-display
# (PC-source) setup: HID touch screen + HID control channel + a CDC-NCM network
# link (the Pi is 10.83.83.1/30 on usb0; fpd-usb-dhcp.service hands the host
# 10.83.83.2, with no gateway and no DNS).
#
#   fpd-usb-gadget.sh up            build the gadget in configfs and bind it
#   fpd-usb-gadget.sh down          unbind and remove it
#   fpd-usb-gadget.sh status
#   fpd-usb-gadget.sh ncm-enabled   exit 0 when the network function is configured
#
# Settings (all optional), read from /etc/default/fpd-hid-bridge and then from
# /var/lib/micropanel/fpd-hid-bridge.conf (persistent, wins):
#   FPD_GADGET_NCM=0     no CDC-NCM network function (default 1)
#   FPD_BRIDGE_OPTS=...  extra fpd-hid-bridge options (--swap-xy, --width-mm=...);
#                        used for the touch descriptor here and by the daemon,
#                        so descriptor and reports always agree
#
# The USB-C port needs the dwc2 controller in peripheral mode. It is not in
# config.txt (so the Pi-source setup is untouched); "up" applies the dwc2
# overlay at runtime when no UDC exists yet.
set -eu

G=/sys/kernel/config/usb_gadget/fpdhid
HERE=$(dirname "$(readlink -f "$0")")
BRIDGE=${FPD_BRIDGE_BIN:-$HERE/fpd-hid-bridge}
for f in /etc/default/fpd-hid-bridge /var/lib/micropanel/fpd-hid-bridge.conf; do
	# shellcheck disable=SC1090
	[ -r "$f" ] && . "$f"
done
FPD_GADGET_NCM=${FPD_GADGET_NCM:-1}
NCM_IF=usb0
NCM_ADDR=10.83.83.1/30
FPD_BRIDGE_OPTS=${FPD_BRIDGE_OPTS:-$("$HERE/fpd-bridge-opts.sh" 2>/dev/null || true)}

# Linux Foundation "Multifunction Composite Gadget": internal proof of concept
# only, not for a product.
VID=0x1d6b
PID=0x0104

serial() {
	s=$(sed -n 's/^Serial[[:space:]]*: *//p' /proc/cpuinfo 2>/dev/null)
	echo "${s:-0000000000000000}"
}

wait_for() {
	# $1 = seconds, rest = command; the himax driver comes up ~15 s into boot
	n=$1
	shift
	while [ "$n" -gt 0 ]; do
		"$@" >/dev/null 2>&1 && return 0
		sleep 1
		n=$((n - 1))
	done
	return 1
}

have_udc() { [ -n "$(ls /sys/class/udc 2>/dev/null)" ]; }

# Fixed MACs from the Pi serial, so the host keeps one connection profile:
# both locally administered (02:/06:), the same 5 bytes after the first.
mac() {
	h=$(serial | sha1sum | cut -c1-10)
	echo "$1:$(echo "$h" | sed 's/../&:/g; s/:$//')"
}

have_ncm_if() { [ -d "/sys/class/net/$NCM_IF" ]; }

up() {
	modprobe libcomposite
	[ -d /sys/kernel/config/usb_gadget ] || mount -t configfs none /sys/kernel/config
	if [ -d "$G" ]; then
		echo "fpd-usb-gadget: already up"
		return 0
	fi
	if ! have_udc; then
		dtoverlay dwc2 dr_mode=peripheral
		wait_for 5 have_udc || {
			echo "fpd-usb-gadget: no UDC after applying the dwc2 overlay" >&2
			exit 1
		}
	fi
	udc=$(ls /sys/class/udc | head -n 1)
	# shellcheck disable=SC2086
	wait_for 60 "$BRIDGE" $FPD_BRIDGE_OPTS --print-touch-len || {
		echo "fpd-usb-gadget: touch device not found" >&2
		exit 1
	}

	mkdir -p "$G"
	echo $VID >"$G/idVendor"
	echo $PID >"$G/idProduct"
	echo 0x0100 >"$G/bcdDevice"
	echo 0x0200 >"$G/bcdUSB"
	mkdir -p "$G/strings/0x409"
	echo "FPD-Link remote display POC" >"$G/strings/0x409/manufacturer"
	echo "FPD Remote Display Touch + Control" >"$G/strings/0x409/product"
	serial >"$G/strings/0x409/serialnumber"

	mkdir -p "$G/configs/c.1/strings/0x409"
	echo "touch+control" >"$G/configs/c.1/strings/0x409/configuration"
	echo 0xC0 >"$G/configs/c.1/bmAttributes"   # self powered (40-pin header)
	echo 2 >"$G/configs/c.1/MaxPower"

	# interface 0 / hidg0: touch screen (input only)
	f="$G/functions/hid.touch"
	mkdir -p "$f"
	echo 0 >"$f/protocol"
	echo 0 >"$f/subclass"
	echo 64 >"$f/report_length"
	[ -e "$f/no_out_endpoint" ] && echo 1 >"$f/no_out_endpoint"
	# shellcheck disable=SC2086
	"$BRIDGE" $FPD_BRIDGE_OPTS --print-touch-desc >"$f/report_desc"
	ln -s "$f" "$G/configs/c.1/"

	# interface 1 / hidg1: control channel (64-byte in/out); fpd-ctl finds it
	# by interface number
	f="$G/functions/hid.ctrl"
	mkdir -p "$f"
	echo 0 >"$f/protocol"
	echo 0 >"$f/subclass"
	echo 64 >"$f/report_length"
	"$BRIDGE" --print-ctrl-desc >"$f/report_desc"
	ln -s "$f" "$G/configs/c.1/"

	# interface 2 (+ data): CDC-NCM network link, after the HID interfaces so
	# their numbers stay as in 0.1.0. A missing ncm function (kernel without
	# usb_f_ncm) is logged; touch and control still come up.
	ncm=0
	if [ "$FPD_GADGET_NCM" = 1 ]; then
		f="$G/functions/ncm.usb0"
		if mkdir -p "$f" 2>/dev/null; then
			mac 02 >"$f/dev_addr"
			mac 06 >"$f/host_addr"
			ln -s "$f" "$G/configs/c.1/"
			ncm=1
		else
			echo "fpd-usb-gadget: no ncm function in this kernel; no network link" >&2
		fi
	fi

	echo "$udc" >"$G/UDC"

	# The network link must never stop touch and control coming up: a usb0
	# that does not appear is logged and left alone.
	if [ "$ncm" = 1 ]; then
		if wait_for 5 have_ncm_if; then
			{ ip addr replace "$NCM_ADDR" dev "$NCM_IF" && ip link set "$NCM_IF" up; } ||
				echo "fpd-usb-gadget: could not configure $NCM_IF" >&2
		else
			echo "fpd-usb-gadget: $NCM_IF did not appear; no network link" >&2
		fi
	fi
	echo "fpd-usb-gadget: up on $udc (ncm=$ncm, opts: ${FPD_BRIDGE_OPTS:-none})"
}

down() {
	[ -d "$G" ] || return 0
	echo "" >"$G/UDC" 2>/dev/null || true
	for l in "$G"/configs/c.1/*; do
		[ -L "$l" ] && rm "$l"
	done
	rmdir "$G"/configs/c.1/strings/0x409 2>/dev/null || true
	rmdir "$G"/configs/c.1 2>/dev/null || true
	for f in "$G"/functions/*; do
		[ -d "$f" ] && rmdir "$f"
	done
	rmdir "$G"/strings/0x409 2>/dev/null || true
	rmdir "$G"
	echo "fpd-usb-gadget: down"
}

case "${1:-}" in
up) up ;;
down) down ;;
run-bridge)
	# the daemon, with the options the descriptor was built from
	shift
	# shellcheck disable=SC2086
	exec "$BRIDGE" $FPD_BRIDGE_OPTS "$@"
	;;
status)
	if [ -d "$G" ]; then
		echo "gadget: present, UDC=$(cat "$G/UDC")"
		for s in /sys/class/udc/*/state; do echo "udc state: $(cat "$s")"; done
		if have_ncm_if; then
			echo "network: $(ip -br addr show dev "$NCM_IF" 2>/dev/null)"
		else
			echo "network: no $NCM_IF"
		fi
	else
		echo "gadget: absent"
	fi
	;;
ncm-enabled) [ "$FPD_GADGET_NCM" = 1 ] ;;
*) echo "usage: $0 up|down|status|ncm-enabled|run-bridge [bridge options]" >&2; exit 2 ;;
esac
