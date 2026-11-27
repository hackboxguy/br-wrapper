# fpd-hid-bridge phase 2: USB network link, gadget profiles, HID changes

| | |
|---|---|
| Status | Draft for review |
| Date | 2026-11-27 |
| Builds on | fpd-hid-bridge 0.1.0 (`README.md`): USB-C HID gadget for an external PC source |
| Depends on | display-hub phase 1 (`display-hub/docs/protocol.md` v1) for part C only |
| Companion plan | `display-hub-web/docs/webui-plan.md`: the web UI served over this link |
| Test rigs | 14.6" FHD + NUC (Linux Mint 21.2; `192.168.1.196` / `192.168.1.216`); 12.3" NQ5 (`192.168.1.169`); a service laptop |

---

## 1. Goals

1. **USB network link (NCM).** The host gets `10.83.83.2` from the Pi, and the Pi is `10.83.83.1`
   (`fpd-display.local`). There is no gateway and no DNS, so the host never routes through the Pi.
2. **Two gadget profiles, chosen by the video-source mode.** No extra switch or Stream Deck key is
   needed.

   | Video source (`fpd-bridge-mode.sh`) | Profile | USB functions | Use |
   |---|---|---|---|
   | `external` (PC → 983 DP) | `pc-source` | HID touch + HID control + NCM | PC: touch, `fpd-ctl`, web UI |
   | `pi` (Pi HDMI → 983) | `service` | HID control + NCM, **no touch** | service laptop: web UI, `fpd-ctl` |

   In `service`, touch stays with the Pi's own apps. The bridge never opens or grabs the touch
   device, and the host sees no touchscreen.
3. **HID control channel on display-hub.** The bridge's own I²C code moves to the hub. A hub
   passthrough channel and change events are added, so an Android/AAOS vendor HAL has what it needs.
4. **Host support:**
   - stable USB identity
   - `fpd-ctl` that finds the control interface by usage, not by interface number
   - a NUC installer
   - a Windows check
   - an option for Android to see the link as `eth0`
5. **No regression.**
   - Pi mode with nothing plugged in keeps the Qt launcher's touch, the Stream Deck and als-dimmer
     unchanged.
   - Boot is not delayed.
   - External mode keeps today's touch behaviour: Pi frames = host frames, no drops.

## 2. Current state (0.1.0)

- **`fpd-usb-gadget.sh up`:**
  - builds configfs gadget `fpdhid` (1d6b:0104, bcdDevice 0x0100), with `hid.touch` as interface 0
    and `hid.ctrl` as interface 1
  - optional `ncm.usb0` when `FPD_GADGET_NCM=1`; this was never tested and nothing configures `usb0`
  - applies `dtoverlay dwc2 dr_mode=peripheral` when no UDC exists
- **Both units have `ExecCondition=... is-external`.** In Pi mode nothing USB-side runs.
- **`fpd-hid-bridge`:**
  - touch from evdev `himax-touchscreen` with EVIOCGRAB
  - control channel 0 = bridge commands (`get_info`, `link_status`, `panel_power`), which do their
    own I²C to 0x66/0x67
  - channel 1 = als-dimmer passthrough
- **`host/fpd-ctl`** finds the hidraw node by VID/PID and interface `1.1`.

## 3. Part A: gadget profiles and the network link

### A1. Profiles in `fpd-usb-gadget.sh`

- **`up [--profile=pc-source|service]`.** The default profile comes from the mode:
  `is-external` → `pc-source`, otherwise `service`.
- **Interface order is the same in both profiles:** interface 0 = HID control, interface 1 = NCM
  (with its IAD), and `pc-source` only adds interface 2 = HID touch.
  - The control interface keeps one number on every host.
  - This changes 0.1.0's numbering (touch was 0, control 1), which is why `fpd-ctl` moves to
    usage-based lookup (D2).
- **USB identity per profile:**
  - VID:PID stays 1d6b:0104 for the internal POC.
  - The product string names the profile and display type, for example
    `FPD Remote Display (14.6-fhd, pc-source)`.
  - The serial is `<pi-serial>-pc` or `<pi-serial>-svc`, and bcdDevice is 0x0200 or 0x0201.
  - Windows keys its device instance on the serial, so the two descriptor sets never share a cached
    instance.
- **Knobs** (`/etc/default/fpd-hid-bridge`, `/var/lib/micropanel/fpd-hid-bridge.conf`):
  - `FPD_GADGET_NCM=1` is now the default. `0` drops NCM in both profiles.
  - `FPD_SERVICE_PORT=1` (default). `0` = no gadget at all in Pi mode, the 0.1.0 behaviour.
  - `FPD_NCM_HOST_MAC_GLOBAL=0` (default). `1` = Android naming (A4).
- **Fixed MACs**, derived from the Pi serial, so the host keeps one connection profile:
  - `dev_addr` = `02:` + 5 bytes of hash(serial) (locally administered)
  - `host_addr` = `06:` + the same (locally administered)

### A2. Pi-side network (`usb0`)

- **NetworkManager must ignore `usb0`:** `/etc/NetworkManager/conf.d/90-fpd-usb0.conf` with
  `[keyfile] unmanaged-devices=interface-name:usb0`.
- **`fpd-usb-gadget.sh up` (NCM part):** wait up to 5 s for `usb0`, then
  `ip addr replace 10.83.83.1/30 dev usb0`, then `ip link set usb0 up`.
- **New unit `fpd-usb-dhcp.service`** (`BindsTo=fpd-usb-bridge.service`). It runs dnsmasq from
  `dnsmasq-base`, which is already in the image at `/usr/sbin/dnsmasq`:
  ```
  dnsmasq --keep-in-foreground --conf-file=/dev/null --interface=usb0 --bind-interfaces
          --except-interface=lo --port=0 --dhcp-authoritative --leasefile-ro
          --dhcp-range=10.83.83.2,10.83.83.2,255.255.255.252,10m
          --dhcp-option=option:router --dhcp-option=option:dns-server
  ```
  - `--port=0` disables DNS. The empty `router` and `dns-server` options mean no gateway and no DNS
    are offered.
  - The subnet is /30, with one host.
- **mDNS:** `fpd-usb-mdns.service` runs `avahi-publish -a -R fpd-display.local 10.83.83.1`.
  `avahi-utils` is already in the image.
  - Side effect: the Pi's LAN also hears this name, pointing at an unreachable address. That is
    harmless.
  - The IP is the primary way in and the name is a convenience.
- **Firewall:** optional, and not in the first cut. The image has no nft or iptables binary.
  - If wanted, add `nftables` to the runtime deps with a `usb0` input policy: allow 22, 80,
    67/udp (DHCP) and 5353/udp (mDNS); drop the rest.
  - als-dimmer's TCP 9000 already binds 127.0.0.1.

### A3. systemd changes

| Unit | 0.1.0 | Phase 2 |
|---|---|---|
| `fpd-usb-bridge.service` | `ExecCondition=is-external` | `ExecCondition=fpd-bridge-mode.sh usb-wanted`: true in external mode, and in Pi mode unless `FPD_SERVICE_PORT=0`. `ExecStart=fpd-usb-gadget.sh up` (profile from the mode) |
| `fpd-hid-bridge.service` | `ExecCondition=is-external` | `ExecCondition=usb-wanted`. Runs `run-bridge`, which passes `--no-touch` in `service` |
| `fpd-usb-dhcp.service`, `fpd-usb-mdns.service` | — | new. `BindsTo=`/`After=fpd-usb-bridge.service`, `ExecCondition` = NCM enabled |
| qt-demo-launcher drop-in | `ExecCondition=is-pi` | unchanged |

- **`fpd-bridge-mode.sh set pi|external`** now stops the USB units, switches the mode, and starts
  them again. The host sees the device go away and come back with the other profile, in about 2-3 s.
  - The order stays: external → stop the launcher first; pi → start the launcher last.
- **Boot must not wait on USB.** The units stay `WantedBy=multi-user.target` with no `Before=` on
  anything user-facing. The 60 s touch wait in `up` applies only to `pc-source`.

### A4. Android naming option

- Android's EthernetService manages only interfaces matching `eth\d` by default.
- The host's `cdc_ncm` names the interface `usb0` when the gadget's `host_addr` is locally
  administered and the driver marks the link point-to-point.
- `FPD_NCM_HOST_MAC_GLOBAL=1` sets a non-locally-administered `host_addr` (first octet with bit 1
  clear, for example `00:1A:83:` + 3 bytes of hash(serial)) so the host names it `eth0`.
- **Internal POC only:** the OUI is not ours. Test it on the Qualcomm board, and note the result
  here. Some vendor kernels differ.

## 4. Part B: fpd-hid-bridge changes (without the hub)

- **B1. `--no-touch`:** no evdev open and no `/dev/hidg` touch node. Only the control interface is
  served. `run-bridge` passes it in `service`.
- **B2. Version 0.2.0.** `get_info` gains:
  - `profile`
  - `usb` (serial, product)
  - `net` (`usb0` address, whether a lease was handed out)
  - `web_url` (`http://10.83.83.1/` when display-hub-web is active)

  These are new fields only. Clients ignore unknown fields.

## 5. Part C: control channel on display-hub

**Channels (64-byte reports, framing unchanged):**

| Ch | 0.1.0 | Phase 2 |
|---|---|---|
| 0 | bridge commands with the bridge's own I²C | bridge commands, **backed by display-hub**: the reply shapes of `get_info`, `link_status` and `panel_power` stay compatible. The bridge no longer opens `/dev/i2c-1` |
| 1 | als-dimmer passthrough | unchanged |
| 2 | — | **display-hub passthrough:** a hub protocol v1 request line in, the reply line out. The hub's own rules apply: no engineering access unless the hub enables it, and the bridge adds an allowlist of `hub.*`, `display.*`, `link.*`, `panel.*`, the `*.get` / `*.read` semantic reads, and later the semantic writes when the hub owns them |
| 3 | — | **events (host → bridge: subscribe; bridge → host: unsolicited reports)** |

**C1. Events (channel 3):**

- The host sends `{"subscribe":["brightness","mode","panel_power","privacy","device"]}`.
- The bridge then sends unsolicited reports with `seq` = 0, for example
  `{"event":"brightness","data":{"percent":42,"mode":"auto"}}`.
- **Sources:**
  - **als-dimmer:** no push API, so the bridge polls `get_status` once per second while a host
    subscription exists, and sends changes only. This has the same cost argument as the web UI's
    polling (`webui-plan.md` §5.3).
  - **display-hub:** `device.state` and `fpga.reconfigured` through `hub.subscribe`, plus
    `panel.get_power` after a `panel_power` set.
- **Why this matters:** AAOS needs it. When the brightness changes on the Stream Deck or the web
  page, the vehicle HAL must update the `DISPLAY_BRIGHTNESS` property so the system slider follows.

**C2. Hub socket access:** the bridge runs as root today, so the hub's `root:root 0660` socket works
as it is.

## 6. Part D: host side

- **D1. NUC / Linux installer** (`host/install-linux.sh`):
  - `fpd-ctl` → `/usr/local/bin`
  - `70-fpd-hid-bridge.rules` → `/etc/udev/rules.d`, updated for the new interface numbering, or
    better, matched without `bInterfaceNumber`
  - optionally, an NM connection profile for the Pi's NCM MAC (`ipv4.method auto`,
    `ipv4.never-default yes`, `ipv6.method ignore`), so no "connected" pop-up appears every time
  - `--uninstall`
- **D2. `fpd-ctl`:**
  - **Lookup:** find the control interface by parsing
    `/sys/class/hidraw/hidraw*/device/report_descriptor` for usage page 0xFF00. This works with any
    interface numbering, both profiles and old firmware.
  - **New commands:**
    - `hub '<json>'` (channel 2)
    - `events` (subscribe and print)
    - `web` (prints, or with `--open` opens, the web URL from `get_info`)
- **D3. Windows (check, then fix what fails):**
  - composite enumeration with NCM (IAD), and binding of the inbox `UsbNcm` driver; a DHCP lease
  - touch in `pc-source`, including the Contact Count Maximum feature report (the f_hid GET_REPORT
    path)
  - a Windows `fpd-ctl` via the `hidapi` Python package
  - Results go into this file.
- **D4. Android/AAOS (preparation only; the HAL gets its own plan when the board and Android
  version are known):**
  - an IDC file for the touchscreen (`Vendor_1d6b_Product_0104.idc`, `touch.deviceType = touchScreen`)
  - a note on `input-port-associations` for multi-display builds
  - the HID control protocol document (D5) as the HAL's contract
- **D5. `docs/hid-control-protocol.md`:** the full contract:
  - report format and framing
  - channels 0-3 and their message schemas
  - errors and timeouts
  - an example session

  Written in step 1, before code.

## 7. Implementation order

1. `docs/hid-control-protocol.md` (D5), reviewed.
2. **Part A on the 14.6" rig:** NCM, `usb0` address, dnsmasq, mDNS; the NUC gets 10.83.83.2 with no
   default route; ping and ssh to 10.83.83.1 work. Touch is still intact (frame counters).
3. **Profiles and `--no-touch`** (A1, A3, B1). Then switch modes back and forth 20 times: each time
   the host shows the right functions and the Pi's own touch goes to the right owner.
4. **Use case B** on the 12.3" rig with a laptop: `service` profile, a lease, no touch device on the
   laptop, the web UI reachable (once display-hub-web runs), and the Pi touch working in the
   launcher meanwhile.
5. **Part C:** channel 0 on the hub, channel 2, events. Compare the replies with 0.1.0 for every
   channel-0 command. Check with the hub trace that the bridge does no direct I²C (no transactions
   outside hub sessions).
6. **Part D:** installer and `fpd-ctl` on the NUC, then the Windows check.
7. **Image:** the hooks gain the new units and the NM conf. The Pi-mode regression check (§8) runs on
   both rigs.

## 8. Regression checklist

- [ ] Pi mode, **nothing plugged in**, cold boot: same active and failed units as before, plus the
  service-port units. The Qt launcher owns `himax-touchscreen`. Boot to the launcher is within 1 s
  of before.
- [ ] Pi mode with `FPD_SERVICE_PORT=0`: identical to 0.1.0 (no UDC, no gadget units running).
- [ ] Pi mode, laptop plugged in: the laptop has no touch device. The Pi's touch still works in the
  launcher, and Stream Deck and als-dimmer are unaffected.
- [ ] External mode, NUC: touch frames Pi = NUC with no drops (as in 0.1.0). `fpd-ctl info`,
  `brightness`, `mode`, `power` all work; old `fpd-ctl` 0.1.0 is accepted on channel 0/1 if its
  interface lookup still finds the node.
- [ ] Mode switches (Stream Deck PC Source key and `fpd-bridge-mode.sh`): 20 cycles with no stuck
  gadget, no orphaned dnsmasq and no lost touch.
- [ ] NUC: no default route or DNS via `usb0` (`ip route`, `resolvectl`). Internet still works over
  its LAN.
- [ ] Unplugging and replugging the cable in both modes: the lease and the link come back without a
  service restart.

## 9. Points for review

1. Profile chosen by the video-source mode, with no separate USB-mode switch (§1, A3).
2. Interface renumbering, with the control interface first, and usage-based lookup in `fpd-ctl` (A1, D2).
3. dnsmasq-base and avahi-publish, both already in the image, rather than NetworkManager "shared"
   mode, which would add a gateway and NAT (A2).
4. The service port enabled by default in Pi mode, with a knob to turn it off (A1).
5. Events by polling als-dimmer once per second while subscribed, rather than an als-dimmer push API
   now (C1).
6. The globally administered MAC option for Android, an internal-POC compromise (A4).
