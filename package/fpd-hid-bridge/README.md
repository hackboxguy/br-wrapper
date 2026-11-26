# fpd-hid-bridge

Lets an external PC drive the remote display behind the 983HH board while the
Pi4 keeps owning the I²C side. The PC's DP output goes into the 983's DP input
(the Pi's HDMI stays disconnected). The Pi4's USB-C port, connected to the PC,
becomes a USB HID device with two interfaces:

| Interface | Pi node | PC sees | Carries |
| --- | --- | --- | --- |
| 0 | `/dev/hidg0` | a touch screen (`hid-multitouch`, `/dev/input/eventN`) | the himax touches, up to 10 contacts, coordinates as the panel reports them |
| 1 | `/dev/hidg1` | `/dev/hidrawN` (vendor page `0xFF00`) | JSON commands: the bridge's own and als-dimmer's |

No driver is needed on the PC. USB ID `1d6b:0104` (Linux Foundation
multifunction composite gadget): an internal proof of concept, not a product
ID. The Pi is powered from the 983HH board's 40-pin header, so the gadget
reports itself self-powered.

## Video-source mode

`fpd-bridge-mode.sh` chooses who feeds the display:

| Mode | Video | qt-demo-launcher | USB-C gadget, bridge |
| --- | --- | --- | --- |
| `pi` (default) | the Pi's HDMI | runs | off |
| `external` | a PC's DP output | does not start | on |

```sh
fpd-bridge-mode.sh get
fpd-bridge-mode.sh set external     # switches now, and at every boot after
fpd-bridge-mode.sh set pi
fpd-bridge-mode.sh toggle
```

The mode is stored in `/var/lib/micropanel/video-source` (data partition: it
survives reboots and A/B updates). With no file the mode is `pi`, so an image
or a device that never used this behaves exactly as before. Nothing in
`config.txt` changes: the dwc2 controller is put in peripheral mode at runtime
(`dtoverlay dwc2 dr_mode=peripheral`) by `fpd-usb-gadget.sh up`, and only in
`external` mode. The display type, the hh983 configuration and the RH850's
init are the same in both modes.

Units: `fpd-usb-bridge.service` (the gadget, oneshot) and
`fpd-hid-bridge.service` (the daemon); both have
`ExecCondition=fpd-bridge-mode.sh is-external`. `qt-demo-launcher.service`
gets the drop-in `qt-demo-launcher-video-source.conf`
(`ExecCondition=... is-pi`), because in `external` mode the bridge takes the
touch device exclusively (`EVIOCGRAB`).

## Control channel

64-byte reports in both directions: `[0]` channel, `[1]` sequence, `[2]`
flags (bit 0 first fragment, bit 1 last), `[3]` payload length, `[4..63]`
payload. A message is the payloads from first to last; the reply carries the
request's channel and sequence.

- **Channel 0, bridge commands** (JSON, `{"command": ...}`):
  - `get_info`: bridge version, display type, touch ranges, 983 silicon,
    display-MCU (`0x66`) and 983-MCU (`0x67`) firmware versions
  - `link_status`: the hh983 driver's counters (DP kicks, link losses, bus
    resets)
  - `panel_power` with optional `"on": 0|1`: display MCU `0x0200`, returns
    `0x0100`
- **Channel 1, als-dimmer**: the message is sent unchanged to als-dimmer's
  unix socket (`/tmp/als-dimmer.sock`) and its one-line reply comes back, so
  every als-dimmer command works (`get_status`, `set_brightness`,
  `adjust_brightness`, `set_mode`, local dimming, privacy, ...).

The bridge's I²C access is limited to the display MCU (`0x66`) and the 983HH
MCU (`0x67`); the serializer, deserializer and touch controller stay with
their kernel drivers.

## Options

`FPD_BRIDGE_OPTS` in `/etc/default/fpd-hid-bridge` or
`/var/lib/micropanel/fpd-hid-bridge.conf` (persistent) overrides the
per-display defaults from `fpd-bridge-opts.sh` (active area in mm). The same
options build the touch descriptor and run the daemon. `--swap-xy`,
`--invert-x`, `--invert-y` rotate the touch; `FPD_GADGET_NCM=1` adds a CDC-NCM
network link for development. The gadget must be rebuilt after a change:
`fpd-bridge-mode.sh set pi; fpd-bridge-mode.sh set external`.

## PC side

`share/fpd-hid-bridge/fpd-ctl` (Python 3, no dependencies) and
`70-fpd-hid-bridge.rules` (access to the control node without sudo):

```sh
sudo cp 70-fpd-hid-bridge.rules /etc/udev/rules.d/ && sudo udevadm control --reload && sudo udevadm trigger
fpd-ctl info
fpd-ctl brightness 40        # also: brightness, brightness +10, mode auto|manual, status
fpd-ctl power off            # panel power through the display MCU
fpd-ctl als '{"version":"1.0","command":"get_config"}'
```

The PC needs the panel's timing. With a 983 whose EDID matches the panel it
picks it by itself; until then set it by hand (14.6" FHD, `dip2.bin` timing):

```sh
xrandr --newmode 1920x1080_hh983 136.53 1920 1955 1990 2028 1080 1112 1114 1122 -hsync -vsync
xrandr --addmode DP-2 1920x1080_hh983 && xrandr --output DP-2 --mode 1920x1080_hh983
```
