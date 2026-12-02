# Display controls over USB for an Android HAL: proposal

| | |
|---|---|
| Status | **Approved by the owner, 2026-12-01**: every recommended answer of §1 (D1-D8) and §8 (Q1-Q14) is decided as recommended. Implementation on `feature/ld-controls` branches, in the order of §7 |
| Date | 2026-12-01 |
| Scope | Local dimming (LD) on/off, pixel compensation (PC) on/off and strength, alpha 1, alpha 2, plus the brightness and lux that already work, for a vendor HAL on an Android board that is the USB host and the DP source |
| Load target | Each of these read and written once per second, sustained (the owner's worst case) |
| Repos touched | display-hub, display-hub-web, br-wrapper (fpd-hid-bridge), streamdeck-ctrl; als-dimmer optionally |
| Related | `hid-control-protocol.md` (the USB contract), display-hub `docs/protocol.md` and `docs/devices.md`, display-hub-web `docs/api.md` §6.2 / §6.2b, the HAL sample `tmp-docs/android-hal-code-sample.cpp` |

Terms used throughout:

- **Spartan-7 FPGA**: the display FPGA with the `0x1E` register slave. Its LD and PC switches
  (`0x1E` page 0, `0x2C` / `0x2D`) read back what was written. It has no PC strength and no
  alpha 1 / alpha 2.
- **Legacy FPGA**: the vendor's bitstream on the 12.3" NQ1 / NQ1 v1.1, with only the `0x1D` slave.
  LD (`0x29`), alpha 1 (`0x2A`), alpha 2 (`0x2B`) and PC with strength (`0x47`) are
  **write-only**: a read returns zeros.
- **Record**: the remembered values of these controls, the only source of truth for a write-only
  register.
- **Restore**: writing the record back into the FPGA after it lost power. Both FPGAs forget these
  values at power loss and come up with LD on, PC on and the power-up alpha values.
- **Remote transaction**: one `I2C_RDWR` to a device on the display side (`0x1D`, `0x1E`, `0x66`).
  It crosses the FPD-Link back channel. A read is one transaction with two messages, a write is one
  with one message.

---

## 1. Recommendation and the decisions needed

**Recommendation in one paragraph.** display-hub becomes the owner of the record for both FPGA
types. It gets three new semantic commands, `ld_controls.get`, `ld_controls.set` and
`ld_controls.restore`, and one event, `ld_controls.changed`. Their shape is the same on both
FPGAs, and the hub's capabilities say which controls the display has and whether each value is
read from the device or remembered. The hub keeps the record in one small file on the data
partition, written with a 5 s debounce, and keeps the apps' shared LD/PC file
`/data/cluster/fpga-ldpc-state.json` in step. It also follows that file, so the Stream Deck and
the Qt apps stay compatible. The hub still never writes the bus on its own: a restore runs only
when a client asks for one (the web gateway at its start and after a panel power-on, the bridge
after a panel power-on). The USB bridge forwards the three commands on channel 2 under new limits,
and turns the hub event and als-dimmer's lux into channel-3 events. The web gateway drops its own
file and calls the same commands, so the page, the HAL and the Stream Deck all see one record. With
the measures in §5 (no rewrite of an unchanged value, one coalesced bus job per write, a trimmed
legacy probe) a HAL that changes every control every second costs at most about 5 remote
transactions per second, and one that rewrites unchanged values costs none. That is to be proven by
the soak in §6 before the HAL depends on it.

**Already decided by the owner (2026-12-01):**

1. **The first display is the 12.3" NQ1**, with the legacy FPGA: LD, PC with strength, alpha 1 and
   alpha 2. The contract stays FPGA-neutral for the displays that follow, but the legacy path is
   the one to prove first (§6).
2. **Concurrent writers:** the last write wins, and every client sees the change (§4).
3. **Persistence:** a value set from Android survives a display power cycle, the same as a value
   set from the web page. This needs the record and the restore of §2.
4. **Brightness:** both the relative percent and the absolute nits are exposed over HID, and the HAL
   must be able to tell whether the nits can be trusted (§4.1).

**Decided with the approval (2026-12-01):** the owner took every recommendation below and every
recommended answer in §8. The reasoning stays further down.

| # | Decision | Decided |
|---|---|---|
| D1 | Who owns the record and the restore | display-hub (§2.3, option A) |
| D2 | How a restore is triggered | By clients, through `ld_controls.restore`; the hub does not trigger it by itself (§2.4) |
| D3 | The USB surface | The new hub commands on channel 2 and two new channel-3 events, bridge 0.3.0. No new channel-0 command (§3) |
| D4 | The rule "LD off takes PC off" on the Spartan-7 too | Yes, the same rule for both FPGAs, enforced in the hub (§3.4) |
| D5 | Stream Deck LD/PC keys and Display Power key go through the hub | Yes (§2.5) |
| D6 | Alpha on the Spartan-7 | Reported absent. The Spartan-7's LD tuning (`ld_alpha` and the others) stays als-dimmer's (§8, Q3) |
| D7 | Pass criteria of the soak | §6.4 |
| D8 | How the HAL learns whether nits are trustworthy | als-dimmer reports where its nits table came from (a reference table or a measurement of this unit); the bridge carries it in the brightness event (§4.1) |

---

## 2. State ownership

### 2.1 What happens today (checked against `main` of each repo, 2026-12-01)

| Writer | FPGA | How it writes | What it records | When it re-applies |
|---|---|---|---|---|
| Web gateway, `ldpc.set` | Spartan-7 | hub `ldpc.set` (writes, then reads both back), under the Stream Deck's flock `/tmp/fpga-ldpc.lock` when that file exists | the read-back LD/PC in the shared file (`protocol":"new"`) | never: the Spartan-7 is not restored by the gateway |
| Web gateway, `ld_legacy.set` | legacy | hub `ld_legacy.set` (probe, then the writes), under the same flock | LD/PC in the shared file (`"protocol":"legacy"`); alpha 1, alpha 2 and PC strength in its own `/var/lib/micropanel/display-hub-web/ld-legacy.json` | once after the gateway starts, and after a `panel.set_power` on that **the gateway itself** handled; in the background, 12 attempts 10 s apart while the hub is down or the bus is reserved |
| Stream Deck LD and PC keys | both, and the 3x QVue | `disptool` directly on `/dev/i2c-1`, after its own probe: a read through the IOC (`0x66`), then a 1-byte read of `0x1E`; legacy PC on writes strength `0x0070` | LD/PC in the shared file | never; the key state follows the file (polled every 1 s, no I²C) |
| Qt apps' `FpgaController` (disp-settings, both clusters, gallery, pattern generator) | both | direct I²C | LD/PC in the shared file; legacy PC on writes `0x0070` | at start, and when the FPGA answers again after it stopped answering (their 5 s refresh reads it). **Pi mode only**: `fpd-bridge-mode.sh` stops `qt-demo-launcher` in external mode |
| als-dimmer | 3x QVue only | through the IOC's bridge | reads the shared file | re-applies on the QVue; not on these two FPGA types |
| display-hub | both | only on a client's request | nothing ("the hub keeps no state and never writes them by itself", protocol.md §6.2) | never |
| fpd-hid-bridge 0.2.0 | none | forwards `ld.get` only; `ldpc.*` and `ld_legacy.*` are refused (`bridge_refused`) | | |

Gaps this leaves, independent of Android:

- **In external mode nothing restores the Spartan-7's LD/PC.** Only the Qt apps did that, and they
  do not run in external mode. After a display power cycle the FPGA is back at LD on / PC on while
  the shared file and the page may say off.
- **A legacy panel power-on that the gateway did not make is not followed by a restore.** A
  `panel.set_power` over USB, or the Stream Deck's Display Power key (disptool, around the hub),
  leaves alpha 1, alpha 2 and the PC strength at their power-up values while the page shows the
  remembered ones.
- **Two records for one legacy FPGA.** LD/PC on-off live in the shared file, the alpha values and
  the strength in the gateway's file. The gateway reconciles them by modification time
  (`strength_note`): when the shared file is newer and says PC on, the strength is assumed to be
  the Stream Deck's and Qt apps' `0x0070`.
- **No one is told about a change.** The page sees another writer's change only when it reloads
  the values. The Stream Deck and the Qt apps follow the file.

### 2.2 What the HAL adds

The HAL is a fourth writer that runs at the same time as the page and the Stream Deck, at up to
1 Hz, and must see their changes. If it wrote around the gateway (with `ld_legacy.set` passed
through by the bridge), the page would go stale, the gateway's next restore would overwrite the
HAL's values with its own record, and on the legacy FPGA the HAL would have no way to read back
what is in effect. So the record must have one owner that every writer goes through or that every
writer's change reaches.

### 2.3 Options

**A. display-hub owns the record (recommended).**
- The hub already sits on every software path to these registers except the Stream Deck's and the
  Qt apps' direct I²C. It has sessions and events, and it serialises bus jobs on one worker per bus.
- Cost against the current rules:
  - *"The hub keeps no durable state."* It would keep one record file. There is precedent: the
    test-pattern state file (`pattern_state_file`, in `/run`) and the `board.get_identity` and
    `display.get_info` caches. The record would live in
    `/var/lib/micropanel/display-hub/ld-controls.json` (inside the `/var/lib/micropanel` bind of
    the data partition, so it survives a reboot and an A/B update; a factory reset empties it, as
    for the gateway's file today). The hub runs as root, so it can also replace the shared file
    under `/data/cluster` the way the gateway does.
  - *"The hub never writes the bus on its own."* Kept, if the restore stays a client request
    (§2.4). The hub's only self-started write today is the test-pattern auto-off; this proposal
    adds none.
  - The hub gains a file watch (inotify on `/data/cluster`) to follow the Stream Deck's and the
    Qt apps' changes. It costs no I²C.
- Writers afterwards: see §2.5.
- Size: the largest share of the work (§7), but each piece is in one place and tested on FakeBus.

**B. The bridge calls the web gateway's HTTP API; the gateway stays the owner.**
- Smallest change to the record, and the page's logic is reused as it is.
- Costs:
  - The USB path then depends on display-hub-web as well as display-hub. A gateway restart or
    crash stops the HAL's controls. The gateway is a Python HTTP server built for a browser, with a
    login, trust zones and a CSRF header; the bridge is C and has no HTTP client.
  - The gateway's bus gate refuses a second bus action instead of queueing it, so a HAL request
    at 1 Hz collides with the page's own actions and returns `busy` more often.
  - The gateway still has no events for other clients, so the HAL would have to poll the
    gateway, and the Spartan-7 restore gap stays.
- Rejected: it turns a browser back end into a system service.

**C. A shared state module or library that the gateway, the bridge and the Stream Deck all use.**
- No new owner process: each writer reads and writes the record files under the flock.
- Costs:
  - Python (gateway), C (bridge) and shell (Stream Deck) each need the same logic: the probe rule,
    "PC needs LD", the strength reconciliation and the restore. That is three copies.
  - Restore would have several possible owners racing, or a lock-holder election.
  - Events would need every client to watch the files.
  - The 0x29 guarantee would rest on every copy getting the probe right.
- Rejected.

**D. als-dimmer owns it.**
- als-dimmer already has a persistent state manager, a 500 ms loop, the QVue LD/PC restore and a
  control socket that the bridge passes through on channel 1 without an allowlist.
- Costs:
  - On the images als-dimmer runs in direct mode (`ALS_DIMMER_HUB_MODE=0`), so the legacy
    registers and the 0x1E probe would move into a second I²C path. The hub's device tier refuses
    the legacy registers on purpose (`semanticOnlyMap()`).
  - It mixes the display's picture controls into the brightness policy daemon, against the
    hub plan's direction that semantic writes move to the hub.
- Rejected.

### 2.4 Restore: who triggers it

Two ways to keep the record in the FPGA after a power loss:

1. **Client-triggered (recommended).** `ld_controls.restore` is an explicit command. It probes,
   then writes:
   - on the legacy FPGA, every value the record holds;
   - on the Spartan-7, it reads both switches and writes only those that differ.

   Callers:
   - the web gateway once after it starts (this replaces its own restore and covers the boot in
     both modes);
   - the gateway after a `panel.set_power` on;
   - the bridge after a `panel.set_power` / `panel_power` on that it handled, once its 1 s re-read
     shows on;
   - the Stream Deck's Display Power key once it goes through the hub (D5).

   The gateway's retry loop (attempts 10 s apart while the bus is reserved) moves into a small
   helper that both the gateway and the bridge use in the same way.
2. **Hub-triggered.** The hub schedules the restore itself when it sees the panel go from off to on
   in any client's `panel.*` result, or `fpga_legacy` go from absent to present. That catches more
   cases, but it is a delayed write the hub starts on its own. It breaks the rule that every
   transaction answers a request, and it can fire during a re-init that a client's restore would
   simply have waited out.

Either way the record carries an `applied` flag. The hub clears it when the FPGA may have lost the
values:
- at hub start;
- on a `panel.set_power` on;
- on a `panel.get_power` that shows a change from off to on;
- on a `device.state` change of the FPGA from absent to present.

The hub sets it after a successful restore or a full write. While `applied` is false, a set does
not skip unchanged values (§5.1), and `ld_controls.get` reports `"applied":false`, so a client can
ask for a restore.

#### 2.4.1 A display power loss that no transaction shows

**The problem.** Every trigger above depends on the hub seeing a transaction or a panel-power
command. Skipping unchanged values (§5.4, measure 1) means that a HAL in the steady state causes no
transactions at all.

If the display loses power while the Pi stays up, the legacy FPGA comes back at its power-up
values. Examples:
- the display's supply is cycled on its own;
- the FPD-Link drops and recovers;
- the 988 is lost and a power cycle of the display cures it.

After that, `applied` is still true, every later set of the same values is skipped, and nothing
reports it. On a write-only FPGA that is silent, and it lasts until some value changes. The
Spartan-7 has the same exposure between its 10 s read-backs, but there the next read-back shows
it.

**Triggers that cost no I²C.** The hub clears `applied` when any of these changes since the last
successful write or restore:

| Signal | Where | What it catches | Checked |
|---|---|---|---|
| `link_lost_count` of the hh983 driver | `/sys/module/hh983_serializer/parameters/`, the files `link.get_status` already reads | the driver's 1 s link poll (`poll_interval_ms`, default 1000) counts one loss when the 988 stops answering over the back channel or its FPD4 lock clears. A display power loss of about a second or more shows up as one of these | the hub reads the sysfs files once a second, like a `link.get_status` without a client |
| `link_retrain_ok_count`, `bus_reset_ok_count` | same | a re-train or a 988 port-0 bus recovery that brought the display side back; neither is proof of an FPGA reset, but both follow an event that can include one | same |
| The driver unloaded and loaded again (`loaded` false then true, or every counter back to 0) | same | a driver reload, around which the display side may have been reset | same |
| The flash lock released | `flock` on `/tmp/target-flash.lock`, tried non-blocking, no I²C | a firmware flash (FPGA, IOC) or the RH850's 0x0300 re-init, both of which can reset the display side | once a second, same loop |
| IOC `uptime_ms` going backwards, or `reset_factor` changing | `ioc.get_diag`, only when a client reads it (the page's MCU card on Refresh) | a reset of the display IOC, which a display power cycle causes | when it happens to be read. **Not on the 12.3" NQ1**: there `ioc.get_diag` answers `io_error` (0x66, EIO; rig, 2026-12-01), so on the first display only the driver's counters, the flash lock and the forced restore cover a power loss |

The once-a-second check reads files and tries a lock. That is no bus access, so the rule that the
hub never touches the bus on its own still holds. When `applied` goes from true to false, the hub
also sends an `ld_controls.changed` event with `"applied":false` and `"by":"hub"`. A client that
cares (the gateway, or the HAL) can then call `ld_controls.restore`.

Checked on the 12.3" NQ1 (2026-12-01): the driver runs `config_mode` 1 with `poll_interval_ms`
1000, and the three counters exist. The flash lock is looked up in `/proc/locks` (never taken: the
web firmware runner takes it with `flock -n`); on the rigs' overlay root `/proc/locks` names the
upper layer's device, so the inode alone is matched there (display-hub `e5fb1eb`). The guard's
0x1E NACK on the NQ1 is EIO, the same errno as a transient I/O error on that path. So the guard
was hardened instead of narrowed (decided 2026-12-01, display-hub feature/ld-controls): the job
that probes the FPGA type does the guard read as well (two 0x1E reads before the first legacy
write of a hub run), and once 0x1E has answered in a hub run every legacy write is refused without
I²C until the hub restarts. A second guard read in every job was judged not worth its cost.

**What still goes undetected:**
- a display power dip shorter than the driver's 1 s poll, in which the 988 keeps or regains lock
  between two polls;
- a panel power cycle made by a writer that goes around the hub. Today that is the Stream Deck's
  Display Power key (disptool); after D5 it would be only a manual disptool or i2ctransfer;
- a reset or reconfiguration of the FPGA alone, by any path that does not hold the flash lock;
- rigs where the driver's link poll does not run: it is the 983 + 988 mode (`config_mode` 1) only,
  or `poll_interval_ms` set to 0.

The legacy FPGA itself cannot help. Its only readable registers are the version (0x00, constant),
the light sensor (0x0C, a continuous value) and the ID (0x10). None of them shows a restart, and
the LD, PC and alpha registers read zeros whatever was written.

**Fallback for those cases: a low-rate forced restore.**
- The web gateway, which runs in both modes, calls `ld_controls.restore` with `"force":true` once
  every 60 s while the record holds a value other than the power-up default.
- On the legacy FPGA that is one 0x1E probe plus at most 4 writes per minute: about 0.08
  transactions per second.
- On the Spartan-7 a restore reads both switches and writes only a difference: 2 reads a minute,
  about 0.03 per second.
- It is skipped while the flash lock is held, and it never runs inside the post-boot window that
  the restore at gateway start already covers.
- The worst case is then a wrong state for up to a minute, instead of until the next change.
- The alternative of leaving it to the HAL's own `ld_controls.restore` is rejected as the only
  measure: the page and the Stream Deck have no HAL, and on the first display the HAL may not be
  running at all.
- The interval is a gateway setting (`ld_controls_refresh_s`, 0 = off). Whether 60 s is the right
  default is **Q14**.

### 2.5 Every writer afterwards (option A)

| Writer | Afterwards |
|---|---|
| HAL (USB) | `ld_controls.get` / `ld_controls.set` on channel 2; follows changes through the channel-3 `ld_controls` event |
| Web gateway | its `ldpc.*` and `ld_legacy.*` actions call `ld_controls.*` (the action names and replies of api.md stay, so the page needs little change); its own file and its restore code go; on first start of the new hub the record is seeded from the gateway's file and the shared file (one-time migration in the hub); the page gets the hub event through the gateway's state stream, so it updates when the HAL or the Stream Deck changes a value |
| Stream Deck LD / PC keys | `display-hub-ctl ld_controls.set` in place of disptool (removes its per-press IOC and 0x1E probes from the bus); the key still follows the shared file, which the hub keeps in step |
| Stream Deck Display Power key | hub `panel.set_power`, then `ld_controls.restore` |
| Qt apps | unchanged. They run only in Pi mode, keep writing LD/PC directly and into the shared file, and re-apply from it. The hub follows the file: a change is adopted into the record and sent as an event with `"by":"shared_file"`. A legacy PC on from them sets the record's strength to `0x0070`, as the gateway assumes today. Their direct writes never touch alpha |
| als-dimmer | unchanged (QVue only) |
| display-hub `ldpc.set` / `ld_legacy.set` | kept for compatibility, and they update the record too, so an older client stays consistent; documented as superseded by `ld_controls.*` |

---

## 3. The USB contract

### 3.1 Where it goes

The HAL already speaks the hub's request shape on channel 2 (`als.read`), and channel 2 exists to
pass hub commands through under the bridge's allowlist and limits. So the new commands are hub
commands, forwarded by the bridge. There is no bridge-specific translation and no new channel-0
command. The page, `display-hub-ctl` and the HAL then use one contract.

### 3.2 Capabilities

`hub.get_capabilities` (no I²C, already allowed on channel 2) gets a feature entry:

```json
"ld_controls": {"state": "supported", "fpga": "legacy", "controls": {
    "ld":          {"type": "bool", "readable": false},
    "pc":          {"type": "bool", "readable": false, "needs": "ld"},
    "pc_strength": {"type": "int", "min": 1, "max": 511, "default": 112, "readable": false},
    "alpha1":      {"type": "int", "min": 0, "max": 255, "default": 32, "recommended": [32, 128], "readable": false},
    "alpha2":      {"type": "int", "min": 0, "max": 255, "default": 64, "recommended": [64, 176], "readable": false}}}
```

- On a Spartan-7: `"fpga":"spartan7"` with `ld` and `pc` only, both `"readable":true`.
- `fpga` comes from the hub's device states (no I²C): `0x1E` present gives `spartan7`; `0x1D`
  present with `0x1E` absent gives `legacy`.
- While either state is still unknown, `fpga` is `"unknown"` with `"reason":"probe_pending"`. The
  first `ld_controls.get` makes the probe (1-2 reads) and settles it. This is the same rule the
  gateway's `controls.ld_legacy` follows today.
- A profile without the `ld` or `ld_legacy` feature gives `"state":"absent"`.
- `readable` answers the question "is this value read from the device or remembered". Each value in
  a reply also carries its own `source`.

### 3.3 `ld_controls.get` and `ld_controls.set`

```json
→ {"v":1,"id":7,"cmd":"ld_controls.get"}
← {"v":1,"id":7,"ok":true,"data":{
     "fpga":"legacy", "applied":true, "revision":42,
     "controls":{
       "ld":          {"value":true, "source":"remembered", "age_s":312.0},
       "pc":          {"value":true, "source":"remembered", "age_s":312.0},
       "pc_strength": {"value":160,  "source":"remembered", "age_s":312.0},
       "alpha1":      {"value":32,   "source":"default"},
       "alpha2":      {"value":96,   "source":"remembered", "age_s":40.5}}}}
```

- **`source`** is one of:
  - `device`: read back from the FPGA `age_s` ago (Spartan-7 only);
  - `remembered`: last written by a writer the hub knows of;
  - `default`: never set since the record began, so the FPGA's power-up value is assumed.
- **`revision`** increases with every change of the record from any writer. The event carries it,
  so a client can drop an event older than a reply it already has.
- **The cost of a get:**
  - legacy: no I²C, except the one probe while `fpga` is unknown;
  - Spartan-7: the record, with a real read of both switches (2 reads) only when the last one is
    older than 10 s.

  Either way a 1 Hz get is cheap.

```json
→ {"v":1,"id":8,"cmd":"ld_controls.set","params":{"alpha1":48,"pc_strength":200}}
← {"v":1,"id":8,"ok":true,"data":{ ...as get..., "written":{"alpha1":48,"pc_strength":200,"pc":true},
                                   "unchanged":[], "requested":{"alpha1":48,"pc_strength":200}}}
```

- Any subset of `ld`, `pc`, `pc_strength`, `alpha1`, `alpha2`.
- The values are applied in one bus job. `written` is what went to the FPGA; `unchanged` names the
  requested values that were skipped because the record already held them while `applied` was true.
- The Spartan-7 reply carries the read-back values with `"source":"device"`.

`ld_controls.restore` takes an optional `"force":true`, which writes every remembered value on the legacy FPGA even while `applied` is true (§2.4.1). It replies like a get, plus `written`.

### 3.4 Client rules, enforced in one place: the hub

| Rule | Behaviour | Today |
|---|---|---|
| PC on needs LD on | `pc:true` with LD off (after this request) is refused: `unsupported`, `reason` `ld_off`, no write | gateway (both FPGAs), disp-settings, Stream Deck (key greyed out) |
| LD off takes PC off | `ld:false` also writes PC off; the reply's `written` shows it | gateway, legacy only. **D4**: on both FPGAs |
| `pc_strength` while PC is off | remembered only, written when PC is switched on | gateway (legacy) |
| `pc_strength` alone while PC is on | written | gateway (legacy) |
| `pc_strength` with `pc:false` | `bad_params` | hub `ld_legacy.set` |
| A control the FPGA lacks | `unsupported`, `reason` `control_absent` (`field` names it) | new |
| Range | `bad_params` with `field` | gateway and hub |
| Never a legacy `0x29` write where `0x1E` answers | the probe before every legacy write job; `unsupported`, `reason` `fpga_new_present` | hub `ld_legacy.set` |

The gateway keeps its own checks only where they make better messages for the page. The hub's
check is the one that holds for every client.

### 3.5 Error model

These are the hub's existing codes, passed through in the hub's shape. A client needs one error
path.

| Code / reason | Meaning for the HAL |
|---|---|
| `bad_params` (`field`) | fix the request |
| `unsupported` / `ld_off`, `control_absent`, `feature_absent`, `fpga_new_present`, `bridge_refused` | not possible on this display or bridge; do not retry |
| `busy` / `flash_lock` | the display bus is reserved (firmware flash, or the boot re-init); show the controls as busy, try again after at least 5 s |
| `busy` / `backoff` | the bridge's 5 s back-off after a `flash_lock`; same |
| `busy` / `in_flight` | the bridge has one bus request out already (only after a timeout, since a host sends one request at a time); try again after 1 s |
| `busy` / `rate_limited` | over the bridge's write limit (§5.6); keep only the latest wanted values and send them after 1 s |
| `io_error`, `device_absent` | the FPGA did not answer; the record is unchanged for the values not written, and the reply's `written` says what was |
| `internal` / `hub_down` | display-hub is not reachable |

### 3.6 Versions and compatibility

- **Hub:** protocol stays 1 (new commands, a new event and a new feature are additive under
  protocol.md's rules); `hub_version` 0.1.0 → 0.2.0.
- **Bridge:** 0.2.0 → 0.3.0. Under `hid-control-protocol.md` §10 new commands and events are not
  breaking.
  - `get_info` gains `"features":["ld_controls","lux_event"]`, so a host detects support by
    capability and not by comparing versions.
- **A 0.2.0 host on a 0.3.0 bridge:** unchanged behaviour.
- **A 0.3.0 host (the HAL) on a 0.2.0 bridge:** `features` is missing, `ld_controls.*` answers
  `bridge_refused`, and subscribing to `ld_controls` or `lux` answers `bad_params`
  (`unknown event`). The HAL then reports the controls as unavailable and keeps its brightness and
  lux loop as in the sample.

---

## 4. Events

Two new channel-3 events, under the existing subscribe rules (a snapshot first, events only on a
change, the 32-entry queue, `overflow`):

| Event | `data` | Source | I²C |
|---|---|---|---|
| `ld_controls` | `{"revision":43, "by":"usb"\|"web"\|"streamdeck"\|"shared_file"\|"restore"\|"hub", "controls":{...as get...}, "applied":true}` | the hub's new `ld_controls.changed` event, which the bridge subscribes to while a host has `ld_controls` subscribed | none: the hub sends it when the record changes, whether through any client's set or restore or through the shared file changing |
| `lux` | `{"lux":412.5, "valid":true, "age_s":0.4}` | the bridge's existing 1 Hz als-dimmer `get_status` poll (it already runs while `brightness`, `mode` or `privacy` is subscribed; it now also runs for `lux`) | none on 14.6"; see below for 12.3" |

- `by` is the hub session's client name. Clients name themselves in `hub.subscribe` or a new
  `hub.hello`; a client without a name is `"hub"`. It lets a HAL ignore the echo of its own write.
- **A lux event is sent when lux changed** by more than 1 lux or 2 % (whichever is larger) since
  the last one sent, at most once per second, and at least every 10 s while subscribed. The 10 s
  sends act as a heartbeat, so a steady room does not look like a dead link.
- **Lux in manual mode on the 12.3" NQ1.** Its als-dimmer config
  (`config_fpga_opti4001_dimmer2048_12_3_nq1v1.json`, chosen by `pi-config-txt.sh` for `12.3-nq1`
  and `12.3-nq1v1.1`) has `"minimal_i2c": true`. In manual mode als-dimmer then stops reading the
  sensor, and `get_status`'s `lux` stays at its last auto-mode value. A HAL that sets manual mode
  to own brightness (as the sample suggests) would get a stale lux. Recommended (Q7):
  - als-dimmer adds `lux_age_ms` to `get_status`;
  - while a host has `lux` subscribed and that age passes 2 s, the bridge reads hub `als.read`
    under its existing 2 s floor.

  On 0x1D 0x0C that read is a split read (two transactions), so this costs about 1 remote
  transaction per second, only in that mode and only while subscribed. The 14.6" configs have
  `minimal_i2c` false, so lux there is always live.
- The HAL sample's open item "whether lux in `get_status` stays live in manual mode" is answered by
  this: yes on 14.6", no on 12.3" NQ1.

### 4.1 Brightness in percent and in nits

**The existing commands do the job, and no new command is needed.** Channel 1 passes every
als-dimmer command through without an allowlist (§5 of the HID protocol). These three already
exist in als-dimmer (`src/main.cpp`, `src/json_protocol.cpp`):

| Command | Reply with a nits table loaded | Reply without one | Bridge limits |
|---|---|---|---|
| `get_absolute_brightness` | `data`: `brightness_pct`, `calibrated: true`, `nits` (from the table, times the thermal factor and the LD profile's factor) | `data`: `brightness_pct`, `calibrated: false`, `nits: null`. Status `success` | none (no I²C) |
| `set_absolute_brightness` `{"nits": N}` | `data`: `brightness_pct` chosen, `target_nits`, `actual_nits`, `clamped` (true when N is outside the table's range). In auto mode it switches to `manual_temporary`, as `set_brightness` does | `{"status":"error", "message":"Calibration table not loaded; cannot map nits to brightness", "data":{"error_code":"CALIBRATION_NOT_LOADED"}}`. Nothing changes | a write: at most 10 per second, under the one-in-flight rule |
| `get_calibration_info` | `data`: `calibrated: true`, `min_nits`, `max_nits`, `label`, `output_type`, `row_count`, plus the thermal fields | `calibrated: false`, `min_nits` / `max_nits` `null`, `label` and `output_type` `""`, `row_count` 0 | none |

`get_status` (the 1 Hz poll) also carries `calibrated`, and `nits` (`null` when `calibrated` is
false). These are als-dimmer's own error shapes. The bridge adds `code` only to the errors it
makes itself, so the HAL reads `data.error_code` for als-dimmer's errors.

**While a calibration runs** (display-hub-web `docs/calibration-plan.md`, from image 2.73), the
page's brightness sweep holds the brightness: every write on channel 1 (`set_brightness`,
`adjust_brightness`, `set_absolute_brightness`, `set_mode`, `set_ld_dynamic`,
`set_privacy_level`, `set_privacy_mode`) answers `{"status":"error", "message":"Held by
calibration: ...", "data":{"error_code":"HELD", "owner":"calibration", "left_s":N}}` and changes
nothing. Reads are answered as usual, and `get_status` shows `"held":{"owner","left_s"}`. The HAL
treats `HELD` as "calibration running, try again later" (not a failure), and should not retry
faster than once per `left_s`. When the run ends, `get_calibration_info` may report a new,
measured table: read it again then.

**What is missing.** The real gap is not the uncalibrated case. It is the case of a reference table
being loaded:

- **On the 12.3" NQ1 rig, `calibrated` is very likely `true` before anyone has calibrated it.**
  - Its als-dimmer config enables `brightness_to_nits` with `calibrations/dimmer_12_3_nq1v1.csv`.
    The image ships that table: a sweep of another 12.3" NQ1 v1 unit, dated 2026-04-30, label
    `warm`.
  - The image seeds the device's calibration directory with the shipped tables
    (`PERSISTENCE.md`: "the image's reference tables" until Brightness Calibration replaces the
    panel's table).
  - So als-dimmer loads a table and reports `nits` that may be 5-15 % off for this unit (the
    config's own comment).
  - `get_calibration_info` cannot tell the two cases apart: the shipped table has the same metadata
    form as a sweep made on the Pi (`script=als-dimmer-sweep-child.py`, `label`, `timestamp`), and
    als-dimmer reports only `label` and `output_type` from it.
  - This comes from the code and the image layout, not from the rig. To confirm it on the rig, check
    that `get_calibration_info` says `calibrated: true` with `label` `warm`, and that the rig's
    `dimmer_12_3_nq1v1.csv` still has the `timestamp=2026-04-30...` header of the shipped table.
- **The brightness event drops `calibrated`.** The bridge's `brightness` event carries `nits` only
  when it is a number, so a missing `nits` can mean "not calibrated" or "an older bridge".
- **Capabilities:** the hub's `backlight` feature says nothing about calibration, and should not.
  The table is als-dimmer's, so the facts belong in als-dimmer's replies.

**Proposed (small, no new command):**

1. **The table's provenance:**
   - The shipped reference tables get a metadata line `# provenance=reference`.
   - The Pi-side sweep (`br-wrapper/package/disp-tester/src/als-dimmer-sweep-child.py`) writes
     `# provenance=measured` and the display IOC's short serial (`# unit=<serial>`, which
     `board.get_identity` provides).
   - als-dimmer adds these to `get_calibration_info` and `get_status`:
     - `calibration_source`: `"measured"`, `"reference"`, or `"unknown"` for a table without the
       line;
     - `calibration_unit`;
     - `calibration_timestamp`.
2. **The bridge's `brightness` event** carries `"calibrated"` and `"calibration_source"` next to
   `percent` and `nits`.
3. **The HAL's rule:** trust `nits` and use `set_absolute_brightness` only when `calibrated` is true
   and `calibration_source` is `measured`. Otherwise drive percent and treat nits as an estimate
   at most. A recalibration restarts als-dimmer (PERSISTENCE.md); the HAL sees the new source in the
   next brightness event and can re-read `get_calibration_info`.

Until item 1 is in, the HAL can only be told out of band whether the rig is calibrated. The owner's
calibration with the i1 Display Pro replaces the table and so changes `timestamp` and `row_count`.

---

## 5. The 1 Hz budget

### 5.1 What is known

| Observation | Source |
|---|---|
| **Unsafe:** 2 `display.get_info` per second right after the boot re-init (13 reads each: 8 remote on `0x1E` and `0x66`, 5 local on `0x67`; about 26 extra reads per second) lost the 988 back channel in 2 of 6 cold boots, at 30.4 s, when streamdeck-ctrl's pollers start | `usb-phase2-plan.md`, rig finding 2026-11-27 (12.3") |
| **Safe:** one `display.get_info` per 10 s (1.3 reads/s, 0.8 remote): 0 of 4 boots. No client: 0 of 7 | same |
| **Background traffic on the 12.3" rig** (30 s trace, als-dimmer and streamdeck-ctrl running, per process, in "transfers" as recorded): hh983 driver ~16/s on `0x18` / `0x2C`, plus a `0x1E` read every ~5 s; Stream Deck disptool ~14/s on `0x66`; als-dimmer ~3.5/s | display-hub `docs/devices.md` §1.1 |
| The re-init window: the bus is reserved from about 7.0-7.3 s to 22.4-23.0 s after power-on; every hub request in it is answered busy | `usb-phase2-plan.md`, 10 cold boots |

There is no measurement between 0.8 and 16 extra remote reads per second. The figures below are
compared against both ends, and the soak in §6 settles where the HAL's load falls.

### 5.2 Cost per request, from the code on `main`

| Request | Remote transactions |
|---|---|
| hub `ld_legacy.set`, today | probe: `0x1E` 1-byte read (fails on the legacy FPGA) + `0x1D` 4-byte version read; then 1 write per value (`0x29`, `0x2A`, `0x2B`, `0x47`): **2 reads + 1-4 writes** |
| hub `ldpc.set`, today | 1-2 writes + 2 reads |
| hub `ldpc.get` | 2 reads |
| als-dimmer `set_brightness` | at least 1 write of `0x1D 0x35` when the output changes (more if it fades; to be counted in the soak) |
| als-dimmer `get_status` | none (its own loop reads lux: every 500 ms on 14.6"; on 12.3" in auto mode only) |
| hub `als.read` on `0x1D 0x0C` | 1 split read = 2 transactions (bridge floor 2 s) |

### 5.3 Worst case, without the measures

The HAL sends, every second, a get and a separate set for each control, plus a brightness write
and a lux read (lux from `get_status`).

| Display | Per second | Remote transactions/s |
|---|---|---|
| Legacy (12.3" NQ1) | 4 sets (LD; PC with strength; alpha 1; alpha 2), each 2 reads + 1 write; gets free; brightness 1 write; in manual mode `als.read` 2 per 2 s | **≈ 14** (9 reads, 5 writes) |
| Spartan-7 (14.6") | 2 sets (LD, PC), each 1 write + 2 reads; get: 2 reads per 2 s (bridge floor); brightness 1 write | **≈ 8** (5 reads, 3 writes) |

Both sit between the safe and the unsafe figures. On the legacy FPGA the reads alone are more than
half the unsafe case's remote reads. That is not acceptable without proof.

### 5.4 The measures

1. **No rewrite of an unchanged value.** While `applied` is true, the hub skips any requested value
   that equals the record. This is allowed for semantic commands; the "never changes a request"
   rule is the device tier's (protocol.md §4).
   - A HAL that sends its full state every second costs nothing in the steady state.
   - On the legacy FPGA, skipping relies on the record being in the FPGA. That is why `applied`
     exists (§2.4), with triggers that cost no I²C for a power loss no transaction shows (§2.4.1).
     Once a power loss is suspected, the first set writes everything.
   - What no trigger catches is covered by the gateway's forced restore once a minute (§2.4.1),
     about 0.08 transactions per second on the legacy FPGA. That is to be added to §5.5's figures.
2. **One bus job per set, with every value in it.** The HAL sends one `ld_controls.set` with all
   the values it wants to change, not one per control.
   - The hub runs it as one job: at most one probe and up to 4 writes.
   - A HAL that sends separate sets still works, under the bridge's write limit (6).
3. **Trim the legacy probe to what the guarantee needs.** The guarantee is "never write `0x29`
   where `0x1E` answers". Only the `0x1E` read decides that.
   - The `0x1D` version read before every write only reports a missing FPGA, and the write itself
     fails with `io_error` in that case.
   - So the probe in a set or restore job becomes the `0x1E` read alone. `ld_legacy.probe` and
     `ld_controls.get` while `fpga` is unknown keep both reads.
   - The `0x1E` check stays **in the same bus job, right before the writes**. It is never cached
     across jobs: between two jobs a display can be swapped or a bitstream reloaded, and the
     flash lock does not cover every such case. This weakens nothing and halves the probe.
   - Skipping the probe altogether, or caching it, is assessed and rejected for the reason just
     given.
4. **Spartan-7 read-back.** It stays in the set job: 2 reads, which also detect a bitstream without
   the switch (`null`). A get is answered from the record with a real read at most every 10 s.
5. **Boot and flash lock.** These rules stay as they are:
   - the hub answers `busy` / `flash_lock` with no transaction while the lock is held;
   - the bridge backs off 5 s;
   - the bridge unit starts after `dip-switch-resolution.service`.

   A further quiet window after the lock is released is not proposed yet. The unsafe case was
   measured at 30.4 s, about 7 s after the release, and was 3 times this budget. If the soak shows
   losses in that window, add a configurable `post_reinit_quiet_s` in which the hub answers
   `busy` / `settling` to `ld_controls.set` (Q9).
6. **Bridge limits for the new commands** (§7 of the HID protocol gains rows):
   - `ld_controls.set`: at most 2 per second, under the one-in-flight rule shared with channel-1
     writes and the other channel-2 bus requests. The answer when exceeded is
     `busy` / `rate_limited`.
   - `ld_controls.restore`: at most 1 per 10 s.
   - `ld_controls.get`: passed to the hub without a bridge cache. The hub answers from the record
     and does the 10 s Spartan-7 floor itself.
7. **Rate-limited replies:** the HAL keeps only the latest wanted values (latest wins, as the page's
   sliders do) and sends them after 1 s. It never queues every intermediate value and never
   retries in a loop.
8. **Brightness and als-dimmer's loop.** The bridge's one-in-flight rule covers a HAL's brightness
   write and its LD write. als-dimmer runs in direct mode on the images, so its own loop is not
   serialised with hub jobs beyond the kernel adapter's per-transaction lock. That is the situation
   today with the page and the Stream Deck too. The soak counts it rather than this proposal
   changing it.
9. **Persisting on change, with a debounce.** The hub writes its record file and the shared file at
   most once per 5 s each, always with the latest values (temp file, fsync, rename, as today). It
   also writes them at stop (SIGTERM).
   - A 1 Hz writer that changes values every second then causes at most 24 small file replacements
     a minute on the data partition, instead of 120.
   - A change within the last 5 s before a power cut is lost. The FPGA lost it too.
   - The Stream Deck key follows the shared file up to 5 s late; the events are immediate.

### 5.5 Worst case with the measures

| Display | Steady state (values sent but unchanged) | Every value changes every second |
|---|---|---|
| Legacy | 0, plus brightness writes when it changes | 1 read (`0x1E`) + 4 writes + 1 brightness write ≈ **6/s** (1 read); + 1/s for `als.read` in 12.3" manual mode with a lux subscriber |
| Spartan-7 | 0 + one 2-read refresh per 10 s (0.2/s) | 2 writes + 2 reads + 1 brightness write ≈ **5/s** (2 reads) |

That is, at most about a third of the unsafe case's remote reads per second, and mostly writes. The
realistic load (a HAL that sends its state at 1 Hz and changes it rarely) is close to the safe case.

---

## 6. How we prove it

### 6.1 Rigs and host

- **First the 12.3" NQ1 (legacy FPGA)**, the owner's first display for the Android board, and the
  CS2.0 983 rig it will use. **Then a 14.6" (Spartan-7)** before any Spartan-7 display goes to the
  Android team. The FPGA-neutral contract is the same on both, but only the legacy run gates the
  first delivery.
- **A PC stands in for the Android board** in external mode: DP into the 983 and USB-C into the
  Pi, exactly the `pc-source` setup that exists today. Everything up to the HID node is the same.
  - What it cannot test: the Qualcomm board's USB host controller and its hidraw handling, the
    Android ueventd and SELinux rules, and the HAL code itself.
  - Those come in a short repeat of §6.3 with the board once it exists.
- **Load generator:** `host/fpd-ctl soak` (new), using the same framing as the HAL sample. Every
  second it sends:
  - `ld_controls.get`;
  - `ld_controls.set`, in two phases: values changed every second (all controls), then the same
    values every second (unchanged);
  - als-dimmer `get_status`;
  - `set_brightness`, alternating between two levels, and in a second phase
    `set_absolute_brightness` (with the table the rig has at that time);

  and it subscribes to `ld_controls`, `lux`, `brightness` and `panel_power`.
- **Background, on together:** als-dimmer in auto mode for part of the run and manual mode for the
  rest; the web page open on the Display tab with its state stream; the Stream Deck connected; and
  a few Stream Deck key presses and page changes during the run, to check that the HAL sees them.

### 6.2 Baseline first

The same rig, the same boots and the same duration, with no USB load (the web page and the Stream
Deck as usual). The pass criteria compare against this, not against zero.

### 6.3 Runs per rig

1. **Cold boots:** 20, done by the owner (only the owner power-cycles a rig). The soak tool starts
   as soon as the gadget enumerates and keeps going through the re-init window, which is the
   window that failed before.
2. **Soak:** 8 h continuous.
3. **Panel power cycles over USB:** 10. Check that the restore follows (see "Values in effect" in
   §6.4 for how).
4. **Display power alone, with the Pi up:** 10 cycles of the display's own supply, by the owner,
   while the soak tool sends the same values every second. This is the steady state in which no
   transaction would show the loss.
   - Half of the cycles are at least 3 s long, which the driver's link poll should see. The time
     from power-on until the values are back in the FPGA (an `applied:false` event, then the
     restore) should be under 15 s.
   - Half are as short as the supply allows, to find out whether the poll misses them. When it
     does, the 60 s forced restore must bring the values back within 60 s.
   - Record which trigger fired each time (hub log), and whether IOC `uptime_ms` restarted.
   - **Watch for flicker from the 60 s forced restore** on the legacy FPGA, which rewrites
     unchanged values. If the vendor FPGA glitches visibly on a rewrite of LD or PC, the interval
     or the set of registers that the forced restore rewrites has to change.
     **Done on the 12.3" NQ1 (2026-12-01): no flicker.** The rig's camera at fixed exposure
     (640x480, 30 fps, 12 s), two forced restores of the unchanged record at about 4 s and 8 s:
     the centre patch's frame luminance stayed flat within 0.2 of 140, with no single-frame dip.
     Control with the same method: `ld:false`, then `ld:true,pc:true` gave a step from 140 to about
     153-162 and back, so the method sees a real change.
5. **Bus trace:** a 60 s kernel I²C trace at peak load (the changing-values phase). Count the hub's
   transactions per second per address against §5.5.

### 6.4 What is counted, and the pass criteria

| Counted | Where | Pass |
|---|---|---|
| Back-channel losses (`988 unreachable over the back channel`) | journal, every boot and the soak | **0** on all 20 boots and the 8 h, per rig |
| `link_lost_count`, `link_retrain_count`, `bus_wedge_count`, `bus_reset_count` | `link_status` over USB, start and end | no increase beyond the baseline run |
| I²C errors | hub `hub.get_info` `bus.main.errors` / `errors_by_addr` | not above the baseline rate. The 0x1E guard read before every legacy write fails by design; the hub counts it in `expected_absent` (by address), not in `errors`, and the soak reports it apart: one per legacy write job, nothing else (decided 2026-12-01, display-hub `f87291f`) |
| Touch gaps | the PC's touch frame counter during the soak (the existing §7.1 check) | no gap attributable to the control channel |
| Busy replies, by reason | the soak tool | `flash_lock` / `backoff` only inside the re-init window; no `in_flight`; `rate_limited` only in a deliberate over-limit test |
| Reply time | the soak tool | every reply within 3 s (the bridge's bound); p99 reported |
| Event delivery | the soak tool | every change by the HAL, the page or the Stream Deck shows as an `ld_controls` event within 2 s, with the right `by` |
| Hub transactions per second | the 60 s trace | within §5.5 |
| Values in effect | the Spartan-7 read-back vs the record; on the legacy FPGA, a visual check after each restore and power cycle (below) | no mismatch |
| Power losses caught (§6.3 step 4) | hub log, events | each loss of 3 s or more is followed by `applied:false` and a restore within 15 s; every loss is corrected within 60 s |

**Making a wrong state obvious on the legacy FPGA.** The FPGA's registers cannot be read, so the
check is by eye, and the record is chosen so that the power-up state looks clearly different from
it. The power-up state is LD on, PC on at 0x0070, alpha 1 0x20 and alpha 2 0x40.

- **Record under test:** LD off, PC off, alpha 1 0x80, alpha 2 0xB0. These are the far ends of the
  vendor's recommended ranges.
- **Test picture,** shown by the PC source: a small white square on a black background, and a
  grey ramp.
  - With LD on (the power-up state), the backlight dims zone by zone: the black around the square
    is darker, with a visible halo.
  - With LD off, the black is uniformly raised.
  - That difference is visible from across the bench, and in a photo from the rig's camera taken
    at the same exposure each time.
  - The alpha and PC differences are subtler and are not relied on alone.
- **A second record**, LD on with PC on at 0x01FF, checks the PC path against the power-up 0x0070
  on the grey ramp.
- **Confirming that the display restarted:** none of the legacy FPGA's readable registers can show
  a restart. The version at 0x00 is constant and the light sensor at 0x0C is a continuous value.
  - The confirmation comes from outside the FPGA: IOC `uptime_ms` through `ioc.get_diag`, if the
    12.3" NQ1's IOC firmware has it; otherwise the driver's `link_lost_count` and the hub log.
  - A rig camera photo before and after each cycle is the record of what was in effect.

---

## 7. Work breakdown

The order matters: the hub first, then the gateway, so that there is never a second record.

| # | Component | Work | Size |
|---|---|---|---|
| 1 | display-hub | The record:<br>• loading and one-time migration from the gateway's file and the shared file<br>• debounced saving to both files<br>• inotify on `/data/cluster`<br>• the `applied` flag and its triggers<br><br>Commands and events:<br>• `ld_controls.get` / `.set` / `.restore` with the rules of §3.4<br>• the trimmed probe<br>• the 10 s Spartan-7 floor<br>• the `ld_controls` feature in the capabilities<br>• the `ld_controls.changed` event with `by` and `revision`<br>• client names<br><br>Compatibility, tests, docs:<br>• `ldpc.set` / `ld_legacy.set` update the record<br>• the flock on `/tmp/fpga-ldpc.lock` as the gateway takes it<br>• unit tests on FakeBus<br>• protocol.md and devices.md | large (about 2-3 days with tests) |
| 2 | display-hub-web | `ldpc.*` / `ld_legacy.*` actions call `ld_controls.*`; restore calls go through `ld_controls.restore` (at its start and after its power-on); its file and reconciliation code go; the hub event reaches the page through the state stream; api.md §6.2 / §6.2b; tests against the fake hub | medium (1-1.5 days) |
| 3 | fpd-hid-bridge | The allowlist entries and the limits of §5.4 (6); events `ld_controls` and `lux` (including the `als.read` fallback for stale lux); restore after a USB panel power-on; `features` in `get_info`; version 0.3.0; `hid-control-protocol.md` §6-§8 and §10; tests in `tests/test_control.py`; `fpd-ctl soak` | medium (1.5-2 days) |
| 4 | streamdeck-ctrl | The LD/PC keys and the Display Power key through `display-hub-ctl`, keeping the file-based key state | small (half a day) |
| 5 | als-dimmer, disp-tester | `lux_age_ms` in `get_status` (if Q7 is answered as recommended); `calibration_source` / `_unit` / `_timestamp` in `get_status` and `get_calibration_info`; `# provenance=reference` in the shipped tables; the sweep writes `provenance=measured` and the unit (§4.1); the bridge's brightness event carries `calibrated` and `calibration_source` (part of row 3) | small (half a day to a day) |
| 6 | Qt apps | none | |
| 7 | Rig work | The §6 runs on both rigs, with the owner doing the power cycles | about 2 days of rig time |
| 8 | HAL sample | See below | small |

**What the HAL sample needs added:**
- channel-2 requests (`{"v":1,"id":N,"cmd":...}`) next to channel 1, with the hub's error shape;
- capability detection: `get_info.features`, then `hub.get_capabilities.features.ld_controls`
  (which controls exist, ranges, `readable`);
- `getControls()` / `setControls(partial)` built on `ld_controls.get` / `.set`, sending one set with
  every changed value, latest wins when the reply is `rate_limited`;
- a channel-3 reader: subscribe to `ld_controls`, `lux` and `brightness` after every open and after
  a `bridge` started event; handle `overflow` by re-reading; drop events whose `revision` is older
  than the last reply;
- in its manual-mode note: the 12.3" lux caveat of §4;
- brightness in nits: `get_absolute_brightness`, `set_absolute_brightness` and
  `get_calibration_info` on channel 1, with the trust rule of §4.1, and percent as the fallback;
  `data.error_code` `CALIBRATION_NOT_LOADED` handled;
- `data.error_code` `HELD` handled as "calibration running, try later" (from 2.73);
- AIDL surface suggestions: `getDisplayControls()`, `setDisplayControls()`, and a callback for
  changes.

---

## 8. Questions the owner decided

All decided on 2026-12-01 as recommended. They are kept with their reasoning for the
implementation.

1. **Q1. Who owns the record?** *Recommended:* display-hub (§2.3 A).
2. **Q2. Should the hub ever trigger a restore by itself** (on a panel off-to-on it observes, or
   the FPGA reappearing)? *Recommended:* no. The restore is client-triggered (§2.4); revisit only
   if the soak shows missed restores.
3. **Q3. Does "alpha" mean anything on the Spartan-7?** Its LD tuning registers (`ld_alpha`,
   `pc_tune`, ...) belong to als-dimmer's dynamic LD and are written by it. *Recommended:* the
   Spartan-7 reports alpha 1 / alpha 2 and PC strength as absent. If the Dolby team needs LD tuning
   on the Spartan-7, that is a separate proposal about als-dimmer's ownership.
4. **Q4. "LD off takes PC off" on the Spartan-7 too?** Today only the legacy path does it.
   *Recommended:* yes, one rule for both (D4).
5. **Q5. Stream Deck LD/PC and Display Power keys through the hub?** *Recommended:* yes (D5). It
   removes their per-press probes from the bus and closes the "power-on without restore" gap.
6. **Q6. (Decided: the last write wins, and everyone sees it.)** What remains is a choice of
   mechanism: there is no ownership lock for the HAL. A HAL that wants to insist can re-apply after
   an event whose `by` is not its own.
7. **Q7. Lux on the 12.3" NQ1 in manual mode:** *Recommended:* als-dimmer reports `lux_age_ms` and
   the bridge falls back to `als.read` under its 2 s floor (about 1 remote transaction per second,
   only then). The alternative, `minimal_i2c: false` in that config, costs about 4 transactions
   per second all the time.
8. **Q8. Brightness mode on Android:** in auto mode a HAL write (percent or nits) is a temporary
   override (`manual_temporary`). *Recommended:* the HAL decides at start; the sample documents both
   modes. Related decision **D8**: the provenance of the nits table (§4.1), so the HAL can tell a
   measured calibration from the shipped reference table.
9. **Q9. A quiet window after the boot re-init for these writes?** *Recommended:* not until the
   soak shows a need. The bridge already starts after the re-init and the hub refuses during it.
10. **Q10. The persistence debounce:** *Recommended:* 5 s for both files, with a flush at stop.
11. **Q11. The soak's scale:** *Recommended:* 20 cold boots and 8 h per rig, and the pass criteria
    of §6.4: zero back-channel losses, everything else not worse than the baseline.
12. **Q12. The 12.3" NQ1 is the first display (decided).** *Recommended:* run the soak on the exact
    unit and 983 board that go to the Android team. A swap afterwards repeats §6.3 steps 1, 4 and 5.
13. **Q13. The 12.3" rig's nits before calibration:** if the check in §4.1 confirms that it reports
    nits from the shipped reference table, should the HAL be allowed to use them as an estimate?
    *Recommended:* only for display, never for `set_absolute_brightness`, until the owner's
    i1 Display Pro calibration is in and `calibration_source` says `measured`.
14. **Q14. The forced restore for power losses no signal shows (§2.4.1):** *Recommended:* the
    gateway calls it every 60 s while the record differs from the power-up defaults, about 0.08
    transactions per second on the legacy FPGA. Lengthen the interval if the soak (§6.3 step 4)
    shows that the free triggers catch every loss that matters; shorten it if a minute of wrong
    picture is too long for the Dolby team.
