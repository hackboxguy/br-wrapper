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

The contract, with every field and error, is `docs/hid-control-protocol.md`. In short:

- **Channel 0, bridge commands** (JSON, `{"command": ...}`), backed by display-hub:
  - `get_info`: bridge version, display type, touch ranges, the 983 silicon, display-MCU and
    983-MCU firmware versions (from hub `display.get_info`), plus profile, USB ids, the USB
    link's addresses, the web page's URL, the hub's state and the data's age. Always succeeds.
  - `link_status`: the hh983 driver's counters (hub `link.get_status`, sysfs without the hub)
  - `panel_power` with optional `"on": 0|1`: hub `panel.get_power` / `panel.set_power`
- **Channel 1, als-dimmer**: the message goes unchanged to als-dimmer's unix socket
  (`/tmp/als-dimmer.sock`) and its one-line reply comes back, so every als-dimmer command works.
  Writes are limited to 10 per second, `get_ld_status` to one real call per 2 s.
- **Channel 2, display-hub**: hub protocol v1 requests under the bridge's allowlist (no `fpga.*`,
  `ioc.*`, `reg.*`, `hub.get_trace`, `hub.subscribe`), with the bridge's own ids towards the hub.
  Since 0.3.0 also `ld_controls.get` / `.set` / `.restore`: LD, PC and alpha for a host HAL, over
  display-hub's one record, with `client` forced to `"usb"`; and a restore after a panel power-on
  the bridge made (`docs/hid-control-protocol.md` §11).
- **Channel 3, events**: `{"subscribe":[...]}` for `brightness`, `mode`, `privacy`,
  `panel_power`, `device`, and since 0.3.0 `ld_controls` and `lux`; events arrive with `seq` 0. At start-up the bridge sends one unsolicited
  `bridge` / `started` event, so a host whose node stayed open across a bridge restart
  subscribes again (`fpd-ctl events` does).

**No I²C in the bridge (0.2.0).** The bridge opens no `/dev/i2c-*`: every display access is a
display-hub request, under the limits of the protocol's §7 (one bus request in flight, the 10 s
and 2 s floors, the rate limits, the 5 s back-off while the display bus is reserved). The old
`--i2c=PATH` option is accepted and ignored with a warning, for one release.

### Compatibility: an image without display-hub

0.1.0 read the firmware versions and panel power itself over I²C. 0.2.0 has no second I²C path,
so on an image without display-hub (or while it is stopped):
- `get_info` still succeeds, with `display_mcu`, `ser_mcu` and `serializer` `null` and `hub`
  `"down"` (or the last cached values with their `age_s`);
- `link_status` reads sysfs directly and is unaffected;
- `panel_power` answers `{"status":"error","code":"hub_down"}`;
- channel 2 answers `{"code":"internal","reason":"hub_down"}`; channel 1 and the als-dimmer
  events do not need the hub.

Images built from the misc-tools hooks include display-hub. The bridge connects by itself when
display-hub starts later (one attempt per 2 s, one log line per change).

## Threads (0.2.0)

Touch must never wait for a control request: the als-dimmer tunnel alone can take 2 s, and a
hub call 2.5 s (`docs/hid-control-protocol.md` §7.1). So the bridge has two threads.
- **The main thread** runs the touch loop: evdev in, touch hidg out, `poll` with a 1 s timeout. It
  is the same loop as 0.1.0.
- **The control thread** (`src/control.c`) owns the control hidg node, the display-hub and
  als-dimmer sockets, the caches and limits, and the event polls. Only it uses cJSON
  (`third_party/cjson`, MIT).

Rules, checked in review:
1. **The control thread never touches the touch fds or the evdev device.** It reads only the touch
   geometry (slots, ranges), which the main thread writes once before starting it.
2. **No shared lock at all,** so the main thread can never block on something the control thread
   holds.
3. **Every blocking call in the control thread has a timeout:** `poll` 1 s, a reply fragment 1 s,
   als-dimmer 2 s, display-hub 2.5 s. The thread handles one host request at a time; events that
   come up meanwhile wait in its queue (32) and go out after the reply, each as a whole message.
   An event the host does not read within 1 s drops the subscriptions (the host's tool exited
   without unsubscribing); the host subscribes again after it reopens.
4. **SIGTERM** sets a flag that both threads check at least once a second. The main thread then
   joins the control thread, which finishes the request in flight (at most 3 s) and exits.
5. **A hidg read or write that fails with ENODEV or EPIPE**, or end of file (the gadget was
   removed under the daemon), makes the bridge exit 1, and `Restart=on-failure` starts it on the
   new gadget.
   - **ESHUTDOWN is a host reset** of the link (the host re-enumerating, e.g. while it boots: the
     NUC's boot resets it twice). While the gadget stays bound (its `UDC` set, the same node), the
     bridge waits until the UDC's `state` is `configured` again, reopens the node and carries on.
     The control side drops its subscriptions, because the host's tools lost their nodes.
   - One reset makes f_hid fail a burst of reads (its aborted requests; about 10 when the NUC
     de-authorized the device, and the UDC state stays `configured` meanwhile). ESHUTDOWNs with no
     report through in between count as one reset. "link back" is logged at the first report
     that goes through.
   - There is no time limit (an unplugged host may come back), and stop is seen within 200 ms.
   - It exits 1 as before when the gadget is gone, after 10 host resets within 30 s, or with no
     report through for about 60 s of ESHUTDOWNs, so a host
     that keeps resetting cannot run into systemd's start limit. A restart after each reset
     could, and then nothing brought control back.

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

## Tests

`tests/run.sh` builds the bridge three times (normal, ThreadSanitizer, and AddressSanitizer +
UndefinedBehaviorSanitizer) and runs every `tests/test_*.py` against each binary, on any Linux
host. `tests/test_desc.py` builds the touch descriptor for 1-10 slots (`--test-touch`, no device
needed) and checks that it parses and that its input report is exactly the report the bridge
writes. `tests/test_control.py`: the bridge runs with
`--no-touch --hidg-ctrl-fd=N` on one end of a `SOCK_SEQPACKET` socketpair (64-byte packets, like
hidg) against fake display-hub and als-dimmer sockets. An `LD_PRELOAD` shim (`tests/openlog.c`)
records every path the bridge opens and every unix socket it connects to; every test fails if a
`/dev/i2c*` path appears, or if ThreadSanitizer reports anything.

`tests/test_mode.py` runs `src/fpd-bridge-mode.sh` against a fake `systemctl` (no build needed:
`python3 -m unittest discover -s tests -p test_mode.py`); `run.sh` runs it too.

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
fpd-ctl power off            # panel power (display MCU, through display-hub)
fpd-ctl als '{"version":"1.0","command":"get_config"}'
fpd-ctl hub thermal.read     # display-hub commands the bridge allows (channel 2)
fpd-ctl events               # brightness / mode / privacy / panel_power / device, until Ctrl-C
fpd-ctl web                  # the settings page on the USB link, e.g. http://10.83.83.1/
```

The PC needs the panel's timing. With a 983 whose EDID matches the panel it
picks it by itself; until then set it by hand (14.6" FHD, `dip2.bin` timing):

```sh
xrandr --newmode 1920x1080_hh983 136.53 1920 1955 1990 2028 1080 1112 1114 1122 -hsync -vsync
xrandr --addmode DP-2 1920x1080_hh983 && xrandr --output DP-2 --mode 1920x1080_hh983
```
