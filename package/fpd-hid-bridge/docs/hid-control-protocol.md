# fpd-hid-bridge HID control protocol

| | |
|---|---|
| Status | Accepted contract (Fable review of 9d4e13c, R1-R3 and S1-S4, S9 applied) |
| Date | 2026-11-27 |
| Bridge version described | 0.2.0 (phase 2, part C built). Differences from 0.1.0 are marked **[0.2.0]** |
| Upstream contracts | display-hub `docs/protocol.md` v1 (channel 2), als-dimmer JSON v1.0 (channel 1) |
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
  "age_s":0.0}}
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
  | later: the semantic writes, once the hub owns them | added to this table when they exist |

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
  {"subscribe":["brightness","mode","privacy","panel_power","device"]}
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
  | `brightness` | `{"percent":42,"nits":512.3}` (`nits` when calibrated) | als-dimmer `get_status`, polled 1 Hz while subscribed |
  | `mode` | `{"mode":"auto"\|"manual"\|"manual_temporary"}` | same poll |
  | `privacy` | `{"level":0,"film":false}` | same poll |
  | `panel_power` | `{"on":true}` | the bridge's own `panel.get_power` reads (channels 0 and 2, a real read 1 s after any `panel_power` / `panel.set_power` it handled, and one at subscribing, cached ≥ 2 s), plus the `panel_power` entry of hub `display.get_state` (no I²C), which display-hub names from `dc825f8` on (IOC 0x0100, filled by any client's `panel.get_power` and `panel.set_power`'s read-back). With an older hub, other clients' reads do not show |
  | `device` | `{"device":"ioc","state":"present"\|"absent"}`; `{"device":"fpga","reconfigured":true}`; `{"device":"hub","state":"present"\|"absent"}` | hub `device.state` and `fpga.reconfigured` events, the device presence in the `display.get_state` poll (every 2 s while `panel_power` or `device` is subscribed; `unknown` is not an event), and the bridge's own connection to the hub |
  | `bridge` | `{"started":true}` | the bridge's start-up, sent unsubscribed (see above) |
  | `overflow` | `{"dropped":N}` | the bridge's event queue (32) overflowed; the host should re-read state |

  Example: `{"event":"brightness","data":{"percent":42,"nits":512.3}}`.
- **Panel power changed outside the hub is not seen until a hub client reads it.** Today the Stream
  Deck's Display Power key uses disptool directly. Its change appears only when some hub client
  next reads the power state (the bridge after its own set, or the web page's `panel.get_power`).
- **Polling:** the bridge polls als-dimmer `get_status` only, at 1 Hz, and only while at least one
  of `brightness`, `mode` or `privacy` is subscribed. It polls hub `display.get_state` (no I²C)
  every 2 s while `panel_power` or `device` is subscribed.
  - `get_status` does no I²C. With als-dimmer `62bbe54` it has no zone side effect when lux < 0
    (review M3).
  - The poll never calls `get_ld_status`.
- **The first event after subscribing** is a snapshot of every subscribed value (als-dimmer's,
  the panel power, the devices the hub knows, the hub itself), so the host starts with known state.
- **Events wait behind a request.** While the bridge handles a request (up to 3 s, §7), events are
  queued and sent after its reply, each as a whole message.
- **A host that stops reading** (its tool exited without unsubscribing) loses its subscriptions:
  when an event has not been taken by the host 1 s after it was written (the control node is
  still not writable), or a later one cannot be sent within 1 s, the bridge drops them and stops
  polling. A host subscribes again after every open anyway.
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
- **A breaking change** to this document (removed or renamed fields, changed framing) bumps the
  bridge's major version. New channels, commands, fields and events are not breaking.
