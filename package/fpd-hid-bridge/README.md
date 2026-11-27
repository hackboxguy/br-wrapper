# fpd-hid-bridge

The Pi4's USB-C port becomes a USB device for the computer plugged into it. The Pi keeps owning
the I²C side of the 983HH remote display. The Pi is powered from the 983HH board's 40-pin header,
so the gadget reports itself self-powered.

There are two profiles, chosen by the video-source mode (below):

| Interface | Pi node | Host sees | `pc-source` | `service` |
| --- | --- | --- | --- | --- |
| 0 | `/dev/hidgN` | `/dev/hidrawN`, vendor page `0xFF00` | the control channel (JSON) | the same |
| 1-2 | `usb0` | a CDC-NCM network link: Pi `10.83.83.1/30`, host `10.83.83.2` (DHCP, no gateway, no DNS) | yes | yes |
| 3 | `/dev/hidgM` | a touch screen (`hid-multitouch`) | the himax touches, up to 10 contacts | **absent** |

- **`pc-source`:** an external PC feeds the 983's DP input and gets touch, control and the network
  link (the web UI at `http://10.83.83.1/`).
- **`service`:** the Pi is the video source and a service laptop gets control and the network link.
  The Pi's own apps keep the touch.
- **Identity:** `1d6b:0104` (Linux Foundation multifunction composite gadget; an internal proof of
  concept, not a product ID). bcdDevice is 0x0200 `pc-source` or 0x0201 `service`, the serial is
  `<pi-serial>-pc` or `-svc`, and the product is `FPD Remote Display (<display type>, <profile>)`.
- **Interface numbers changed in 0.2.0** (0.1.0: touch 0, control 1). Hosts find the control
  interface by its report descriptor (`fpd-ctl` does), never by number. The wire protocol is in
  `docs/hid-control-protocol.md`.

## Video-source mode

`fpd-bridge-mode.sh` chooses who feeds the display:

| Mode | Video | qt-demo-launcher | USB-C gadget |
| --- | --- | --- | --- |
| `pi` (default) | the Pi's HDMI | runs, owns touch | the `service` profile (control + network, no touch); off with `FPD_SERVICE_PORT=0` |
| `external` | a PC's DP output | does not start | the `pc-source` profile |

```sh
fpd-bridge-mode.sh get              # pi | external
fpd-bridge-mode.sh set external     # switches now, and at every boot after
fpd-bridge-mode.sh set pi
fpd-bridge-mode.sh toggle
fpd-bridge-mode.sh profile          # pc-source | service | none
fpd-bridge-mode.sh usb-wanted       # exit 0 when the gadget should be up
```

- **Where the mode lives:** `/var/lib/micropanel/video-source` (data partition: it survives reboots
  and A/B updates). With no file the mode is `pi`. With `FPD_SERVICE_PORT=0` Pi mode behaves
  exactly as before this package (no gadget); the default `1` adds the `service` profile, so a
  laptop on the USB-C port reaches the web UI at http://10.83.83.1/.
- **One switch at a time:** `set` takes `/run/fpd-bridge-mode.lock` (flock, waits up to 60 s), so the
  web page and the Stream Deck key cannot interleave. It stops the USB units, writes the mode,
  stops or starts the launcher, and starts the USB units if `usb-wanted`.
- **Nothing in `config.txt` changes.** `fpd-usb-gadget.sh up` puts the dwc2 controller in
  peripheral mode at runtime.

**Units.** All four have `ExecCondition=fpd-bridge-mode.sh usb-wanted`. The last two are
`WantedBy=`/`BindsTo=` the gadget unit, so they come and go with it.

| Unit | What it is |
| --- | --- |
| `fpd-usb-bridge.service` | the gadget (oneshot) |
| `fpd-hid-bridge.service` | the daemon |
| `fpd-usb-dhcp.service` | dnsmasq on `usb0` only |
| `fpd-usb-firewall.service` | `fpd-usb0.nft` |

All four are ordered after `dip-switch-resolution.service`, so nothing starts during the RH850 cold
re-init. `qt-demo-launcher.service` gets the drop-in `qt-demo-launcher-video-source.conf`
(`ExecCondition=... is-pi`).

**The network link's firewall** (`fpd-usb0.nft`, table `inet fpd_usb0`, only `iifname "usb0"`):
- **Open:** ssh 22, the web UI 80, DHCP 67, ICMP/ICMPv6. Everything else from the host is refused.
- **Stateless, no connection tracking:** a TCP SYN without ACK is dropped, and so is other UDP.
  Replies to connections the Pi opened pass.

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

## Threads (0.2.0)

Touch must never wait for a control request: the als-dimmer tunnel alone can take 2 s, and a
hub call 2.5 s (`docs/hid-control-protocol.md` §7.1). So the bridge has two threads.
- **The main thread** runs the touch loop: evdev in, touch hidg out, `poll` with a 1 s timeout. It
  is the same loop as 0.1.0.
- **The control thread** owns the control hidg node and the backend sockets.

Rules, checked in review:
1. **The control thread never touches the touch fds or the evdev device.** It reads only the touch
   geometry (slots, ranges), which the main thread writes once before starting it.
2. **No shared lock at all,** so the main thread can never block on something the control thread
   holds.
3. **Every blocking call in the control thread has a timeout:** `poll` 1 s, a reply fragment 1 s,
   als-dimmer 2 s.
4. **SIGTERM** sets a flag that both threads check at least once a second. The main thread then
   joins the control thread, which finishes the request in flight (at most 3 s) and exits.
5. **A hidg read or write that fails with ENODEV, ESHUTDOWN or EPIPE** (the gadget was removed
   under the daemon) makes the bridge exit 1, and `Restart=on-failure` starts it on the new gadget.

A thread rather than a non-blocking state machine, because the backend calls are request/reply
code that is simplest and easiest to test written as blocking calls with timeouts.

## Options

`FPD_BRIDGE_OPTS` in `/etc/default/fpd-hid-bridge` or
`/var/lib/micropanel/fpd-hid-bridge.conf` (persistent) overrides the
per-display defaults from `fpd-bridge-opts.sh` (active area in mm). The same
options build the touch descriptor and run the daemon. `--swap-xy`,
`--invert-x`, `--invert-y` rotate the touch.
- `FPD_GADGET_NCM=0` drops the network link (default 1).
- `FPD_SERVICE_PORT=0` turns the `service` profile in Pi mode off (default 1, the owner's decision
  of 2026-11-27).

The gadget must be rebuilt after a change: run `fpd-bridge-mode.sh set` with the current mode
again.

## PC side

`share/fpd-hid-bridge/fpd-ctl` (Python 3, no dependencies) and `70-fpd-hid-bridge.rules`
(access without sudo).
- **The rule** matches every hidraw node of the gadget, whatever the interface numbering, so the
  touch interface's hidraw is readable by the seated user too. That's a POC trade-off.
- **fpd-ctl** finds the control node by its report descriptor, so it works with 0.1.0 and 0.2.0
  bridges.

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
