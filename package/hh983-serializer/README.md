# hh983-serializer

Kernel driver for the TI DS90UH983 serializer on the 983HH adapter, with the 984 (`config_mode=0`),
the 988 (`config_mode=1`) or the 988 in video-only use (`config_mode=2`) behind it. It brings the
link up, routes the touch controller and the panel FPGA through the 983's target slots, and runs a
1 s poll that watches the link and the video. Built out of tree by misc-tools'
`custom-pi-kernel-builder` (`04-build-drivers.sh`, `DRIVERS_DIR`) for the image's kernel.

## Mode 1 (983 + 988): the two faults behind the 988, and what the driver does

| | Fault A (2026-10-05) | Fault B (2026-10-07) |
| --- | --- | --- |
| 988 registers (0x2C) | time out | answer (~20 ms) |
| FPGA 0x1D/0x1E, display MCU 0x66, PMICs, an empty address | time out (~500 ms) | time out (~500 ms) |
| Touch (988 port 1) | works, sluggish while the poll runs | works |
| Picture | fine | fine |
| What clears it | only a power cycle | a 988 digital reset (`0x2C` reg `0x01` = `0x01`), ~2 s |
| What the driver does | logs `988 unreachable over the back channel (port-0 I2C block gone, class W) …; a power cycle is needed`, counts `link_lost_count`, and backs its poll off to `link_lost_poll_s` (30 s) until the 988 answers again, so touch is not stalled every second | probes the FPGA every `bus_check_interval` polls; after `bus_wedge_polls` consecutive timed-out probes logs `988 port-0 I2C bus wedged …; digital reset of the 988` and resets it, bounded (backoff 1/2/5/10/30/60 s, at most `bus_reset_max` per wedge), then `988 port-0 bus recovered` or `… stays wedged after N resets; power cycle needed` |

Details and the measurements: `tmp-docs/non-responsive-mcu-fpga-debug.md` (wifi-app workspace) and
`tmp-docs/hh983-bus-recovery-report-v1.md`.

**The probe.** One combined `I2C_RDWR`-style transaction reading the FPGA's VERSION register
(offset `0x00`, read-only, latches nothing) on its page/register slave `0x1E`. That slave is chosen
because nobody else addresses it with a split write and read: als-dimmer reads its ambient sensor on
`0x1D` with a separate pointer write and read, and a probe between the two would move its pointer.
A board whose FPGA has no `0x1E` falls back to `0x1D` (4-byte pointer); a board with no FPGA turns
the check off after the first clean NACK. The transfer is timed with the adapter locked, so waiting
behind another program's long read does not count: an answer or a NACK in milliseconds is a healthy
bus, a failure after ≥250 ms is a suspect.

**Side effect of the reset.** The 988 restarts its port 1 too: once in five forced resets the
touch driver lost one read and reset the touch controller (about 1 s). The picture stayed (owner,
2026-10-07, and the FPGA's "video present" bit through every reset); after a reset the driver says
so in the log if the FPGA reports no video.

**Reloading the module costs the picture on rig 1** (`rmmod`/`insmod` by hand): the remove issues a
983 digital reset, after which the DP source behind the 983 does not re-train, and the panel shows
its test pattern until a power cycle. This is old behaviour, not the bus check's; a hand swap for a
test needs a power cycle afterwards.

## Mode 1 on DS90UH983 CS2.0: no DP sink events

The mode-1 recovery after a DP source change (display-board GPIO reset, 983 digital reset, HPD
toggle) is triggered by APB `SINK_0_INT_CAUSE` (0x194), a read-clear register on CS1.0. On the
CS2.0 that replaces the discontinued CS1.0 (983v3, 12.3"-NQ1.1, 2026-10-09) that address reads
`0x7FFF7FFF` on every poll and never clears, so every poll looked like a video event: the panel
showed its BIST pattern, the Qt launcher for 2-3 s, then BIST again (a recovery every 7.7 s).

The driver now reads the revision at probe as TI's script generator does (APB block 3,
`UNIQUE_ID_3`, bit 6 set = CS1.0) and logs `983 silicon: ...` and `DP sink-event recovery on|off`.
Only CS1.0 gets the sink-event recovery; on later silicon the poll keeps the FPD-Link, bus and DTG
checks and never touches 0x190/0x194. Measured: CS1.0 (17" OLED-OTS rig) `UNIQUE_ID_3=0x40`,
`MASK_ID_REV=0x10`; CS2.0 `UNIQUE_ID_3=0x00`, `MASK_ID_REV=0x30`. A failed read keeps CS1.0
behaviour.

### DP RX kick (2026-10-10)

Without the sink-event recovery, image 2.10 came up black on the CS2.0 + 12.3"-NQ1.1 rig: after
the RH850's init the CS2.0 DP RX never trains (APB PHY_STATUS 0x208 = 0, VP0 not synced), and
neither an HPD pulse nor restarting the Pi's HDMI output changes that. What does: a 983 digital
reset, then HPD low for about 1 s. 200 ms is too short for the HDMI-to-DP converter (1 of 5); 1 s
worked 5 of 5, and an HPD pulse without the reset worked 0 of 3 after the RH850 init.

So on non-CS1.0 silicon, when VP0 has not synced for 3 polls the poll does that "kick", at most
`dp_kick_max` times until video arrives (video re-arms it). It leaves the display board alone, so
no BIST flash. VP0 and not 0x208 because about one kick in three locks the PHY with no stream
behind it. Bench: 7 of 7 recoveries with one kick each (reload + 6 RH850 re-inits), video about
5.6 s after the kick; cold boot: kick at 9.3 s, video at 14.9 s. The limit was 3 until a CS2.0
12.3" NQ5 cold boot needed all three (two locked the PHY with no stream); it is 6 now.

Where the 983HH's RH850 owns DP HPD (`0x67` `0x0319` `CAPS` bit 0, see `dp_kick_skipped`) the kick
is skipped, and so is the 983 digital reset that `rmmod` used to end with: both put the 983's own
"HH983" EDID back and drop the DP link, and nothing on the Pi restores that (the DIP script sees
the profile running and skips its re-init). With an older module, a reload on those boards needs a
`0x0300 = 0x11` afterwards.

`hh983_apb_write()` also changed. It wrote address, DATA0 and then APB_CTL; on the CS2.0 the APB
write starts on the DATA3 (0x4E) write, TI's order (enable, address, DATA0..DATA3), and the old
order never landed (LINK_ENABLE read back unchanged). Every HPD toggle the driver did on CS2.0,
including the 2.09 recoveries, did nothing; only their digital reset had an effect. On CS1.0
mode 1 the HPD toggles and the SINK_0_INT_MASK write now take effect as intended; mode 0 does not
use this path.

## Parameters

`/sys/module/hh983_serializer/parameters/`; 0644 ones can be changed at runtime.

| Parameter | Default | Mode | |
| --- | --- | --- | --- |
| `config_mode` | 0 | all | 0 = 983+984, 1 = 983+988 (TDDI pass-through), 2 = 983+988 video only (read-only) |
| `poll_interval_ms` | 1000 | all | the poll; 0 stops it (the update tools do, around a write) |
| `dp_guard`, `dtg_check`, `dtg_tolerance`, `wedge_holdoff_s`, `dtg_recover`, `wedge_recovery` | | 0/2 | the DP video guard and the DTG-wedge check (`docs/hh983-984-black-screen/`) |
| `dtg_wedge_count`, `dtg_boot_wedge_count` | | 0 | read-only counters |
| `tddi_port`, `fpga_addr`, `fpga_new_addr` | -1, 0x1D, 0x1E | 1 | where the touch controller and the panel FPGA's two slaves (legacy, page/register) are routed (target slots 2 and 3) |
| **`dp_events`** | **-1** | 1 | the DP sink-event recovery (HDMI-switch case): -1 = only on CS1.0 silicon, 0 = off, 1 = on; see below |
| **`ser_unique_id3`**, **`ser_mask_id_rev`** | | 1 | read-only: the 983's revision bytes read at probe (UNIQUE_ID_3 bit 6 = CS1.0) |
| **`dp_kick_max`**, **`dp_kick_hpd_ms`** | **6**, **1000** | 1 | not CS1.0: DP RX kicks (983 digital reset + HPD low) while no DP video arrives, re-armed by video; 0 = never; see above |
| **`dp_kick_count`** | | 1 | read-only: DP RX kicks since load |
| **`dp_kick_skipped`** | | 1 | read-only: kicks skipped because the 983HH's RH850 owns DP HPD: 983_manager's `0x67` `0x0319` (`CAPS`, high nibble `0xE` = valid) bit 0, set on the 12.3" OLDI CS2.0 profiles (EDID in the 983's built-in slot); no firmware-version test, firmware without `CAPS` answers `0xFF` there and keeps the kick. A kick there would put the 983's own "HH983" EDID back and has cost the FPD link on the bench. If `0x67` does not answer, the kick goes ahead as before |
| `link_retrain_after`, `link_retrain_max`, `link_retrain_reset`, `link_retrain_hpd_ms`, `force_retrain` | 0, 10, 2, 200, 0 | 1 | FPD-Link re-train, off by default (it recovered none of the natural losses) |
| `link_lost_count`, `link_retrain_count`, `link_retrain_ok_count` | | 1 | read-only: 988 losses (fault A), re-trains |
| **`link_lost_poll_s`** | **30** | 1 | poll interval while the 988 is unreachable (fault A); 0 = keep `poll_interval_ms` |
| **`bus_recover`** | **1** | 1 | the port-0 bus check and the 988 reset; 0 = off |
| **`bus_check_interval`** | **5** | 1 | probe every N polls in which the 988 answered (every 5 s) |
| **`bus_wedge_polls`** | **3** | 1 | consecutive timed-out probes that count as a wedge |
| **`bus_reset_max`** | **5** | 1 | resets per wedge before giving up until the FPGA answers again |
| **`force_bus_reset`** | 0 | 1 | test hook: 1 = one 988 reset at the next poll (reads back 0) |
| **`bus_probe_count`**, **`bus_probe_timeout_count`**, **`bus_wedge_count`**, **`bus_reset_count`**, **`bus_reset_ok_count`** | | 1 | read-only counters (resets include forced ones) |
| `ots_touch`, `ots_scl_high`, `ots_scl_low` | | 0 | the OTS board's HX8530 touch route and its I²C speed |
| `ib_touch` | | 0 | mode 2 only: the 17" OLED-IB's HX8530 touch (988 I²C Port 1, phys 0x49 -> host 0x48) through target slot 2, leaving slot 0 to the RH850's 988 alias; also sets the 988 port to the `ots_scl_*` speed and arms REM_INTB |
| **`diag_min_interval_s`** | **10** | all | the floor on `diag/timing` and `diag/timing_overrides` (below): a real read at most once per this many seconds, at least 2 |
| **`pattern_timeout_s`** | **300** | all | a `diag/pattern` test pattern ends by itself after this many seconds unless extended (10-3600) |

The update tools (`update-iocs.sh`, `update-fpga.sh`) set `poll_interval_ms=0`, `dtg_recover=0`,
`wedge_recovery=0` around a write and restore them; the bus check lives inside the poll, so it stops
with it. The read-only checks do not quiesce: the probe is one byte every 5 s beside them.

## Bus-locked sequences and `diag/` (the Diagnostics tab's SerDes card)

**Locked sequences.** Every indirect-page access (0x40-0x42) and every APB access (0x48-0x4E), on
the 983 and on the deserializer, runs as one unit under the root I²C adapter's lock
(`__i2c_transfer`, as the bus probe does). No other master on the Pi can select another page or APB
address between our pointer write and our data access, and the bench tool can no longer split one
of ours. The bytes on the wire are the same as before. The 983HH's RH850 is a separate master on
the 983 and is not covered; it uses these registers only while the DIP script runs, with this
driver unloaded. The bench tool's own sequences can still be split by the driver: do not run
`fpdlink-tool.sh` while the page's Diagnostics tab is in use.

**`diag_lock`.** Each poll iteration (every mode), each `diag/` read and the mode-0 shutdown cut
hold one mutex, so a snapshot never lands inside a poll's guard pulse, DP kick or recovery.

**`/sys/bus/i2c/devices/1-0018/diag/timing`** (0444) - one snapshot as `key=value` lines, read
on request only (display-hub `serdes.get_timing`), never by the poll:

| Keys | What | Registers |
| --- | --- | --- |
| `t_ms` | age of the snapshot (the floor returns the cached one) | |
| `mode`, `deser` | `config_mode`; `988`, `984` or `none` (does not answer, or the mode-1 poll has it as unreachable) | |
| `ser_sts`, `ser_rx_lock`, `ser_link_det` | 983 general status | 0x0C |
| `vp0_sts`, `vp0_synced` | VP0 synced to the input | VP page 0x30 |
| `prog_h_active` ... `prog_v_fp` | VP0 timing as programmed by the init script (not a measurement) | VP page 0x10-0x1F |
| `dp_phy_status` | the trained DP link: per-lane clock recovered (bits 7:4) and equalization done (bits 19:16). There is no link rate: the DPCD mirror at APB 0x400-0x440 does not hold it on the CS2.0 983 (0x400 and 0x404 both read 0x377, 0x43C / 0x440 read 0, with 4 lanes up) | APB 0x208 |
| `msa_*` | what the source announces: H/V active, sync polarity and width, start, total; MISC0/1; Mvid/Nvid; VBID. `msa_h_sync_pol` / `msa_v_sync_pol` are the raw MSA bit: **1 = active low** (DisplayPort standard), not "1 = active high" as the datasheet words 0x518. Measured with a negative-sync source through an HDMI-to-DP adapter on 2026-11-30 (.19: NUC flags NHSYNC/NVSYNC, read 1 / 1); to be re-checked once with a direct-DP source | APB 0x500-0x538 |
| `des_sts0`, `des_fpd4_lock`, `des_sts1`, `des_lock`, `des_pll_lock`, `des_sig_det` | deserializer lock (no `des_sig_det` on a 984). `des_sig_det` reads 0 on the 12.3" 988 with a working picture: raw only, not a video indicator. Both registers have latched bits that clear on read (0x53 bits 4 and 7, 0x54 bit 2); the poll already reads 0x53 every second and nothing uses those bits | 0x53, 0x54 |
| `dtg_ctl`, `dtg_source` | DTG timing source select | DTG page 0x20 |
| `meas_h_total` ... `meas_v_start`, `meas_h_sync`, `meas_v_sync` | what the deserializer's DTG measures, tear-checked | DTG page 0x40-0x4F |
| `meas_torn` | tear retries in this snapshot | |
| `xfers_local`, `xfers_remote`, `err` | transfers made (983 / back channel) and the first I²C error | |

A value whose read failed is left out. No clear-on-read register that anything uses is touched (not SINK_0_INT_CAUSE, not
the CRC counters, not 0x45). Cost of a real read: 130 transfers to the 983 and 71 over the back
channel (9 more per torn retry; none when the deserializer does not answer).

**`diag/timing_overrides`** (0444, 988 only, same floor, separate cache): the DTG timing fields
`dtg_*` with `dtg_*_override` (DTG page 0x21-0x30; each holds the detected value or, with its
enable bit, the override). 48 back-channel transfers. On a 984 or with no deserializer:
`supported=0`.

Both answer `-EAGAIN` before the first poll after probe and while a mode-1 recovery settles,
and `-EBUSY` when a poll iteration holds `diag_lock` for more than 3 s.

**`diag/pattern`** (0644): the deserializer's pattern generator, for display-hub
`serdes.get_pattern` / `serdes.set_pattern` (display-hub-web `docs/calibration-plan.md` §1.3: the
brightness calibration's white).

- Write one line: `des <name> [owner=<tag>]`, `off [owner=<tag>]`, `extend [owner=<tag>]`, or
  `off force`. Names: `checker white black red green blue hgrad-{white,red,green,blue}
  vgrad-{white,red,green,blue} vcom vcom-alt colorbar`, as `fpdlink-tool.sh`. `ser ...` (the
  983's generator) is refused with `-EOPNOTSUPP` for now: its off path is a digital reset and an
  HPD toggle (a hot-plug at a PC), which the driver may not do where the RH850 owns DP HPD.
- Read: `des=<name|off> owner=<tag|-> left_s=<n> count=<n> last_end=<off|timeout|link_lost|remove|error|-> off_pending=<0|1> ser=off src_video=<0|1|?> timing=<measured|programmed|external|-> start=<source|kick|-> reset_owed=<0|1> kick_owed=<0|1>`.
- **Its own raster (988, from 2026-12-03):** the first `des` of a pattern saves DTG page 20
  0x20..0x30 and 0x32, writes the panel's raster into the programmed block (0x21..0x30, each
  field's override bit kept as found), sets the DTG's timing source to those registers
  (0x20 bits 1:0 = 00; the init scripts leave 11, "measured from the input") and releases the DTG
  (0x32 bit 1 held meanwhile). The raster is the 988's measured timing, copied by name, when the
  source runs and the numbers hold together, else the 983's VP0 programmed timing (local reads:
  the init script's panel timing). The OLDI pixel clock is the 988's own PLL on its 27 MHz
  crystal, so **the pattern keeps showing when the source stops** (.19, 2026-12-03: white and
  colour bars with the DP cable pulled). **It still needs the source to have been running since
  the 988's last reset:** started with no video since that reset, the pattern does not reach the
  panel, which stays in the display's own test sequence (.19, 2026-12-03; the DTG watchdog, an
  OLDI re-align, an OLDI PLL reset, the generator's own timing and start delay 0 did not change
  that). Off writes the 17 bytes and 0x32 back, then the soft reset; a restore that fails is owed
  like the off sequence. **With no source video at off (VP0 not synced) the soft reset is skipped
  and owed** (`reset_owed=1`): a reset then is what puts a source-less display into that test
  sequence. The poll does it on the first iteration that sees VP0 synced (no pattern on, link
  up), then the usual cooldown. An unload while it is owed drops it.
- **Kick-start with no source (988, from 2026-12-03):** the 988 needs to have received video once
  since its last reset; the 983's own generator supplies it. The first `des` with VP0 not synced
  saves the 983's VP0 PGCTL/PGCFG (page 12, 0x28/0x29), writes PGCFG 0x08 and PGCTL = the same
  pattern value (the two generators share the encoding; free-running on the VP0 timing), waits up
  to 300 ms for the 988 to measure a raster, gives the 988 its own raster (from the 983's
  programmed timing: the measured one is the 983 generator's) and its generator, then writes the
  two 983 registers back as found. No 983 reset and no HPD write (on the CS2.0 board a 983 reset
  wipes the RH850's EDID slot). On .19 by hand: white at once, and the 988's colour bars stayed
  for 60 s after the 983 generator went off. The read shows `start=kick` (or `source`); a 983
  restore that fails is `kick_owed=1`, retried each poll, at off and at unload, and the guards stay
  suspended meanwhile. The read shows `timing=measured|programmed|external`
  (`external`: no valid raster, or a 984: the generator follows the source as before). Note the
  two blocks order the sync widths differently: measured 0x4C/0x4E = H then V, programmed
  0x2D/0x2F = V then H.
- **`src_video`**: the 983's VP0 is synced to incoming DP video (VP page 0x30 bit 0, one local
  indirect read per read of the file; `?` when it fails). **The deserializer's white is not
  independent of the source:** on .196 (2026-12-02) the panel went dark (0.55 cd/m²) with
  `des=white` still on when the PC put its output into power save. A user of the white watches
  `src_video` and stops when it drops; the driver keeps the pattern state as it is.
  **Once dark, it stays dark:** when the source came back (`src_video` 1 again) the panel stayed
  dark (0.34 cd/m²) with the pattern still on; only `off` brought the picture back (.196,
  2026-12-02). So `src_video` back at 1 does not mean the white is back, and a short blip between
  two reads leaves `src_video` 1 at both over a dark panel: a user of the white must also check
  what it measures. After any drop: `off`, then `des` again.
- **On:** DTG page 0x14 offset 0x01 = 0x08 (24 bpp), offset 0x00 = `(id << 3) | 0x05` (enable,
  free-run), read back. **Off:** both back to 0x08 (the chip's default; **never 0x00**, which
  corrupts the 988 OLDI / 984 eDP colour-depth path), the deserializer's soft digital reset (0x01 =
  0x01, registers kept), 0.5 s. The PC or Pi picture comes back with no hot-plug at the source
  (.196 and .19, 2026-12-02: within 4 s).
- **Ends by itself** after `pattern_timeout_s` (`extend` restarts it), with no display-hub or
  gateway running; at module remove; at a mode-1 FPD-Link loss (`last_end=link_lost`, and the
  off sequence is written once the deserializer answers again: `off_pending=1` until then).
  Registers do not survive a reboot.
- **Owner:** a change by another owner than the one that started the pattern is `-EBUSY`, except
  `off force`. The tag lives in the driver, so it outlives a display-hub restart.
- **Guards while on** (and while an off is owed, and for 5 polls after an off): the DTG wedge
  check, the DP kick, the SINK-event and blind recoveries, and the mode-0 stream cut are
  suspended; the FPD-Link loss check and the bus check are kept. A mode-1 video event that
  arrives meanwhile is logged, and the recovery it would have caused runs once after the pattern.
- Refused with `-EAGAIN` while the driver is settling (as `diag/timing`), `-ENODEV` while the
  deserializer does not answer, `-ENOENT` for `extend` with nothing on, `-EBUSY` after 3 s of
  `diag_lock`.
