# fpd-hid-bridge HID control protocol

| | |
|---|---|
| Status | Accepted contract (Fable review of 9d4e13c, R1-R3 and S1-S4, S9 applied) |
| Date | 2026-11-27 |
| Bridge version described | 0.3.0. Differences from 0.1.0 are marked **[0.2.0]**, from 0.2.0 **[0.3.0]** (display controls for a host HAL: §6, §7, §8, §11) |
| Upstream contracts | display-hub `docs/protocol.md` v1 (channel 2; `ld_controls.*` §6.2b needs display-hub 0.2.0), als-dimmer JSON v1.0 (channel 1) |
| Clients | `host/fpd-ctl` (Linux, later Windows), a future Android/AAOS vendor HAL |

This is the contract between the Pi4's `fpd-hid-bridge` and a USB host. The host side is the PC that
feeds the 983 (`pc-source` profile, external mode) or a service laptop (`service` profile, Pi mode;
on by default since 2026-11-27, `FPD_SERVICE_PORT=0` turns it off). The bridge implements
this contract. Host tools are written against it, not against the bridge's code. Words in **must**
are requirements that the bridge's unit tests or the phase-2 rig checklist check.

---

## 1. Finding the interface

- The control interface is a HID interface whose report descriptor has a top-level collection with
  **usage page 0xFF00 (vendor), usage 0x01**. It has:
  - one 64-byte input report (usage 0x02, device → host)
  - one 64-byte output report (usage 0x03, host → device)
  - no report IDs, so on Linux hidraw the host writes a leading `0x00`
- **Hosts must find it by that usage, never by interface number.**
  - On Linux, parse `/sys/class/hidraw/hidraw*/device/report_descriptor`. On Windows, use hidapi's
    `usage_page` and `usage`.
  - Interface numbers changed in 0.2.0: control = 0, NCM = 1 (+ data), touch = 2, `pc-source` only.
    In 0.1.0 they were touch = 0, control = 1.
- **USB identity [0.2.0]:**

  | Field | Value |
  |---|---|
  | VID:PID | 1d6b:0104 (an internal POC; not ours to ship) |
  | bcdDevice | 0x0200 `pc-source`, 0x0201 `service` |
  | iSerial | `<pi-serial>-pc` / `<pi-serial>-svc` |
  | iProduct | `FPD Remote Display (<display-type>, <profile>)` |

  A host can tell the profile from bcdDevice without opening the device.

## 2. Reports and framing

Every report is 64 bytes, in both directions:

| Byte | Field | Meaning |
|---|---|---|
| 0 | `ch` | channel (§3) |
| 1 | `seq` | message sequence number, 0-255, chosen by the host; echoed in the reply |
| 2 | `flags` | bit 0 FIRST, bit 1 LAST; other bits 0 |
| 3 | `len` | payload bytes in this report, 0-60 |
| 4-63 | payload | `len` bytes used, the rest 0 |

- **A message** is a UTF-8 JSON object, at most **8192 bytes**, without a trailing newline. It is
  split into reports in order:
  - the first report has FIRST, the last has LAST, and a one-report message has both
  - every report of one message carries the same `ch` and `seq`
- **Reassembly** (both sides do the same):
  - A report with FIRST starts a new message for its `ch`/`seq` and discards any partial one.
  - A report without FIRST whose `ch`/`seq` does not match the message being assembled is dropped.
  - A message over 8192 bytes is dropped, and the bridge answers
    `{"status":"error","code":"too_long","message":"message too long"}` on that `ch`/`seq`.
  - `len` greater than 60 is treated as 60.
- **One request at a time.** The bridge handles one control request at a time. The host must send
  one request and wait for its reply, or its timeout (§7), before sending the next. **A host never
  interleaves the reports of two requests.**
- **Messages are contiguous.** The reports of one message are sent back to back. The bridge never
  interleaves the reports of an event with the reports of a reply, or of another event.
  - [0.2.0] An unsolicited event (channel 3, `seq` = 0) can arrive between a request and its reply,
    but always as a whole message. The host tells them apart by `ch`.
- **Touch reports are never delayed by a control request [0.2.0].** In `pc-source` the touch
  interface is served independently of the control channel (§7.1), so a slow or timed-out control
  request causes no gap in touch reports.
- **`seq`:** the host increments it per request. 0 is reserved for events, so hosts use 1-255 and
  wrap from 255 to 1.
  - A reply carries the request's `ch` and `seq`. The host drops any reply whose `ch`/`seq` it is not
    waiting for: a stale reply after a timeout.
- **On open:** the host must drain (read and drop) whatever input reports are queued before it sends
  its first request.

## 3. Channels

| Ch | Name | Payload | Since |
|---|---|---|---|
| 0 | bridge | bridge commands (§4) | 0.1.0; backed by display-hub in 0.2.0 |
| 1 | als | als-dimmer JSON v1.0, passed through (§5) | 0.1.0 |
| 2 | hub | display-hub protocol v1, passed through under the bridge's allowlist (§6) | **[0.2.0]** |
| 3 | events | subscribe requests and unsolicited events (§8) | **[0.2.0]** |

An unknown channel is answered `{"status":"error","code":"unknown_channel","message":"unknown channel"}`
on the same `ch`/`seq`.

## 4. Channel 0: bridge commands

**Request:** `{"command":"<name>", ...params}`.

**Reply:** `{"status":"success","data":{...}}` or `{"status":"error","code":"<code>","message":"..."}`.
`code` is **[0.2.0]**; 0.1.0 had `message` only. Hosts must not parse `message`.

### 4.1 `get_info`

Bridge, USB, display and firmware facts.

```json
{"status":"success","data":{
  "bridge":"0.2.0",
  "display_type":"14.6-fhd",
  "touch":{"contacts":5,"max_x":1919,"max_y":1079,"width_mm":323,"height_mm":182},
  "serializer":{"config_mode":1,"unique_id3":0,"mask_id_rev":48},
  "display_mcu":{"version":"1.12","build":"2026-11-15 16:01"},
  "ser_mcu":{"version":"1.17","build":"2026-10-28 14:48"},
  "profile":"pc-source",
  "usb":{"serial":"10000000abcd1234-pc","product":"FPD Remote Display (14.6-fhd, pc-source)"},
  "net":{"usb0":"10.83.83.1","lease":"10.83.83.2"},
  "web_url":"http://10.83.83.1/",
  "hub":"up",
  "age_s":0.0,
  "features":["ld_controls","lux_event"]}}
```

- **Fields kept from 0.1.0, same names and types:** `bridge`, `display_type`, `touch`,
  `serializer`, `display_mcu`, `ser_mcu`.
  - `display_mcu` / `ser_mcu`: `{"version","build"}`, or `null` for a part that did not answer.
  - `touch` in `service`: `{"contacts":0,"max_x":0,"max_y":0,...}`. That is 0.1.0's shape for a
    bridge without touch.
- **[0.2.0] Where the data comes from:**
  - `display_mcu`, `ser_mcu` and `serializer` come from display-hub `display.get_info`, mapped to
    the 0.1.0 shape (`ioc` → `display_mcu`, `ser_mgr` → `ser_mcu`). The bridge no longer opens
    `/dev/i2c-1`.
  - `get_info` reports the hub-mapped values. Field-by-field equality with 0.1.0 is part of the
    phase-2 step-5 check (plan C2, review S9).
  - On an image without display-hub, the display parts are `null` and `hub` is `"down"`; there is no
    second I²C path in the bridge (README, "Compatibility").
- **[0.2.0] New fields:** `profile`, `usb`, `net`, `web_url`, `hub` and `age_s`.
- **[0.3.0] `features`:** what this bridge offers beyond 0.2.0: `ld_controls` (the commands of §6
  and the event of §8) and `lux_event` (§8). A host detects support by this list, never by
  comparing `bridge` versions. Absent on a 0.2.0 bridge.
  - `net.lease` is `null` while no lease has been handed out.
  - `web_url` is `null` when display-hub-web is not active.
  - `hub` says where the display parts came from:
    - `"up"`: the hub answered (inside the §7 floor: answered earlier and is still connected).
    - `"down"`: the socket is missing or there was no reply, also when the parts come from the
      cache inside the floor and the hub has gone since.
    - `"busy"`: the hub answered `busy`, for example the display bus reserved during a flash or the
      boot re-init, or the bridge's own `in_flight` / `backoff`.
  - `age_s` is the age of the hub data: the bridge's own cache age plus the hub's `age_ms` (the
    hub's floor, §7), so 0 only when the hub read the display for this request. `null` when there
    is no hub data at all.
- **`get_info` always succeeds (review R3).** A service laptop plugged in to diagnose a dead hub, or
  a host that connects during boot, needs the bridge version, profile, `usb`, `net` and `web_url`
  exactly then.
  - When the hub gave nothing, `display_mcu`, `ser_mcu` and `serializer` are `null`, as 0.1.0 did on
    an I²C failure, and `hub` says why.
  - When a cached hub reply exists (§7), it is used, with its age, even when `hub` is `"down"` or
    `"busy"`.

### 4.2 `link_status`

`{"status":"success","data":{"dp_kick_count":0,"link_lost_count":0,"link_retrain_count":0,"bus_wedge_count":0,"bus_reset_count":0}}`

- These are the same five fields as in 0.1.0. A missing parameter is `-1`.
- [0.2.0] They come from hub `link.get_status`, or from sysfs directly if the hub is down. Both
  sources read `/sys/module/hh983_serializer/parameters/`, with no I²C, so there is no rate limit.

### 4.3 `panel_power`

- **Request:** `{"command":"panel_power"}` reads; `{"command":"panel_power","on":0|1}` sets, then reads.
- **Reply:** `{"status":"success","data":{"on":0|1}}`, the same as 0.1.0.
- [0.2.0] It uses hub `panel.get_power` / `panel.set_power`.
  - The display MCU applies a set asynchronously, so the `on` read straight after a set can still
    show the old state. A host that needs the result reads again after about 1 s.
- **Errors:**
  - `busy` (§7)
  - `io_error`: the hub reported an I²C failure. `message` keeps 0.1.0's text, "display MCU write
    failed" / "display MCU read failed".
  - `hub_down`

### 4.4 Unknown command

`{"status":"error","code":"unknown_command","message":"unknown command <name>"}`. A request without
`command` gets `code` `bad_request` (0.1.0: message "no command").

## 5. Channel 1: als-dimmer passthrough

- **Request:** one als-dimmer JSON v1.0 request object, for example
  `{"version":"1.0","command":"get_status"}`. The bridge appends `\n` and sends it to
  `/tmp/als-dimmer.sock`.
- **Reply:** the first reply line als-dimmer sends, without its newline, passed back unchanged.
- **Timeout:** 2 s.
  - A stale connection is reconnected once per request.
  - The connection is persistent otherwise. als-dimmer before `e7e1a08` leaked about 12 KB per
    connection.
- **Errors (bridge-made, als-dimmer's own shape):**
  - `{"status":"error","message":"als-dimmer not reachable"}`
  - `{"status":"error","message":"no reply from als-dimmer"}`
  - [0.2.0] plus `"code":"als_down"`
- **No bridge-side allowlist.** als-dimmer's API is the brightness policy API, the same one the
  Stream Deck and disp-settings use.
  - **Its command set today:** `get_status`, `set_mode`, `set_brightness`, `adjust_brightness`,
    `get_config`, `get_absolute_brightness`, `set_absolute_brightness`, `get_calibration_info`,
    `get_ld_status`, `set_ld_dynamic`, `get_privacy_status`, `set_privacy_level`,
    `get_privacy_mode`, `set_privacy_mode`.
  - None is dangerous.
  - A command not in this list is still passed through. Any command that later adds I²C per call
    must be added to §7's limits.
- **Rate limit [0.2.0]:** writes (`set_*`, `adjust_*`) at most 10 per second. Beyond that:
  `{"status":"error","code":"busy","reason":"rate_limited"}`.
  - als-dimmer itself serialises them onto the bus with its 500 ms loop. The limit only bounds how
    hard a host can push.
  - `get_ld_status` costs 6-24 I²C reads per call (review M2), so it is limited like a channel-2
    semantic read: at most once per 2 s, otherwise the cached reply with `"age_s"` added to `data`.

## 6. Channel 2: display-hub passthrough [0.2.0]

- **Request:** one display-hub protocol v1 request object, `{"v":1,"id":N,"cmd":"...","params":{...}}`.
- **Reply:** the hub's reply object for it, unchanged (`{"v":1,"id":N,"ok":...}`). See the hub's
  `protocol.md` for every command, error and field.
- **Allowlist.** The bridge forwards only these:

  | Allowed | Notes |
  |---|---|
  | `hub.ping`, `hub.get_info`, `hub.get_capabilities` | no I²C |
  | `display.get_state`, `link.get_status` | no I²C |
  | `display.get_info` | 13 reads. Cached ≥ 10 s (§7) |
  | `als.read`, `thermal.read`, `ld.get`, `privacy_film.get`, `privacy_light.get`, `panel.get_power` | semantic reads. Cached ≥ 2 s per command (§7) |
  | `panel.set_power` | ≤ 2 per second |
  | `ld_controls.get` **[0.3.0]** | the hub's LD record (no I²C on the legacy FPGA). Not cached by the bridge; held back only while a bus request is in flight |
  | `ld_controls.set` **[0.3.0]** | ≤ 2 per second; the back-off and in-flight rules |
  | `ld_controls.restore` **[0.3.0]** | ≤ 1 per 10 s; the back-off and in-flight rules |
  | later: other semantic writes, once the hub owns them | added to this table when they exist |
- **`client` [0.3.0].** For `ld_controls.set` and `.restore` the bridge sets `params.client` to
  `"usb"`, replacing anything the host sent: the hub names the writer in its events (`by`), and a
  host cannot pose as another writer (the web page is `"web"`).

- **Always refused**, whatever the hub's config says (review M4). There is a unit test for each.
  - `fpga.*`, `ioc.*`: the device tier, als-dimmer's raw path.
  - `reg.*`: engineering access.
  - `hub.get_trace`.
  - `hub.subscribe` and `hub.unsubscribe`: subscriptions are channel 3's job.
  - Any command not in the allowlist.
- **The refusal** is answered in the hub's shape, so a hub client needs one error path:
  `{"v":1,"id":N,"ok":false,"error":{"code":"unsupported","reason":"bridge_refused","message":"not allowed over USB"}}`.
- **Bridge-made errors, also in the hub's shape:**
  - `busy` with `reason` `in_flight` / `backoff` / `rate_limited` (§7), and the hub's own
    `flash_lock` passed through
  - `{"code":"internal","reason":"hub_down"}` when the hub socket is missing or no reply came within
    the wait below
  - `bad_request` for an unparsable object or a missing `cmd`
- **`id`:** the host's `id` is echoed. The bridge uses its own ids towards the hub and maps them back.
- **Hub call timing (review S2):** every hub request the bridge makes carries `deadline_ms` 1500,
  and the bridge waits up to **2500 ms** for the reply.
  - Per the hub's `protocol.md` §4, a request the hub started before its deadline completes within
    one adapter timeout, so the bridge reports the hub's real result rather than a guess.
  - These are the values als-dimmer uses, measured on the rig during a bus wedge.
  - A request from the host therefore gets its reply within 3 s.
- **Cached replies** have `"age_s"` added to `data`. The age is 0 for a fresh read. For
  `display.get_info` it includes the hub's own `age_ms`, which stays in `data` as the hub sent it.
- **`id`** must be an integer from 0 to 2^53-1, as for the hub. A request without one, or with
  another value, is answered `bad_request` with `"id":null`; so is a `v` other than 1 (with
  `"supported":[1]`), and a missing `cmd` (with the host's `id`).

## 7. Limits, busy, timeouts

The bridge, not the host, keeps the display bus safe. A host on the USB link needs no login.

**Review finding, 2026-11-27, 12.3" rig:**
- With a client asking display-hub for `display.get_info` twice per second after the boot re-init
  (about 26 extra reads per second on 0x1E, 0x66 and 0x67), 2 of 6 cold boots logged
  `hh983-serializer: 988 unreachable over the back channel (port-0 I2C block gone, class W, loss #1)`
  at 30.4 s. That is when streamdeck-ctrl's disptool pollers start.
- With one request per 10 s: 0 of 4. With no client: 0 of 7.
- **These limits are load-bearing, not niceties.**

| Rule | Value | Error when exceeded |
|---|---|---|
| Bus-causing requests in flight (channel 0 `get_info` / `panel_power`, channel 2 semantic reads and writes, channel 1 writes and `get_ld_status`) | **one at a time** across all channels | `busy` / `in_flight` |
| `display.get_info` (channel 0 `get_info`, channel 2) | at least **10 s** between real reads | none: the cached reply, with `age_s` |
| Channel 2 semantic reads; channel 1 `get_ld_status` | at least **2 s** per command between real reads | none: cached, with `age_s` |
| `panel.set_power` / channel 0 `panel_power` with `on` | ≤ 2 per second | `busy` / `rate_limited` |
| `ld_controls.set` **[0.3.0]** | ≤ 2 per second | `busy` / `rate_limited` |
| `ld_controls.restore` **[0.3.0]** | ≤ 1 per 10 s | `busy` / `rate_limited` |
| `ld_controls.get` **[0.3.0]** | no floor (the hub answers from its record; on the Spartan-7 it reads the switches at most once per 10 s itself); refused only while a bus request is in flight | `busy` / `in_flight` |
| Channel 1 writes | ≤ 10 per second | `busy` / `rate_limited` |
| Hub answered `busy` / `flash_lock` (display bus reserved: firmware flash, or the RH850 re-init at boot) | **5 s back-off** for every bus-causing request. A **read** with a cached reply gets the cache with `age_s` and `"display_busy":true` in `data` (review S9). A read without a cache, or a write, gets the error | `busy` / `flash_lock`, then `busy` / `backoff` during the back-off |
| display-hub's own floor (prerequisite P5, review R2) | the hub itself answers `display.get_info` from its cache when its last read is younger than `info_min_interval_ms` (10 s) | none: the hub reply carries `age_ms` |

- **Two layers.** The bridge's cache and limits are per bridge. The hub-side floor (P5) keeps the
  total at one real `display.get_info` per 10 s across every client (gateway, bridge,
  `display-hub-ctl`, a later HAL).
- **No retries in the bridge.** A host must not retry `busy` in a loop. It shows the display as
  busy and tries again after at least 5 s (`flash_lock`, `backoff`) or 1 s (`in_flight`,
  `rate_limited`).
- **Timeouts:** the bridge answers every request within 3 s (hub calls: `deadline_ms` 1500, wait 2500, §6). Hosts wait 5 s before giving up, then
  drop the late reply by `seq` (§2).
- **Boot:** the bridge's unit is ordered after `dip-switch-resolution.service`, so it does not run
  during the RH850 cold re-init. The hub's lock check covers any gap.
- **After a panel power-on [0.3.0]** that the bridge made (channel 0 `panel_power` with `on` 1,
  channel 2 `panel.set_power` on), the bridge asks the hub for `ld_controls.restore` (client
  `"usb"`) 1 s later: the FPGA comes back at its power-up values. While the display bus is
  reserved or the hub is down it tries again every 5 s, 12 times at most.

### 7.1 Touch is independent of the control channel (review R1)

- 0.1.0 runs one poll loop for touch and control. Its als-dimmer passthrough could block it for up
  to 2 s, and in 0.2.0 a hub call can wait 2.5 s (slow bus, queued behind als-dimmer, hub
  restarting).
- **In 0.2.0, all control work runs off the touch path:** channels 0-3, both backend sockets and the
  1 Hz and 2 s polls.
  - It runs either on its own thread or as non-blocking state machines in the poll loop. The
    implementation chooses, and documents the choice in the README.
- **Requirement:** touch reports are forwarded with no added delay while any control request is
  outstanding, including one that runs into its timeout.
- **Check:** compare the touch frame counters (Pi = host, no gap) while a host runs
  `fpd-ctl hub display.get_info` in a loop with display-hub stopped, so that every call runs into
  the timeout.

## 8. Channel 3: events [0.2.0]

- **Subscribe:** host → bridge on channel 3 with a host `seq`:
  ```json
  {"subscribe":["brightness","mode","privacy","panel_power","device","ld_controls","lux"]}
  ```
  The reply on the same `seq` is `{"status":"success","data":{"subscribed":[...]}}`.
  - An empty list unsubscribes.
  - Unknown names are `{"status":"error","code":"bad_params","message":"unknown event <name>"}`.
  - The subscription lives until the host unsubscribes or the USB link resets (unplug, mode
    switch, bridge restart). After every (re)open the host subscribes again.
  - **A restart of the bridge alone** (`systemctl restart fpd-hid-bridge`) keeps the gadget, so
    the host sees no device change. The bridge therefore sends, once at start-up and outside any
    subscription, `{"event":"bridge","data":{"started":true}}` on channel 3, `seq` 0. It is one
    report: f_hid holds one, and a second fragment would wait 1 s. `get_info` has the version and
    profile. A host that receives it subscribes again (`fpd-ctl events` does).
    - It is sent only if the node takes it at once. A report left unread by the previous run is
      not waited for, so the start-up is never delayed.
    - A host that opens the node later may read it as its first report. `fpd-ctl` drains the node
      when it opens it.
- **Events:** bridge → host on channel 3 with `seq` = 0, one message each, sent only on a change:

  | Event | `data` | Source |
  |---|---|---|
  | `brightness` | `{"percent":42,"nits":512.3,"calibrated":true,"calibration_source":"measured"}` (`nits` when calibrated; **[0.3.0]** `calibrated` and `calibration_source` when als-dimmer reports them, §11.6) | als-dimmer `get_status`, polled 1 Hz while subscribed |
  | `mode` | `{"mode":"auto"\|"manual"\|"manual_temporary"}` | same poll |
  | `privacy` | `{"level":0,"film":false}` | same poll |
  | `panel_power` | `{"on":true}` | the bridge's own `panel.get_power` reads (channels 0 and 2, a real read 1 s after any `panel_power` / `panel.set_power` it handled, and one at subscribing, cached ≥ 2 s), plus the `panel_power` entry of hub `display.get_state` (no I²C), which display-hub names from `dc825f8` on (IOC 0x0100, filled by any client's `panel.get_power` and `panel.set_power`'s read-back). With an older hub, other clients' reads do not show |
  | `device` | `{"device":"ioc","state":"present"\|"absent"}`; `{"device":"fpga","reconfigured":true}`; `{"device":"hub","state":"present"\|"absent"}` | hub `device.state` and `fpga.reconfigured` events, the device presence in the `display.get_state` poll (every 2 s while `panel_power` or `device` is subscribed; `unknown` is not an event), and the bridge's own connection to the hub |
  | `bridge` | `{"started":true}` | the bridge's start-up, sent unsubscribed (see above) |
  | `overflow` | `{"dropped":N}` | the bridge's event queue (32) overflowed; the host should re-read state |
  | `ld_controls` **[0.3.0]** | as hub `ld_controls.get`'s `data` (§11.3), plus `"by"`: the writer (`"usb"`, `"web"`, `"streamdeck"`, `"shared_file"` for the Stream Deck or a Qt app through the shared file, `"device"` for a Spartan-7 read that differs, `"hub"` when `applied` is cleared, `"snapshot"` for the first event after subscribing) and, when `applied` was cleared, `"reason"` | the hub's `ld_controls.changed`, which the bridge subscribes to while the host has `ld_controls` subscribed; the snapshot is one `ld_controls.get`. No polling, no I²C |
  | `lux` **[0.3.0]** | `{"lux":412.5, "valid":true, "age_s":0.4}` (`age_s` when known; `valid` false for als-dimmer's -1) | als-dimmer `get_status`'s `lux`, in the same 1 Hz poll as `brightness` (no I²C of its own). When `get_status` carries `lux_age_ms` above 2000 or `null` (als-dimmer not reading the sensor: manual mode with `minimal_i2c`, the 12.3" NQ1; `null`: no valid read since it started, its `lux` is then `null` or 0, not a reading), the hub's `als.read` under the 2 s floor instead; no event when that fails too. Sent when it moved by more than 1 lux or 2 % since the last one sent, and at least every 10 s |

  Example: `{"event":"brightness","data":{"percent":42,"nits":512.3}}`.
- **A display without an IOC [0.3.0]** (the 12.3" NQ1): once the hub reports `ioc` absent, the
  bridge makes no `panel.get_power` reads for the `panel_power` event (each would be a failed
  transaction at 0x66), so that event does not come there; the `device` event says `ioc` absent.
  The first read of a hub run can still fail once: that is how the hub learns it.
- **Panel power changed outside the hub is not seen until a hub client reads it.** Today the Stream
  Deck's Display Power key uses disptool directly. Its change appears only when some hub client
  next reads the power state (the bridge after its own set, or the web page's `panel.get_power`).
- **Polling:** the bridge polls als-dimmer `get_status` only, at 1 Hz, and only while at least one
  of `brightness`, `mode`, `privacy` or `lux` is subscribed. It polls hub `display.get_state` (no I²C)
  every 2 s while `panel_power` or `device` is subscribed.
  - `get_status` does no I²C. With als-dimmer `62bbe54` it has no zone side effect when lux < 0
    (review M3).
  - The poll never calls `get_ld_status`.
- **The first event after subscribing** is a snapshot of every subscribed value (als-dimmer's,
  the panel power, the devices the hub knows, the hub itself), so the host starts with known state.
- **Events wait behind a request.** While the bridge handles a request (up to 3 s, §7), events are
  queued and sent after its reply, each as a whole message.
- **A host that stops reading** (its tool exited without unsubscribing) loses its subscriptions:
  when the host has sent nothing since an event was written, and 1 s later the control node is
  still not writable after a further 250 ms, or a later event cannot be sent within 1 s, the
  bridge drops them and stops polling. A host subscribes again after every open anyway.
  - **[0.3.0] A busy host keeps them.** Until 0.3.0 the check looked at a single instant, and
    f_hid is unwritable right after every reply (one report queued until the host's next poll).
    A host making several requests a second was taken for gone: on the 12.3" NQ1 rig the events
    stopped about 20 s into a 1 Hz soak, with no `overflow` (2026-12-01). A host that sent
    anything since the event is now known to be reading.
  - Tested on real hidg (14.6" rig, part C): f_hid holds one report, so a single unread event
    never made a later write fail. The first check alone left the subscriptions, and the polls,
    in place until the next change. With the check, the drop follows about 1 s after the first
    unread event.
  - A host tool that keeps the node open without reading is not detected: the host's hidraw
    buffers the reports itself.
  - After a drop, the unread event is the first report the next opener reads; `fpd-ctl` drains
    the node when it opens it.
- **Without the hub**, subscribing to `panel_power` or `device` still succeeds; there are no hub
  events until it appears (`{"device":"hub","state":"present"}`). The bridge tries to connect
  at most once per 2 s.

## 9. Example session (Linux hidraw, `pc-source`)

```
host: open /dev/hidraw3 (usage page 0xFF00, usage 1), drain
host → ch0 seq1  {"command":"get_info"}
host ← ch0 seq1  {"status":"success","data":{"bridge":"0.2.0",...,"age_s":0.0}}         (2 reports)
host → ch3 seq2  {"subscribe":["brightness","mode"]}
host ← ch3 seq2  {"status":"success","data":{"subscribed":["brightness","mode"]}}
host ← ch3 seq0  {"event":"brightness","data":{"percent":3,"nits":45.8}}                (snapshot)
host ← ch3 seq0  {"event":"mode","data":{"mode":"manual"}}
host → ch1 seq3  {"version":"1.0","command":"set_brightness","params":{"brightness":40}}
host ← ch1 seq3  {"status":"success",...}                                                (als-dimmer's reply)
host ← ch3 seq0  {"event":"brightness","data":{"percent":40,"nits":512.3}}             (next 1 Hz poll)
host → ch2 seq4  {"v":1,"id":7,"cmd":"thermal.read"}
host ← ch2 seq4  {"v":1,"id":7,"ok":true,"data":{"bl_temp_c":33.8,"raw":[1,82],"valid":true,"age_s":0.0}}
host → ch2 seq5  {"v":1,"id":8,"cmd":"ioc.read","params":{"reg":4098,"len":2}}
host ← ch2 seq5  {"v":1,"id":8,"ok":false,"error":{"code":"unsupported","reason":"bridge_refused","message":"not allowed over USB"}}
```

## 10. Compatibility

- **A 0.1.0 host tool on a 0.2.0 bridge:**
  - Channels 0 and 1 are compatible: same requests, same reply fields, added fields only.
  - But 0.1.0 `fpd-ctl` finds the interface by number `1.1`, which is NCM in 0.2.0. It will not find
    the control interface; update `fpd-ctl`.
- **A 0.2.0 host tool on a 0.1.0 bridge:** usage lookup works. Channels 2 and 3 answer
  `unknown channel`, and the tool reports "bridge too old".
- **A 0.2.0 host tool on a 0.3.0 bridge:** unchanged; the new commands and events are opt-in.
- **A 0.3.0 host (the HAL) on a 0.2.0 bridge [0.3.0]:** `get_info` has no `features`;
  `ld_controls.*` answer `bridge_refused`; subscribing to `ld_controls` or `lux` answers
  `bad_params` (`unknown event`). The host reports the controls as unavailable and keeps its
  brightness and lux loop on channel 1.
- **A 0.3.0 bridge on a display-hub before 0.2.0:** `ld_controls.*` answer `unknown_command` (the
  hub's), and no `ld_controls` event comes. `hub.get_capabilities` has no `features.ld_controls`.
- **A breaking change** to this document (removed or renamed fields, changed framing) bumps the
  bridge's major version. New channels, commands, fields and events are not breaking.

## 11. Display controls for a host HAL [0.3.0]

What an Android vendor HAL (or any host) needs to drive local dimming (LD), pixel compensation (PC),
alpha 1 / alpha 2 and brightness, and to follow lux, at up to one request of each kind per second.
Everything in §1-§10 applies; this section collects it. Upstream: display-hub `protocol.md` §6.2b
(the commands) and fpd-hid-bridge `docs/usb-display-controls-proposal.md` (why it is shaped so).

**One record for every writer.** display-hub keeps what LD / PC / alpha should be, whoever set it:
this host, the web page, the Stream Deck, the Pi's own Qt apps. The last write wins, and every
writer is told (§11.5). The legacy FPGA's registers are write-only, so the record is the only
source for their values; a display power cycle is followed by a restore (§11.4).

### 11.1 Finding out what the display has

1. Channel 0 `get_info`: `data.features` contains `"ld_controls"` (and `"lux_event"`). Missing:
   a bridge before 0.3.0 (§10); LD / PC / alpha are not available.
2. Channel 2 `hub.get_capabilities` (no I²C): `data.features.ld_controls`:

   ```json
   {"state":"supported", "fpga":"legacy", "controls":{
      "ld":          {"type":"bool", "readable":false},
      "pc":          {"type":"bool", "readable":false, "needs":"ld"},
      "pc_strength": {"type":"int", "min":1, "max":511, "default":112, "readable":false},
      "alpha1":      {"type":"int", "min":0, "max":255, "default":32, "recommended":[32,128], "readable":false},
      "alpha2":      {"type":"int", "min":0, "max":255, "default":64, "recommended":[64,176], "readable":false}}}
   ```

   - `state`: `supported`, `absent` (the display has no LD controls: offer none), or `unknown` (no
     profile for the display type).
   - `fpga`: `legacy` (the 12.3" NQ1: all five controls, write-only), `spartan7` (`ld` and `pc`
     only, read back from the FPGA), or `unknown` with `"reason":"probe_pending"` until the hub
     has talked to the FPGA; the first `ld_controls.get` settles it (its reply carries `fpga`).
   - Offer only the controls listed. `recommended` is the vendor's range for alpha; the full
     0-255 is allowed. `default` is the FPGA's power-up value.
   - No `features.ld_controls`: a display-hub before 0.2.0.

### 11.2 Reading: `ld_controls.get`

```json
→ ch2 {"v":1,"id":7,"cmd":"ld_controls.get"}
← ch2 {"v":1,"id":7,"ok":true,"data":{"fpga":"legacy","applied":true,"revision":42,"controls":{
        "ld":{"value":true,"source":"remembered","age_s":312.0},
        "pc":{"value":true,"source":"remembered","age_s":312.0},
        "pc_strength":{"value":160,"source":"remembered","age_s":312.0},
        "alpha1":{"value":32,"source":"default"},
        "alpha2":{"value":96,"source":"remembered","age_s":40.5}}}}
```

- `value`: on the legacy FPGA what the record holds; `source` `remembered` (set by some writer,
  `age_s` ago) or `default` (never set: the power-up value is assumed).
- On the Spartan-7: `value` is what the FPGA read (`source` `device`, `age_s` since that read;
  `null` when the bitstream has no switch), and `"wanted"` appears when the record asks for
  something else (the display lost power, or someone wrote around the hub).
- `applied`: the hub knows the FPGA holds the record. `false` after a possible power loss until a
  restore or a full write (§11.4).
- `revision`: increases with every change of the record, from any writer. Compare with events.
- Cost: none on the legacy FPGA once its type is known; on the Spartan-7 two reads at most once
  per 10 s (the hub's floor). Safe at 1 Hz, but with the `ld_controls` event (§11.5) a host needs
  no polling at all.

### 11.3 Writing: `ld_controls.set`

```json
→ ch2 {"v":1,"id":8,"cmd":"ld_controls.set","params":{"alpha1":48,"pc_strength":200}}
← ch2 {"v":1,"id":8,"ok":true,"data":{ ...as get...,
        "written":{"alpha1":48,"pc":true,"pc_strength":200}, "unchanged":[], "requested":{"alpha1":48,"pc_strength":200}}}
```

- Params: any of `ld`, `pc` (bool), `pc_strength` 1-511, `alpha1`, `alpha2` 0-255. Send **every
  value you want to change in one request**: the hub writes them in one job. `client` is set to
  `"usb"` by the bridge (§6).
- A requested value that already holds is skipped (`unchanged`) and costs nothing on the bus, so a
  host may send its whole wanted state every second.
- `written` is what went to the FPGA; on the Spartan-7 the reply's values are the read-back.
- **Rules (the hub's, for every writer):**
  - `pc:true` while LD is off, or switched off in the same request: refused, `unsupported` /
    `ld_off`.
  - `ld:false` also switches PC off (it shows in `written`).
  - `pc_strength` while PC is off is remembered only, and written when PC is switched on;
    `pc:true` without a strength writes the remembered one (default 112 = 0x70).
  - `pc_strength` together with `pc:false`: `bad_params`.
  - On the Spartan-7, `pc_strength`, `alpha1`, `alpha2`: `unsupported` / `control_absent`, with
    `field`.
- At most 2 per second (§7); beyond that `busy` / `rate_limited`: keep only the latest wanted
  values and send them after 1 s (latest wins). Never queue every intermediate value.

### 11.4 Restore

The FPGA forgets LD / PC / alpha when the display loses power. Who puts them back:

- the bridge, after a panel power-on it made (§7);
- the web gateway on the Pi, after its start (boot), after a panel power-on through the page, and
  forced once a minute (for a power loss nothing reported);
- the hub clears `applied` (an `ld_controls` event with `"applied":false`, `"by":"hub"` and a
  `reason`) when it sees a sign of a power loss.

A host normally needs to do nothing. A host that sees `"applied":false` may call
`ld_controls.restore` (no params; at most once per 10 s), which re-applies the record.

### 11.5 Events

Subscribe once after every open (and again after a `bridge` `started` event, §8):

```json
→ ch3 {"subscribe":["ld_controls","lux","brightness"]}
← ch3 {"status":"success","data":{"subscribed":["ld_controls","lux","brightness"]}}
← ch3 seq0 {"event":"ld_controls","data":{ ...as get..., "by":"snapshot"}}
← ch3 seq0 {"event":"lux","data":{"lux":412.5,"valid":true}}
← ch3 seq0 {"event":"brightness","data":{"percent":40,"nits":512.3}}
```

- `ld_controls`: the whole record after every change, with `by` = the writer: `usb` (a host,
  including this one: the echo of its own write), `web`, `streamdeck`, `shared_file` (the Stream
  Deck or a Qt app on the Pi), `device` (a Spartan-7 read that differs), `hub` (`applied`
  cleared; with `reason`), `snapshot` (the first one after subscribing). Keep the highest
  `revision` seen in replies and events; an event with a lower one is older than a reply already
  applied.
- `lux`: on a change of more than 1 lux or 2 %, at most once per second, and at least every 10 s
  (a steady room still shows the link is alive). See §11.6 for manual mode.
- `brightness`: percent, and `nits` while als-dimmer has a nits table.
- `overflow`: events were dropped; read `ld_controls.get` and `get_status` again.

### 11.6 Brightness in percent and in nits (channel 1, als-dimmer)

| Request | Reply | Without a nits table |
|---|---|---|
| `{"version":"1.0","command":"get_status"}` | `data`: `brightness` (percent), `mode` (`auto` / `manual` / `manual_temporary`), `lux`, `lux_age_ms`, `calibrated`, `calibration_source`, `nits`, ... | `calibrated:false`, `calibration_source:null`, `nits:null` |
| `{"version":"1.0","command":"set_brightness","params":{"brightness":40}}` | success | works the same |
| `{"version":"1.0","command":"get_absolute_brightness"}` | `data`: `brightness_pct`, `calibrated`, `calibration_source`, `nits` | `calibrated:false`, `calibration_source:null`, `nits:null`, status `success` |
| `{"version":"1.0","command":"set_absolute_brightness","params":{"nits":300}}` | `data`: `brightness_pct`, `target_nits`, `actual_nits`, `clamped` (outside the table's range) | `{"status":"error","message":"Calibration table not loaded; ...","data":{"error_code":"CALIBRATION_NOT_LOADED"}}`, nothing changes |
| `{"version":"1.0","command":"get_calibration_info"}` | `data`: `calibrated`, `min_nits`, `max_nits`, `label`, `output_type`, `row_count`, `calibration_source`, `calibration_unit`, `calibration_timestamp`, thermal fields (with `thermal_source`, `thermal_unit`, `thermal_timestamp`) | `calibrated:false`, `min_nits`/`max_nits` `null`, `row_count` 0, `calibration_*` `null` |

- als-dimmer's own errors carry `data.error_code`; only the bridge's errors carry `code` (§5).
- **Writes are at most 10 per second** (§7); `get_*` cause no I²C.
- **Mode.** In `auto` mode a brightness write (percent or nits) is temporary: the mode becomes
  `manual_temporary` and goes back to `auto` after `auto_resume_timeout_sec` (60 s in the shipped
  configs). A host that owns brightness sends `set_mode` `manual` once.
- **Whether nits can be trusted.** `calibrated:true` means a nits table is loaded, not that it was
  measured on this unit. `calibration_source` says where it came from:
  - `measured`: swept on this unit (the Pi's Brightness Calibration with a colorimeter;
    `calibration_unit` names the unit by its display IOC's short chip serial). Trust `nits` and
    use `set_absolute_brightness`.
  - `reference`: a table shipped with the image, swept on another unit of the type (5-15 %
    per-unit variation; the 12.3" NQ1 rig has one until it is calibrated). Show nits as an
    estimate at most; drive brightness in percent.
  - `unknown`: a table written before provenance existed (a copy already on the device). Treat
    as `reference`.
  - `null` / absent: no table (`calibrated:false`), or an als-dimmer before provenance (treat as
    `unknown`).

  The `brightness` event (§8) carries `calibrated` and `calibration_source`, so a host sees the
  change when the owner calibrates (als-dimmer restarts with the new table). The thermal table's
  `thermal_source` follows the same rule; it corrects nits for the backlight temperature.
- **Lux in manual mode on the 12.3" NQ1.** Its als-dimmer config does not read the sensor in manual
  mode, so `get_status`'s `lux` stays at its last auto-mode value and `lux_age_ms` (the age of the
  last valid read) grows. Started in manual mode it has never read the sensor: `lux_age_ms` is
  `null` and `lux` is `null` (0.0 from an als-dimmer before `3b58f8e`): no reading, never a
  real 0. The `lux` event then switches to the hub's `als.read` under the 2 s floor by itself
  (about one transaction per second, only then), and sends nothing when that fails too. A host
  that reads `get_status` instead of the event treats a `null` or large `lux_age_ms` as stale. (An als-dimmer without `lux_age_ms` gives no such sign:
  then read lux with channel 2 `{"v":1,"id":N,"cmd":"als.read"}`, cached ≥ 2 s, §7.)

### 11.7 A 1 Hz loop

- One request at a time (§2); wait for each reply (or 5 s) before the next.
- Per second, at most: `ld_controls.set` with the wanted values (only when they changed, or every
  time: unchanged values cost nothing), `set_brightness` when wanted, `get_status` when not
  subscribed to `brightness` / `lux`.
- Follow everything else through the events; `ld_controls.get` only after `overflow`, after a
  reconnect, or at start (the subscription's snapshot does the same).
- `busy`: `in_flight` / `rate_limited` → try again after 1 s with the latest values;
  `flash_lock` / `backoff` → show the controls as busy (a firmware flash or the boot re-init),
  try again after at least 5 s. Never retry in a loop.
- Errors that need no retry: `bad_params`, `unsupported` (`ld_off`, `control_absent`,
  `feature_absent`, `fpga_new_present`, `device_not_configured`, `bridge_refused`). `io_error` /
  `device_absent`: the display did not answer; the record keeps what was written before the
  failure. `internal` / `hub_down`: display-hub is not running.

### 11.8 Example session (12.3" NQ1, legacy FPGA)

```
host → ch0 seq1  {"command":"get_info"}
host ← ch0 seq1  {"status":"success","data":{"bridge":"0.3.0",...,"features":["ld_controls","lux_event"]}}
host → ch2 seq2  {"v":1,"id":1,"cmd":"hub.get_capabilities"}
host ← ch2 seq2  {"v":1,"id":1,"ok":true,"data":{...,"features":{...,"ld_controls":{"state":"supported","fpga":"legacy",...}}}}
host → ch3 seq3  {"subscribe":["ld_controls","lux","brightness"]}
host ← ch3 seq3  {"status":"success","data":{"subscribed":["ld_controls","lux","brightness"]}}
host ← ch3 seq0  {"event":"ld_controls","data":{"fpga":"legacy","applied":true,"revision":42,...,"by":"snapshot"}}
host ← ch3 seq0  {"event":"lux","data":{"lux":412.5,"valid":true}}
host → ch2 seq4  {"v":1,"id":2,"cmd":"ld_controls.set","params":{"ld":true,"pc":true,"pc_strength":200,"alpha1":48,"alpha2":96}}
host ← ch2 seq4  {"v":1,"id":2,"ok":true,"data":{...,"revision":43,"written":{"alpha1":48,"pc":true,"pc_strength":200},"unchanged":["ld","alpha2"]}}
host ← ch3 seq0  {"event":"ld_controls","data":{...,"revision":43,"by":"usb"}}
host → ch2 seq5  {"v":1,"id":3,"cmd":"ld_controls.set","params":{"pc":true}}            (unchanged: no bus traffic)
host ← ch2 seq5  {"v":1,"id":3,"ok":true,"data":{...,"written":{},"unchanged":["pc"]}}
host ← ch3 seq0  {"event":"ld_controls","data":{...,"revision":44,"by":"web","controls":{"alpha1":{"value":64,...}}}}   (the web page moved a slider)
```
