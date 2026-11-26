#!/bin/sh
# fpd-bridge-opts.sh: print the fpd-hid-bridge options for the display type
# config.txt was written for (pi-config-txt.sh's "micropanel-display-type"
# marker). Used when FPD_BRIDGE_OPTS is not set explicitly, by both the gadget
# (touch descriptor) and the daemon, so the two always agree.
#
# Sizes are the panels' active areas in mm (the host uses them for the touch
# screen's physical size only; coordinates are not affected).

type=$(sed -n 's/^# *micropanel-display-type: *//p' \
	/boot/firmware/micropanel-display.txt /boot/firmware/config.txt 2>/dev/null |
	head -n 1 | tr -d '[:space:]')

case "$type" in
14.6-fhd*) echo "--width-mm=323 --height-mm=182" ;;   # 14.6" 16:9
14.6-2k5*) echo "--width-mm=323 --height-mm=182" ;;
12.3-*)    echo "--width-mm=292 --height-mm=110" ;;   # 12.3" 8:3
*)         echo "" ;;                                 # bridge defaults
esac
