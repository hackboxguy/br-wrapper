# Part C rig checklist (fpd-hid-bridge 0.2.0 on display-hub)

| | |
|---|---|
| Status | Run on the 14.6" (v2.65 image) 2026-11-28: all steps pass after two bridge fixes (`4f86b8b` R3 hub state, `e060019` the 1 s rule on real hidg); the corrections below come from that run |
| Code under test | br-wrapper `b57ab9c`, `14f29b2`, `51c6cb0` (bridge 0.2.0, fpd-ctl); display-hub `dc825f8` (`panel_power` in the state cache) |
| Rig | a reflashed rig (the owner's new image) with the NUC on USB. Service profile first (Pi as source, today's 14.6" cabling); the pc-source checks need the NUC's DP connected (marked **DP**) |
| Contract | `docs/hid-control-protocol.md`; plan `docs/usb-phase2-plan.md` §8 part C |

Rules: overlay only (no slot-A writes), tell Fable before any reboot, no reboot on the 14.6" while the
USB cable back-powers the Pi. Every check records its command output under
`/var/lib/micropanel/fpd-partc/` (persistent) so a reboot does not lose the evidence.

Shell names below: `PI$` = ssh to the Pi as `pi`; `NUC$` = the NUC; `HOST$` = this workstation.

## 0. Before installing: the image itself, then the reference replies

### 0a. The image is right (first build with the new hooks)

Nothing installed yet. **A mismatch here is a hook problem: report it to Fable and stop; part C
does not start.**

```sh
PI$ cd /var/lib/micropanel/fpd-partc 2>/dev/null || { sudo mkdir -p /var/lib/micropanel/fpd-partc && sudo chown pi: /var/lib/micropanel/fpd-partc && cd /var/lib/micropanel/fpd-partc; }
PI$ {
  echo "== units"; for u in display-hub display-hub-web als-dimmer fpd-usb-bridge fpd-hid-bridge fpd-usb-dhcp fpd-usb-firewall qt-demo-launcher; do
      echo "$u enabled=$(systemctl is-enabled $u 2>&1) active=$(systemctl is-active $u)"; done
  echo "== failed"; systemctl --failed --no-legend
  echo "== display-hub-web process"; P=$(systemctl show -p MainPID --value display-hub-web)
      ps -o user=,comm= -p $P; grep -E '^Cap(Inh|Prm|Eff|Bnd|Amb)' /proc/$P/status
  echo "== group"; getent group display-hub
  echo "== socket"; stat -c '%U:%G %a %n' /run/display-hub/display-hub.sock
  echo "== als-dimmer transport"; sudo /home/pi/display-hub/bin/display-hub-mode.sh status
      ls /etc/systemd/system/als-dimmer.service.d/ 2>&1
  echo "== dip-switch P2"; D=$(systemctl show -p ExecStart --value dip-switch-resolution | grep -o '/[^ ;]*dip-switch-resolution.sh' | head -1)
      echo "$D"; grep -c 'FLASH_LOCK=/tmp/target-flash.lock' "$D"; journalctl -b -u dip-switch-resolution | grep -iE 'lock|already running|cold re-init' | head -5
  echo "== bridge"; journalctl -b -u fpd-hid-bridge | grep -m1 'fpd-hid-bridge 0'
  echo "== service port"; grep -H SERVICE_PORT /etc/default/fpd-hid-bridge /var/lib/micropanel/fpd-hid-bridge.conf 2>&1
      /home/pi/micropanel/bin/fpd-bridge-mode.sh get; /home/pi/micropanel/bin/fpd-bridge-mode.sh profile
} > 0a-image.txt 2>&1; cat 0a-image.txt
NUC$ curl -s -o /dev/null -w '%{http_code}\n' http://10.83.83.1/ ; curl -s http://10.83.83.1/api/v1/session
HOST$ curl -s -o /dev/null -w '%{http_code}\n' http://<rig-lan-ip>/
```
**Must show:**

| Item | Expected |
|---|---|
| display-hub, display-hub-web, als-dimmer | enabled, active |
| fpd-usb-bridge, fpd-hid-bridge, fpd-usb-dhcp, fpd-usb-firewall | enabled; active in Pi mode (service port on by default) and in external mode; qt-demo-launcher active in Pi mode only |
| failed units | none |
| display-hub-web | user `pi`; `CapEff` and `CapAmb` = `0000000000000400` (cap_net_bind_service only), `CapPrm` the same |
| group | `display-hub:x:<gid>:pi` |
| socket | `root:display-hub 660 /run/display-hub/display-hub.sock` |
| als-dimmer | direct mode: `display-hub-mode.sh status` reports no drop-in and a direct-I2C transport line; no `20-display-hub.conf` in `als-dimmer.service.d` (`ALS_DIMMER_HUB_MODE=0`) |
| dip-switch-resolution.sh | the P2 version: the `FLASH_LOCK=/tmp/target-flash.lock` count is 1; the journal shows the lock taken for a cold re-init, or "already running" on a warm boot |
| bridge | `fpd-hid-bridge 0.2.0-pre (service)` (the image's br-wrapper is 5d6c168) |
| service port | no `FPD_SERVICE_PORT` line in either file; mode `pi`, profile `service` |
| web page | 200 from the NUC (`/api/v1/session` zone trusted) and from the LAN (login zone) |

### 0b. The reference replies

The image carries bridge 0.2.0-pre (5d6c168: direct I²C for channel 0) and display-hub without
`dc825f8`. Its channel-0 replies are the reference for S9.

```sh
PI$  mkdir -p /var/lib/micropanel/fpd-partc && cd /var/lib/micropanel/fpd-partc
PI$  { journalctl -b -u fpd-hid-bridge | grep -m1 "fpd-hid-bridge 0"; systemctl is-active display-hub als-dimmer \
       fpd-usb-bridge fpd-hid-bridge fpd-usb-dhcp fpd-usb-firewall qt-demo-launcher display-hub-web; \
       /home/pi/micropanel/bin/fpd-bridge-mode.sh get; /home/pi/micropanel/bin/fpd-bridge-mode.sh profile; } > 0-image.txt
NUC$ for c in info link power; do sudo fpd-ctl $c; done > ref-0.2.0-pre.json     # the image's fpd-ctl
```
**Must show:** display-hub active (else stop: the hub is a prerequisite), profile `service` (Pi
mode, default on), the NUC's control node found. Keep `ref-0.2.0-pre.json`.

## 1. Install into the overlay

```sh
HOST$ git -C br-wrapper archive HEAD package/fpd-hid-bridge | gzip > /tmp/fhb.tgz       # b57ab9c..51c6cb0
HOST$ git -C display-hub archive HEAD | gzip > /tmp/dh.tgz                               # dc825f8
HOST$ scp /tmp/fhb.tgz /tmp/dh.tgz pi@RIG:/data/          # /data on the 12.3"; /var/lib/micropanel/... on the 14.6"
PI$   build both with cmake in the build directory (display-hub about 3 min);
      back up /home/pi/micropanel/bin/{fpd-hid-bridge,display-hub} and share/fpd-hid-bridge/fpd-ctl to fpd-partc/orig/
PI$   sudo install -m755 build/fpd-hid-bridge /home/pi/micropanel/bin/; sudo install -m755 build/display-hub ...
PI$   sudo systemctl restart display-hub; sudo systemctl restart fpd-hid-bridge
NUC$  copy the new host/fpd-ctl next to the old one as fpd-ctl-0.2.0
```
**Must show:** `journalctl -u fpd-hid-bridge -b` has `fpd-hid-bridge 0.2.0 (service)`,
`display-hub: connected`, `als-dimmer: connected`, and no `--i2c` warning (the unit passes none).
Undo = copy `orig/` back and restart both units.

## 2. Channel 0 against the reference (S9, R3)

```sh
NUC$ F=./fpd-ctl-0.2.0; sudo $F info; sudo $F link; sudo $F power
```
**Must show:**
- `bridge` 0.2.0; `display_type`, `touch`, `serializer`, `display_mcu`, `ser_mcu` **equal to
  `ref-0.2.0-pre.json` field by field** (versions and builds from the hub's `display.get_info`).
- new fields: `profile` service, `usb.serial` `…-svc`, `net.usb0` 10.83.83.1, `net.lease`
  10.83.83.2, `web_url` http://10.83.83.1/, `hub` up, `age_s` a number.
- `link`: the five counters equal `/sys/module/hh983_serializer/parameters/*` on the Pi.
- `power`: `on` matches the panel.

R3, the hub stopped:
```sh
PI$  sudo systemctl stop display-hub
NUC$ sudo $F info; sudo $F power; sudo $F link
PI$  sudo systemctl start display-hub; sleep 3; journalctl -u fpd-hid-bridge --since -2min
```
**Must show:** `info` success, `hub` down (or the cached parts with their age), `power`
`hub_down`, `link` from sysfs; then exactly one `connection lost` and one `connected` line.

## 3. No I²C from the bridge (plan §8 part C)

```sh
PI$  sudo ls -l /proc/$(systemctl show -p MainPID --value fpd-hid-bridge)/fd | grep -c i2c      # 0
PI$  T=/sys/kernel/tracing; echo 1 | sudo tee $T/events/i2c/i2c_write/enable $T/events/i2c/i2c_read/enable
PI$  sudo sh -c "cat $T/trace_pipe > /var/lib/micropanel/fpd-partc/i2c-trace.txt" &   # 60 s
NUC$ for i in $(seq 30); do sudo $F info; sudo $F power; sudo $F hub thermal.read; sleep 2; done >/dev/null
PI$  stop the trace; echo 0 into both enable files
PI$  awk '{print $1}' i2c-trace.txt | sed 's/-[0-9]*$//' | sort | uniq -c
```
Count per task and address (the trace's first column is `task-pid`; `a=` is the 7-bit address
in hex):
```sh
PI$ awk '{t=$1; sub(/-[0-9]+$/,"",t); for(i=1;i<=NF;i++) if($i ~ /^a=/) print t, $i}' i2c-trace.txt | sort | uniq -c | sort -rn
```
**Must show: no line at all from `fpd-hid-bridge`** (or any task name starting `fpd-`). The
bridge's requests run on display-hub's bus worker, task **`dhub-main`**. On the image als-dimmer is
in **direct mode** (`ALS_DIMMER_HUB_MODE=0`), so its own transactions appear next to dhub-main's
under its own name. They are not the bridge's. Expected tasks per address:

| Address | Device | Expected tasks (direct mode) | Of these, from the NUC's loop |
|---|---|---|---|
| 0x1D | FPGA legacy | `als-dimmer` (backlight, ALS, legacy privacy film), `dhub-main` | `dhub-main`: display.get_info's FPGA reads |
| 0x1E | FPGA new | `als-dimmer` (LD, privacy film, white point), `dhub-main` | `dhub-main`: display.get_info's FPGA reads (whichever slave the display has) |
| 0x66 | IOC | `als-dimmer` (privacy light 0x0202, thermal 0x1002), `disptool` (Stream Deck pollers, about 14 transfers/s), `dhub-main` | `dhub-main`: version page, panel power 0x0100, thermal.read 0x1002 |
| 0x67 | 983_manager | `disptool` (if a poller reads it), `dhub-main` | `dhub-main`: display.get_info's version page |
| 0x18, 0x2C, 0x48 | serializer, deserializer, touch | kernel threads (`irq/...`, `kworker/...`, the hh983 and himax drivers) | none |

- Run the same 60 s once more **without** the NUC loop: dhub-main's count must drop to (near)
  zero, which ties dhub-main's traffic to the bridge's requests.
- **If hub mode is wanted for a check** (so that all FPGA and IOC traffic except disptool's runs on
  dhub-main): `sudo /home/pi/display-hub/bin/display-hub-mode.sh enable`, run the check,
  `sudo /home/pi/display-hub/bin/display-hub-mode.sh disable`, and confirm with `status` that
  als-dimmer is back on direct I²C. Both only touch `/etc/systemd/system` in the tmpfs overlay.

## 4. Channel 2: allowlist and limits

```sh
NUC$ for c in fpga.read ioc.read reg.read reg.write hub.get_trace hub.subscribe; do sudo $F hub $c '{"reg":4098,"len":2}'; done
```
Also with the hub's `"engineering": true` (a config override in the overlay, hub restarted, then
reverted). **Must show:** every one `unsupported` / `bridge_refused`, and the hub's
`hub.get_info` `bus.main.transactions` unchanged across the loop.

Hammer (60 s, as fast as the host can):
```sh
PI$  display-hub-ctl hub.get_info | grep transactions          # before
NUC$ end=$((SECONDS+60)); while [ $SECONDS -lt $end ]; do sudo $F hub thermal.read; sudo $F hub display.get_info; sudo $F info; done > hammer.txt
PI$  display-hub-ctl hub.get_info | grep transactions          # after
```
**Must show:** extra transactions ≤ 60/2 × 1 (thermal) + 60/10 × 13 (info) ≈ 108, plus the
background clients' own traffic (measure the same 60 s idle first and subtract). A hammer that
also reads `power` adds 60/2 × 1 (14.6": 138 in 60 s at 94 requests/s, in-process; one `fpd-ctl`
per call only reaches about 6/s). Every
reply ok, cached ones with `age_s`. No `988 unreachable` in `dmesg` during or after.

## 5. Busy and back-off (flash lock)

```sh
PI$  sudo systemd-run -q --uid=pi --unit=partc-lock flock /tmp/target-flash.lock sleep 20
     # as pi, never root: the lock file is pi's in sticky /tmp, and fs.protected_regular=2 makes
     # root's O_CREAT open fail ("Permission denied", the lock silently not taken)
NUC$ sudo $F hub thermal.read; sudo $F hub ld.get; sudo $F power on; sudo $F info; sudo $F hub hub.ping
```
Read at least one command that has no cache yet (for example `privacy_film.get`).
**Must show:** a read with a cache → `display_busy` true; without one → `busy` / `flash_lock`
then `busy` / `backoff`; `power on` → `busy`; `info` → success with `hub` busy; `hub.ping` ok.
After the lock ends + 5 s: all ok again. **Do not run this on a display that is being flashed.**

## 6. Events

```sh
NUC$ sudo $F events | tee events.txt          # leave running
```
Then, one at a time, at least 3 s apart:
1. Stream Deck brightness key; the web page's brightness slider; `als-dimmer-client set_brightness 30` on the Pi
2. the page's mode switch (auto / manual)
3. the page's privacy level
4. the page's panel power off, then on (the event comes from the page's own read, dc825f8)
5. `sudo systemctl restart display-hub` (`device` hub absent / present)

**Must show:** the snapshot first; then one `brightness` per change (several during a ramp are
fine), `mode`, `privacy`, `panel_power` false / true within about 2 s of the page's read, `device`
hub absent then present. No events with no change for 30 s.
- **M3:** with the display off and `events` running for 60 s: `journalctl -u als-dimmer --since -1min`
  shows no ZoneMapper transition.
- **The 1 s rule (not yet tested on real hidg):** `kill -9` the running `fpd-ctl events`, change the
  brightness once. **Must show:** the bridge logs `events: host not reading, subscriptions dropped`
  within a few seconds; als-dimmer's `get_status` polls from the bridge stop (als-dimmer debug log
  or `ss -xp` counts); the next `sudo $F info` answers at once.

## 7. Process

- `sudo systemctl restart fpd-hid-bridge` during a `fpd-ctl events`: the unit stops within 4 s and
  `info` works at once. The gadget stays, so the host sees no device change, and the running
  `events` tool silently has no subscription any more (14.6", 2026-11-28: open question to Fable).
- `fpd-bridge-mode.sh set pi` (re-creates the gadget): the bridge exits 1 (`gadget is gone`), is
  restarted, the NUC finds the control node again; web page 200 within 3 s.
- No failed units at the end: `systemctl --failed`.

## 8. pc-source checks (mode external; touch goes over USB, so the NUC's DP is not needed)

- **Touch is never delayed by control (§7.1):** display-hub stopped with `kill -STOP` (every hub
  call runs into its 2.5 s wait); on the NUC `while :; do sudo $F hub display.get_info; done`; a
  synthetic 100 Hz finger on the Pi for 60 s (the existing `touchrun-pi.sh`, the NUC's X touchscreen
  disabled during the run). **Must show:** all reports on the NUC, gap p99 ≤ 11 ms, max ≤ 20 ms; the
  bridge's touch counters with eagain 0. Then `kill -CONT` display-hub.
  - Run the same 60 s without the control load and with the hub running as the baseline: the
    generator's own jitter is about that large (14.6": loaded p99 11.1 / max 14 ms, baseline
    p99 12.0 / max 16 ms).
  - Use an in-process control loop for the worst reply time. `touchrun-pi.sh` restarts the
    bridge, which gave one 4.1 s reply; without restarts the worst is 2.5 s.
- Repeat §2 in pc-source: `touch` is the real geometry, `profile` pc-source, `usb.serial` `…-pc`.

## 9. Leave the rig

Restore `orig/` binaries and restart the units, unless Fable says to keep part C in the overlay.
State to leave: as Fable says (today: mode pi, service port on by default). Report: every check
with its output file, and what was not run.
