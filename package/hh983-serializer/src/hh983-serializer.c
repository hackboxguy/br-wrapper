// SPDX-License-Identifier: GPL-2.0
/*
 * HH983 FPDLink Serializer Driver
 *
 * Supports three configurations:
 *   Mode 0: DS90UH983 + DS90UH984 (REM_INTB forwarding)
 *   Mode 1: DS90UH983 + DS90UH988 (I2C passthrough for TDDI + REM_INTB).
 *           Which of the deserializer's two local I2C ports the TDDI is on
 *           differs per panel board and is probed, not assumed -- see the
 *           tddi_port parameter and hh983_route_tddi().
 *   Mode 2: DS90UH983 + DS90Ux988, video only (no touch, no interrupts),
 *           or with ib_touch=1 the 17" OLED-IB's HX8530 touch through target
 *           slot 2, leaving slot 0 to the RH850's 988 alias.
 *
 * All three modes guard against the same deserializer DTG wedge: the DTG's
 * measured input line length wanders away from the line length the 983 is
 * actually sending, the panel goes black, and it never recovers on its own.
 * Mode 0 has done this since the OTS-OLED bring-up; modes 1 and 2 gained it
 * after the failure was reproduced on a 988 (see hh983_des988_check_dtg).
 *
 * The measurement all three act on is a free-running counter in two registers,
 * so it is read tear-proof (hh983_read_meas15) and a wedge is only declared on
 * measurements that agree with each other (hh983_wedge_consistent): a torn read
 * of it cost the 15.6" 2K5 panel its picture every 40 s until 2026-09-13.
 *
 * Author: Albert David
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/timekeeping.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>

/* Configuration mode: 0=983+984, 1=983+988, 2=983+988 video only */
static int config_mode = 0;
module_param(config_mode, int, 0444);
MODULE_PARM_DESC(config_mode, "Configuration mode: 0=983+984, 1=983+988, 2=983+988 video only, no touch (default: 0)");

/* Link status poll interval (0 = disable monitoring) */
static int poll_interval_ms = 1000;
static struct hh983_data *hh983_poll_owner;	/* device whose poll follows the parameter */
static int hh983_set_poll_interval(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops hh983_poll_ops = {
	.set = hh983_set_poll_interval,
	.get = param_get_int,
};
module_param_cb(poll_interval_ms, &hh983_poll_ops, &poll_interval_ms, 0644);
MODULE_PARM_DESC(poll_interval_ms, "Link status poll interval in ms (0=disable, default: 1000); writing a positive value restarts a stopped poll");

/* Mode 0 (983+984) DP video guard.
 *
 * Without DP input video the 983 timing generator keeps running but
 * stretches every line while it waits for data.  The 984 forwards that
 * distorted timing to the eDP panel: after ~5 s the 984 DTG wedges
 * (measured line length stays wrong after video returns) and after ~10 s
 * an eDP panel TCON can latch black until a power cycle.  The guard
 * disables the 984 main video stream while the 983 VP is out of sync so
 * the panel sees an idle link, then pulses the 984 DTG reset and
 * re-enables the stream once the VP has resynced.  Verified on the
 * OTS-OLED 17.3 (2880x1620) with 25 s, 60 s and Pi-reboot outages.
 */
static int dp_guard = 1;
module_param(dp_guard, int, 0444);
MODULE_PARM_DESC(dp_guard, "Mode 0 only: 1=cut 984 video stream on DP video loss, restore after 983 resync (default: 1), 0=off");

/* Mode 0 (983+984) DTG-wedge check, the guard's second failure mode.
 *
 * The guard above keys on the 983 losing DP input video.  Twice on the
 * OTS-OLED bench (2026-09-08 and both black screens of 2026-09-10) the panel
 * went black without any such loss: the 983 VP stayed synced, the 984 main
 * stream stayed on, and only the 984 DTG's *measured* input line length
 * wandered off -- 4400..6300 and once 5313, against a programmed 3440.  The
 * panel latches black about ten seconds later and only a power cycle brings it
 * back, so it has to be caught inside the panel's ~5 s tolerance.
 *
 * The measurement and the recovery already exist here: the restore path reads
 * both H totals and compares them, and it knows the safe order (cut the
 * stream, pulse the DTG only while it is off, settle, enable).  This check
 * simply runs that comparison on every poll while video is up, and calls the
 * same restore.  Two consecutive bad polls are required, and a holdoff keeps a
 * genuinely broken link from looping the pulse.
 */
static int dtg_check = 1;
module_param(dtg_check, int, 0444);
MODULE_PARM_DESC(dtg_check, "Modes 0, 1 and 2: 1=detect a wedged deserializer DTG (measured vs programmed H total) and recover it (default: 1), 0=off");

/* A wedged 984 DTG is off by more than a thousand pixels; a healthy one
 * measures 3441..3443 against a programmed 3440, so 32 leaves room for the
 * measurement's own jitter without hiding a real wedge. */
#define DP_GUARD_HTOTAL_TOL_DEFAULT  32
static int dtg_tolerance = DP_GUARD_HTOTAL_TOL_DEFAULT;
module_param(dtg_tolerance, int, 0644);
MODULE_PARM_DESC(dtg_tolerance, "Modes 0, 1 and 2: |measured - programmed| H total, in pixels, before the deserializer DTG counts as wedged (default: 32)");

static int wedge_holdoff_s = 30;
module_param(wedge_holdoff_s, int, 0644);
MODULE_PARM_DESC(wedge_holdoff_s, "Modes 0, 1 and 2: minimum seconds between two DTG-wedge recoveries (default: 30)");

static int dtg_wedge_count;
module_param(dtg_wedge_count, int, 0444);
MODULE_PARM_DESC(dtg_wedge_count, "Modes 0, 1 and 2: DTG wedges detected by the periodic check since load (read-only)");

/*
 * Wedges found by the boot/resync restore path rather than by the periodic
 * check.  These are the common ones in practice -- every one of the 18 warm
 * reboots recorded on the 15.6" 2K5 rig wedged the DTG at boot, and all 18 were
 * found here -- but they never touched dtg_wedge_count, so anything watching
 * that alone (the power-cycle validation harness included) could not see them.
 *
 * Kept as a second counter rather than folded into dtg_wedge_count, because
 * that one has a settled meaning: "the guard fired while video was up", which
 * is what makes dtg_wedge_count == 0 a useful pass criterion for a cold-cycle
 * run.  A boot wedge is expected on a warm reboot and would turn that criterion
 * into noise.  Two numbers, each answering its own question.
 */
static int dtg_boot_wedge_count;
module_param(dtg_boot_wedge_count, int, 0444);
MODULE_PARM_DESC(dtg_boot_wedge_count, "Mode 0: DTG wedges found by the boot/resync restore path since load (read-only)");

/*
 * Whether a detected wedge is acted on.
 *
 * The recovery is a DTG reset pulse, and a pulse is known to be able to
 * black-latch this panel: forcing one on a healthy DTG on 2026-09-10 did
 * exactly that. What is not known is whether the pulse is also what latches the
 * panel during a *real* wedge, or whether the wedge would have taken it anyway.
 * Three observations do not separate the two -- one real wedge was pulsed and
 * the panel stayed lit, a later burst of two was pulsed and it did not.
 *
 * dtg_recover=0 detects and logs without pulsing, which answers that question:
 * if the panel goes black on a wedge that was never pulsed, the wedge takes the
 * panel and the recovery is worth keeping; if it stays lit, the pulse is
 * implicated. The VP-sync resync path is untouched either way, so a genuine
 * video loss still recovers normally.
 *
 * Default 1: this is an experiment, not a change of behaviour.
 */
static int dtg_recover = 1;
module_param(dtg_recover, int, 0644);
MODULE_PARM_DESC(dtg_recover, "Modes 0, 1 and 2: 1=pulse the DTG to recover a detected wedge (default), 0=detect and log only");

/*
 * Mode 0: how a confirmed wedge is recovered.
 *
 * 0 (default) cuts the 984 main stream, pulses the DTG reset, settles and
 * re-enables -- the order the OTS-OLED bring-up validated with a colorimeter,
 * and the only one tried on that panel.
 *
 * 1 cuts the stream, issues a 984 digital reset (main page 0x01 = 0x01, the
 * same action as the Stream Deck "Sync Video" button), waits for the FPD-Link
 * to re-lock, re-enables, and falls back to a pulse once if the measurement is
 * still wrong.  That is for panels where the pulse itself is the problem: on
 * the 15.6" 2K5 a pulse on a healthy stream dropped the panel into its TDDI
 * self test four times out of five, and pulsing a genuine mid-session wedge on
 * 2026-09-13 left the measurement correct and the panel dark, while one digital
 * reset fixed the measurement and the picture together.
 *
 * Stays 0 by default: the digital reset has never been tried on the OTS-OLED,
 * which is the panel that black-latches, and that part is not on this bench.
 * Set it per display type -- see /etc/modprobe.d/hh983.conf on the 15.6-2k5 rig.
 */
static int wedge_recovery;
module_param(wedge_recovery, int, 0644);
MODULE_PARM_DESC(wedge_recovery, "Mode 0: 0=cut stream, pulse the DTG, enable (default, OLED-validated); 1=cut stream, 984 digital reset, wait for lock, enable (panels that lose the eDP stream on a DTG pulse, e.g. 15.6-2k5)");

/* Mode 0 (983+984) OLED-OTS touch controller routing.
 *
 * On the OLED-OTS 17.3 board the HX8530 TDDI touch controller is on the
 * DS90UB984's SECOND local I2C bus (I2C_SDA1/SCL1 = "Port 1"), physically
 * at address 0x49.  Plain I2C pass-through (reg 0x07) only reaches the 984's
 * Port 0, so the touch is invisible to the host by default.  A 983
 * target-alias entry hops the transaction over the back channel to the
 * deserializer's I2C Port 1 (TARGET_DEST=0x20, datasheet SNLS608 Table 7-45)
 * and remaps the physical 0x49 to the host-visible 0x48 the himax driver
 * probes.  Off by default so other 983+984 boards are unchanged.
 */
static int ots_touch;
module_param(ots_touch, int, 0444);
MODULE_PARM_DESC(ots_touch, "Mode 0 only: 1=route the OLED-OTS HX8530 touch (984 I2C Port 1, phys 0x49) to host 0x48 (default: 0)");

/* 17" OLED-IB (983HH -> dual FPD-Link -> 988 -> OLED TCON): the same HX8530
 * as the OTS-OLED, at the same physical 0x49 on the deserializer's I2C Port 1
 * (measured 2026-10-20 by routing a free target slot across both ports and
 * both addresses), but behind a 988 that the RH850 aliases from its strapped
 * 0x38 to 0x2C in target slot 0, as on the 3x QVue.  Mode 1 would overwrite
 * that slot with its TDDI route and lose the 988, so the OLED-IB runs mode 2
 * and ib_touch adds touch on top of it: the route goes into slot 2, and the
 * interrupt chain is the one mode 1 arms.  Off by default, so the 3x QVue
 * (mode 2, no touch) is unchanged.
 */
static int ib_touch;
module_param(ib_touch, int, 0444);
MODULE_PARM_DESC(ib_touch, "Mode 2 only: 1=route the OLED-IB HX8530 touch (988 I2C Port 1, phys 0x49) to host 0x48 via target slot 2, and arm REM_INTB (default: 0)");

/* SCL timing for the 984's I2C controller, applied with ots_touch only.
 *
 * DS90HH984-Q1 7.6.1.41/42: the high and low pulse widths are
 * 38.0952ns * (N + 5), the constant being one period of the 26.25 MHz internal
 * oscillator.  The reset value of 0x7F on both gives 5.03us each way, i.e.
 * 99.4 kHz - which is what the bus measured at before this was set.
 *
 * Himax specify 400 kHz for the HX8530.  0x1A/0x1E gives 1.18us high and
 * 1.33us low, 397.7 kHz, keeping t_LOW above the 1.3us I2C Fast-mode minimum
 * (a symmetric 0x1C/0x1C hits the same frequency but leaves t_LOW 3% short).
 *
 * This is worth more than compliance tidiness: a 56-byte touch report takes
 * ~5ms at 100 kHz against the controller's ~5.5ms scan period, so the host
 * could only service every second frame.  Measured on the bench, raising the
 * bus took the report rate from 90 Hz to ~180 Hz with the checksum error rate
 * unchanged (1.21% -> 1.11%) and no TDDI recoveries.
 */
#define DES984_SCL_HIGH_TIME	0x2B
#define DES984_SCL_LOW_TIME	0x2C

static int ots_scl_high = 0x1A;
module_param(ots_scl_high, int, 0444);
MODULE_PARM_DESC(ots_scl_high, "ots_touch/ib_touch only: 984/988 SCL_HIGH_TIME, 38.1ns*(N+5) (default: 0x1A, ~398 kHz with ots_scl_low)");

static int ots_scl_low = 0x1E;
module_param(ots_scl_low, int, 0444);
MODULE_PARM_DESC(ots_scl_low, "ots_touch/ib_touch only: 984/988 SCL_LOW_TIME, 38.1ns*(N+5) (default: 0x1E)");

/* Mode 1 (983+988): which of the deserializer's two local I2C ports the TDDI
 * touch controller hangs off.  The two 12.3" boards do not agree, and both are
 * driven by the same SD image with the same config_mode=1, so the driver finds
 * out instead of being told:
 *
 *   12.3"-NQ5  (Spartan-7 + RH850 F1KM-S4):  TDDI 0x48 on 988 I2C Port 1.
 *       Port 0 carries the board's own devices -- FPGAs 0x1d/0x1e, the 988 at
 *       0x2c, PMIC 0x50, 0x58, IOC 0x66.
 *   12.3"-NQ1.1 (Lattice-25, no MCU on the display): TDDI 0x48 on 988 I2C
 *       Port 0, beside the 988 itself.  Port 1 carries 0x1d, 0x2d and 0x49.
 *   (Both measured 2026-09-20 by walking TARGET_ID0 across each port.)
 *
 * Pointing the route at the wrong port does more than miss the touch.
 * TARGET_ALIAS0 claims host address 0x48 unconditionally, so a wrong
 * TARGET_DEST0 *hijacks* that address and NACKs everything the himax driver
 * sends -- which is how NQ1.1 failed, with "himax_bus_write: i2c_write_block
 * retry over 3" and probe -EREMOTEIO, even though plain pass-through on Port 0
 * would have reached the TDDI perfectly well had the alias not been in the way.
 *
 * -1 probes Port 1 first and falls back to Port 0.  Port 1 first is deliberate:
 * on a board where the TDDI is on Port 1 the register writes end up identical
 * to what this driver did before auto-detection existed.
 *
 * Note that target slot 0 is shared property.  The 983HH's RH850 claims it
 * during its own bring-up: the DIP3 "12.3in 1920x720 OLDI" profile writes
 * TARGET_ID0/ALIAS0/DEST0 = 0x58/0x58/0x00, aliasing the deserializer 0x2C to
 * 0x2C on Port 0.  That is an identity alias, so overwriting it here costs
 * nothing -- host access to 0x2C falls back to plain pass-through, which lands
 * on the same device (verified on both 12.3" rigs).  A future profile that
 * aliased a deserializer from a *different* physical address would not survive
 * this, and the fix would be to move the TDDI onto slots 2/3; mode 2 already
 * avoids slot 0 for exactly this reason.  Do not assume slot 0 is free.
 */
static int tddi_port = -1;
module_param(tddi_port, int, 0444);
MODULE_PARM_DESC(tddi_port, "Mode 1 only: deserializer I2C port carrying the TDDI touch controller, 0 or 1; -1 = probe Port 1 then Port 0 (default)");

/* Local-dimming FPGA on the panel board (mode 1).
 *
 * The same port split that hides the TDDI hides this too, and the two boards
 * swap BOTH devices across the ports (measured 2026-09-20/21):
 *
 *   12.3"-NQ5  : FPGA 0x1d on 988 I2C Port 0, TDDI 0x48 on Port 1.
 *   12.3"-NQ1.1: FPGA 0x1d on 988 I2C Port 1, TDDI 0x48 on Port 0.
 *
 * Port 0 is what plain pass-through reaches, so on NQ5 the FPGA needs no help
 * and is left alone -- no target slot is spent and that rig's registers are
 * unchanged.  On NQ1.1 nothing routed Port 1, so 0x1d was simply absent from
 * the host bus: i2cdetect showed nothing, and als-dimmer -- which drives BOTH
 * the OPT4001 ambient sensor and the backlight through 0x1d -- failed every
 * 500 ms with "I2C write failed (wrote -1 of 6 bytes): Input/output error".
 * Routing it fixes the backlight slider and lets als-dimmer start.
 *
 * Slot 2 is used, not slot 0 or 1: those carry the TDDI, and slot 0 is also
 * the one the 983HH's RH850 claims for its own deserializer alias.  Slots 2
 * and 3 are written by none of the generated 983_manager profiles (checked
 * across all 14), so slot 2 is free on every board this driver runs on.
 *
 * Set to 0 to route nothing, or to another 7-bit address for a board that puts
 * the FPGA elsewhere.
 */
static int fpga_addr = 0x1D;
module_param(fpga_addr, int, 0444);
MODULE_PARM_DESC(fpga_addr, "Mode 1 only: 7-bit address of the panel's local-dimming FPGA to expose to the host, routed via target slot 2 only if plain pass-through cannot already reach it (default: 0x1D; 0 = route nothing)");

/* The same FPGA's second slave (pixelpipe bitstreams): the page/register
 * protocol at 0x1E, beside the legacy 0x1D one.  It sits on the same
 * deserializer port as 0x1d, so on NQ1.1 it is just as unreachable without a
 * route -- and the host tools then fall back to the legacy protocol, whose
 * local-dimming register 0x29 is the OTA work-mode bit on these bitstreams:
 * setting it locks every FPGA register write until a power cycle (seen
 * 2026-10-13 with disp-settings on a 12.3" NQ1.1).  Routed via target slot 3
 * (unused by every 983_manager profile, like slot 2) only when pass-through
 * cannot reach it, and only when something answers there once routed, so a
 * vendor bitstream without the slave leaves slot 3 disarmed.
 */
static int fpga_new_addr = 0x1E;
module_param(fpga_new_addr, int, 0444);
MODULE_PARM_DESC(fpga_new_addr, "Mode 1 only: 7-bit address of the FPGA's page/register slave, routed via target slot 3 the same way as fpga_addr via slot 2 (default: 0x1E; 0 = route nothing)");

/* DP sink events (mode 1) and the 983 silicon revision, 2026-10-09.
 *
 * The mode-1 HDMI-switch recovery watches APB SINK_0_INT_CAUSE (0x194), a
 * read-clear register on DS90UH983 CS1.0.  CS1.0 is discontinued; on the
 * CS2.0 that replaces it (983v3 board, 12.3"-NQ1.1) the same address reads
 * 0x7FFF7FFF on every poll, never clears, and SINK_0_INT_MASK (0x190) reads
 * 0x07FFFFFF.  The low byte decodes as NO_VIDEO | VIDEO_DETECT | MODE_CHANGE,
 * so every poll ran hh983_recover_link(): display-board GPIO reset (the panel
 * shows its BIST pattern), 983 digital reset, HPD toggle -- 73 recoveries in
 * 9.5 min, a picture for 2-3 s in between.
 *
 * So the driver reads the revision at probe the way TI's script generator
 * does (98x Script Gen v6p1, "Verify Silicon Revision"): APB block 3, byte
 * UNIQUE_ID_3, bit 6 set = CS1.0.  MASK_ID_REV (reg 0x30) is logged beside
 * it; TI tells ES1.0 (0x10) and CS1.5 (bit 5) apart with it, the CS2.0 here
 * reads 0x30.  Only CS1.0 gets the sink-event monitor; on later silicon the
 * mode-1 poll keeps the FPD-Link, bus and DTG checks and never touches
 * 0x190/0x194.  A failed read keeps the CS1.0 behaviour.
 */
static int dp_events = -1;
module_param(dp_events, int, 0444);
MODULE_PARM_DESC(dp_events, "Mode 1: watch the 983's DP sink events and recover the link on them (-1 = auto: only on CS1.0 silicon, 0 = off, 1 = on; default -1)");

/* DP RX kick (modes 0 and 1, not CS1.0), 2026-10-10.
 *
 * On the CS2.0 983 the DP RX does not train after the RH850's CS1.0 init
 * sequence (12.3"-NQ1.1, dip3_oldi profile): APB PHY_STATUS (0x208) stays 0,
 * and neither an HPD pulse nor a restart of the Pi's HDMI output changes
 * that.  A 983 digital reset followed by HPD low for 1 s, and the HDMI-to-DP
 * converter trains within 2.5 s (3 of 3 after the RH850 init, 5 of 5 after
 * a reset of a trained link).  The 200 ms HPD pulse of hh983_recover_link()
 * is too short for that converter (1 of 5), and an HPD pulse without the
 * reset never works after the RH850 init (0 of 3).  With the sink-event
 * monitor off on that silicon (dp_events) nothing ran either, so image 2.10
 * came up black; 2.09 showed a picture between its looping recoveries.
 *
 * So when the 983 sees no DP video (VP0 not synced) for DP_KICK_POLLS polls
 * in a row, the poll kicks the DP RX, at most dp_kick_max times until video
 * arrives; video re-arms it.  VP0 and not 0x208: about one kick in three
 * locks the PHY but no stream follows (bench, 5 re-init cycles), and only a
 * further kick brings the video.
 * The count is bounded so a source that is simply absent costs a few
 * resets, not a loop.  It was 3 until a cold boot of the CS2.0 12.3" NQ5
 * needed all three (2026-10-10, two kicks locking the PHY with no stream);
 * 6 leaves the same margin again, about 45 s of kicks for an absent source.  The kick leaves the display board alone (no 988 GPIO
 * reset, so no BIST pattern): it was never needed on the bench.
 *
 * Mode 0 too since 2026-10-13: the CS2.0 983 with the 15.6" 2.5K (984,
 * profile 0x00) came up with no DP video at every boot -- VP0 never synced,
 * the boot HPD toggle did not help -- and one manual kick brought 2560x1440.
 * The mode-0 DP guard calls it while the video is down.
 */
static int dp_kick_max = 6;
module_param(dp_kick_max, int, 0644);
MODULE_PARM_DESC(dp_kick_max, "Modes 0 and 1, not CS1.0: maximum 983 digital reset + HPD toggles while no DP video arrives, re-armed by video (default 6; 0 = never)");

static int dp_kick_count;
module_param(dp_kick_count, int, 0444);
MODULE_PARM_DESC(dp_kick_count, "Modes 0 and 1: DP RX kicks since load (read-only)");

#define DP_KICK_POLLS  3        /* consecutive unlocked polls before a kick */

static int dp_kick_hpd_ms = 1000;
module_param(dp_kick_hpd_ms, int, 0644);
MODULE_PARM_DESC(dp_kick_hpd_ms, "Modes 0 and 1, not CS1.0: HPD low time of a DP RX kick in ms (default 1000; 200 is too short for the HDMI-to-DP converter)");

/* No DP RX kick when the 983HH's RH850 owns DP HPD (2026-11-30).
 *
 * On the 12.3" OLDI CS2.0 profiles 983_manager installs the panel EDID into
 * the 983 firmware's built-in slot and raises HPD itself once the receiver
 * is final.  A kick's digital reset makes the 983 firmware put its own
 * "HH983" 4K EDID back, so a PC on the DP input reads the wrong EDID, and on
 * the bench the CS2.0 FPD link was lost after digital resets with the link
 * up.  So before a kick, ask the RH850 (0x67) whether it owns HPD and skip
 * the kick if it does: register 0x0319 (CAPS), high nibble 0xE = valid,
 * bit 0 OWNS_DP_HPD.  The test is the CAPS register alone, not a firmware
 * version: firmware without it answers 0xFF there (not valid), so it keeps
 * the kick.  One read per kick decision, nothing in the normal poll.  If
 * 0x67 does not answer (no 983HH, or the RH850 busy) the kick goes ahead as
 * before.
 */
#define RH850_ADDR             0x67
#define RH850_REG_CAPS         0x0319
#define RH850_CAPS_VALID_MASK  0xF0
#define RH850_CAPS_VALID       0xE0
#define RH850_CAPS_OWNS_DP_HPD 0x01

static int dp_kick_skipped;
module_param(dp_kick_skipped, int, 0444);
MODULE_PARM_DESC(dp_kick_skipped, "DP RX kicks skipped because the 983HH's RH850 owns DP HPD (read-only)");

static int ser_unique_id3 = -1;
module_param(ser_unique_id3, int, 0444);
MODULE_PARM_DESC(ser_unique_id3, "Mode 1: the 983's UNIQUE_ID_3 fuse byte read at probe, bit 6 = CS1.0 (read-only; -1 = not read)");

static int ser_mask_id_rev = -1;
module_param(ser_mask_id_rev, int, 0444);
MODULE_PARM_DESC(ser_mask_id_rev, "Mode 1: the 983's MASK_ID_REV (reg 0x30) read at probe (read-only; -1 = not read)");

/* FPD-Link re-train (mode 1), 2026-09-28.
 *
 * During long I2C-heavy transfers to the panel (the FPGA OTA flash) the
 * FPD-Link PHY between the 983 and the 988 has been seen to drop while the DP
 * input stays locked (tmp-docs/fpga-ab-update-test-report-v3.md section 4):
 * every 988 access then fails with -121, the FPGA behind it keeps running,
 * and until now only a power cycle brought the link back.  The poll now
 * notices the loss (988 GP_STATUS_0 unreadable or FPD4_LOCK clear on
 * link_retrain_after consecutive polls) and re-trains the link: 983 digital
 * reset, passthrough, wait for 988 lock, 988 passthrough, TDDI and FPGA
 * routing.  It does NOT use the display-board GPIO4/GPIO6 reset of
 * hh983_recover_link(): that would reset the panel electronics and kill an
 * FPGA flash in progress.  Bounded: backoff 1/2/5/10/30/60 s, at most
 * link_retrain_max attempts per loss.
 */
/* Default OFF (report v6/v7): the re-train recovered 0 of 4 natural link losses
 * (the 988 stays unreachable; class W is the 988's port-0 I2C controller, which
 * nothing on the 983 side clears), and a 983 digital reset blanks the DP video
 * until the source re-trains. Kept for its loss counters and as an opt-in. */
static int link_retrain_after = 0;
module_param(link_retrain_after, int, 0644);
MODULE_PARM_DESC(link_retrain_after, "Mode 1: consecutive polls with the 988 unreachable or FPD4_LOCK clear before an FPD-Link re-train (default: 0 = never re-train; opt-in, see report v7)");

static int link_retrain_max = 10;
module_param(link_retrain_max, int, 0644);
MODULE_PARM_DESC(link_retrain_max, "Mode 1: maximum re-train attempts per link loss (default: 10)");

/* Re-train tuning (bench, 2026-09-28): the 983 digital reset also resets the
 * DP RX and the video stays empty until the DP source re-trains. */
static int link_retrain_reset = 2;
module_param(link_retrain_reset, int, 0644);
MODULE_PARM_DESC(link_retrain_reset, "Mode 1 re-train: 2=escalate: first attempt of a loss without reset, later ones with the 983 digital reset (default); 1=always reset; 0=never reset");
static int link_retrain_hpd_ms = 200;
module_param(link_retrain_hpd_ms, int, 0644);
MODULE_PARM_DESC(link_retrain_hpd_ms, "Mode 1 re-train: HPD low time in ms after the re-train (default 200; 0 = no HPD toggle)");

static int force_retrain;
module_param(force_retrain, int, 0644);
MODULE_PARM_DESC(force_retrain, "Mode 1: write 1 to run one FPD-Link re-train at the next poll (test hook; reads back 0 once done)");

static int link_lost_count;
module_param(link_lost_count, int, 0444);
MODULE_PARM_DESC(link_lost_count, "Mode 1: FPD-Link losses detected since load (read-only)");

static int link_retrain_count;
module_param(link_retrain_count, int, 0444);
MODULE_PARM_DESC(link_retrain_count, "Mode 1: FPD-Link re-train attempts since load (read-only)");

static int link_retrain_ok_count;
module_param(link_retrain_ok_count, int, 0444);
MODULE_PARM_DESC(link_retrain_ok_count, "Mode 1: FPD-Link re-trains that brought the 988 back (read-only)");

/* Poll backoff in fault A (2026-10-07): once the 988 itself stops answering,
 * every poll blocks the shared back channel for ~500 ms and touch stalls
 * (3 of 416 reads >100 ms with the 1 s poll, 0 of 585 without it).  The poll
 * then runs every link_lost_poll_s until the 988 answers again. */
static int link_lost_poll_s = 30;
module_param(link_lost_poll_s, int, 0644);
MODULE_PARM_DESC(link_lost_poll_s, "Mode 1: poll interval in seconds while the 988 is unreachable (default 30; 0 = keep poll_interval_ms)");

/* 988 port-0 I2C bus recovery (mode 1), 2026-10-07.
 *
 * Fault B (tmp-docs/non-responsive-mcu-fpga-debug.md section 2a): the 988's
 * own registers answer, but every device on its external port-0 bus -- the
 * FPGA, the display MCU, the PMICs, an empty address -- times out at the
 * 983's ~500 ms back-channel timeout instead of answering or NACKing in a few
 * ms.  The 988 poll alone never sees it.  A 988 digital reset (register 0x01
 * bit 0, self-clearing, registers kept) cleared it in ~2 s with the picture,
 * touch and brightness unaffected.
 * Re-checked on a healthy rig 1 the same day: the panel FPGA keeps "external
 * video present" (TP status 0x03) through the reset -- its LVDS receiver drops
 * and re-locks (LOCK_LOST sticky) -- and the owner saw the picture stay.  What
 * does cost the picture on that rig is reloading this module: the remove's
 * 983 digital reset, after which the DP source does not re-train.
 *
 * Detection: every bus_check_interval polls, only when the 988 answered in
 * that poll, one combined read of the FPGA's VERSION register (read-only,
 * latches nothing) -- on its 0x1E slave when it has one, which no other
 * program addresses with a split write/read (als-dimmer reads its sensor on
 * 0x1D with a separate pointer write and read; a probe between the two would
 * move its pointer).  The transfer is timed inside the adapter's bus lock, so
 * waiting behind a tool's long read does not count: an answer or a NACK in
 * milliseconds is a healthy bus; a failure that took >= BUS_PROBE_SLOW_MS is
 * a suspect.  bus_wedge_polls consecutive suspects (15 s at the defaults) are
 * a wedge: digital reset of the 988, wait for its relock, 988 pass-through
 * again, probe, and a look at whether the panel FPGA still sees video.  Bounded like the re-train: backoff 1/2/5/10/30/60 s, at most
 * bus_reset_max resets per wedge.  The check lives inside the poll, so the
 * update tools' poll_interval_ms=0 stops it too. */
/* diag/timing and diag/timing_overrides (the page's Diagnostics tab, through
 * display-hub serdes.get_timing): a real read at most once per this many
 * seconds; inside it the cached snapshot is returned with its age.  Each
 * snapshot is ~70 transactions over the FPD-Link back channel (overrides: 48
 * more), and back-channel bursts after a re-init have cost link losses, so
 * the floor is load-bearing.  Values below 2 are taken as 2. */
static int diag_min_interval_s = 10;
module_param(diag_min_interval_s, int, 0644);
MODULE_PARM_DESC(diag_min_interval_s, "Minimum seconds between real diag/timing reads (default 10, at least 2)");

static int pattern_timeout_s = 300;
module_param(pattern_timeout_s, int, 0644);
MODULE_PARM_DESC(pattern_timeout_s, "A diag/pattern test pattern ends by itself after this many seconds unless extended (default 300; 10-3600)");

static int bus_recover = 1;
module_param(bus_recover, int, 0644);
MODULE_PARM_DESC(bus_recover, "Mode 1: 1 = watch the 988 port-0 I2C bus through the FPGA and digital-reset the 988 when it wedges (default); 0 = off");

static int bus_check_interval = 5;
module_param(bus_check_interval, int, 0644);
MODULE_PARM_DESC(bus_check_interval, "Mode 1: probe the FPGA every N polls in which the 988 answered (default 5, i.e. every 5 s)");

static int bus_wedge_polls = 3;
module_param(bus_wedge_polls, int, 0644);
MODULE_PARM_DESC(bus_wedge_polls, "Mode 1: consecutive timed-out FPGA probes that count as a wedged bus (default 3)");

static int bus_reset_max = 5;
module_param(bus_reset_max, int, 0644);
MODULE_PARM_DESC(bus_reset_max, "Mode 1: maximum 988 digital resets per wedge before giving up until the FPGA answers again (default 5)");

static int force_bus_reset;
module_param(force_bus_reset, int, 0644);
MODULE_PARM_DESC(force_bus_reset, "Mode 1: write 1 to run one 988 digital reset at the next poll (test hook; reads back 0 once done)");

static int bus_probe_count;
module_param(bus_probe_count, int, 0444);
MODULE_PARM_DESC(bus_probe_count, "Mode 1: FPGA bus probes since load (read-only)");

static int bus_probe_timeout_count;
module_param(bus_probe_timeout_count, int, 0444);
MODULE_PARM_DESC(bus_probe_timeout_count, "Mode 1: FPGA bus probes that timed out (read-only)");

static int bus_wedge_count;
module_param(bus_wedge_count, int, 0444);
MODULE_PARM_DESC(bus_wedge_count, "Mode 1: 988 port-0 bus wedges detected since load (read-only)");

static int bus_reset_count;
module_param(bus_reset_count, int, 0444);
MODULE_PARM_DESC(bus_reset_count, "Mode 1: 988 digital resets for the port-0 bus since load, forced ones included (read-only)");

static int bus_reset_ok_count;
module_param(bus_reset_ok_count, int, 0444);
MODULE_PARM_DESC(bus_reset_ok_count, "Mode 1: 988 digital resets after which the FPGA answered (read-only)");

/* HX8530 on the 984's local I2C Port 1: physical address vs host-visible alias. */
#define OTS_TOUCH_PHYS_ADDR	0x49	/* actual 7-bit addr on the 984 Port 1 bus */
#define OTS_TOUCH_HOST_ADDR	0x48	/* address presented to the Pi (himax DT reg) */

/* Common serializer registers */
#define SER_RESET_CTL            0x01  /* Reset control */
#define SER_I2C_CONTROL          0x07
#define SER_GENERAL_STS          0x0C  /* Link status (RO): [6]=RX_LOCK, [4]=LINK_LOST, [0]=LINK_DET */
#define SER_GPIO4_CONFIG         0x1B
#define SER_APB_CTL              0x48  /* APB indirect access control */
#define SER_APB_ADR0             0x49  /* APB address low byte */
#define SER_APB_ADR1             0x4A  /* APB address high byte */
#define SER_APB_DATA0            0x4B  /* APB data byte 0 */
#define SER_APB_DATA1            0x4C
#define SER_APB_DATA2            0x4D
#define SER_APB_DATA3            0x4E  /* writing it starts an APB write */
#define SER_INTERRUPT_CTL        0x51  /* Interrupt enable: [7]=INTB_PIN_EN [4]=IE_DP_RX0 */
#define SER_TARGET_ID0           0x70
#define SER_TARGET_ID1           0x71
#define SER_TARGET_ID2           0x72
#define SER_TARGET_ID3           0x73
#define SER_TARGET_ALIAS0        0x78
#define SER_TARGET_ALIAS1        0x79
#define SER_TARGET_ALIAS2        0x7A
#define SER_TARGET_ALIAS3        0x7B
#define SER_TARGET_DEST0         0x88
#define SER_TARGET_DEST1         0x89
#define SER_TARGET_DEST2         0x8A
#define SER_TARGET_DEST3         0x8B
#define SER_INTERRUPT_CTRL       0xC6
#define SER_IND_ACC_CTL          0x40  /* [5:2]=page, [1]=auto-inc, [0]=read strobe */
#define SER_IND_ACC_ADDR         0x41
#define SER_IND_ACC_DATA         0x42
#define SER_IND_PAGE_VP          0x0C  /* Video processor 0..3 registers (script byte 0x32) */
#define SER_VP0_STS              0x30  /* VP_STS_VP0: [0]=TIMING_GEN_STS synced to input video */
#define SER_MASK_ID_REV          0x30  /* MASK_ID_REV, main page (the line above is the VP page) */

/* Serializer configuration values */
#define SER_ENABLE_PASSTHROUGH   0xD8
#define SER_ENABLE_REM_INT       0x21
#define SER_GPIO4_PORT0_REM_INT  0x88
#define SER_GPIO4_PORT1_REM_INT  0x98
#define SER_ENABLE_GLOBAL_INT    0x93  /* INTB_PIN_EN + IE_DP_RX0 + IE_FPD_TX1 + IE_FPD_TX0 */
#define SER_ENABLE_GLOBAL_INT_NO_DP 0x83  /* INTB_PIN_EN + IE_FPD_TX1 + IE_FPD_TX0 (no DP RX int) */
#define SER_DIGITAL_RESET_0      0x01  /* bit 0 of RESET_CTL: self-clearing digital reset, preserves regs */

/* APB_CTL field values */
#define APB_ENABLE               0x01  /* bit 0: enable APB access */
#define APB_READ                 0x02  /* bit 1: start APB read (W1S, self-clears when done) */
#define APB_SELECT_EFUSE         0x18  /* bits 4:3 = 3: the fuse block holding UNIQUE_ID_0..3 */

/* APB fuse block (APB_SELECT=3), byte-wide: only APB_DATA0 is updated */
#define APB_EFUSE_UNIQUE_ID_3    0x003
#define UNIQUE_ID_3_CS10         0x40  /* set on DS90UH983 CS1.0 (TI script generator v6p1) */

/* APB register addresses (DP RX block, APB_SELECT=0) */
#define APB_LINK_ENABLE          0x000 /* bit 0: 1=HPD HIGH + RX enabled, 0=HPD LOW */
#define APB_PHY_STATUS           0x208 /* DP RX PHY lock, low byte 0xF0 = 4 lanes; 0 = not trained */
#define APB_SINK_0_INT_MASK      0x190 /* Sink 0 interrupt mask (default 0x79 = most masked) */
#define APB_SINK_0_INT_CAUSE     0x194 /* Sink 0 interrupt cause (read-clear):
                                        *   [2]=NO_VIDEO  [1]=VIDEO_DETECT  [0]=VIDEO_MODE_CHANGE */

/* 984 Deserializer registers */
#define DES984_GENERAL_CFG       0x04  /* I2C pass-through control (default 0xC1) */
#define DES984_GPIO4_PIN_CTL     0x19  /* GPIO4 pin control (RX Lock indicator) */
#define DES984_GPIO6_PIN_CTL     0x1B  /* GPIO6 pin control (Combined Lock indicator) */
#define DES984_INTB_ENABLE       0x44
#define DES984_GENERAL_STS       0x0C  /* Deserializer general status */
#define DES984_CRC_ERR_LO        0x6C  /* FPD4 CRC error count, read-to-clear */
#define DES984_CRC_ERR_HI        0x6D
#define DES984_DTG_CTL           0x20  /* DTG page: PG_DATA_SOURCE_SEL */
#define DES984_DTG_MEAS_HACTIVE_HI 0x44 /* DTG page: measured H active, 15-bit BE */
#define DES984_DTG_MEAS_HACTIVE_LO 0x45
#define DES984_DTG_MEAS_VACTIVE_HI 0x46
#define DES984_DTG_MEAS_VACTIVE_LO 0x47
#define DES984_DTG_MEAS_HSTART_HI  0x48
#define DES984_DTG_MEAS_HSTART_LO  0x49
#define SER_CRC_ERROR0           0x0A  /* 983 CRC error count */
#define DES984_GP_STATUS_0       0x53  /* [0]=FPD4RX_LOCK [1]=FPD3RX_LOCK [2]=FPDTX_PLL_LOCK */
#define DES984_GP_STATUS_1       0x54  /* [0]=LOCK [6]=FPDRX_PLL_LOCK (no SIG_DET) */
#define DES984_INTB_VALUE        0x81
/* 984 local display timing generator and DP TX (same indirect/APB scheme as 983) */
#define DES984_RESET_CTL         0x01  /* [0] digital reset, self-clearing, registers preserved */
#define DES984_DIGITAL_RESET     0x01
#define DES984_LOCK_WAIT_MS      1000  /* how long to wait for FPD-Link re-lock after one */
#define DES984_IND_PAGE_DTG      0x14  /* DTG page (script byte 0x50) */
#define DES984_DTG_P0_CTL        0x32  /* Port 0 DTG control */
#define DES984_DTG_P1_CTL        0x62  /* Port 1 DTG control */
#define DES984_DTG_HOLD_RESET    0x06
#define DES984_DTG_RELEASE       0x04
#define DES984_DTG_MEAS_HTOTAL_HI 0x40 /* Measured input H total, 15-bit big-endian */
#define DES984_DTG_MEAS_HTOTAL_LO 0x41
#define DES984_DTG_MEAS_VTOTAL_HI 0x42 /* Measured input V total, 15-bit big-endian */
#define DES984_DTG_MEAS_VTOTAL_LO 0x43
#define DES984_APB_MAIN_STREAM_EN 0x0084 /* DP TX main video stream enable (1=on) */
#define SER_VP0_H_TOTAL_LO       0x16  /* VID_H_TOTAL0_VP0 (programmed output H total) */
#define SER_VP0_H_TOTAL_HI       0x17
/* The H-total tolerance is the dtg_tolerance module parameter above, so the
 * restore path and the wedge check cannot drift apart. */

/* DP guard poll debouncing (in poll_interval_ms units) */
#define DP_GUARD_LOSS_POLLS      2     /* consecutive unsynced polls before cutting the stream */
#define DP_GUARD_RESYNC_POLLS    2     /* consecutive synced polls before restoring the stream */
#define DP_GUARD_WEDGE_POLLS     2     /* consecutive out-of-tolerance polls before calling it a wedge */
#define DP_GUARD_CURED_MAX       5     /* mode 1/2: DTG pulses that cured a wedge, per wedge_holdoff_s, before the hold-off applies to them too */
#define DP_GUARD_MEAS_TRIES      3     /* attempts at an untorn read of a measured 15-bit counter */
#define DP_GUARD_MEAS_SAMPLES    5     /* measurements that must all be wrong before a poll counts as bad */

/* 984 configuration values */
#define DES984_ENABLE_PASSTHROUGH 0xC9  /* GENERAL_CFG default 0xC1 | bit[3] I2C_PASS_THROUGH */
#define DES984_GPIO_FORCED_LOW    0xC0  /* Output enabled, Device Status, fixed output 0 */
#define DES984_GPIO4_RX_LOCK      0x9C  /* Port 0 RX Lock Detect (default) */
#define DES984_GPIO6_COMBINED_LOCK 0xC2 /* Mode-dependent Lock indication (default) */

/* 988 Deserializer registers */
#define DES988_RESET_CTL         0x01  /* [0] digital reset, self-clearing, registers preserved */
#define DES988_DIGITAL_RESET     0x01
#define DES988_I2C_CONTROL       0x04
#define DES988_GPIO4_PIN_CTL     0x19  /* GPIO4 pin control (LOCK0 on display driver board) */
#define DES988_GPIO6_PIN_CTL     0x1B  /* GPIO6 pin control (LOCK_DUAL on display driver board) */
#define DES988_RX_INTN_CTL       0x44  /* INTB_IN enable register (datasheet 7.3.9) */
#define DES988_GP_STATUS_0       0x53  /* [0]=FPD4_LOCK, [1]=FPD3_LOCK, [2]=FPDTX_PLL_LOCK */
#define DES988_GP_STATUS_1       0x54  /* [0]=LOCK, [1]=SIG_DET, [6]=FPD_PLL_LOCK */

/* 988 Deserializer configuration values */
#define DES988_ENABLE_PASSTHROUGH 0xD9
#define DES988_INTB_IN_ENABLE    0x81  /* 0x81 required, not 0x80! Enables INTB_IN -> REM_INTB forwarding */

/* 988 GPIO pin modes — GPIO4/GPIO6 drive reset signals on the display driver board.
 * Toggling LOW then restoring to lock-indicator mode simulates FPDLink cable unplug/replug.
 */
#define DES988_GPIO_FORCED_LOW   0xC0  /* Output enabled, forced LOW (resets display driver) */
#define DES988_GPIO4_RX_LOCK     0x9C  /* Port 0 RX Lock indicator (default) */
#define DES988_GPIO6_COMBINED_LOCK 0xC2 /* Combined lock indicator (default) */

/* TDDI I2C targets (7-bit addresses) */
#define TDDI_ADDR_1              0x48
#define TDDI_ADDR_2              0x49

/* TARGET_ID/ALIAS format: (7-bit addr << 1) */
#define MAKE_TARGET_ID(addr)     ((addr) << 1)

/* TARGET_DEST format: [7:5]=port, [1:0]=depth */
#define TARGET_DEST_PORT0        0x00
#define TARGET_DEST_PORT1        0x20

struct hh983_data {
	struct i2c_client *client;
	u8 deser_addr;
	int mode;
	bool initialized;
	/* Link monitoring */
	struct delayed_work link_work;
	bool link_up;
	int recovery_count;
	int recovery_cooldown;  /* poll cycles to skip after recovery */
	int down_count;         /* consecutive polls with link down */
	bool dp_events;         /* mode 1: watch SINK_0_INT_CAUSE (CS1.0 only, see dp_events) */
	int dp_nolock;          /* not CS1.0: consecutive polls without DP video */
	int dp_kicks;           /* not CS1.0: kicks since video was last seen */
	bool dp_kick_held_off;  /* this episode's kicks were skipped (RH850 owns HPD): dp_kicks is a marker */
	/* Mode 0 DP video guard */
	bool guard_video_up;    /* last known 983 VP0 sync state */
	int guard_up_count;     /* consecutive synced polls while down */
	bool guard_stream_cut;  /* 984 main stream currently disabled by the guard */
	/* Mode 0 DTG-wedge check (video up, DTG measurement wrong) */
	bool guard_wedged;           /* currently in the wedged state */
	int guard_dtg_count;         /* consecutive out-of-tolerance polls */
	int guard_dtg_first;         /* first measurement of that run, for the plausibility check */
	unsigned long guard_wedge_at;/* jiffies of the last wedge restore */
	bool guard_wedge_armed;      /* guard_wedge_at holds a real timestamp */
	int guard_nostream;          /* mode 1/2: DTG pulses in a row that read back 0 (DP source unplugged) */
	int guard_cured;             /* mode 1/2: pulses that cured the wedge since guard_cured_at */
	unsigned long guard_cured_at;/* mode 1/2: start of the window guard_cured counts in */
	/* Mode 1 TDDI routing */
	int tddi_port_used;          /* deserializer I2C port the touch route points at */
	bool tddi_found;             /* the TDDI answered there */
	/* Mode 1 FPD-Link re-train */
	int fpd_fail;                /* consecutive polls with the 988 unreachable / unlocked */
	int fpd_attempts;            /* re-train attempts in the current loss */
	unsigned long fpd_next_at;   /* jiffies: earliest next re-train */
	unsigned long fpd_log_at;    /* jiffies: next "still down" log line */
	bool fpd_unreachable;        /* the 988 itself does not answer (fault A): poll backed off */
	/* Mode 1 988 port-0 bus check */
	u8 bus_addr;                 /* probe target: 0 = not yet decided */
	bool bus_new_slave;          /* bus_addr is the FPGA's page/register slave */
	bool bus_off;                /* no FPGA answers: check off until reload */
	int bus_polls;               /* polls since the last probe */
	int bus_suspect;             /* consecutive timed-out probes */
	int bus_resets;              /* resets in the current wedge */
	bool bus_gave_up;            /* bus_reset_max reached in this wedge */
	unsigned long bus_next_at;   /* jiffies: earliest next reset */
	/* diag/ attributes (see hh983_diag_*) */
	struct mutex diag_lock;      /* one poll iteration, one snapshot, shutdown: never two at once */
	void (*poll_fn)(struct work_struct *work);  /* the mode's poll, run under diag_lock */
	unsigned int polls;          /* poll iterations since probe */
	bool diag_group;             /* the diag attribute group was created */
	struct hh983_snap {
		char *buf;           /* PAGE_SIZE: the snapshot's key=value lines, without t_ms */
		int len;
		unsigned long at;    /* jiffies of the real read */
		bool valid;
	} snap_timing, snap_overrides;
	/* diag/pattern: the deserializer's pattern generator (hh983_pat_*) */
	u8 pat_des;                  /* the generator's control value while a pattern is on, 0 = off */
	const char *pat_name;        /* its name while on */
	char pat_owner[16];          /* who started it ("" = nobody named) */
	unsigned long pat_until;     /* jiffies: when the timeout ends it */
	unsigned int pat_count;      /* patterns started since load */
	const char *pat_last_end;    /* why the last one ended: off, timeout, link_lost, remove, error */
	bool pat_off_pending;        /* ended by a link loss: off is written once the deserializer answers */
	int pat_cooldown;            /* polls after an off before the guards resume */
	bool pat_missed_video;       /* mode 1: a video event came while suspended: one recovery afterwards */
	struct delayed_work pat_work;/* the timeout */
	/* The deserializer's own raster for the pattern (988 only, see hh983_pat_own_timing) */
	bool pat_dtg_held;           /* P20 0x20..0x30 / 0x32 saved and reprogrammed: restore owed */
	u8 pat_dtg_saved[17];        /* P20 0x20..0x30 as found (DTG_CTL, then the programmed block) */
	u8 pat_dtg_reset;            /* P20 0x32 as found */
	const char *pat_timing;      /* "measured", "programmed" (983 VP0) or "external" (source timing) */
	bool pat_reset_owed;         /* off skipped the 988 soft reset (no source video): done once VP0 syncs */
	/* The 983 generator's kick-start (hh983_pat_kick_on): its two registers as found */
	bool pat_kick_held;          /* the 983 generator is on for a kick-start: restore owed */
	u8 pat_kick_ctl, pat_kick_cfg;
	const char *pat_start;       /* "source" (video was there) or "kick" (983 generator started it) */
};

/* diag/pattern (see there): while a deserializer test pattern is on, while its off sequence is
 * still owed after a link loss, and for a few polls after it, every guard that would reset or
 * re-train something is suspended. Link-loss detection is kept. */
static bool hh983_pat_guards_off(const struct hh983_data *data)
{
	return data->pat_des || data->pat_off_pending || data->pat_cooldown > 0 || data->pat_kick_held;
}
static void hh983_pat_link_lost(struct hh983_data *data);
static void hh983_pat_link_back(struct hh983_data *data);

static int hh983_write_reg(struct i2c_client *client, u8 reg, u8 value)
{
	int ret;

	ret = i2c_smbus_write_byte_data(client, reg, value);
	if (ret < 0) {
		dev_err(&client->dev, "Failed to write reg 0x%02X: %d\n", reg, ret);
		return ret;
	}
	dev_dbg(&client->dev, "SER 0x%02X <- 0x%02X\n", reg, value);
	return 0;
}

static int hh983_read_reg(struct i2c_client *client, u8 reg)
{
	int ret;

	ret = i2c_smbus_read_byte_data(client, reg);
	if (ret < 0)
		dev_err(&client->dev, "Failed to read reg 0x%02X: %d\n", reg, ret);
	else
		dev_dbg(&client->dev, "SER 0x%02X = 0x%02X\n", reg, ret);
	return ret;
}

static int hh983_write_deser_reg(struct i2c_client *client, u8 deser_addr, u8 reg, u8 value)
{
	struct i2c_msg msg;
	u8 buf[2];
	int ret;

	buf[0] = reg;
	buf[1] = value;

	msg.addr = deser_addr;
	msg.flags = 0;
	msg.len = 2;
	msg.buf = buf;

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret != 1) {
		dev_err(&client->dev, "Failed to write DES[0x%02X] reg 0x%02X: %d\n",
			deser_addr, reg, ret);
		return ret < 0 ? ret : -EIO;
	}
	dev_dbg(&client->dev, "DES[0x%02X] 0x%02X <- 0x%02X\n", deser_addr, reg, value);
	return 0;
}

static int hh983_read_deser_reg(struct i2c_client *client, u8 deser_addr, u8 reg)
{
	struct i2c_msg msgs[2];
	u8 reg_buf = reg;
	u8 val_buf;
	int ret;

	msgs[0].addr = deser_addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &reg_buf;

	msgs[1].addr = deser_addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = 1;
	msgs[1].buf = &val_buf;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2) {
		dev_err(&client->dev, "Failed to read DES[0x%02X] reg 0x%02X: %d\n",
			deser_addr, reg, ret);
		return ret < 0 ? ret : -EIO;
	}
	dev_dbg(&client->dev, "DES[0x%02X] 0x%02X = 0x%02X\n", deser_addr, reg, val_buf);
	return val_buf;
}

/* Multi-step register sequences (indirect page, APB) as one unit on the bus.
 *
 * The 983's and the deserializer's indirect-access and APB pointer registers
 * (0x40-0x42, 0x48-0x4E) are shared state in the chip: a sequence is a pointer
 * write or two followed by the data access.  Each step used to be its own
 * i2c_smbus_* / i2c_transfer call, so another master on the Pi (the bench
 * tool, disptool, display-hub, a second reader in this driver) could select a
 * different page between our steps and we would read or write the wrong
 * register.  Each sequence now runs under the root adapter's lock with
 * __i2c_transfer, as hh983_bus_probe() does: no Pi-side master can step in
 * between.  (The 983HH's own RH850 is a separate master on the 983 and is not
 * covered; it only touches these registers while the DIP script runs, when
 * this driver is unloaded.)
 *
 * Wire traffic is unchanged: a byte write is one 2-byte message, a byte read
 * is a 1-byte write plus a 1-byte read with a repeated start, exactly what
 * the SMBus emulation sent before.
 *
 * The __hh983_* helpers below expect the caller to hold the lock.
 */
static void hh983_seq_lock(struct i2c_client *client)
{
	i2c_lock_bus(client->adapter, I2C_LOCK_ROOT_ADAPTER);
}

static void hh983_seq_unlock(struct i2c_client *client)
{
	i2c_unlock_bus(client->adapter, I2C_LOCK_ROOT_ADAPTER);
}

static int __hh983_wr(struct i2c_client *client, u8 addr, u8 reg, u8 value)
{
	u8 buf[2] = { reg, value };
	struct i2c_msg msg = { .addr = addr, .flags = 0, .len = 2, .buf = buf };
	int ret = __i2c_transfer(client->adapter, &msg, 1);

	if (ret != 1) {
		ret = ret < 0 ? ret : -EIO;
		if (addr == client->addr)
			dev_err(&client->dev, "Failed to write reg 0x%02X: %d\n", reg, ret);
		else
			dev_err(&client->dev, "Failed to write DES[0x%02X] reg 0x%02X: %d\n",
				addr, reg, ret);
		return ret;
	}
	return 0;
}

static int __hh983_rd(struct i2c_client *client, u8 addr, u8 reg)
{
	u8 val = 0;
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = 1, .buf = &val },
	};
	int ret = __i2c_transfer(client->adapter, msgs, 2);

	if (ret != 2) {
		ret = ret < 0 ? ret : -EIO;
		if (addr == client->addr)
			dev_err(&client->dev, "Failed to read reg 0x%02X: %d\n", reg, ret);
		else
			dev_err(&client->dev, "Failed to read DES[0x%02X] reg 0x%02X: %d\n",
				addr, reg, ret);
		return ret;
	}
	return val;
}

/* Write to 983 APB register (indirect access to DP RX block) */
static int hh983_apb_write(struct i2c_client *client, u16 apb_addr, u8 data)
{
	/* TI's order: enable, address, then all four data bytes -- the write
	 * to DATA3 starts the APB write.  The old order (address, DATA0, then
	 * APB_CTL) never reached the APB on the CS2.0 983 (2026-10-10:
	 * LINK_ENABLE read back unchanged), so its HPD toggles did nothing. */
	static const u8 seq_reg[] = {
		SER_APB_CTL, SER_APB_ADR0, SER_APB_ADR1,
		SER_APB_DATA0, SER_APB_DATA1, SER_APB_DATA2, SER_APB_DATA3,
	};
	u8 seq_val[] = {
		APB_ENABLE, apb_addr & 0xFF, (apb_addr >> 8) & 0xFF,
		data, 0x00, 0x00, 0x00,
	};
	int i, ret = 0;

	hh983_seq_lock(client);
	for (i = 0; i < ARRAY_SIZE(seq_reg) && ret == 0; i++)
		ret = __hh983_wr(client, client->addr, seq_reg[i], seq_val[i]);
	hh983_seq_unlock(client);
	if (ret < 0)
		return ret;

	dev_dbg(&client->dev, "APB 0x%03X <- 0x%02X\n", apb_addr, data);
	return 0;
}

/* Read the low n bytes (1-4) of a 983 APB register into out[], LSB first.
 * Procedure per datasheet Table 7-119:
 *   1. Set APB_ADR0/ADR1 with target address
 *   2. Write APB_CTL with APB_ENABLE | APB_READ to start the read
 *   3. APB_READ bit (W1S) self-clears when read completes
 *   4. Read result from APB_DATA0 (and up)
 * 3 + n transactions, one bus-locked unit.
 */
static int hh983_apb_read_n(struct i2c_client *client, u16 apb_addr, u8 *out, int n)
{
	int i, ret;

	hh983_seq_lock(client);
	ret = __hh983_wr(client, client->addr, SER_APB_ADR0, apb_addr & 0xFF);
	if (ret == 0)
		ret = __hh983_wr(client, client->addr, SER_APB_ADR1, (apb_addr >> 8) & 0xFF);
	if (ret == 0)
		ret = __hh983_wr(client, client->addr, SER_APB_CTL, APB_ENABLE | APB_READ);
	if (ret == 0) {
		/* APB_READ self-clears when the internal read completes;
		 * allow time for the APB transaction to finish. */
		usleep_range(100, 200);
		for (i = 0; i < n; i++) {
			ret = __hh983_rd(client, client->addr, SER_APB_DATA0 + i);
			if (ret < 0)
				break;
			out[i] = ret;
			ret = 0;
		}
	}
	hh983_seq_unlock(client);
	return ret;
}

/* Read byte 0 (bits 7:0) from 983 APB register. */
static int hh983_apb_read(struct i2c_client *client, u16 apb_addr)
{
	u8 v;
	int ret = hh983_apb_read_n(client, apb_addr, &v, 1);

	return ret < 0 ? ret : v;
}

/* Read the 983's revision and decide whether the mode-1 poll watches DP sink
 * events -- see dp_events.  The same register sequence as TI's script
 * generator, and APB_CTL is put back to APB_ENABLE (block 0) afterwards so
 * the next hh983_apb_write() lands in the DP RX block. */
static void hh983_detect_silicon(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int id3 = -EIO, rev;
	int ret;

	hh983_seq_lock(client);
	ret = __hh983_wr(client, client->addr, SER_APB_ADR0, APB_EFUSE_UNIQUE_ID_3 & 0xFF);
	if (ret == 0)
		ret = __hh983_wr(client, client->addr, SER_APB_ADR1,
				 (APB_EFUSE_UNIQUE_ID_3 >> 8) & 0xFF);
	if (ret == 0)
		ret = __hh983_wr(client, client->addr, SER_APB_CTL,
				 APB_SELECT_EFUSE | APB_ENABLE | APB_READ);
	if (ret == 0) {
		usleep_range(100, 200);
		id3 = __hh983_rd(client, client->addr, SER_APB_DATA0);
	}
	__hh983_wr(client, client->addr, SER_APB_CTL, APB_ENABLE);
	hh983_seq_unlock(client);
	rev = hh983_read_reg(client, SER_MASK_ID_REV);

	ser_unique_id3 = id3 < 0 ? -1 : id3;
	ser_mask_id_rev = rev < 0 ? -1 : rev;

	if (dp_events >= 0)
		data->dp_events = dp_events != 0;
	else
		data->dp_events = id3 < 0 || (id3 & UNIQUE_ID_3_CS10);

	if (id3 < 0)
		dev_warn(&client->dev, "983 silicon revision unreadable (%d); assuming CS1.0\n", id3);
	else
		dev_info(&client->dev, "983 silicon: %s (UNIQUE_ID_3=0x%02X, MASK_ID_REV=0x%02X)\n",
			 (id3 & UNIQUE_ID_3_CS10) ? "CS1.0" : "CS1.5 or later (not CS1.0)",
			 id3, rev < 0 ? 0 : rev);
	dev_info(&client->dev, "DP sink-event recovery %s%s\n",
		 data->dp_events ? "on" : "off",
		 dp_events >= 0 ? " (forced by dp_events)" : "");
}

/* Log link status from both serializer and deserializer */
static void hh983_check_link_status(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int ser_sts;

	ser_sts = hh983_read_reg(client, SER_GENERAL_STS);
	if (ser_sts >= 0)
		dev_info(&client->dev, "SER GENERAL_STS=0x%02X [%s%s%s]\n", ser_sts,
			 (ser_sts & 0x40) ? "RX_LOCK " : "",
			 (ser_sts & 0x10) ? "LINK_LOST " : "",
			 (ser_sts & 0x01) ? "LINK_DET" : "NO_LINK");

	if (data->mode == 1 || data->mode == 2) {
		/* Mode 2 is a 988 too, so the same status registers apply. */
		int des_sts0, des_sts1;

		des_sts0 = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_0);
		des_sts1 = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_1);
		if (des_sts0 >= 0 && des_sts1 >= 0)
			dev_info(&client->dev, "DES STS0=0x%02X STS1=0x%02X [%s%s%s]\n",
				 des_sts0, des_sts1,
				 (des_sts0 & 0x01) ? "FPD4_LOCK " : "",
				 (des_sts1 & 0x02) ? "SIG_DET " : "",
				 (des_sts1 & 0x01) ? "LOCK" : "NO_LOCK");
	} else if (data->mode == 0) {
		int des_sts0, des_sts1;

		des_sts0 = hh983_read_deser_reg(client, data->deser_addr, DES984_GP_STATUS_0);
		des_sts1 = hh983_read_deser_reg(client, data->deser_addr, DES984_GP_STATUS_1);
		if (des_sts0 >= 0 && des_sts1 >= 0)
			dev_info(&client->dev, "DES STS0=0x%02X STS1=0x%02X [%s%s%s]\n",
				 des_sts0, des_sts1,
				 (des_sts0 & 0x01) ? "FPD4_LOCK " : "",
				 (des_sts1 & 0x40) ? "PLL_LOCK " : "",
				 (des_sts1 & 0x01) ? "LOCK" : "NO_LOCK");
	}
}

/* Read an indirect-page register of the 983 (addr = client->addr) or of the
 * deserializer (page select in IND_ACC_CTL[5:2], read strobe bit 0).  Three
 * transactions, one bus-locked unit. */
static int hh983_ind_read_at(struct i2c_client *client, u8 addr, u8 page, u8 offset)
{
	int ret;

	hh983_seq_lock(client);
	ret = __hh983_wr(client, addr, SER_IND_ACC_CTL, (u8)((page << 2) | 0x01));
	if (ret == 0)
		ret = __hh983_wr(client, addr, SER_IND_ACC_ADDR, offset);
	if (ret == 0)
		ret = __hh983_rd(client, addr, SER_IND_ACC_DATA);
	hh983_seq_unlock(client);
	return ret;
}

static int hh983_ind_read(struct i2c_client *client, u8 page, u8 offset)
{
	return hh983_ind_read_at(client, client->addr, page, offset);
}

/* Read a deserializer indirect-page register (through 983 I2C passthrough). */
static int hh983_deser_ind_read(struct i2c_client *client, u8 deser_addr,
				u8 page, u8 offset)
{
	return hh983_ind_read_at(client, deser_addr, page, offset);
}

/* Read the low byte of a deserializer APB register (DP TX block). */
static int hh983_deser_apb_read8(struct i2c_client *client, u8 deser_addr, u16 apb_addr)
{
	int ret;

	hh983_seq_lock(client);
	ret = __hh983_wr(client, deser_addr, SER_APB_CTL, APB_ENABLE);
	if (ret == 0)
		ret = __hh983_wr(client, deser_addr, SER_APB_ADR0, apb_addr & 0xFF);
	if (ret == 0)
		ret = __hh983_wr(client, deser_addr, SER_APB_ADR1, (apb_addr >> 8) & 0xFF);
	if (ret == 0)
		ret = __hh983_wr(client, deser_addr, SER_APB_CTL, APB_ENABLE | APB_READ);
	if (ret == 0) {
		usleep_range(500, 1000);
		ret = __hh983_rd(client, deser_addr, SER_APB_DATA0);
	}
	hh983_seq_unlock(client);
	return ret;
}

/* Write a deserializer indirect-page register (through 983 I2C passthrough). */
static int hh983_deser_ind_write(struct i2c_client *client, u8 deser_addr,
				 u8 page, u8 offset, u8 value)
{
	int ret;

	hh983_seq_lock(client);
	ret = __hh983_wr(client, deser_addr, SER_IND_ACC_CTL, (u8)(page << 2));
	if (ret == 0)
		ret = __hh983_wr(client, deser_addr, SER_IND_ACC_ADDR, offset);
	if (ret == 0)
		ret = __hh983_wr(client, deser_addr, SER_IND_ACC_DATA, value);
	hh983_seq_unlock(client);
	return ret;
}

/* Write a 32-bit deserializer APB register (DP TX block). */
static int hh983_deser_apb_write32(struct i2c_client *client, u8 deser_addr,
				   u16 apb_addr, u32 value)
{
	const u8 seq_reg[] = {
		SER_APB_CTL, SER_APB_ADR0, SER_APB_ADR1,
		SER_APB_DATA0, SER_APB_DATA0 + 1, SER_APB_DATA0 + 2, SER_APB_DATA0 + 3,
	};
	const u8 seq_val[] = {
		APB_ENABLE, apb_addr & 0xFF, (apb_addr >> 8) & 0xFF,
		value & 0xFF, (value >> 8) & 0xFF, (value >> 16) & 0xFF, (value >> 24) & 0xFF,
	};
	int i, ret = 0;

	/* The write is issued when the last data byte is written */
	hh983_seq_lock(client);
	for (i = 0; i < ARRAY_SIZE(seq_reg) && ret == 0; i++)
		ret = __hh983_wr(client, deser_addr, seq_reg[i], seq_val[i]);
	hh983_seq_unlock(client);
	return ret;
}

/* Mode 0 DP guard: stop feeding the panel while the 983 has no input video. */
static void hh983_guard_cut_stream(struct hh983_data *data)
{
	struct i2c_client *client = data->client;

	if (hh983_deser_apb_write32(client, data->deser_addr,
				    DES984_APB_MAIN_STREAM_EN, 0) == 0)
		data->guard_stream_cut = true;
}

/* Read one of the deserializer's measured 15-bit DTG counters without tearing.
 *
 * MEAS_HTOTAL and MEAS_VTOTAL are two plain read-only bytes each (SNLS726
 * 7.6.2.16.29/30): no latch, no shadow register, and the counter keeps
 * updating between the two I2C transactions it takes to fetch them.  When the
 * live value happens to sit on a 256 boundary that is a real problem: on the
 * 15.6" 2K5 profile the programmed H total is 2816 = 0x0B00 and the measured
 * one jitters 2811..2817, so it crosses the boundary many times a second and
 * about 15 % of plain MSB+LSB reads came back as 2560 (fresh MSB, stale LSB)
 * or 3070 (stale MSB, fresh LSB).  Two of those in a row looked exactly like a
 * wedged DTG, and the guard spent a DTG reset pulse on a healthy pipeline
 * every 40 s -- which throws that panel into its own BIST four times out of
 * five (2026-09-13 analysis).  Every other profile on the bench is 12 px or
 * more from a boundary, which is why only this one ever showed it.
 *
 * Re-reading the MSB after the LSB catches the plain case: if the counter
 * crossed a byte boundary and stayed there, the two MSB reads disagree and the
 * attempt is retried.  It does NOT catch a counter that crosses and comes
 * straight back inside the ~3 ms the triple takes -- both MSB reads then see
 * 0x0A while the LSB read sees the 0x00 of 0x0B00, which is self-consistent
 * and wrong by exactly 256.  That is not a corner case on a value that
 * straddles the boundary continuously: it still left about one read in twenty
 * torn, enough to pulse the DTG twice in 83 s on 2026-09-13.  Nothing a single
 * read can look at distinguishes that result from a genuine 2560, so the
 * callers that act on it confirm with hh983_dtg_confirmed_bad() instead.
 *
 * When all three attempts tear, this used to give up and return an error, and
 * that was a bug with the failure mode exactly backwards.  A *wedged* DTG is
 * precisely the case where the measurement moves hundreds of px between reads,
 * so the MSB rarely holds still, so every attempt tore, so the guard decided it
 * could not read the register and did nothing -- the more wedged the part, the
 * blinder the guard.  On 2026-09-13 a genuine wedge measuring 4495 was declined
 * at boot for that reason and was still wedged, unnoticed, 95 s later.
 *
 * A torn read is a measurement, not a failure.  Tearing can only move a value
 * within its own 256-block or into the neighbouring one, so it can never make a
 * wedged value look healthy and never makes a healthy value look more than
 * ~256 px wrong.  The last raw pair is therefore returned as a value and the
 * caller is told, through *torn, that it may be off by a multiple of 256;
 * a negative return is now reserved for a real I2C failure.
 *
 * Returns the 15-bit value, or -EIO on an I2C failure.  *torn (optional) is set
 * when no attempt produced two matching MSB reads.
 */
static int hh983_read_meas15(struct hh983_data *data, u8 hi_off, u8 lo_off,
			     bool *torn)
{
	struct i2c_client *client = data->client;
	int attempt, hi = 0, lo = 0, hi_again;

	if (torn)
		*torn = false;

	for (attempt = 0; attempt < DP_GUARD_MEAS_TRIES; attempt++) {
		hi = hh983_deser_ind_read(client, data->deser_addr,
					  DES984_IND_PAGE_DTG, hi_off);
		lo = hh983_deser_ind_read(client, data->deser_addr,
					  DES984_IND_PAGE_DTG, lo_off);
		hi_again = hh983_deser_ind_read(client, data->deser_addr,
						DES984_IND_PAGE_DTG, hi_off);
		if (hi < 0 || lo < 0 || hi_again < 0)
			return -EIO;
		if ((hi & 0x7F) == (hi_again & 0x7F))
			return ((hi & 0x7F) << 8) | lo;
	}

	if (torn)
		*torn = true;
	return ((hi & 0x7F) << 8) | lo;
}

/* Do two consecutive out-of-tolerance measurements describe the same fault?
 *
 * A wedged DTG holds a wrong value on one side of the programmed one: the
 * OTS-OLED sat above a programmed 3440 at 4415..5313, the 988 above 2028 at
 * 3730..4456, and this bench's own 984 above 2816 at 4201..5110 after a warm
 * reboot on 2026-09-13.  A torn read lands instead on whichever side the stale
 * byte came from -- 2560 below 2816, 3070 above it -- so it alternates, and
 * requiring the pair to fall on the same side rejects it without the code
 * having to know anything about byte boundaries.
 *
 * Deliberately no "and the two agree within N pixels" on top of that.  The
 * measurement of a real wedge is not steady: the 150 reads taken during the
 * 2026-09-13 one were spread over 909 px with consecutive samples hundreds of
 * px apart, so a 64 px agreement rule stretched detection from two polls to
 * roughly ten -- past the ~10 s at which the OTS-OLED latches black, which is
 * the deadline this check exists to meet.  Torn reads are kept out by
 * hh983_read_meas15(), where the problem actually is; this is only here to
 * stop an alternating artefact from pairing up with itself.
 *
 * Both arguments are known to be outside dtg_tolerance, so neither equals
 * prog and the side test is unambiguous.
 */
static bool hh983_wedge_consistent(int meas, int prev, int prog)
{
	return (meas > prog) == (prev > prog);
}

/* Read the 984's measured input line length and the 983's programmed output
 * line length, the pair the guard compares to decide whether the 984 DTG has
 * wedged.  Returns 0 with both filled in, or a negative value only if an I2C
 * transfer failed; a torn measurement is still a measurement and is reported
 * through *torn (optional) rather than as an error.
 *
 * Only the measured value needs the tear-proof read: the programmed pair is
 * static configuration in the 983's VP, not a running counter.
 */
static int hh983_read_htotals(struct hh983_data *data, int *meas, int *prog,
			      bool *torn)
{
	struct i2c_client *client = data->client;
	int meas_htotal, prog_hi, prog_lo;

	meas_htotal = hh983_read_meas15(data, DES984_DTG_MEAS_HTOTAL_HI,
					DES984_DTG_MEAS_HTOTAL_LO, torn);
	prog_lo = hh983_ind_read(client, SER_IND_PAGE_VP, SER_VP0_H_TOTAL_LO);
	prog_hi = hh983_ind_read(client, SER_IND_PAGE_VP, SER_VP0_H_TOTAL_HI);
	if (meas_htotal < 0 || prog_lo < 0 || prog_hi < 0)
		return -EIO;

	*meas = meas_htotal;
	*prog = (prog_hi << 8) | prog_lo;
	return 0;
}

/* Confirm that the DTG measurement is really wrong before a poll acts on it.
 *
 * One read is not enough even after hh983_read_meas15(), and the bench proved
 * it on 2026-09-13: two polls read exactly 2560 against a programmed 2816, the
 * guard pulsed the DTG twice inside 83 s, and that is what put the panel into
 * its own BIST.  See hh983_read_meas15() for why a single read cannot tell a
 * bounced boundary crossing from a genuine 2560.
 *
 * Another look can.  A tear is an accident of timing that most reads do not
 * have, so further samples land back on the true value almost at once; a
 * wedged DTG is out of tolerance on every one of them and on the same side,
 * however much it wanders (4201..5110 against 2816 on this bench after a warm
 * reboot, 4415..5313 against 3440 on the OTS-OLED, 3730..4456 against 2028 on
 * the 988).
 *
 * The samples are deliberately *raw*: a torn one counts like any other, and
 * only a real I2C failure aborts.  That is the whole point, because tearing
 * cannot cross the two cases.  With a healthy 2816 a torn sample is 2560
 * (below) or 3070 (above), so five samples that are all out of tolerance AND
 * all on the same side would need five tears of the same kind in a row: at the
 * ~15 % tear rate measured on this rig that is under 1e-4 per poll, and the
 * two-poll debounce squares it.  With a wedged 4500 every sample is far above
 * 2816 whatever tearing does to it, because a tear only moves a value inside
 * its own 256-block or the neighbouring one.  Demanding untorn samples here
 * instead is what blinded the guard to real wedges before 2026-09-13.
 *
 * So a real wedge is still declared on the poll it always was, which is what
 * keeps the response inside the ~10 s the OTS-OLED takes to latch black.
 *
 * Only the suspicious path pays: a healthy pipeline returns on the first extra
 * sample, and a first read inside tolerance never gets here at all.
 */
static bool hh983_dtg_confirmed_bad(struct hh983_data *data, int first, int prog)
{
	struct i2c_client *client = data->client;
	bool above = first > prog;
	int i, meas = 0, meas_prog = 0;

	for (i = 1; i < DP_GUARD_MEAS_SAMPLES; i++) {
		if (hh983_read_htotals(data, &meas, &meas_prog, NULL) != 0) {
			dev_warn_ratelimited(&client->dev,
					     "DP guard: I2C failure while confirming a DTG measurement, not deciding\n");
			return false;
		}
		if (abs(meas - meas_prog) <= dtg_tolerance)
			return false;
		if ((meas > meas_prog) != above)
			return false;
	}

	return true;
}

/*
 * One-line context dump for the moment a wedge starts, for whoever ends up
 * scoping the DTG input clocking. The root cause is upstream of this driver --
 * a wedge that is not pulsed never recovers and takes the panel with it, which
 * is what the dtg_recover=0 experiment showed -- so the most useful thing the
 * driver can do is make sure the next one is not a mystery.
 *
 * Everything here is a register the driver already knows how to read, gathered
 * in the same poll that noticed the wedge. Emitted once per event: a wedge that
 * persists is re-reported every wedge_holdoff_s, and repeating this each time
 * would bury the transition that matters.
 *
 * Both paths that can detect a wedge call this -- the periodic check below and
 * the boot/resync restore -- gated on the same guard_wedged edge, because at
 * boot the restore path is the one that usually finds it.
 */
static void hh983_guard_wedge_snapshot(struct hh983_data *data, int meas, int prog)
{
	struct i2c_client *client = data->client;
	int meas_vtotal, meas_hact, meas_vact, meas_hstart;
	int vp_sts, ser_sts, stream_en, des_sts0, des_sts1;
	int des_gen_sts, des_crc_lo, des_crc_hi, ser_crc, sink_cause;
	int dtg_ctl, dtg_rst;
	unsigned int since_boot_s, since_last_s = 0;

	/* Same counter, same tearing: the measured values are only logged, never
	 * decided on, but a torn one here would misdirect whoever reads the
	 * snapshot. */
	meas_vtotal = hh983_read_meas15(data, DES984_DTG_MEAS_VTOTAL_HI,
					DES984_DTG_MEAS_VTOTAL_LO, NULL);
	meas_hact   = hh983_read_meas15(data, DES984_DTG_MEAS_HACTIVE_HI,
					DES984_DTG_MEAS_HACTIVE_LO, NULL);
	meas_vact   = hh983_read_meas15(data, DES984_DTG_MEAS_VACTIVE_HI,
					DES984_DTG_MEAS_VACTIVE_LO, NULL);
	meas_hstart = hh983_read_meas15(data, DES984_DTG_MEAS_HSTART_HI,
					DES984_DTG_MEAS_HSTART_LO, NULL);

	vp_sts    = hh983_ind_read(client, SER_IND_PAGE_VP, SER_VP0_STS);
	ser_sts   = hh983_read_reg(client, SER_GENERAL_STS);
	ser_crc   = hh983_read_reg(client, SER_CRC_ERROR0);
	stream_en = hh983_deser_apb_read8(client, data->deser_addr,
					  DES984_APB_MAIN_STREAM_EN);

	/* These four are clear-on-read or read-to-clear, so this is the only
	 * place they are read: whatever they hold is consumed here and will not
	 * be seen again by anything else, which is the point -- they describe the
	 * link right at the moment the wedge was confirmed.  Note that reading
	 * the 983's SINK_0_INT_CAUSE consumes the NO_VIDEO / VIDEO_DETECT /
	 * MODE_CHANGE flags that the mode-1 SINK monitor would otherwise see; on
	 * mode 0 nothing else looks at them. */
	des_sts0   = hh983_read_deser_reg(client, data->deser_addr, DES984_GP_STATUS_0);
	des_sts1   = hh983_read_deser_reg(client, data->deser_addr, DES984_GP_STATUS_1);
	des_gen_sts = hh983_read_deser_reg(client, data->deser_addr, DES984_GENERAL_STS);
	des_crc_lo = hh983_read_deser_reg(client, data->deser_addr, DES984_CRC_ERR_LO);
	des_crc_hi = hh983_read_deser_reg(client, data->deser_addr, DES984_CRC_ERR_HI);
	sink_cause = hh983_apb_read(client, APB_SINK_0_INT_CAUSE);

	dtg_ctl = hh983_deser_ind_read(client, data->deser_addr,
				       DES984_IND_PAGE_DTG, DES984_DTG_CTL);
	dtg_rst = hh983_deser_ind_read(client, data->deser_addr,
				       DES984_IND_PAGE_DTG, DES984_DTG_P0_CTL);

	/* jiffies start at INITIAL_JIFFIES (about -5 min, wrapped), so they are
	 * only good for differences; the boottime clock is what "since boot" means. */
	since_boot_s = (unsigned int)ktime_get_boottime_seconds();
	if (data->guard_wedge_armed)
		since_last_s = jiffies_to_msecs(jiffies - data->guard_wedge_at) / 1000;

	dev_notice(&client->dev,
		   "DP guard wedge snapshot: 984 measured Htot=%d Vtot=%d Hact=%d Vact=%d Hstart=%d, "
		   "983 programmed Htot=%d, 983 VP_STS=0x%02X GENERAL_STS=0x%02X CRC0=0x%02X SINK_CAUSE=0x%02X, "
		   "984 stream_en=%d STS0=0x%02X STS1=0x%02X GEN_STS=0x%02X CRC=%d DTG_CTL=0x%02X DTG_RST=0x%02X, "
		   "t=%us since boot, %us since last recovery\n",
		   meas, meas_vtotal, meas_hact, meas_vact, meas_hstart,
		   prog, vp_sts, ser_sts, ser_crc, sink_cause,
		   stream_en, des_sts0, des_sts1, des_gen_sts,
		   (des_crc_hi >= 0 && des_crc_lo >= 0) ? ((des_crc_hi << 8) | des_crc_lo) : -1,
		   dtg_ctl, dtg_rst,
		   since_boot_s, since_last_s);
}

/* Mode 0 wedge recovery by 984 digital reset (wedge_recovery=1).
 *
 * Main page 0x01 bit 0 is self-clearing and leaves the configuration registers
 * alone -- the analysis session diffed the 984's main page either side of one
 * and only the clear-on-read status bits moved -- so the driver's GPIO, INTB and
 * pass-through setup survives and does not need reapplying.  What it does do is
 * re-initialise the output pipeline and re-train the eDP link to the panel,
 * which is why the Stream Deck "Sync Video" button (the same write) brings this
 * panel's picture back.
 *
 * Called with the main stream already cut.  Waits for the FPD-Link lock rather
 * than a fixed delay, then re-measures: returns true only if the DTG is back
 * inside tolerance, so the caller can fall back to a pulse when it is not.
 */
static bool hh983_guard_digital_reset(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int waited, sts1, meas = -1, prog = -1;

	if (hh983_write_deser_reg(client, data->deser_addr, DES984_RESET_CTL,
				  DES984_DIGITAL_RESET) < 0)
		return false;

	/* waited counts the sleeps already taken when the loop body starts, so
	 * the elapsed time at the break is waited + 50, not waited -- which is
	 * why this used to report a lock acquired on the first poll as
	 * "after 0 ms". */
	for (waited = 0; waited < DES984_LOCK_WAIT_MS; waited += 50) {
		msleep(50);
		sts1 = hh983_read_deser_reg(client, data->deser_addr,
					    DES984_GP_STATUS_1);
		if (sts1 >= 0 && (sts1 & 0x01))
			break;
	}

	/* The DTG reads 0 for a moment after the reset while it re-locks onto
	 * the incoming stream; measuring straight away would report a failure
	 * that fixes itself. */
	msleep(200);

	if (hh983_read_htotals(data, &meas, &prog, NULL) != 0)
		return false;

	dev_info(&client->dev,
		 "DP guard restore: 984 digital reset after %d ms, DTG measured Htotal=%d, 983 Htotal=%d\n",
		 waited + 50, meas, prog);

	return abs(meas - prog) <= dtg_tolerance;
}

/* Mode 0 DP guard: bring the 984 output back after the 983 VP has resynced.
 *
 * Order matters and follows the sequence verified with a colorimeter:
 *   1. make sure the main stream is off while the DTG is touched;
 *   2. pulse the 984 DTG reset only if it is actually wedged (its measured
 *      input line length no longer matches the 983 programmed H total);
 *   3. wait for the DTG to settle, then enable the main stream.
 * On a healthy pipeline (stream on, DTG fine) this is a no-op, so displays
 * that never lost video are not disturbed.
 *
 * force_wedged is for a caller that has already measured and decided -- the
 * DTG-wedge check below. The measurement jitters by a pixel or two from one
 * read to the next, so re-deciding here would let the recovery be skipped for
 * a caller that had just seen a bad value, and would make the log claim a
 * restore that never happened.
 *
 * When the measurement cannot be read at all this used to assume a wedge and
 * pulse anyway, on the reasoning that a pulse is harmless with the stream off.
 * It is not harmless: on 2026-09-10 a pulse on a healthy DTG black-latched the
 * OTS-OLED panel, recoverable only by a power cycle. The read is retried once
 * and then the stream is simply re-enabled without a pulse -- and if the DTG
 * really was wedged, the periodic check catches it within two polls and pulses
 * then, on a measurement it actually has.
 */
static void hh983_guard_restore_stream(struct hh983_data *data, bool force_wedged)
{
	struct i2c_client *client = data->client;
	int stream_en;
	int meas_htotal = -1, prog_htotal = -1;
	bool wedged = force_wedged;
	bool unreadable = false;

	stream_en = hh983_deser_apb_read8(client, data->deser_addr,
					  DES984_APB_MAIN_STREAM_EN);

	if (hh983_read_htotals(data, &meas_htotal, &prog_htotal, NULL) != 0) {
		/* One retry: a single failed transfer on a bus this busy is not
		 * evidence of anything. */
		msleep(20);
		unreadable = hh983_read_htotals(data, &meas_htotal, &prog_htotal, NULL) != 0;
	}

	if (!force_wedged && !unreadable) {
		wedged = abs(meas_htotal - prog_htotal) > dtg_tolerance;
		/* This path decides on one measurement, and at boot it is the
		 * path that usually runs: on 15.6-2k5 it pulsed 2 s after every
		 * probe, on a torn 2560.  A pulse costs that panel its picture
		 * four times out of five, so it has to pass the same
		 * confirmation the periodic check applies. */
		if (wedged && !hh983_dtg_confirmed_bad(data, meas_htotal, prog_htotal)) {
			dev_info(&client->dev,
				 "DP guard restore: DTG measured %d not confirmed by further reads (programmed %d), no pulse\n",
				 meas_htotal, prog_htotal);
			wedged = false;
		}
	}

	if (unreadable && !force_wedged) {
		dev_info(&client->dev,
			 "DP guard restore: H totals unreadable, enabling stream without DTG pulse\n");
	} else {
		dev_info(&client->dev,
			 "DP guard restore: 984 stream_en=%d, DTG measured Htotal=%d, 983 Htotal=%d%s\n",
			 stream_en, meas_htotal, prog_htotal, wedged ? " (DTG wedged)" : "");
	}

	/* Boot and resync catch most wedges, so the snapshot has to be here too or
	 * it would rarely fire.  Same guard_wedged edge the periodic check uses, so
	 * one wedge never prints two snapshots: when that check calls us with
	 * force_wedged it has already snapshotted and set the flag. */
	if (wedged && !data->guard_wedged) {
		data->guard_wedged = true;
		/* Counted separately from dtg_wedge_count: see that parameter.
		 * The periodic check sets guard_wedged before it calls us, so a
		 * wedge it found is never counted twice here. */
		dtg_boot_wedge_count++;
		hh983_guard_wedge_snapshot(data, meas_htotal, prog_htotal);
	}

	if (!wedged && !unreadable && stream_en == 1 && !data->guard_stream_cut)
		return;	/* healthy, nothing to do */

	if (stream_en != 0)
		hh983_deser_apb_write32(client, data->deser_addr,
					DES984_APB_MAIN_STREAM_EN, 0);

	if (wedged) {
		bool fixed = false;

		if (wedge_recovery == 1) {
			/* Two digital resets before the pulse, not one.
			 *
			 * The pulse is the last thing to try on a panel running
			 * wedge_recovery=1, because that setting exists for
			 * panels the pulse hurts: on the OTS-OLED a pulse has
			 * black-latched a healthy streaming pipeline by itself
			 * (bring-up event C), and on 2026-09-14 a wedge that was
			 * pulsed left the 984 healthy and the panel latched with
			 * TCON_INT asserted.  Falling back to it after a single
			 * failed reset would spend the one action known to do
			 * harm while a second, harmless one was still available:
			 * five digital resets on a healthy streaming OLED that
			 * same day left TCON_INT clear every time and the
			 * picture arriving.
			 */
			fixed = hh983_guard_digital_reset(data);
			if (!fixed) {
				dev_notice(&client->dev,
					   "DP guard restore: 984 digital reset did not clear the wedge, trying a second one\n");
				fixed = hh983_guard_digital_reset(data);
			}
			if (!fixed)
				dev_warn(&client->dev,
					 "DP guard restore: two 984 digital resets did not clear the wedge, falling back to a DTG pulse as the third attempt\n");
		}

		if (!fixed) {
			hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
					      DES984_DTG_P0_CTL, DES984_DTG_HOLD_RESET);
			hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
					      DES984_DTG_P1_CTL, DES984_DTG_HOLD_RESET);
			msleep(200);
			hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
					      DES984_DTG_P0_CTL, DES984_DTG_RELEASE);
			hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
					      DES984_DTG_P1_CTL, DES984_DTG_RELEASE);
		}
	}
	msleep(500);

	if (hh983_deser_apb_write32(client, data->deser_addr,
				    DES984_APB_MAIN_STREAM_EN, 1) == 0)
		data->guard_stream_cut = false;

	msleep(50);
	stream_en = hh983_deser_apb_read8(client, data->deser_addr,
					  DES984_APB_MAIN_STREAM_EN);
	if (stream_en != 1)
		dev_warn(&client->dev,
			 "DP guard restore: 984 main stream readback %d (expected 1)\n",
			 stream_en);
}

/* Mode 0 DP guard, second failure mode: the 984 DTG's measured line length
 * wanders off while the 983 stays synced and the main stream stays on.  The
 * VP-sync guard never sees this -- there is no video loss to trigger it -- and
 * the panel latches black about ten seconds later, recoverable only by a power
 * cycle.  Both black screens recorded on 2026-09-10 had this signature (once
 * with a measured H total of 5313 against a programmed 3440).
 *
 * Runs on every poll while video is up, and hands the recovery to the same
 * restore path a resync uses, so there is exactly one place that knows the safe
 * order.  Two consecutive bad polls plus the restore is about 3 s, inside the
 * panel's ~5 s tolerance for distorted timing.
 */
static void hh983_guard_check_dtg(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int meas = -1, prog = -1;

	if (!dtg_check || data->guard_stream_cut)
		return;

	if (hh983_read_htotals(data, &meas, &prog, NULL) < 0) {
		/* Only a real I2C failure gets here now -- a bus that has gone
		 * away is the VP-sync guard's problem, not this one.  A torn
		 * measurement is no longer an error: see hh983_read_meas15(). */
		data->guard_dtg_count = 0;
		return;
	}

	if (abs(meas - prog) <= dtg_tolerance) {
		data->guard_dtg_count = 0;
		data->guard_wedged = false;
		return;
	}

	/* One out-of-tolerance read is not evidence: confirm it with more samples
	 * before this poll counts against the debounce at all. */
	if (!hh983_dtg_confirmed_bad(data, meas, prog)) {
		dev_dbg(&client->dev,
			"DP guard: out-of-tolerance %d (programmed %d) not confirmed, torn read\n",
			meas, prog);
		data->guard_dtg_count = 0;
		return;
	}

	/* Out of tolerance.  A run of bad polls only counts as a wedge while the
	 * polls stay on the same side of the programmed value
	 * (hh983_wedge_consistent): one that does not starts a new run instead of
	 * completing the old one, so an artefact that alternates sides never
	 * reaches DP_GUARD_WEDGE_POLLS, while a real wedge -- which sits on one
	 * side however much it wanders -- still fires on the second poll.
	 */
	if (data->guard_dtg_count > 0 &&
	    !hh983_wedge_consistent(meas, data->guard_dtg_first, prog)) {
		dev_dbg(&client->dev,
			"DP guard: out-of-tolerance %d does not agree with %d (programmed %d), not a wedge\n",
			meas, data->guard_dtg_first, prog);
		data->guard_dtg_first = meas;
		data->guard_dtg_count = 1;
		return;
	}
	if (data->guard_dtg_count == 0)
		data->guard_dtg_first = meas;

	data->guard_dtg_count++;
	if (data->guard_dtg_count < DP_GUARD_WEDGE_POLLS)
		return;			/* one odd measurement is not a wedge */
	data->guard_dtg_count = 0;

	/* Before the holdoff, so a new wedge always gets its context even when the
	 * pulse itself is held off after a recent one. */
	if (!data->guard_wedged) {
		data->guard_wedged = true;
		hh983_guard_wedge_snapshot(data, meas, prog);
	}

	/* A link that is genuinely broken would otherwise loop the DTG pulse. */
	if (data->guard_wedge_armed &&
	    time_before(jiffies, data->guard_wedge_at +
				 msecs_to_jiffies(wedge_holdoff_s * 1000)))
		return;

	data->guard_wedge_at = jiffies;
	data->guard_wedge_armed = true;
	dtg_wedge_count++;

	if (!dtg_recover) {
		dev_notice(&client->dev,
			   "DP guard: DTG wedge detected (measured %d, programmed %d), NOT recovering (log-only)\n",
			   meas, prog);
		return;
	}

	dev_notice(&client->dev,
		   "DP guard: DTG wedge without video loss (measured %d, programmed %d), restoring\n",
		   meas, prog);
	hh983_guard_restore_stream(data, true);
}

/* Modes 1 and 2: the same DTG wedge mode 0 guards against, on the 988 path.
 *
 * Reproduced on a 988 with the owner watching, 2026-09-12: after a plain reboot
 * of the host the 988's measured input H total wanders (3730, 3862, 3946, 4377,
 * 4456 against a programmed 2028) while its measured H/V *active* stay correct
 * and the 983's DP input stays steady.  The panel is black for as long as that
 * lasts and it does not self-heal -- five minutes of sampling showed the
 * measurement drifting but never recovering.  A DTG pulse snapped it back and
 * the picture returned at that instant, twice.  Mode 1 never noticed, because
 * its monitor watches SINK video events and video is already back by the time
 * it probes.
 *
 * Two deliberate differences from mode 0's hh983_guard_check_dtg():
 *
 *   - It gates on the FPD-Link lock, not on VP sync.  The 983's VP free-runs
 *     its programmed timing when the DP input is absent, and the 988 measures
 *     that free-running timing correctly, so a wedge is both detectable and
 *     curable with no DP video at all (measured 5671 / 5872 / 10335 against a
 *     programmed 5628 in exactly that state).  Requiring VP sync would leave
 *     those unfixed.  While the 983 is instead stretching lines waiting for
 *     video the measurement is long for a reason a 988 pulse cannot fix; the
 *     holdoff is what stops a pulse storm there, as it does in mode 0.
 *
 *   - It pulses with the main stream left running.  Mode 0 cuts the 984 stream
 *     first because an eDP OLED latches black on distorted timing and a pulse
 *     on a healthy DTG has itself latched that panel.  On this 988/LCD path the
 *     pulse with the stream running restored the picture every time it was
 *     tried -- several times across 2026-09-11/12, twice with the owner
 *     watching -- and cutting the stream would add a visible blank that the
 *     panel does not need.  If a 988 path ever turns out to latch, this is the
 *     decision to revisit first.
 *
 * Register names below are the DES984_* DTG constants: the two parts share that
 * block, which hh983_read_htotals() already relies on for whatever deserializer
 * sits at deser_addr.
 */
static void hh983_des988_check_dtg(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int meas = -1, prog = -1;
	int sts0, nostream;

	if (!dtg_check)
		return;

	/* No lock means there is nothing to measure, and a measurement taken
	 * across a re-lock is meaningless rather than wrong. */
	sts0 = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_0);
	if (sts0 < 0 || (sts0 & 0x01) == 0) {
		data->guard_dtg_count = 0;
		return;
	}

	if (hh983_read_htotals(data, &meas, &prog, NULL) < 0) {
		/* A real I2C failure is a bus problem, not evidence of a wedge.
		 * A torn measurement is not a failure: see hh983_read_meas15(). */
		data->guard_dtg_count = 0;
		return;
	}

	/* A measured length of zero is not a wedge, it is "no measurement yet":
	 * the DTG reads 0 while it is still locking, which happens for a second
	 * or two after a digital reset or a module reload, and it also reads 0
	 * when there is no valid stream at all. A pulse cannot help either case
	 * -- the warm-re-init state that reads 0 needs the DP input back, not a
	 * DTG reset -- so skip rather than spend a pulse on it. Seen on the bench
	 * 2026-09-12: a modprobe straight after a mode-1 unload pulsed once for
	 * exactly this reason before the check was tightened. */
	if (meas <= 0) {
		data->guard_dtg_count = 0;
		return;
	}

	if (abs(meas - prog) <= dtg_tolerance) {
		data->guard_dtg_count = 0;
		data->guard_wedged = false;
		data->guard_nostream = 0;   /* the source is back, and not wedged */
		return;
	}

	/* Same confirmation mode 0 uses: one out-of-tolerance read is not
	 * evidence.  The 988 path is exposed to the same tearing -- the 3x-qvue
	 * profile programs an H total of 5628, four pixels below 0x1600 -- and
	 * the shared hh983_read_meas15() cannot remove it on its own.
	 * Code-reviewed, not bench-tested: no 988 rig was attached. */
	if (!hh983_dtg_confirmed_bad(data, meas, prog)) {
		dev_dbg(&client->dev,
			"DTG guard (mode %d): out-of-tolerance %d (programmed %d) not confirmed, torn read\n",
			data->mode, meas, prog);
		data->guard_dtg_count = 0;
		return;
	}

	data->guard_dtg_count++;
	if (data->guard_dtg_count < DP_GUARD_WEDGE_POLLS)
		return;			/* one odd measurement is not a wedge */
	data->guard_dtg_count = 0;

	data->guard_wedged = true;

	/* A link that is genuinely broken would otherwise loop the DTG pulse.
	 * The hold-off is armed only by a pulse that did not help (below). */
	if (data->guard_wedge_armed &&
	    time_before(jiffies, data->guard_wedge_at +
				 msecs_to_jiffies(wedge_holdoff_s * 1000)))
		return;

	data->guard_wedge_at = jiffies;
	data->guard_wedge_armed = true;
	dtg_wedge_count++;

	if (!dtg_recover) {
		dev_notice(&client->dev,
			   "DTG guard (mode %d): DTG wedge detected (measured %d, programmed %d), NOT recovering (log-only)\n",
			   data->mode, meas, prog);
		return;
	}

	/* With the source unplugged this repeats every few polls (below): log
	 * the first one only. */
	nostream = data->guard_nostream;
	if (!nostream)
		dev_notice(&client->dev,
			   "DTG guard (mode %d): DTG wedge without video loss (measured %d, programmed %d), pulsing DTG\n",
			   data->mode, meas, prog);

	hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
			      DES984_DTG_P0_CTL, DES984_DTG_HOLD_RESET);
	hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
			      DES984_DTG_P1_CTL, DES984_DTG_HOLD_RESET);
	msleep(200);
	hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
			      DES984_DTG_P0_CTL, DES984_DTG_RELEASE);
	hh983_deser_ind_write(client, data->deser_addr, DES984_IND_PAGE_DTG,
			      DES984_DTG_P1_CTL, DES984_DTG_RELEASE);
	msleep(300);

	/* Read back, but give the link a second chance first: when the wedge was
	 * caused by the video going away and coming back, the DTG is still
	 * re-locking 300 ms after the release and reads 0, which would log a
	 * "failed" recovery that in fact succeeded a moment later (seen on the
	 * bench 2026-09-12 after an HPD drop). One retry, then report whatever it
	 * says - including a genuine failure. */
	if (hh983_read_htotals(data, &meas, &prog, NULL) == 0 &&
	    (meas <= 0 || abs(meas - prog) > dtg_tolerance)) {
		msleep(700);
		(void)hh983_read_htotals(data, &meas, &prog, NULL);
	}

	/* The hold-off is for a pulse that did not help: a link that stays wedged
	 * must not loop the pulse. Two outcomes are not that, and leave the next
	 * wedge free to be pulsed at once (rig, 14.6", 2026-11-28, a DP source
	 * hot-plugged with the Pi running):
	 *
	 * - The pulse reads back 0: no stream to measure. The DP source was
	 *   unplugged and the "wedge" was the DTG running free (5551 against
	 *   2028 at the unplug). The real wedge comes when the source is plugged
	 *   back in (4504), and with the hold-off armed by the unplug it waited
	 *   out the rest of the 30 s with the panel on its test pattern. Should
	 *   the free-running value come back while the source is away, the pulse
	 *   repeats; it is harmless on a link without video, and logged once.
	 *
	 * - The pulse cured it (the measured length is back in tolerance). The
	 *   next wedge is a new event: the source unplugged and plugged again a
	 *   few seconds later waited 10 s for the hold-off of the pulse that had
	 *   cured the previous replug. A link that wedges again and again is
	 *   still bounded: DP_GUARD_CURED_MAX cured pulses per hold-off window,
	 *   then the hold-off applies. */
	if (meas <= 0) {
		data->guard_wedge_armed = false;
		if (data->guard_nostream++ == 0)
			dev_notice(&client->dev,
				   "DTG guard (mode %d): after pulse measured 0 (no DP stream), programmed %d; pulsing quietly until the source is back\n",
				   data->mode, prog);
		return;
	}
	data->guard_nostream = 0;

	if (abs(meas - prog) <= dtg_tolerance) {
		if (!data->guard_cured ||
		    time_after(jiffies, data->guard_cured_at +
					msecs_to_jiffies(wedge_holdoff_s * 1000))) {
			data->guard_cured = 0;
			data->guard_cured_at = jiffies;
		}
		if (++data->guard_cured <= DP_GUARD_CURED_MAX)
			data->guard_wedge_armed = false;
	}

	dev_notice(&client->dev,
		   "DTG guard (mode %d): after pulse measured %d, programmed %d%s\n",
		   data->mode, meas, prog, nostream ? " (DP source back)" : "");
}

/* Mode 2 poll: the wedge check and nothing else.  Mode 2 arms no interrupts and
 * has no SINK-event recovery to run, so this work function exists only so that
 * a mode-2 board is not left black by a wedge the way mode 1 was.
 */
static void hh983_des988_dtg_work_fn(struct work_struct *work)
{
	struct hh983_data *data = container_of(work, struct hh983_data,
					       link_work.work);

	if (!hh983_pat_guards_off(data))        /* no DTG pulse under a test pattern */
		hh983_des988_check_dtg(data);

	if (poll_interval_ms > 0)
		schedule_delayed_work(&data->link_work,
				      msecs_to_jiffies(poll_interval_ms));
}

/* poll_interval_ms sysfs write: the poll work only reschedules itself while
 * the interval is positive, so a 0 stops it for good.  Restart it here when
 * a positive value is written and the work is not pending.
 */
static int hh983_set_poll_interval(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);

	if (ret)
		return ret;
	if (poll_interval_ms > 0 && hh983_poll_owner &&
	    !delayed_work_pending(&hh983_poll_owner->link_work))
		schedule_delayed_work(&hh983_poll_owner->link_work,
				      msecs_to_jiffies(poll_interval_ms));
	return 0;
}

static bool hh983_dp_kick(struct hh983_data *data);

/* Mode 0 DP guard poll.  Tracks the 983 VP0 timing-generator sync bit:
 * lost for DP_GUARD_LOSS_POLLS -> cut the 984 stream (must happen within a
 * few seconds; the OTS-OLED panel tolerates ~5 s of distorted timing but
 * latches black at ~10 s), back for DP_GUARD_RESYNC_POLLS -> restore.
 * While the video is down on silicon that is not CS1.0, it also kicks the DP
 * RX (see dp_kick_max).
 */
static void hh983_dp_guard_work_fn(struct work_struct *work)
{
	struct hh983_data *data = container_of(work, struct hh983_data,
					       link_work.work);
	struct i2c_client *client = data->client;
	int vp_sts;
	bool synced;

	/* A test pattern is on (diag/pattern): no cut, restore, kick or DTG pulse under it. */
	if (hh983_pat_guards_off(data))
		goto resched;

	vp_sts = hh983_ind_read(client, SER_IND_PAGE_VP, SER_VP0_STS);
	if (vp_sts < 0)
		goto resched;
	synced = (vp_sts & 0x01) != 0;

	if (data->guard_video_up) {
		if (!synced) {
			data->down_count++;
			if (data->down_count >= DP_GUARD_LOSS_POLLS) {
				dev_notice(&client->dev,
					   "DP video lost (VP_STS=0x%02X), cutting 984 video stream\n",
					   vp_sts);
				hh983_guard_cut_stream(data);
				data->guard_video_up = false;
				data->guard_up_count = 0;
				data->guard_dtg_count = 0;
				data->guard_wedged = false;
			}
		} else {
			data->down_count = 0;
			/* Video is up and the stream is on: the only failure
			 * left to look for is the DTG wedging under us. */
			hh983_guard_check_dtg(data);
		}
	} else {
		/* Also re-arms the kicks once the video is back (it is called
		 * on the synced polls before the restore). */
		if (!data->dp_events && hh983_dp_kick(data)) {
			data->guard_up_count = 0;
			goto resched;
		}
		if (synced) {
			data->guard_up_count++;
			if (data->guard_up_count >= DP_GUARD_RESYNC_POLLS) {
				dev_notice(&client->dev,
					   "DP video back (VP_STS=0x%02X), restoring 984 video stream\n",
					   vp_sts);
				data->guard_wedged = false;
				hh983_guard_restore_stream(data, false);
				data->guard_video_up = true;
				data->down_count = 0;
				data->guard_dtg_count = 0;
				data->recovery_count++;
			}
		} else {
			data->guard_up_count = 0;
		}
	}

resched:
	if (poll_interval_ms > 0)
		schedule_delayed_work(&data->link_work,
				      msecs_to_jiffies(poll_interval_ms));
}

/* Reset the video link: GPIO toggle + digital reset + HPD toggle.
 * Reusable by both probe() and the link monitor work function.
 *
 * Modes 0 and 1 only: mode 2 starts no link monitor, so nothing calls this.
 * If that ever changes, note that the sequence below does a 983 digital reset
 * and an HPD toggle unconditionally, which a mode-2 board must not get for
 * free -- plan 4.3 describes the mode-2 variant (983 reset + HPD only, no 988
 * GPIO forcing) if phase 2 is ever needed.
 *
 * Sequence (both mode 0/984 and mode 1/988):
 *   1. Ensure I2C passthrough is up (so we can talk to deserializer)
 *   2. Deserializer GPIO4/GPIO6 LOW — hold display driver board in reset
 *   3. 983 digital reset — clear stale FPDLink TX + DP RX pipelines
 *   4. Deserializer GPIO4/GPIO6 restore — un-reset display driver board
 *   5. Re-enable I2C passthrough (safety measure)
 *   6. HPD toggle — force DP source to re-read EDID and re-train
 */
static void hh983_recover_link(struct hh983_data *data)
{
	struct i2c_client *client = data->client;

	dev_info(&client->dev, "Recovering video link (recovery #%d)...\n",
		 data->recovery_count + 1);

	if (data->mode == 1) {
		/* Ensure I2C passthrough works so we can reach the 988.
		 * FPDLink control channel stays up even when DP input is lost,
		 * so this write goes through even with a black display.
		 */
		hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
		msleep(10);

		/* Force GPIO4/GPIO6 LOW — resets display driver board.
		 * These pins drive LOCK0/LOCK_DUAL which are reset signals
		 * on the display driver board's internal circuitry.
		 */
		hh983_write_deser_reg(client, data->deser_addr,
				      DES988_GPIO4_PIN_CTL, DES988_GPIO_FORCED_LOW);
		hh983_write_deser_reg(client, data->deser_addr,
				      DES988_GPIO6_PIN_CTL, DES988_GPIO_FORCED_LOW);
	} else if (data->mode == 0) {
		/* Same GPIO reset sequence for 984 — registers and values
		 * are identical to 988 (GPIO4=0x19, GPIO6=0x1B, LOW=0xC0).
		 */
		hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
		msleep(10);

		hh983_write_deser_reg(client, data->deser_addr,
				      DES984_GPIO4_PIN_CTL, DES984_GPIO_FORCED_LOW);
		hh983_write_deser_reg(client, data->deser_addr,
				      DES984_GPIO6_PIN_CTL, DES984_GPIO_FORCED_LOW);
	}

	/* Digital reset: resets FPDLink TX + DP RX pipelines.
	 * Self-clearing bit, preserves register configuration.
	 * Display driver held in reset during this period (GPIOs still LOW).
	 */
	hh983_write_reg(client, SER_RESET_CTL, SER_DIGITAL_RESET_0);
	msleep(500);

	if (data->mode == 1) {
		/* Restore GPIOs to lock-indicator mode — un-resets display driver */
		hh983_write_deser_reg(client, data->deser_addr,
				      DES988_GPIO4_PIN_CTL, DES988_GPIO4_RX_LOCK);
		hh983_write_deser_reg(client, data->deser_addr,
				      DES988_GPIO6_PIN_CTL, DES988_GPIO6_COMBINED_LOCK);
		msleep(300);
	} else if (data->mode == 0) {
		hh983_write_deser_reg(client, data->deser_addr,
				      DES984_GPIO4_PIN_CTL, DES984_GPIO4_RX_LOCK);
		hh983_write_deser_reg(client, data->deser_addr,
				      DES984_GPIO6_PIN_CTL, DES984_GPIO6_COMBINED_LOCK);
		msleep(300);
	}

	/* Re-enable I2C passthrough as safety measure.
	 * Digital reset preserves regs, but re-enabling ensures clean state.
	 */
	hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
	usleep_range(1000, 2000);
	if (data->mode == 1) {
		hh983_write_deser_reg(client, data->deser_addr,
				      DES988_I2C_CONTROL, DES988_ENABLE_PASSTHROUGH);
		usleep_range(1000, 2000);
	} else if (data->mode == 0) {
		hh983_write_deser_reg(client, data->deser_addr,
				      DES984_GENERAL_CFG, DES984_ENABLE_PASSTHROUGH);
		usleep_range(1000, 2000);
	}

	/* HPD toggle: force DP source to re-read EDID and re-train */
	hh983_apb_write(client, APB_LINK_ENABLE, 0x00);
	msleep(200);
	hh983_apb_write(client, APB_LINK_ENABLE, 0x01);
	msleep(500);

	hh983_check_link_status(data);
	data->recovery_count++;
}

/* Clear pending DP RX events by reading the read-clear cause register. */
static void hh983_clear_dp_events(struct hh983_data *data)
{
	if (!data->dp_events)
		return;
	hh983_apb_read(data->client, APB_SINK_0_INT_CAUSE);
}

/* 988 register read that does not log: the FPD-Link check below expects
 * failures while the link is down and rate-limits its own message. */
static int hh983_read_deser_quiet(struct i2c_client *client, u8 deser_addr, u8 reg)
{
	struct i2c_msg msgs[2];
	u8 reg_buf = reg, val_buf = 0;
	int ret;

	msgs[0].addr = deser_addr; msgs[0].flags = 0;        msgs[0].len = 1; msgs[0].buf = &reg_buf;
	msgs[1].addr = deser_addr; msgs[1].flags = I2C_M_RD; msgs[1].len = 1; msgs[1].buf = &val_buf;
	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	return val_buf;
}

static void hh983_route_fpga(struct hh983_data *data);
static int hh983_route_tddi(struct hh983_data *data);

/* Re-train the FPD-Link to the 988 without touching the display board.
 * Returns true when the 988 answers with FPD4_LOCK set afterwards. */
static bool hh983_fpd_retrain(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int i, sts0 = -1;

	link_retrain_count++;
	dev_notice(&client->dev, "FPD-Link re-train #%d (attempt %d of this loss)\n",
		   link_retrain_count, data->fpd_attempts + 1);

	/* The 983 digital reset also resets the DP RX: the video stays empty
	 * until the DP source re-trains, and an HPD pulse (tried 0.2 to 4 s)
	 * does not make the rig's HDMI-to-DP converter do that (HW 2026-09-28).
	 * So the first attempt of a loss goes without it. */
	if (link_retrain_reset == 1 ||
	    (link_retrain_reset == 2 && data->fpd_attempts > 0)) {
		hh983_write_reg(client, SER_RESET_CTL, SER_DIGITAL_RESET_0);   /* self-clearing, keeps registers */
		msleep(100);
	}
	hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
	msleep(10);

	for (i = 0; i < 40; i++) {                                     /* up to 2 s for the 988 to lock */
		sts0 = hh983_read_deser_quiet(client, data->deser_addr, DES988_GP_STATUS_0);
		if (sts0 >= 0 && (sts0 & 0x01))
			break;
		msleep(50);
	}
	if (sts0 < 0 || !(sts0 & 0x01)) {
		dev_notice(&client->dev, "FPD-Link re-train: 988 not locked after 2 s (sts0=%d)\n", sts0);
		return false;
	}

	hh983_write_deser_reg(client, data->deser_addr, DES988_I2C_CONTROL, DES988_ENABLE_PASSTHROUGH);
	usleep_range(5000, 10000);
	hh983_route_tddi(data);
	hh983_route_fpga(data);

	/* The digital reset also resets the DP RX: the video stream to the
	 * 988 stays empty until the source re-trains (HW 2026-09-28: "FPD-Link
	 * locked but no video in stream" after a reset).  Toggle HPD, as
	 * hh983_recover_link() does, so the source re-reads EDID and re-trains
	 * -- without the display-board GPIO reset.  Then clear the SINK events
	 * this causes so the existing NO_VIDEO/VIDEO_DETECT path (which does
	 * pulse the display-board reset) does not fire on our own re-train. */
	if (link_retrain_hpd_ms > 0) {
		hh983_apb_write(client, APB_LINK_ENABLE, 0x00);
		msleep(min(link_retrain_hpd_ms, 10000));
		hh983_apb_write(client, APB_LINK_ENABLE, 0x01);
		msleep(500);
	}
	hh983_clear_dp_events(data);
	data->recovery_cooldown = 5;

	sts0 = hh983_read_deser_quiet(client, data->deser_addr, DES988_GP_STATUS_0);
	if (sts0 >= 0 && (sts0 & 0x01)) {
		link_retrain_ok_count++;
		dev_notice(&client->dev, "FPD-Link re-train OK (988 STS0=0x%02X), ok count %d\n",
			   sts0, link_retrain_ok_count);
		return true;
	}
	dev_notice(&client->dev, "FPD-Link re-train: 988 lost again right after routing (sts0=%d)\n", sts0);
	return false;
}

/* Mode 1 FPD-Link watchdog, run every poll.  Returns true while the link is
 * considered down (the caller then skips the 988 DTG check, whose reads would
 * only fail and flood the log). */
static bool hh983_fpd_link_check(struct hh983_data *data)
{
	static const int backoff_s[] = { 1, 2, 5, 10, 30, 60 };
	struct i2c_client *client = data->client;
	int sts0;

	if (force_retrain) {
		force_retrain = 0;
		dev_notice(&client->dev, "force_retrain requested\n");
		if (hh983_fpd_retrain(data)) {
			data->fpd_fail = 0;
			data->fpd_attempts = 0;
		}
		return data->fpd_fail > 0;
	}

	sts0 = hh983_read_deser_quiet(client, data->deser_addr, DES988_GP_STATUS_0);
	data->fpd_unreachable = sts0 < 0;
	if (sts0 >= 0 && (sts0 & 0x01)) {
		if (data->fpd_fail)
			dev_notice(&client->dev, "988 answers again after %d polls (%d re-train attempts)\n",
				   data->fpd_fail, data->fpd_attempts);
		data->fpd_fail = 0;
		data->fpd_attempts = 0;
		return false;
	}

	if (data->fpd_fail == 0) {
		link_lost_count++;
		if (sts0 < 0)
			dev_warn(&client->dev, "988 unreachable over the back channel (port-0 I2C block gone, class W, loss #%d); the FPD-Link and video are usually fine; a power cycle is needed\n",
				 link_lost_count);
		else
			dev_warn(&client->dev, "FPD-Link to the 988 lost (FPD4_LOCK clear, loss #%d)\n",
				 link_lost_count);
		data->fpd_attempts = 0;
		data->fpd_next_at = jiffies;
		data->fpd_log_at = jiffies + 30 * HZ;
	} else if (time_after_eq(jiffies, data->fpd_log_at)) {
		if (sts0 < 0)
			dev_warn(&client->dev, "988 still unreachable (%d polls, now every %d s; %d re-train attempts)\n",
				 data->fpd_fail, link_lost_poll_s > 0 ? link_lost_poll_s : poll_interval_ms / 1000,
				 data->fpd_attempts);
		else
			dev_warn(&client->dev, "FPD-Link to the 988 still down (%d polls, %d re-train attempts)\n",
				 data->fpd_fail, data->fpd_attempts);
		data->fpd_log_at = jiffies + 30 * HZ;
	}
	data->fpd_fail++;

	if (link_retrain_after > 0 && data->fpd_fail >= link_retrain_after &&
	    data->fpd_attempts < link_retrain_max &&
	    time_after_eq(jiffies, data->fpd_next_at)) {
		int b = data->fpd_attempts < (int)ARRAY_SIZE(backoff_s) ?
			backoff_s[data->fpd_attempts] : backoff_s[ARRAY_SIZE(backoff_s) - 1];

		if (hh983_fpd_retrain(data)) {
			data->fpd_fail = 0;
			data->fpd_attempts = 0;
			return false;
		}
		data->fpd_attempts++;
		data->fpd_next_at = jiffies + b * HZ;
		if (data->fpd_attempts >= link_retrain_max)
			dev_warn(&client->dev, "FPD-Link re-train: giving up after %d attempts; a power cycle is needed\n",
				 data->fpd_attempts);
	}
	return true;
}

/* The 0x1D legacy FPGA slave also exposes this page/register slave (new
 * bitstreams); only it is probed by default, see bus_recover. */
#define FPGA_NEW_SLAVE_ADDR	0x1E
/* A healthy port answers or NACKs in 3-20 ms through the back channel; a
 * wedged one fails after the 983's ~500 ms timeout. */
#define BUS_PROBE_SLOW_MS	250

enum hh983_probe { PROBE_ACK, PROBE_NACK, PROBE_TIMEOUT };

/* One combined read of the FPGA's VERSION register (offset 0x00, read-only,
 * latches nothing): [0x00] on the page/register slave, [00 00 00 00] on the
 * legacy one, then one byte.  Timed with the adapter locked, so the time is
 * this transaction's alone. */
static enum hh983_probe hh983_bus_probe(struct hh983_data *data, u8 addr, bool new_slave)
{
	struct i2c_client *client = data->client;
	struct i2c_adapter *adap = client->adapter;
	u8 ptr[4] = { 0, 0, 0, 0 }, val = 0;
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0, .len = new_slave ? 1 : 4, .buf = ptr },
		{ .addr = addr, .flags = I2C_M_RD, .len = 1, .buf = &val },
	};
	ktime_t t0;
	s64 ms;
	int ret;

	i2c_lock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
	t0 = ktime_get();
	ret = __i2c_transfer(adap, msgs, 2);
	ms = ktime_ms_delta(ktime_get(), t0);
	i2c_unlock_bus(adap, I2C_LOCK_ROOT_ADAPTER);

	bus_probe_count++;
	if (ret == 2) {
		dev_dbg(&client->dev, "bus probe 0x%02x: 0x%02x in %lld ms\n", addr, val, ms);
		return PROBE_ACK;
	}
	if (ret == -ETIMEDOUT || ms >= BUS_PROBE_SLOW_MS) {
		bus_probe_timeout_count++;
		dev_dbg(&client->dev, "bus probe 0x%02x: %d after %lld ms (timeout)\n", addr, ret, ms);
		return PROBE_TIMEOUT;
	}
	dev_dbg(&client->dev, "bus probe 0x%02x: %d in %lld ms (NACK)\n", addr, ret, ms);
	return PROBE_NACK;
}

/* Which slave to probe, decided on the first probe that is not a timeout:
 * the page/register slave if it answers, else the legacy one, else none (no
 * FPGA on this board's port 0, or a board without one: the check stops). */
static enum hh983_probe hh983_bus_probe_fpga(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	enum hh983_probe r;

	if (data->bus_addr)
		return hh983_bus_probe(data, data->bus_addr, data->bus_new_slave);

	if (fpga_addr == 0x1D) {
		r = hh983_bus_probe(data, FPGA_NEW_SLAVE_ADDR, true);
		if (r != PROBE_NACK) {
			if (r == PROBE_ACK) {
				data->bus_addr = FPGA_NEW_SLAVE_ADDR;
				data->bus_new_slave = true;
				dev_info(&client->dev, "988 port-0 bus check: probing the FPGA at 0x%02x every %d polls\n",
					 data->bus_addr, bus_check_interval);
			}
			return r;
		}
	}
	r = hh983_bus_probe(data, fpga_addr, false);
	if (r == PROBE_ACK) {
		data->bus_addr = fpga_addr;
		data->bus_new_slave = false;
		dev_info(&client->dev, "988 port-0 bus check: probing the FPGA at 0x%02x (legacy slave) every %d polls\n",
			 data->bus_addr, bus_check_interval);
	} else if (r == PROBE_NACK) {
		data->bus_off = true;
		dev_info(&client->dev, "988 port-0 bus check: no FPGA answers at 0x%02x; check off\n", fpga_addr);
	}
	return r;
}

/* The panel FPGA's TP status (page-0 0x23 on its page/register slave; bit 0 =
 * external video present), or -1. */
static int hh983_fpga_tp_status(struct hh983_data *data)
{
	u8 reg = 0x23, val = 0;
	struct i2c_msg msgs[2] = {
		{ .addr = data->bus_addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = data->bus_addr, .flags = I2C_M_RD, .len = 1, .buf = &val },
	};

	return i2c_transfer(data->client->adapter, msgs, 2) == 2 ? val : -1;
}

/* Digital reset of the 988 for a wedged port-0 bus.  Returns true when the
 * FPGA answers afterwards. */
static bool hh983_bus_reset(struct hh983_data *data, const char *why)
{
	struct i2c_client *client = data->client;
	int i, tp_pre, tp, sts0 = -1;

	bus_reset_count++;
	dev_warn(&client->dev, "%s; digital reset of the 988 (#%d)\n", why, bus_reset_count);

	tp_pre = data->bus_new_slave ? hh983_fpga_tp_status(data) : -1;
	hh983_write_deser_reg(client, data->deser_addr, DES988_RESET_CTL, DES988_DIGITAL_RESET);
	msleep(200);
	/* Relock: FPD4_LOCK within 2 s (the video bit is checked below) */
	for (i = 0; i < 40; i++) {
		sts0 = hh983_read_deser_quiet(client, data->deser_addr, DES988_GP_STATUS_0);
		if (sts0 >= 0 && (sts0 & 0x01))
			break;
		msleep(50);
	}
	if (sts0 < 0 || !(sts0 & 0x01))
		dev_notice(&client->dev, "988 not locked 2 s after its reset (sts0=%d)\n", sts0);

	/* The reset keeps the registers (pass-through measured 0xD9 after it);
	 * written again as the re-train does, as a safety */
	hh983_write_deser_reg(client, data->deser_addr, DES988_I2C_CONTROL, DES988_ENABLE_PASSTHROUGH);
	data->recovery_cooldown = 3;                     /* the DTG guard does not read across the relock */
	msleep(500);

	/* The panel FPGA's own view of the video (TP status bit 0, external
	 * video present): it stayed set through every reset on rig 1, but if a
	 * reset ever costs the picture the log should say so */
	tp = data->bus_new_slave ? hh983_fpga_tp_status(data) : -1;
	if (tp >= 0 && !(tp & 0x01) && (tp_pre < 0 || (tp_pre & 0x01)))
		dev_warn(&client->dev, "the panel FPGA sees no video after the 988 reset (TP status 0x%02x); the panel shows its test pattern\n",
			 tp);

	if (data->bus_off || hh983_bus_probe_fpga(data) == PROBE_ACK) {
		bus_reset_ok_count++;
		dev_notice(&client->dev, "988 port-0 bus recovered (988 STS0=0x%02x), ok count %d\n",
			   sts0 & 0xff, bus_reset_ok_count);
		return true;
	}
	return false;
}

/* The bus check, run from the poll only when the 988 answered in it. */
static void hh983_bus_check(struct hh983_data *data)
{
	static const int backoff_s[] = { 1, 2, 5, 10, 30, 60 };
	struct i2c_client *client = data->client;
	enum hh983_probe r;
	char why[128];

	if (force_bus_reset) {
		force_bus_reset = 0;
		if (hh983_bus_reset(data, "force_bus_reset requested")) {
			data->bus_suspect = 0;
			data->bus_resets = 0;
			data->bus_gave_up = false;
		}
		return;
	}
	if (!bus_recover || data->bus_off || fpga_addr <= 0 || fpga_addr > 0x7F)
		return;
	if (++data->bus_polls < max(bus_check_interval, 1))
		return;
	data->bus_polls = 0;

	r = hh983_bus_probe_fpga(data);
	if (r != PROBE_TIMEOUT) {
		if (data->bus_suspect >= bus_wedge_polls || data->bus_gave_up)
			dev_notice(&client->dev, "988 port-0 bus: the FPGA answers again (%d resets in this wedge)\n",
				   data->bus_resets);
		data->bus_suspect = 0;
		data->bus_resets = 0;
		data->bus_gave_up = false;
		return;
	}

	if (++data->bus_suspect < max(bus_wedge_polls, 1) || data->bus_gave_up)
		return;
	if (data->bus_suspect == max(bus_wedge_polls, 1)) {
		bus_wedge_count++;
		data->bus_resets = 0;
		data->bus_next_at = jiffies;
	}
	if (!time_after_eq(jiffies, data->bus_next_at))
		return;

	snprintf(why, sizeof(why),
		 "988 port-0 I2C bus wedged (FPGA 0x%02x unreachable for %d polls, 988 answers)",
		 data->bus_addr ? data->bus_addr : fpga_addr, data->bus_suspect);
	if (hh983_bus_reset(data, why)) {
		data->bus_suspect = 0;
		data->bus_resets = 0;
		return;
	}
	data->bus_next_at = jiffies + backoff_s[min_t(int, data->bus_resets, ARRAY_SIZE(backoff_s) - 1)] * HZ;
	if (++data->bus_resets >= max(bus_reset_max, 1)) {
		data->bus_gave_up = true;
		dev_warn(&client->dev, "988 port-0 bus stays wedged after %d resets; power cycle needed\n",
			 data->bus_resets);
	}
}

/* Periodic link status monitor — detects DP input video loss/return
 * and triggers automatic video recovery.
 *
 * Detection method: APB_SINK_0_INT_CAUSE (0x194) — fires on video events
 * (NO_VIDEO, VIDEO_DETECT, VIDEO_MODE_CHANGE). This is the only register
 * empirically confirmed to change when the DP input is interrupted.
 *
 * Registers that do NOT work for detection:
 *   - GENERAL_STS (0x0C): reflects FPDLink back-channel, not DP input
 *   - APB_PHY_STATUS (0x208): latched, never clears on input loss
 *   - APB_INTERRUPT_CAUSE (0x188): stuck at 0xFFFF, mask (0x180) not writable
 *
 * Fallback: blind recovery after 10+ poll cycles with no events.
 */
/* 983_manager status slave (0x67): 16-bit register address, n data bytes. */
static int hh983_rh850_read(struct i2c_client *client, u16 reg, u8 *val, u16 n)
{
	u8 adr[2] = { reg >> 8, reg & 0xFF };
	struct i2c_msg msgs[2] = {
		{ .addr = RH850_ADDR, .flags = 0, .len = 2, .buf = adr },
		{ .addr = RH850_ADDR, .flags = I2C_M_RD, .len = n, .buf = val },
	};

	return i2c_transfer(client->adapter, msgs, 2) == 2 ? 0 : -EIO;
}

/* True when the RH850 says it owns DP HPD -- see dp_kick_skipped. */
static bool hh983_rh850_owns_hpd(struct i2c_client *client)
{
	u8 v;

	if (hh983_rh850_read(client, RH850_REG_CAPS, &v, 1) < 0)
		return false;
	return (v & RH850_CAPS_VALID_MASK) == RH850_CAPS_VALID &&
	       (v & RH850_CAPS_OWNS_DP_HPD);
}

/* Not CS1.0: kick a DP RX that brings no video -- see dp_kick_max.
 * Returns true when it kicked. */
static bool hh983_dp_kick(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int vp_sts, phy;

	vp_sts = hh983_ind_read(client, SER_IND_PAGE_VP, SER_VP0_STS);
	if (vp_sts < 0)
		return false;

	if (vp_sts & 0x01) {
		if (data->dp_kick_held_off)
			dev_info(&client->dev, "DP video up (VP_STS=0x%02X), no kick made (the RH850 owns DP HPD)\n",
				 vp_sts);
		else if (data->dp_kicks)
			dev_info(&client->dev, "DP video up (VP_STS=0x%02X) after %d kick(s)\n",
				 vp_sts, data->dp_kicks);
		data->dp_nolock = 0;
		data->dp_kicks = 0;
		data->dp_kick_held_off = false;
		return false;
	}

	if (++data->dp_nolock < DP_KICK_POLLS || data->dp_kicks >= dp_kick_max)
		return false;

	if (hh983_rh850_owns_hpd(client)) {
		/* Count it as spent so this episode asks once, re-armed by video. */
		data->dp_nolock = 0;
		data->dp_kicks = dp_kick_max;
		data->dp_kick_held_off = true;
		dp_kick_skipped++;
		dev_notice(&client->dev,
			   "No DP video for %d polls (VP_STS=0x%02X), but the RH850 owns DP HPD (EDID slot profile): no kick\n",
			   DP_KICK_POLLS, vp_sts);
		return false;
	}

	phy = hh983_apb_read(client, APB_PHY_STATUS);
	data->dp_nolock = 0;
	data->dp_kicks++;
	dp_kick_count++;
	dev_notice(&client->dev,
		   "No DP video for %d polls (VP_STS=0x%02X, PHY=0x%02X), kicking the DP RX (%d of %d)\n",
		   DP_KICK_POLLS, vp_sts, phy < 0 ? 0 : phy, data->dp_kicks, dp_kick_max);

	/* Digital reset (self-clearing, registers preserved), then a long HPD
	 * low so the source sees an unplug and trains again. */
	hh983_write_reg(client, SER_RESET_CTL, SER_DIGITAL_RESET_0);
	msleep(500);
	hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
	usleep_range(1000, 2000);
	hh983_apb_write(client, APB_LINK_ENABLE, 0x00);
	msleep(clamp(dp_kick_hpd_ms, 0, 10000));
	hh983_apb_write(client, APB_LINK_ENABLE, 0x01);

	data->recovery_cooldown = 3;
	return true;
}

static void hh983_link_work_fn(struct work_struct *work)
{
	struct hh983_data *data = container_of(work, struct hh983_data,
					       link_work.work);
	struct i2c_client *client = data->client;
	int sink_cause;

	/* Skip polling during post-recovery cooldown */
	if (data->recovery_cooldown > 0) {
		data->recovery_cooldown--;
		goto resched;
	}

	/* A video event came while a test pattern was on: the recovery it asked for, now. */
	if (data->pat_missed_video && !hh983_pat_guards_off(data)) {
		data->pat_missed_video = false;
		dev_notice(&client->dev,
			   "Test pattern over: running the recovery a video event asked for during it\n");
		hh983_recover_link(data);
		data->link_up = true;
		data->down_count = 0;
		data->recovery_cooldown = 5;
		goto resched;
	}

	/* Not CS1.0: 0x194 is not the sink cause register there (dp_events);
	 * link_up stays true, so the blind recovery below never fires either.
	 * What that silicon does need is a kick when the DP RX never trains. */
	if (!data->dp_events) {
		if (!hh983_pat_guards_off(data) && hh983_dp_kick(data))
			goto resched;
		goto checks;
	}

	/* Read SINK_0_INTERRUPT_CAUSE — read-clear register.
	 * Any non-zero value means a video event occurred.
	 */
	sink_cause = hh983_apb_read(client, APB_SINK_0_INT_CAUSE);
	if (sink_cause < 0)
		goto resched;

	if (sink_cause) {
		dev_info(&client->dev,
			 "Video event: SINK_INT=0x%02X [%s%s%s]\n",
			 sink_cause,
			 (sink_cause & 0x04) ? "NO_VIDEO " : "",
			 (sink_cause & 0x02) ? "VIDEO_DETECT " : "",
			 (sink_cause & 0x01) ? "MODE_CHANGE " : "");

		/* A test pattern is on: no recovery now (it would reset the 983 and pulse the
		 * display board under the pattern); one runs after the pattern if video came. */
		if (hh983_pat_guards_off(data)) {
			if (sink_cause & 0x04)
				data->link_up = false;
			if (sink_cause & 0x03) {
				data->link_up = true;
				data->pat_missed_video = true;
			}
			data->down_count = 0;
			dev_notice(&client->dev, "Test pattern on: no recovery now%s\n",
				   data->pat_missed_video ? ", one after the pattern" : "");
			goto checks;
		}

		if (sink_cause & 0x04) {
			/* NO_VIDEO: DP source stopped sending video */
			data->link_up = false;
			data->down_count = 0;
		}

		if ((sink_cause & 0x02) || (sink_cause & 0x01)) {
			/* VIDEO_DETECT or MODE_CHANGE: video (re)appeared.
			 * The 983 saw new video but the pipeline may be stale
			 * from the interruption — recovery re-trains everything.
			 */
			dev_notice(&client->dev,
				   "Video detected, triggering recovery\n");
			hh983_recover_link(data);
			data->link_up = true;
			data->down_count = 0;
			data->recovery_cooldown = 5;
			goto resched;
		}

		/* Upper bits (0xF0 seen empirically) may indicate
		 * undocumented video events — treat as recovery trigger
		 * if we're currently down or if no specific bit matched.
		 */
		if (!data->link_up || !(sink_cause & 0x07)) {
			dev_notice(&client->dev,
				   "Video event (0x%02X) while %s, recovering\n",
				   sink_cause,
				   data->link_up ? "up" : "down");
			hh983_recover_link(data);
			data->link_up = true;
			data->down_count = 0;
			data->recovery_cooldown = 5;
			goto resched;
		}
	}

	/* Blind recovery fallback: if link has been down for 10+ polls
	 * with no SINK events, try recovery anyway. Harmless if cable
	 * is still out (no source to train with).
	 */
	if (!data->link_up && !hh983_pat_guards_off(data)) {
		data->down_count++;
		if (data->down_count >= 10) {
			dev_notice(&client->dev,
				   "Link down for %ds, blind recovery\n",
				   data->down_count * poll_interval_ms / 1000);
			hh983_recover_link(data);
			data->down_count = 0;
			data->recovery_cooldown = 5;
		}
	}

checks:
	/* Video is up and no recovery is settling: the failure left to look for
	 * is the 988 DTG wedging under us, which this monitor is blind to
	 * because it watches SINK video events and a wedge produces none. */
	if (hh983_fpd_link_check(data)) {
		hh983_pat_link_lost(data);      /* a test pattern on it has ended */
		goto resched;                   /* FPD-Link down: nothing behind the 988 is reachable */
	}
	hh983_pat_link_back(data);              /* an off sequence owed since a link loss */

	/* The 988 answered: is the bus behind it alive? */
	hh983_bus_check(data);

	if (data->link_up && data->recovery_cooldown == 0 && !hh983_pat_guards_off(data))
		hh983_des988_check_dtg(data);

resched:
	if (poll_interval_ms > 0) {
		unsigned int ms = poll_interval_ms;

		/* Fault A: every poll of an unreachable 988 blocks the back
		 * channel ~500 ms; poll it rarely until it answers again */
		if (data->fpd_unreachable && link_lost_poll_s > 0)
			ms = max_t(unsigned int, ms, link_lost_poll_s * 1000);
		schedule_delayed_work(&data->link_work, msecs_to_jiffies(ms));
	}
}

/* Program one of the 983's remote-target slots.
 *
 * TARGET_ALIAS is what claims a host address, so it is cleared first and
 * written last: that way the slot is never live with a stale ID or DEST, and
 * a caller that is re-pointing an existing route cannot leave a window where
 * host transactions go somewhere unintended.
 */
static int hh983_set_target(struct i2c_client *client, u8 id_reg, u8 alias_reg,
			    u8 dest_reg, u8 remote_addr, u8 host_addr, u8 dest)
{
	int ret;

	ret = hh983_write_reg(client, alias_reg, 0x00);
	if (ret < 0)
		return ret;
	ret = hh983_write_reg(client, id_reg, MAKE_TARGET_ID(remote_addr));
	if (ret < 0)
		return ret;
	ret = hh983_write_reg(client, dest_reg, dest);
	if (ret < 0)
		return ret;
	return hh983_write_reg(client, alias_reg, MAKE_TARGET_ID(host_addr));
}

/* Does a 7-bit address answer on the host bus?
 *
 * One 1-byte read and nothing else -- no register pointer write, so it cannot
 * disturb the state of whatever answers.  i2c_transfer() goes to the adapter
 * directly, so it works whether or not a driver has claimed the address.
 */
static bool hh983_addr_acks(struct i2c_client *client, u8 addr)
{
	u8 buf = 0;
	struct i2c_msg msg = {
		.addr = addr,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = &buf,
	};

	return i2c_transfer(client->adapter, &msg, 1) == 1;
}

/* Point the touch route at the deserializer I2C port the TDDI is actually on.
 *
 * Returns the port in use.  data->tddi_found records whether the TDDI answered
 * there; when it did not, the route is left on Port 1, which is what this
 * driver always did, so a board that is merely slow to release its touch
 * controller behaves exactly as before rather than being routed somewhere new.
 *
 * See the tddi_port module parameter for why this is probed and not assumed.
 */
static int hh983_route_tddi(struct hh983_data *data)
{
	static const u8 dest_of_port[2] = { TARGET_DEST_PORT0, TARGET_DEST_PORT1 };
	static const int probe_order[2] = { 1, 0 };	/* Port 1 first: see above */
	struct i2c_client *client = data->client;
	int port = -1;
	int i, ret;

	if (tddi_port == 0 || tddi_port == 1) {
		port = tddi_port;
	} else {
		for (i = 0; i < ARRAY_SIZE(probe_order); i++) {
			ret = hh983_set_target(client, SER_TARGET_ID0,
					       SER_TARGET_ALIAS0, SER_TARGET_DEST0,
					       TDDI_ADDR_1, TDDI_ADDR_1,
					       dest_of_port[probe_order[i]]);
			if (ret < 0)
				return ret;
			usleep_range(2000, 4000);

			if (hh983_addr_acks(client, TDDI_ADDR_1)) {
				port = probe_order[i];
				break;
			}
			dev_dbg(&client->dev,
				"TDDI 0x%02X did not answer on deserializer I2C Port %d\n",
				TDDI_ADDR_1, probe_order[i]);
		}
	}

	data->tddi_found = (port >= 0);
	if (port < 0)
		port = 1;

	/* Slot 0: the TDDI itself, host 0x48 -> remote 0x48 on the chosen port. */
	ret = hh983_set_target(client, SER_TARGET_ID0, SER_TARGET_ALIAS0,
			       SER_TARGET_DEST0, TDDI_ADDR_1, TDDI_ADDR_1,
			       dest_of_port[port]);
	if (ret < 0)
		return ret;

	/* Slot 1: the TDDI's second address, same port.  Neither 12.3" board
	 * answers on it and the himax driver only ever uses 0x48, so this is
	 * kept for boards that do rather than because anything here needs it.
	 */
	ret = hh983_set_target(client, SER_TARGET_ID1, SER_TARGET_ALIAS1,
			       SER_TARGET_DEST1, TDDI_ADDR_2, TDDI_ADDR_2,
			       dest_of_port[port]);
	if (ret < 0)
		return ret;

	data->tddi_port_used = port;

	if (data->tddi_found)
		dev_info(&client->dev,
			 "TDDI 0x%02X found on deserializer I2C Port %d (%s); host 0x%02X/0x%02X routed there\n",
			 TDDI_ADDR_1, port,
			 (tddi_port < 0) ? "probed" : "forced by tddi_port",
			 TDDI_ADDR_1, TDDI_ADDR_2);
	else
		dev_warn(&client->dev,
			 "TDDI 0x%02X answered on neither deserializer I2C port; routing host 0x%02X to Port 1 as before. Touch will not work until the panel releases it\n",
			 TDDI_ADDR_1, TDDI_ADDR_1);

	return port;
}

/* Expose the panel's local-dimming FPGA to the host if it is not already
 * reachable: its legacy slave (fpga_addr) via target slot 2, its page/register
 * slave (fpga_new_addr) via slot 3.  See those parameters for why this is
 * needed and why these slots.
 *
 * Costs nothing on a board whose FPGA is on the deserializer's I2C Port 0:
 * plain pass-through already reaches it, the probe says so, and the slot is
 * left disarmed exactly as this driver has always left it.
 */
static void hh983_route_one(struct hh983_data *data, int addr, int slot,
			    u8 id_reg, u8 alias_reg, u8 dest_reg)
{
	struct i2c_client *client = data->client;

	if (addr <= 0 || addr > 0x7F)
		return;

	/* Clear the slot before probing, so a stale alias from a previous boot
	 * cannot make an unreachable FPGA look reachable.  A host reboot resets
	 * neither the 983 nor the deserializer.
	 */
	hh983_write_reg(client, alias_reg, 0x00);
	usleep_range(2000, 4000);

	if (hh983_addr_acks(client, addr)) {
		dev_info(&client->dev,
			 "FPGA 0x%02x reachable by pass-through (deserializer I2C Port 0); no target slot used\n",
			 addr);
		return;
	}

	if (hh983_set_target(client, id_reg, alias_reg, dest_reg, addr, addr,
			     TARGET_DEST_PORT1) < 0) {
		dev_warn(&client->dev, "Failed to program target slot %d for FPGA 0x%02x\n",
			 slot, addr);
		return;
	}
	usleep_range(2000, 4000);

	if (hh983_addr_acks(client, addr)) {
		dev_info(&client->dev,
			 "FPGA 0x%02x routed via target slot %d to deserializer I2C Port 1\n",
			 addr, slot);
		return;
	}

	/* Not on either port.  Leave the slot disarmed rather than claiming a
	 * host address that answers nothing -- an armed alias intercepts the
	 * address, which is what made the TDDI's wrong port worse than no
	 * routing at all.
	 */
	hh983_write_reg(client, alias_reg, 0x00);
	dev_info(&client->dev,
		 "No FPGA at 0x%02x on either deserializer I2C port; slot %d left disarmed\n",
		 addr, slot);
}

static void hh983_route_fpga(struct hh983_data *data)
{
	hh983_route_one(data, fpga_addr, 2,
			SER_TARGET_ID2, SER_TARGET_ALIAS2, SER_TARGET_DEST2);
	hh983_route_one(data, fpga_new_addr, 3,
			SER_TARGET_ID3, SER_TARGET_ALIAS3, SER_TARGET_DEST3);
}

/* Configure REM_INTB on serializer (common to both modes) */
static int hh983_configure_rem_intb(struct i2c_client *client, int port, int mode)
{
	int ret, readback;
	u8 gpio4_val = (port == 0) ? SER_GPIO4_PORT0_REM_INT : SER_GPIO4_PORT1_REM_INT;
	u8 int_val = (mode == 0) ? SER_ENABLE_GLOBAL_INT_NO_DP : SER_ENABLE_GLOBAL_INT;

	dev_info(&client->dev, "Configuring REM_INTB for Port %d (GPIO4=0x%02X, INT_CTL=0x%02X)\n",
		 port, gpio4_val, int_val);

	/* Enable REM_INT in interrupt control */
	ret = hh983_write_reg(client, SER_INTERRUPT_CTRL, SER_ENABLE_REM_INT);
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	/* Configure GPIO4 for REM_INT forwarding */
	dev_info(&client->dev, "Writing GPIO4_CONFIG (0x%02X) = 0x%02X\n", SER_GPIO4_CONFIG, gpio4_val);
	ret = hh983_write_reg(client, SER_GPIO4_CONFIG, gpio4_val);
	if (ret < 0)
		return ret;
	usleep_range(1000, 2000);

	/* Verify write */
	readback = hh983_read_reg(client, SER_GPIO4_CONFIG);
	if (readback != gpio4_val)
		dev_warn(&client->dev, "GPIO4_CONFIG readback mismatch: wrote 0x%02X, read 0x%02X\n",
			 gpio4_val, readback);
	else
		dev_info(&client->dev, "GPIO4_CONFIG verified: 0x%02X\n", readback);

	/* Enable global INTB — mode 0 (984) omits IE_DP_RX0 to keep
	 * DP video interrupts off the shared INTB/GPIO4 line, avoiding
	 * interference with touch REM_INTB.  The link monitor polls
	 * APB_SINK_0_INT_CAUSE directly so INTB is not needed for DP.
	 */
	ret = hh983_write_reg(client, SER_INTERRUPT_CTL, int_val);
	if (ret < 0)
		return ret;

	return 0;
}

/* Mode 0: 983 + 984 configuration */
static int hh983_init_mode_984(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int ret;

	dev_info(&client->dev, "Initializing Mode 0: 983 + 984\n");

	/* Enable I2C passthrough on serializer */
	ret = hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
	if (ret < 0)
		return ret;
	msleep(10);

	/* Configure REM_INTB for Port 0 (no DP RX interrupt for 984) */
	ret = hh983_configure_rem_intb(client, 0, 0);
	if (ret < 0)
		return ret;

	/* Enable INTB on 984 deserializer.
	 * Clear first to reset any latched interrupt from a previous session.
	 */
	hh983_write_deser_reg(client, data->deser_addr, DES984_INTB_ENABLE, 0x00);
	usleep_range(2000, 3000);

	ret = hh983_write_deser_reg(client, data->deser_addr, DES984_INTB_ENABLE, DES984_INTB_VALUE);
	if (ret < 0) {
		dev_err(&client->dev, "Failed to configure 984 INTB\n");
		return ret;
	}

	if (ots_touch) {
		/* Route HX8530 (phys 0x49 on 984 I2C Port 1) to host 0x48.
		 * TARGET_ID  = physical remote address, TARGET_ALIAS = host address,
		 * TARGET_DEST = 0x20 (deserializer I2C Port 1).  Pass-through for the
		 * other devices (0x2c/0x50/0x66/0x70 on Port 0) stays as set above.
		 */
		ret = hh983_write_reg(client, SER_TARGET_ID0,
				      MAKE_TARGET_ID(OTS_TOUCH_PHYS_ADDR));
		if (ret < 0)
			return ret;
		ret = hh983_write_reg(client, SER_TARGET_ALIAS0,
				      MAKE_TARGET_ID(OTS_TOUCH_HOST_ADDR));
		if (ret < 0)
			return ret;
		ret = hh983_write_reg(client, SER_TARGET_DEST0, TARGET_DEST_PORT1);
		if (ret < 0)
			return ret;
		dev_info(&client->dev,
			 "OTS touch routed: host 0x%02x -> 984 Port 1 phys 0x%02x\n",
			 OTS_TOUCH_HOST_ADDR, OTS_TOUCH_PHYS_ADDR);

		/* Raise the 984's local I2C bus to the 400 kHz Himax specify for
		 * the HX8530.  Only under ots_touch, so the other mode 0 board
		 * (15.6-2k5) is left at the 984's 100 kHz reset value.
		 *
		 * 12.3-nq1 used to be named here as a board with no touch on the
		 * deserializer.  That was wrong: it has an HX83192A TDDI at 0x48
		 * on its deserializer's I2C Port 0, and it runs mode 1 (988), not
		 * mode 0.  Measured 2026-09-20 -- see hh983_route_tddi().
		 */
		ret = hh983_write_deser_reg(client, data->deser_addr,
					    DES984_SCL_HIGH_TIME, ots_scl_high);
		if (ret < 0)
			return ret;
		ret = hh983_write_deser_reg(client, data->deser_addr,
					    DES984_SCL_LOW_TIME, ots_scl_low);
		if (ret < 0)
			return ret;
		dev_info(&client->dev,
			 "OTS touch bus: 984 SCL high=0x%02x low=0x%02x (~%u kHz)\n",
			 ots_scl_high, ots_scl_low,
			 10000000U / (381U * (ots_scl_high + ots_scl_low + 10U)));
	}

	/* Put the DTG's configuration on record once, so the snapshots of any
	 * later wedge can be read against the setup it happened under.
	 * DTG_CTL bit[1:0] selects where the timing generator gets its numbers
	 * (3 = measured input plus main-link HACTIVE, the default here), and
	 * DTG_RESET_CTL bit 2 is reset-on-lock, which is one of the two suspects
	 * for the spontaneous wedge. */
	{
		int dtg_ctl = hh983_deser_ind_read(client, data->deser_addr,
						   DES984_IND_PAGE_DTG, DES984_DTG_CTL);
		int dtg_rst = hh983_deser_ind_read(client, data->deser_addr,
						   DES984_IND_PAGE_DTG, DES984_DTG_P0_CTL);

		dev_info(&client->dev,
			 "984 DTG config at probe: DTG_CTL=0x%02X DTG_RESET_CTL=0x%02X\n",
			 dtg_ctl, dtg_rst);
	}

	dev_info(&client->dev, "Mode 0 (983+984) initialization complete\n");
	return 0;
}

/* Mode 1: 983 + 988 configuration */
static int hh983_init_mode_988(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int ret;

	dev_info(&client->dev, "Initializing Mode 1: 983 + 988 (TDDI passthrough)\n");

	/* Step 1: Enable I2C passthrough on serializer */
	ret = hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
	if (ret < 0)
		return ret;
	msleep(10);

	/* Step 2: Enable I2C passthrough on 988 deserializer */
	ret = hh983_write_deser_reg(client, data->deser_addr, DES988_I2C_CONTROL, DES988_ENABLE_PASSTHROUGH);
	if (ret < 0) {
		dev_err(&client->dev, "Failed to enable 988 passthrough\n");
		return ret;
	}
	usleep_range(5000, 10000);

	/* Step 3: Check link status */
	ret = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_0);
	if (ret >= 0)
		dev_info(&client->dev, "988 RX Lock Status: 0x%02X\n", ret);

	/* Step 4/5: route the TDDI (host 0x48 and 0x49) to whichever of the
	 * deserializer's two local I2C ports it is on.  Which one that is
	 * differs between the 12.3" boards -- see the tddi_port parameter.
	 */
	ret = hh983_route_tddi(data);
	if (ret < 0)
		return ret;

	/* Step 5b: the panel's local-dimming FPGA hides behind the same port
	 * split.  Done after the TDDI so touch owns slots 0/1 regardless.
	 */
	hh983_route_fpga(data);

	/* Step 6: Configure REM_INTB for Port 0
	 * IMPORTANT: Use Port 0, NOT Port 1!
	 * - TARGET_DEST_PORT1 routes I2C to the 988's I2C Port 1 (where TDDI is connected)
	 * - But REM_INT comes over the single FPDLink link, which is always Port 0
	 * - The 983 has only one deserializer (988) connected = FPDLink Port 0
	 * Signal path: TDDI touch_int -> 988 INTB_IN -> BCC Port 0 -> 983 REM_INTB -> GPIO4
	 */
	ret = hh983_configure_rem_intb(client, 0, 1);
	if (ret < 0)
		return ret;

	/* Step 7: Enable INTB_IN forwarding on 988 deserializer (datasheet 7.3.9)
	 * RX_INTN_CTL (0x44) bit 7 = 1 enables INTB_IN -> back channel -> REM_INTB
	 * Signal path: TDDI touch_int -> 988 INTB_IN (pin 45) -> BCC -> 983 REM_INTB -> Host GPIO
	 *
	 * First ensure INTB_IN is disabled to clear any latched interrupt state
	 * from a previous session. Without this, a stale interrupt can latch
	 * GPIO4 LOW immediately on enable, causing an All Zero flood in the
	 * touch driver.
	 */
	hh983_write_deser_reg(client, data->deser_addr, DES988_RX_INTN_CTL, 0x00);
	usleep_range(2000, 3000);

	ret = hh983_write_deser_reg(client, data->deser_addr, DES988_RX_INTN_CTL, DES988_INTB_IN_ENABLE);
	if (ret < 0) {
		dev_warn(&client->dev, "Failed to configure 988 INTB_IN forwarding\n");
		/* Don't fail - passthrough may still work */
	}

	dev_info(&client->dev,
		 "Mode 1 (983+988) initialization complete (TDDI route: deserializer I2C Port %d, %s)\n",
		 data->tddi_port_used,
		 data->tddi_found ? "TDDI answering" : "TDDI SILENT");

	/* Allow FPDLink I2C passthrough to fully stabilize before returning.
	 * The himax touch driver may probe during this delay via deferred probe.
	 * Initial I2C commands work but touch reporting can be degraded if the
	 * link isn't fully stable. 100ms provides adequate stabilization.
	 */
	msleep(100);

	return 0;
}

/* Mode 2: 983 + 988, video only (no touch controller on the panel).
 *
 * Deliberately does far less than mode 1, and the omissions are the point:
 *
 *   - No SER_TARGET_ID0/ALIAS0/DEST0 writes.  On a 3x QVue the RH850 firmware
 *     has already used target slot 0 to alias the 988 from its strapped
 *     physical 7-bit 0x38 to 0x2C (TARGET_ID0=0x70, TARGET_ALIAS0=0x58).
 *     Overwriting that slot -- which mode 1 does, with 0x90/0x90/0x20 for the
 *     TDDI touch -- would make the 988 vanish from 0x2C for every later
 *     access: link status here, the recovery path, and every Pi-side debug
 *     script.  On the existing 988 boards this went unnoticed because their
 *     988 sits at 0x2C physically, so plain pass-through still reached it.
 *
 *   - No hh983_configure_rem_intb() and no DES988_RX_INTN_CTL.  There is no
 *     touch controller, so the 988's INTB_IN pin floats and REM_INTB toward
 *     the host GPIO has no consumer; arming an interrupt path with no owner
 *     is a good way to latch GPIO4 LOW for no reason.
 *
 * What is left is the pass-through pair plus a lock-status read, which is
 * everything a video-only board needs from the host.
 *
 * One thing that can mislead on a bench: after a *warm* reboot from mode 1,
 * mode 2 may appear to have working touch. A host reboot resets neither the
 * 983 nor the deserializer, and mode 2 writes none of the registers involved,
 * so the mode-1 touch routing (TARGET_ID0/ALIAS0/DEST0) and the whole
 * interrupt chain (983 GPIO4_CONFIG, INTERRUPT_CTL, INTERRUPT_CTRL, the
 * deserializer's RX_INT_CTL) are all still in the silicon, and the touch
 * driver finds a fully working path - it registers a real interrupt, it is not
 * falling back to polling. Measured on the bench 2026-09-12. That is leftover
 * state, not a feature: a cold boot in mode 2 has no touch, because nothing
 * ever writes those registers. It is also the same property that makes mode 2
 * safe on a 3x QVue, where the slot holds the RH850's 988 alias instead.
 */
static int hh983_init_mode_988_video(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int ret;

	dev_info(&client->dev, "Initializing Mode 2: 983 + 988 (video only, no touch)\n");

	/* Step 1: Enable I2C passthrough on serializer */
	ret = hh983_write_reg(client, SER_I2C_CONTROL, SER_ENABLE_PASSTHROUGH);
	if (ret < 0)
		return ret;
	msleep(10);

	/* Step 2: Enable I2C passthrough on 988 deserializer */
	ret = hh983_write_deser_reg(client, data->deser_addr, DES988_I2C_CONTROL,
				    DES988_ENABLE_PASSTHROUGH);
	if (ret < 0) {
		dev_err(&client->dev, "Failed to enable 988 passthrough\n");
		return ret;
	}
	usleep_range(5000, 10000);

	/* Step 3: Report link status.  Both registers, because a video-only
	 * board gives no other sign of life -- there is no touch device
	 * appearing on the bus to confirm the back channel works.
	 */
	ret = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_0);
	if (ret >= 0)
		dev_info(&client->dev, "988 GP_STATUS_0=0x%02X [%s%s]\n", ret,
			 (ret & 0x01) ? "FPD4_LOCK " : "",
			 (ret & 0x04) ? "FPDTX_PLL_LOCK" : "");

	ret = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_1);
	if (ret >= 0)
		dev_info(&client->dev, "988 GP_STATUS_1=0x%02X [%s%s%s]\n", ret,
			 (ret & 0x02) ? "SIG_DET " : "",
			 (ret & 0x40) ? "FPD_PLL_LOCK " : "",
			 (ret & 0x01) ? "LOCK" : "NO_LOCK");

	if (ib_touch) {
		/* Slot 2, not slot 0: slot 0 holds the RH850's 988 alias. */
		ret = hh983_set_target(client, SER_TARGET_ID2, SER_TARGET_ALIAS2,
				       SER_TARGET_DEST2, OTS_TOUCH_PHYS_ADDR,
				       OTS_TOUCH_HOST_ADDR, TARGET_DEST_PORT1);
		if (ret < 0)
			return ret;
		dev_info(&client->dev,
			 "OLED-IB touch routed: host 0x%02x -> 988 Port 1 phys 0x%02x (slot 2)\n",
			 OTS_TOUCH_HOST_ADDR, OTS_TOUCH_PHYS_ADDR);

		/* Touch-only INTB, as mode 0: no DP RX interrupt on the line the
		 * touch driver waits on. */
		/* The same 400 kHz the HX8530 needs behind the 984 (ots_scl_high):
		 * the 988 has the same SCL_HIGH_TIME/SCL_LOW_TIME pair at 0x2B/0x2C,
		 * both reading the 984's 0x7F reset value.  At that reset value the
		 * himax probe read its touch information as garbage (X/Y resolution
		 * 16704/61022) over a 400 kHz host bus, the failure the OTS-OLED had
		 * before the same change.
		 */
		ret = hh983_write_deser_reg(client, data->deser_addr,
					    DES984_SCL_HIGH_TIME, ots_scl_high);
		if (ret < 0)
			return ret;
		ret = hh983_write_deser_reg(client, data->deser_addr,
					    DES984_SCL_LOW_TIME, ots_scl_low);
		if (ret < 0)
			return ret;

		ret = hh983_configure_rem_intb(client, 0, 0);
		if (ret < 0)
			return ret;

		/* Same as mode 1 step 7: clear a latched INTB_IN first. */
		hh983_write_deser_reg(client, data->deser_addr, DES988_RX_INTN_CTL, 0x00);
		usleep_range(2000, 3000);
		ret = hh983_write_deser_reg(client, data->deser_addr, DES988_RX_INTN_CTL,
					    DES988_INTB_IN_ENABLE);
		if (ret < 0)
			dev_warn(&client->dev, "Failed to configure 988 INTB_IN forwarding\n");

		dev_info(&client->dev,
			 "Mode 2 (983+988 video, OLED-IB touch) initialization complete (TDDI %s)\n",
			 hh983_addr_acks(client, OTS_TOUCH_HOST_ADDR) ? "answering" : "SILENT");
		msleep(100);	/* as mode 1: let pass-through settle for the himax probe */
		return 0;
	}

	dev_info(&client->dev, "Mode 2 (983+988 video only) initialization complete\n");
	return 0;
}

/* Kernel 6.3+ changed I2C probe signature - handle both versions */
/* ---- diag/: the video timing snapshot (display-hub serdes.get_timing) ----------
 *
 * Read on request only, never from the poll: a sysfs read takes diag_lock (so
 * it never overlaps a poll iteration, a guard pulse or a recovery), and each
 * indirect/APB sequence in it is bus-locked (hh983_seq_lock).  Floor:
 * diag_min_interval_s.  Refused with -EAGAIN until the first poll after probe
 * has run and while a mode-1 recovery is settling (recovery_cooldown), and
 * with -EBUSY when a poll iteration holds the lock for more than 3 s.
 *
 * Nothing clear-on-read is touched: not the 983's SINK_0_INT_CAUSE (the poll
 * consumes it), not the deserializer's CRC counters or status 0x45.
 *
 * Transactions per real `timing` read (one I2C transfer each):
 *   983, local:   GENERAL_STS 1, VP0 status 3, VP0 programmed timing 16 x 3,
 *                 PHY status 1 APB read (3 + 3 data), source's MSA 15 APB
 *                 reads (45 + 27 data) = 130
 *   deserializer, over the back channel: status 2, DTG source 3, measured
 *                 totals/active/start 6 x 9 (+9 per torn retry), sync widths
 *                 2 x 6 = 71 (none when the deserializer does not answer)
 * `timing_overrides` (988 only): 16 indirect reads = 48 over the back channel.
 * The counts of the read are in the output (xfers_local, xfers_remote).
 */
#define SER_VP0_TIMING_FIRST     0x10  /* VP page: H active ... V front porch, 8 x 16-bit LE */
#define APB_MSA_FIRST            0x500 /* the source's main stream attributes, 0x500-0x538 */
#define DES_DTG_OVR_FIRST        0x21  /* DTG page: timing fields, detected or overridden */

struct hh983_diag_ctx {
	struct hh983_data *data;
	char *buf;
	int len;
	int err;            /* first I2C error, 0 if none */
	int local, remote;  /* transfers made */
	int torn;           /* tear retries of the measured counters */
	bool remote_dead;   /* a back-channel read failed: no more of them */
};

static __printf(2, 3) void hh983_diag_put(struct hh983_diag_ctx *c, const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	c->len += vscnprintf(c->buf + c->len, PAGE_SIZE - c->len, fmt, args);
	va_end(args);
}

static void hh983_diag_err(struct hh983_diag_ctx *c, int ret)
{
	if (ret < 0 && c->err == 0)
		c->err = ret;
}

/* 983 indirect read, counted; <0 on error (recorded). */
static int hh983_diag_ser_ind(struct hh983_diag_ctx *c, u8 page, u8 off)
{
	int v = hh983_ind_read(c->data->client, page, off);

	c->local += 3;
	hh983_diag_err(c, v);
	return v;
}

/* Deserializer indirect read, counted; stops all back-channel reads after a
 * failure, since each one would then block the back channel again. */
static int hh983_diag_des_ind(struct hh983_diag_ctx *c, u8 page, u8 off)
{
	int v;

	if (c->remote_dead)
		return -EIO;
	v = hh983_deser_ind_read(c->data->client, c->data->deser_addr, page, off);
	c->remote += 3;
	if (v < 0) {
		hh983_diag_err(c, v);
		c->remote_dead = true;
	}
	return v;
}

/* A 983 APB register's low n bytes as one value, counted; <0 on error. */
static long hh983_diag_apb(struct hh983_diag_ctx *c, u16 addr, int n)
{
	u8 b[4] = { 0 };
	int ret = hh983_apb_read_n(c->data->client, addr, b, n);

	c->local += 3 + n;
	if (ret < 0) {
		hh983_diag_err(c, ret);
		return ret;
	}
	return b[0] | (b[1] << 8) | (b[2] << 16) | ((u32)b[3] << 24);
}

static void hh983_diag_apb_put(struct hh983_diag_ctx *c, const char *key, u16 addr, int n)
{
	long v = hh983_diag_apb(c, addr, n);

	if (v >= 0)
		hh983_diag_put(c, "%s=%ld\n", key, v);
}

/* A measured 15-bit DTG counter, tear-checked as hh983_read_meas15() does
 * (high byte, low byte, high byte again; up to DP_GUARD_MEAS_TRIES times). */
static int hh983_diag_meas15(struct hh983_diag_ctx *c, u8 hi_off, u8 lo_off)
{
	int attempt, hi = 0, lo = 0, hi2;

	for (attempt = 0; attempt < DP_GUARD_MEAS_TRIES; attempt++) {
		if (attempt)
			c->torn++;
		hi = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, hi_off);
		lo = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, lo_off);
		hi2 = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, hi_off);
		if (hi < 0 || lo < 0 || hi2 < 0)
			return -EIO;
		if ((hi & 0x7F) == (hi2 & 0x7F))
			break;
	}
	return ((hi & 0x7F) << 8) | lo;
}

static void hh983_diag_meas_put(struct hh983_diag_ctx *c, const char *key, u8 hi_off)
{
	int v = hh983_diag_meas15(c, hi_off, hi_off + 1);

	if (v >= 0)
		hh983_diag_put(c, "%s=%d\n", key, v);
}

/* deser=: 988 in modes 1 and 2, 984 in mode 0, none when it does not answer. */
static const char *hh983_diag_deser(struct hh983_data *data)
{
	if (data->mode == 1 && data->fpd_unreachable)
		return NULL;    /* the poll already knows: do not block the back channel */
	return data->mode == 0 ? "984" : "988";
}

static void hh983_diag_timing(struct hh983_diag_ctx *c)
{
	static const char * const vp_keys[] = {
		"prog_h_active", "prog_h_bp", "prog_h_sync", "prog_h_total",
		"prog_v_active", "prog_v_bp", "prog_v_sync", "prog_v_fp",
	};
	static const struct { const char *key; u16 off; u8 n; } msa[] = {
		{ "msa_h_active", 0x00, 2 }, { "msa_h_sync_pol", 0x04, 1 },
		{ "msa_h_sync", 0x08, 2 },   { "msa_h_start", 0x0C, 2 },
		{ "msa_h_total", 0x10, 2 },  { "msa_v_active", 0x14, 2 },
		{ "msa_v_sync_pol", 0x18, 1 }, { "msa_v_sync", 0x1C, 2 },
		{ "msa_v_start", 0x20, 2 },  { "msa_v_total", 0x24, 2 },
		{ "msa_misc0", 0x28, 1 },    { "msa_misc1", 0x2C, 1 },
		{ "msa_mvid", 0x30, 3 },     { "msa_nvid", 0x34, 3 },
		{ "msa_vbid", 0x38, 1 },
	};
	static const struct { const char *key; u8 hi; } meas[] = {
		{ "meas_h_total", 0x40 }, { "meas_v_total", 0x42 },
		{ "meas_h_active", 0x44 }, { "meas_v_active", 0x46 },
		{ "meas_h_start", 0x48 }, { "meas_v_start", 0x4A },
	};
	struct hh983_data *data = c->data;
	struct i2c_client *client = data->client;
	const char *deser = hh983_diag_deser(data);
	int i, v, lo, hi;

	hh983_diag_put(c, "mode=%d\n", data->mode);

	/* -- 983: DP receiver and video processor -- */
	v = hh983_read_reg(client, SER_GENERAL_STS);
	c->local++;
	hh983_diag_err(c, v);
	if (v >= 0)
		hh983_diag_put(c, "ser_sts=%d\nser_rx_lock=%d\nser_link_det=%d\n",
			       v, !!(v & 0x40), !!(v & 0x01));
	v = hh983_diag_ser_ind(c, SER_IND_PAGE_VP, SER_VP0_STS);
	if (v >= 0)
		hh983_diag_put(c, "vp0_sts=%d\nvp0_synced=%d\n", v, v & 0x01);
	for (i = 0; i < ARRAY_SIZE(vp_keys); i++) {
		lo = hh983_diag_ser_ind(c, SER_IND_PAGE_VP, SER_VP0_TIMING_FIRST + 2 * i);
		hi = hh983_diag_ser_ind(c, SER_IND_PAGE_VP, SER_VP0_TIMING_FIRST + 2 * i + 1);
		if (lo >= 0 && hi >= 0)
			hh983_diag_put(c, "%s=%d\n", vp_keys[i], (hi << 8) | lo);
	}
	/* The trained link: the receiver PHY's per-lane status (clock recovered
	 * bits 7:4, equalization done bits 19:16; lane 0 lowest). The DPCD
	 * mirror at 0x400-0x440 (rate code, lane count, lane status) does not
	 * hold those values on the CS2.0 983: on .19 (2026-11-30) 0x400 and
	 * 0x404 both read 0x377 and 0x43C / 0x440 read 0 with 4 lanes up. No
	 * other register gives the link rate, so the snapshot has none. */
	hh983_diag_apb_put(c, "dp_phy_status", APB_PHY_STATUS, 3);
	for (i = 0; i < ARRAY_SIZE(msa); i++)
		hh983_diag_apb_put(c, msa[i].key, APB_MSA_FIRST + msa[i].off, msa[i].n);

	/* -- deserializer, over the back channel -- */
	if (deser) {
		int s0, s1;

		s0 = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_0);
		c->remote++;
		if (s0 < 0) {
			hh983_diag_err(c, s0);
			deser = NULL;
		} else {
			s1 = hh983_read_deser_reg(client, data->deser_addr, DES988_GP_STATUS_1);
			c->remote++;
			hh983_diag_err(c, s1);
			/* Both have latched bits that clear on read (0x53 bits 4 and 7,
			 * 0x54 bit 2). The poll reads 0x53 every second already and no
			 * one in this driver uses those bits; they are not reported. */
			hh983_diag_put(c, "des_sts0=%d\ndes_fpd4_lock=%d\n", s0, s0 & 0x01);
			if (s1 >= 0) {
				hh983_diag_put(c, "des_sts1=%d\ndes_lock=%d\ndes_pll_lock=%d\n",
					       s1, s1 & 0x01, !!(s1 & 0x40));
				/* bit 1 "valid FPD-Link frame": reads 0 on the 12.3"
				 * 988 with a working picture (0xC1/0xC5), so it is
				 * exported raw and not taken as "video" */
				if (data->mode != 0)     /* reserved on the 984 */
					hh983_diag_put(c, "des_sig_det=%d\n", !!(s1 & 0x02));
			}
		}
	}
	hh983_diag_put(c, "deser=%s\n", deser ? deser : "none");
	if (deser) {
		v = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, DES984_DTG_CTL);
		if (v >= 0)
			hh983_diag_put(c, "dtg_ctl=%d\ndtg_source=%d\n", v, v & 0x03);
		for (i = 0; i < ARRAY_SIZE(meas); i++)
			hh983_diag_meas_put(c, meas[i].key, meas[i].hi);
		/* sync widths: the tool's 13-bit read (high bits masked 0x3F) */
		for (i = 0; i < 2; i++) {
			hi = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, 0x4C + 2 * i);
			lo = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, 0x4D + 2 * i);
			if (hi >= 0 && lo >= 0)
				hh983_diag_put(c, "%s=%d\n", i ? "meas_v_sync" : "meas_h_sync",
					       ((hi & 0x3F) << 8) | lo);
		}
		hh983_diag_put(c, "meas_torn=%d\n", c->torn);
	}
}

/* The 988's DTG timing fields: each the detected value, or the override when
 * its enable bit is set (bit 7; bit 6 for the two sync widths). */
static void hh983_diag_overrides(struct hh983_diag_ctx *c)
{
	static const struct { const char *key; u8 off; u8 en; } f[] = {
		{ "dtg_h_total", 0x21, 7 }, { "dtg_v_total", 0x23, 7 },
		{ "dtg_h_active", 0x25, 7 }, { "dtg_v_active", 0x27, 7 },
		{ "dtg_h_start", 0x29, 7 }, { "dtg_v_start", 0x2B, 7 },
		{ "dtg_v_sync", 0x2D, 6 }, { "dtg_h_sync", 0x2F, 6 },
	};
	const char *deser = hh983_diag_deser(c->data);
	int i, hi, lo;

	hh983_diag_put(c, "mode=%d\n", c->data->mode);
	if (!deser || c->data->mode == 0) {
		/* no deserializer, or a 984 (no override registers) */
		hh983_diag_put(c, "deser=%s\nsupported=0\n", deser ? deser : "none");
		return;
	}
	for (i = 0; i < ARRAY_SIZE(f); i++) {
		hi = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, f[i].off);
		lo = hh983_diag_des_ind(c, DES984_IND_PAGE_DTG, f[i].off + 1);
		if (hi < 0 || lo < 0)
			break;
		hh983_diag_put(c, "%s=%d\n%s_override=%d\n", f[i].key,
			       ((hi & ((1 << f[i].en) - 1)) << 8) | lo, f[i].key, (hi >> f[i].en) & 1);
	}
	hh983_diag_put(c, "deser=%s\nsupported=1\n", c->remote_dead ? "none" : deser);
}

/* Has the driver settled since probe / the last recovery? */
static bool hh983_diag_steady(struct hh983_data *data)
{
	bool polling = poll_interval_ms > 0 &&
		(data->mode == 1 || (data->mode == 0 && dp_guard) || (data->mode == 2 && dtg_check));

	if (!data->initialized)
		return false;
	if (polling && data->polls == 0)
		return false;
	return !(data->mode == 1 && data->recovery_cooldown > 0);
}

static ssize_t hh983_diag_show(struct hh983_data *data, char *out, struct hh983_snap *snap,
			       void (*fill)(struct hh983_diag_ctx *))
{
	struct device *dev = &data->client->dev;
	unsigned long floor = max(diag_min_interval_s, 2) * HZ;
	unsigned long end = jiffies + 3 * HZ;
	ssize_t n;

	if (!snap->buf)
		return -ENODEV;
	while (!mutex_trylock(&data->diag_lock)) {
		if (time_after(jiffies, end))
			return -EBUSY;      /* a poll iteration (DP kick, recovery) holds it */
		if (msleep_interruptible(20))
			return -EINTR;
	}
	if (!snap->valid || time_after_eq(jiffies, snap->at + floor)) {
		struct hh983_diag_ctx c = { .data = data, .buf = snap->buf };

		if (!hh983_diag_steady(data)) {
			mutex_unlock(&data->diag_lock);
			return -EAGAIN;
		}
		fill(&c);
		hh983_diag_put(&c, "xfers_local=%d\nxfers_remote=%d\nerr=%d\n",
			       c.local, c.remote, c.err);
		snap->len = c.len;
		snap->at = jiffies;
		snap->valid = true;
		dev_dbg(dev, "diag snapshot: %d local + %d back-channel transfers, err %d\n",
			c.local, c.remote, c.err);
	}
	n = scnprintf(out, PAGE_SIZE, "t_ms=%u\n", jiffies_to_msecs(jiffies - snap->at));
	n += scnprintf(out + n, PAGE_SIZE - n, "%.*s", snap->len, snap->buf);
	mutex_unlock(&data->diag_lock);
	return n;
}

static ssize_t timing_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hh983_data *data = i2c_get_clientdata(to_i2c_client(dev));

	if (!data)
		return -ENODEV;
	return hh983_diag_show(data, buf, &data->snap_timing, hh983_diag_timing);
}

static ssize_t timing_overrides_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hh983_data *data = i2c_get_clientdata(to_i2c_client(dev));

	if (!data)
		return -ENODEV;
	return hh983_diag_show(data, buf, &data->snap_overrides, hh983_diag_overrides);
}

/* ---- diag/pattern: the deserializer's pattern generator (display-hub serdes.*_pattern) --------
 *
 * Write one line:
 *   des <name> [owner=<tag>]   turn the deserializer's generator on with <name>
 *   off [owner=<tag>]          turn it off
 *   extend [owner=<tag>]       restart the timeout
 *   off force                  turn it off whoever started it
 * Read: des=<name|off> owner=<tag|-> left_s=<n> count=<n> last_end=<why|-> off_pending=<0|1> ser=off
 *       src_video=<0|1|?> timing=<measured|programmed|external|-> start=<source|kick|-> reset_owed=<0|1>
 *       kick_owed=<0|1>
 *
 * start: kick when the pattern started with no source video and the 983's generator gave the 988
 * its first frames (hh983_pat_kick_on); kick_owed: that generator's restore failed and is retried.
 *
 * reset_owed: the last off found no source video and skipped the 988 soft reset (see
 * hh983_pat_soft_reset); the poll does it once VP0 syncs.
 *
 * src_video: the 983's VP0 is synced to incoming DP video (VP page 0x30 bit 0; one local indirect
 * read per read of this file, "?" when it fails). It matters because the deserializer's white is
 * NOT independent of the source: on .196 (14.6", Spartan-7, 2026-12-02) the panel went dark
 * (0.55 cd/m2) with des=white still on when the PC put its output into power save. So a user of
 * the white (the calibration sweep) watches src_video and stops when it drops.
 *
 * The 983's own generator ("ser ...") is refused (-EOPNOTSUPP) for now: its off path is a digital
 * reset and an HPD toggle, which a PC sees as a hot-plug, and where the RH850 owns DP HPD the
 * driver may not do it (display-hub-web diagnostics-plan.md §3.2, calibration-plan.md §1.3).
 *
 * On: the config register to 0x08 (24 bpp), then the control register to (id << 3) | 0x05
 * (enable, free-run), read back. Off: both back to 0x08, the chip's default -- never 0x00, which
 * corrupts the 988's OLDI / the 984's eDP colour-depth path -- then the deserializer's soft digital
 * reset (registers kept) and 0.5 s. That brings the incoming FPD-Link video back with no hot-plug
 * at the source (14.6" .196, 2026-12-02: the PC's desktop back within 4 s). The values are the
 * ones fpdlink-tool.sh uses.
 *
 * A pattern ends by itself after pattern_timeout_s; "extend" restarts that time. A change by
 * another owner than the one that started it is -EBUSY, except "off force". The owner tag lives
 * here, so it outlives a display-hub restart. While a pattern is on, hh983_pat_guards_off()
 * suspends the guards that reset or re-train; a mode-1 FPD-Link loss ends the pattern
 * ("link_lost"), and the generator is turned off once the deserializer answers again.
 * Refused with -EAGAIN while the driver is settling (as diag/timing) and -ENODEV while the
 * deserializer does not answer. Locking: diag_lock, as every poll iteration; each indirect write
 * is one bus-locked sequence (hh983_deser_ind_write).
 */
#define DES_PATGEN_PAGE     0x14  /* the deserializer's pattern generator (script byte 0x50) */
#define DES_PATGEN_CTL      0x00
#define DES_PATGEN_CFG      0x01
#define DES_PATGEN_DEFAULT  0x08
#define PAT_COOLDOWN_POLLS  5

static const struct {
	const char *name;
	u8 val;
} hh983_patterns[] = {
	{ "checker", 0x05 }, { "white", 0x0D }, { "black", 0x15 }, { "red", 0x1D },
	{ "green", 0x25 }, { "blue", 0x2D }, { "hgrad-white", 0x35 }, { "hgrad-red", 0x3D },
	{ "hgrad-green", 0x45 }, { "hgrad-blue", 0x4D }, { "vgrad-white", 0x55 },
	{ "vgrad-red", 0x5D }, { "vgrad-green", 0x65 }, { "vgrad-blue", 0x6D }, { "vcom", 0x7D },
	{ "vcom-alt", 0x85 }, { "colorbar", 0x95 },
};

static unsigned int hh983_pat_timeout(void)
{
	return clamp_val(pattern_timeout_s, 10, 3600);
}

/* ---- The pattern's own raster (988): it no longer needs the source's video ----------------
 *
 * The page-20 generator takes its timing from the DTG, and DTG_CTL (P20 0x20) bits 1:0 = 11 -- the
 * chip's default and what the init scripts write (0x57 on the NQ1) -- means "measured from the
 * incoming video". With the source off there is nothing to measure: on .19 (2026-12-02) the white
 * became a band across the top (measured H total 5599) or nothing (0 x 0). With bits 1:0 = 00 the
 * DTG uses the programmed block 0x21..0x30 (whatever its per-field override bits say), and the
 * OLDI pixel clock comes from the 988's own PLL on its 27 MHz crystal, so the pattern runs with
 * the DP cable pulled (.19, 2026-12-03: full white and colour bars, 450.7 cd/m2 at 30 %).
 *
 * On the first `des` of a pattern: save 0x20..0x30 and 0x32, choose the raster, hold the DTG in
 * reset (0x32 bit 1), write all eight fields (each MSB keeps its override bit as found), set the
 * source select to 00, release. Off puts the 17 bytes and 0x32 back before the soft reset; a
 * restore that fails is owed like the off sequence (pat_off_pending).
 *
 * The raster, by name (the measured block orders the two sync widths H then V, the programmed
 * block V then H):
 *   - measured (P20 0x40..0x4F), when the 983's VP0 is synced to the source and the numbers hold
 *     together: what the panel runs now;
 *   - else the 983's VP0 programmed timing (VP page 0x10..0x1F, local reads, no back channel):
 *     the init script's panel timing, the raster the 988 measures when the source runs (.19:
 *     2070 x 761, HSTART 100, VSTART 20, against 2069 x 761 measured);
 *   - else "external": the generator follows the source as before.
 * 988 only (modes 1 and 2); a 984 keeps the source timing (not tried).
 * Cost at `on`: about 35 indirect accesses over the back channel, once; at off: 20. */
struct hh983_raster {
	int htotal, vtotal, hactive, vres, hstart, vstart, hsync, vsync;
};

#define DES_DTG_CTL        0x20
#define DES_DTG_BLOCK_LEN  17     /* 0x20..0x30 */
#define DES_DTG_RESET_CTL  0x32
#define DES_DTG_HOLD       0x02   /* 0x32 bit 1: DTG held in reset */

static bool hh983_raster_ok(const struct hh983_raster *r)
{
	return r->hactive > 0 && r->htotal > r->hactive && r->htotal < 0x8000 &&
	       r->vres > 0 && r->vtotal > r->vres && r->vtotal < 0x8000 &&
	       r->hsync > 0 && r->hstart >= r->hsync && r->hstart <= r->htotal - r->hactive &&
	       r->vsync > 0 && r->vstart >= r->vsync && r->vstart <= r->vtotal - r->vres;
}

/* The 988's measured block, by name; false when unreadable, torn or not a raster. */
static bool hh983_raster_measured(struct hh983_data *data, struct hh983_raster *r)
{
	static const u8 hi[8] = { 0x40, 0x42, 0x44, 0x46, 0x48, 0x4A, 0x4C, 0x4E };
	int v[8], i;
	bool torn;

	for (i = 0; i < 8; i++) {
		v[i] = hh983_read_meas15(data, hi[i], hi[i] + 1, &torn);
		if (v[i] < 0 || torn)
			return false;
	}
	/* 0x4C/0x4D is the H sync width, 0x4E/0x4F the V sync width (.19 read 50 then 2) */
	*r = (struct hh983_raster){ .htotal = v[0], .vtotal = v[1], .hactive = v[2], .vres = v[3],
				    .hstart = v[4], .vstart = v[5], .hsync = v[6], .vsync = v[7] };
	return hh983_raster_ok(r);
}

/* The 983's VP0 programmed timing (local): H active, bp, sync, total; V active, bp, sync, fp. */
static bool hh983_raster_programmed(struct hh983_data *data, struct hh983_raster *r)
{
	int v[8], i, lo, hi;

	for (i = 0; i < 8; i++) {
		lo = hh983_ind_read(data->client, SER_IND_PAGE_VP, 0x10 + 2 * i);
		hi = hh983_ind_read(data->client, SER_IND_PAGE_VP, 0x10 + 2 * i + 1);
		if (lo < 0 || hi < 0)
			return false;
		v[i] = (hi << 8) | lo;
	}
	*r = (struct hh983_raster){ .hactive = v[0], .hstart = v[2] + v[1], .hsync = v[2], .htotal = v[3],
				    .vres = v[4], .vstart = v[6] + v[5], .vsync = v[6],
				    .vtotal = v[4] + v[5] + v[6] + v[7] };
	return hh983_raster_ok(r);
}

static int hh983_dtg_write(struct hh983_data *data, u8 off, u8 val)
{
	return hh983_deser_ind_write(data->client, data->deser_addr, DES_PATGEN_PAGE, off, val);
}

/* Put P20 0x20..0x30 and 0x32 back as found. 0 or the first error (the restore stays owed). */
static int hh983_pat_restore_timing(struct hh983_data *data)
{
	int i, ret;

	if (!data->pat_dtg_held)
		return 0;
	ret = hh983_dtg_write(data, DES_DTG_RESET_CTL, data->pat_dtg_reset | DES_DTG_HOLD);
	for (i = 0; i < DES_DTG_BLOCK_LEN && ret == 0; i++)
		ret = hh983_dtg_write(data, DES_DTG_CTL + i, data->pat_dtg_saved[i]);
	if (ret == 0)
		ret = hh983_dtg_write(data, DES_DTG_RESET_CTL, data->pat_dtg_reset);
	if (ret == 0) {
		data->pat_dtg_held = false;
		dev_info(&data->client->dev, "test pattern: DTG timing source restored (0x%02X)\n",
			 data->pat_dtg_saved[0]);
	}
	return ret;
}

/* Give the generator its own raster (see above). Sets pat_timing; 0, or an error after which the
 * caller restores. */
static int hh983_pat_own_timing(struct hh983_data *data, bool kicked)
{
	static const struct { u8 msb; u8 en; } f[8] = {   /* programmed block, in raster order */
		{ 0x21, 0x80 }, { 0x23, 0x80 }, { 0x25, 0x80 }, { 0x27, 0x80 },   /* HTOTAL VTOTAL HACTIVE VRES */
		{ 0x29, 0x80 }, { 0x2B, 0x80 }, { 0x2F, 0x40 }, { 0x2D, 0x40 },   /* HSTART VSTART HSYNC VSYNC */
	};
	struct device *dev = &data->client->dev;
	struct hh983_raster r;
	int vp, i, v, val[8], ret = 0;

	data->pat_timing = "external";
	if (data->mode == 0)
		return 0;                                   /* 984: source timing, as before */
	vp = hh983_ind_read(data->client, SER_IND_PAGE_VP, SER_VP0_STS);
	/* kicked: what the 988 measures is the 983 generator's raster, not a source's; the 983's
	 * programmed timing is the same panel timing without the generator's rounding. */
	if (!kicked && vp >= 0 && (vp & 0x01) && hh983_raster_measured(data, &r))
		data->pat_timing = "measured";
	else if (hh983_raster_programmed(data, &r))
		data->pat_timing = "programmed";
	else {
		dev_warn(dev, "test pattern: no valid raster (measured or 983 VP0): it follows the source's timing\n");
		return 0;
	}
	for (i = 0; i < DES_DTG_BLOCK_LEN; i++) {
		v = hh983_deser_ind_read(data->client, data->deser_addr, DES_PATGEN_PAGE, DES_DTG_CTL + i);
		if (v < 0)
			return v;
		data->pat_dtg_saved[i] = v;
	}
	v = hh983_deser_ind_read(data->client, data->deser_addr, DES_PATGEN_PAGE, DES_DTG_RESET_CTL);
	if (v < 0)
		return v;
	data->pat_dtg_reset = v;
	data->pat_dtg_held = true;                         /* from here on a restore is owed */

	val[0] = r.htotal; val[1] = r.vtotal; val[2] = r.hactive; val[3] = r.vres;
	val[4] = r.hstart; val[5] = r.vstart; val[6] = r.hsync; val[7] = r.vsync;
	ret = hh983_dtg_write(data, DES_DTG_RESET_CTL, data->pat_dtg_reset | DES_DTG_HOLD);
	for (i = 0; i < 8 && ret == 0; i++) {
		const u8 keep = data->pat_dtg_saved[f[i].msb - DES_DTG_CTL] & f[i].en;
		const u8 mask = f[i].en - 1;                   /* the value bits below the enable bit */

		ret = hh983_dtg_write(data, f[i].msb, keep | ((val[i] >> 8) & mask));
		if (ret == 0)
			ret = hh983_dtg_write(data, f[i].msb + 1, val[i] & 0xFF);
	}
	if (ret == 0)
		ret = hh983_dtg_write(data, DES_DTG_CTL, data->pat_dtg_saved[0] & 0xFC);   /* source select 00 */
	if (ret == 0)
		ret = hh983_dtg_write(data, DES_DTG_RESET_CTL, data->pat_dtg_reset);
	if (ret == 0)
		dev_info(dev, "test pattern: own raster from the %s timing, %d x %d (active %d x %d, start %d/%d, sync %d/%d); DTG_CTL 0x%02X -> 0x%02X\n",
			 data->pat_timing, r.htotal, r.vtotal, r.hactive, r.vres, r.hstart, r.vstart,
			 r.hsync, r.vsync, data->pat_dtg_saved[0], data->pat_dtg_saved[0] & 0xFC);
	return ret;
}

/* The 983's VP0 sees source video (local read; an error counts as no). */
static bool hh983_pat_src_video(struct hh983_data *data)
{
	int vp = hh983_ind_read(data->client, SER_IND_PAGE_VP, SER_VP0_STS);

	return vp >= 0 && (vp & 0x01);
}

/* ---- Kick-start through the 983's own generator (988, no source video) -------------------------
 *
 * .19 cold case (2026-12-03): after a 988 reset with no source video since, the 988's own-raster
 * pattern does not reach the panel (the display stays in its own test sequence), whatever is done
 * on the 988 or to the display-board reset lines. The 988 needs to have received video once since
 * its reset. The 983's VP0 pattern generator, free-running on the VP0 timing, supplies that: on
 * .19 its white showed at once with no source, the 988 measured its raster, and the 988's own
 * pattern kept running after the 983 generator was turned off again with just its two registers
 * (no 983 reset, no HPD write: on the CS2.0 board a 983 reset wipes the RH850's EDID slot).
 *
 * So the first `des` of a pattern with no source video: 983 VP0 PGCTL/PGCFG (page 12, 0x28/0x29)
 * saved; PGCFG 0x08 (24-bit, VP timing, not inverted, no scrolling); PGCTL = the same pattern
 * value (free-running, generator on), up to KICK_WAIT_MS for the 988 to measure a raster; the
 * 988's own raster and generator as usual; then both 983 registers back as found. The two
 * generators share the pattern encoding, so the user sees the pattern from the first frame. */
#define SER_VP0_PGCTL     0x28
#define SER_VP0_PGCFG     0x29
#define SER_PGCFG_KICK    0x08
#define KICK_WAIT_MS      300
#define KICK_STEP_MS      30

static int hh983_ser_vp_write(struct hh983_data *data, u8 off, u8 val)
{
	return hh983_deser_ind_write(data->client, data->client->addr, SER_IND_PAGE_VP, off, val);
}

/* The 983 generator's two registers back as found. 0, or an error (still owed). */
static int hh983_pat_kick_off(struct hh983_data *data)
{
	int ret;

	if (!data->pat_kick_held)
		return 0;
	ret = hh983_ser_vp_write(data, SER_VP0_PGCTL, data->pat_kick_ctl);
	if (ret == 0)
		ret = hh983_ser_vp_write(data, SER_VP0_PGCFG, data->pat_kick_cfg);
	if (ret == 0) {
		data->pat_kick_held = false;
		dev_info(&data->client->dev, "test pattern: 983 generator back as found (PGCTL 0x%02X PGCFG 0x%02X)\n",
			 data->pat_kick_ctl, data->pat_kick_cfg);
	}
	return ret;
}

/* Turn the 983 generator on with pattern val and wait for the 988 to measure a raster. 0 (also
 * when the wait ran out: logged, the sequence goes on) or an error (the caller ends the pattern,
 * which restores). */
static int hh983_pat_kick_on(struct hh983_data *data, u8 val)
{
	struct device *dev = &data->client->dev;
	struct hh983_raster m;
	int ctl, cfg, ret, vp, waited = 0;

	ctl = hh983_ind_read(data->client, SER_IND_PAGE_VP, SER_VP0_PGCTL);
	cfg = hh983_ind_read(data->client, SER_IND_PAGE_VP, SER_VP0_PGCFG);
	if (ctl < 0 || cfg < 0)
		return ctl < 0 ? ctl : cfg;
	data->pat_kick_ctl = ctl;
	data->pat_kick_cfg = cfg;
	data->pat_kick_held = true;                     /* from here on a restore is owed */
	ret = hh983_ser_vp_write(data, SER_VP0_PGCFG, SER_PGCFG_KICK);
	if (ret == 0)
		ret = hh983_ser_vp_write(data, SER_VP0_PGCTL, val);
	if (ret < 0)
		return ret;
	while (!hh983_raster_measured(data, &m) && waited < KICK_WAIT_MS) {
		msleep(KICK_STEP_MS);
		waited += KICK_STEP_MS;
	}
	/* Does the free-running generator set VP0's sync bit? (src_video would read 1 meanwhile) */
	vp = hh983_ind_read(data->client, SER_IND_PAGE_VP, SER_VP0_STS);
	if (waited >= KICK_WAIT_MS)
		dev_warn(dev, "test pattern: kick-start, the deserializer measured no raster within %d ms (VP0_STS 0x%02X); going on\n",
			 KICK_WAIT_MS, vp < 0 ? 0xFF : vp);
	else
		dev_info(dev, "test pattern: no source video, kick-started by the 983 generator (PGCTL 0x%02X -> 0x%02X, PGCFG 0x%02X -> 0x%02X); the deserializer measured %d x %d after %d ms; VP0_STS 0x%02X\n",
			 ctl, val, cfg, SER_PGCFG_KICK, m.htotal, m.vtotal, waited, vp < 0 ? 0xFF : vp);
	return 0;
}

/* The 988 soft reset that ends a pattern. It brings incoming video back to the panel, but a 988
 * reset with no video since leaves the display in its own test sequence, and nothing on the 988
 * brings it out (.19, 2026-12-03: DTG watchdog, OLDI re-align, OLDI PLL reset, patgen timing all
 * tried). So without source video it is not done here: it is owed, and the poll does it once VP0
 * syncs (hh983_pat_owed_reset). */
static int hh983_pat_soft_reset(struct hh983_data *data)
{
	int ret;

	if (!hh983_pat_src_video(data)) {
		if (!data->pat_reset_owed)
			dev_info(&data->client->dev,
				 "test pattern off: no source video, the deserializer reset waits for it\n");
		data->pat_reset_owed = true;
		return 0;
	}
	ret = hh983_write_deser_reg(data->client, data->deser_addr, DES984_RESET_CTL,
				    DES984_DIGITAL_RESET);
	if (ret == 0) {
		data->pat_reset_owed = false;
		msleep(500);
	}
	return ret;
}

/* Poll, no pattern on and no off owed: the reset an off skipped, once the source sends. Guards
 * stay suspended for the cooldown after it, as after any off. Caller holds diag_lock. */
static void hh983_pat_owed_reset(struct hh983_data *data)
{
	if (!data->pat_reset_owed || data->pat_des || data->pat_off_pending)
		return;
	if (data->mode == 1 && (data->fpd_fail || data->fpd_unreachable))
		return;
	if (!hh983_pat_src_video(data))
		return;
	if (hh983_pat_soft_reset(data) < 0)
		return;                              /* still owed: the next poll tries again */
	data->pat_cooldown = PAT_COOLDOWN_POLLS;
	dev_info(&data->client->dev, "source video back: the deserializer reset owed since the pattern's off is done\n");
}

static int hh983_pat_write_off(struct hh983_data *data)
{
	struct i2c_client *client = data->client;
	int ret, kret;

	kret = hh983_pat_kick_off(data);                /* local: whatever the 988 does */
	ret = hh983_deser_ind_write(client, data->deser_addr, DES_PATGEN_PAGE, DES_PATGEN_CTL,
				    DES_PATGEN_DEFAULT);
	if (ret == 0)
		ret = hh983_deser_ind_write(client, data->deser_addr, DES_PATGEN_PAGE, DES_PATGEN_CFG,
					    DES_PATGEN_DEFAULT);
	if (ret == 0)
		ret = hh983_pat_restore_timing(data);      /* the DTG's source back before the reset */
	if (ret == 0)
		ret = hh983_pat_soft_reset(data);         /* or owed until the source sends */
	return ret < 0 ? ret : kret;
}

/* End the pattern that is on. Caller holds diag_lock. */
static void hh983_pat_end(struct hh983_data *data, const char *why)
{
	struct device *dev = &data->client->dev;

	if (!data->pat_des)
		return;
	cancel_delayed_work(&data->pat_work);
	data->pat_des = 0;
	data->pat_last_end = why;
	if (hh983_pat_write_off(data) < 0) {
		data->pat_off_pending = true;
		dev_warn(dev, "test pattern %s ended (%s), but the deserializer did not take the off sequence: retried while polling\n",
			 data->pat_name, why);
		return;
	}
	data->pat_cooldown = PAT_COOLDOWN_POLLS;
	dev_info(dev, "test pattern %s off (%s)\n", data->pat_name, why);
}

/* Mode-1 poll, FPD-Link down. Caller holds diag_lock. */
static void hh983_pat_link_lost(struct hh983_data *data)
{
	if (!data->pat_des)
		return;
	cancel_delayed_work(&data->pat_work);
	data->pat_des = 0;
	data->pat_last_end = "link_lost";
	data->pat_off_pending = true;
	dev_notice(&data->client->dev,
		   "test pattern %s ended: FPD-Link lost; the generator is turned off once the deserializer answers\n",
		   data->pat_name);
}

/* Write an off sequence owed since a link loss. Caller holds diag_lock. */
static void hh983_pat_link_back(struct hh983_data *data)
{
	if (!data->pat_off_pending || hh983_pat_write_off(data) < 0)
		return;
	data->pat_off_pending = false;
	data->pat_cooldown = PAT_COOLDOWN_POLLS;
	dev_info(&data->client->dev, "test pattern generator off after the deserializer answered again\n");
}

static void hh983_pat_timeout_fn(struct work_struct *work)
{
	struct hh983_data *data = container_of(work, struct hh983_data, pat_work.work);

	mutex_lock(&data->diag_lock);
	if (data->pat_des && time_after_eq(jiffies, data->pat_until))
		hh983_pat_end(data, "timeout");
	mutex_unlock(&data->diag_lock);
}

/* diag_lock for a sysfs handler: at most 3 s, as hh983_diag_show. */
static int hh983_diag_lock_user(struct hh983_data *data)
{
	unsigned long end = jiffies + 3 * HZ;

	while (!mutex_trylock(&data->diag_lock)) {
		if (time_after(jiffies, end))
			return -EBUSY;
		if (msleep_interruptible(20))
			return -EINTR;
	}
	return 0;
}

static ssize_t pattern_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hh983_data *data = i2c_get_clientdata(to_i2c_client(dev));
	unsigned long left = 0;
	ssize_t n;
	int ret, vp;

	if (!data)
		return -ENODEV;
	ret = hh983_diag_lock_user(data);
	if (ret)
		return ret;
	if (data->pat_des && time_before(jiffies, data->pat_until))
		left = (data->pat_until - jiffies + HZ - 1) / HZ;
	vp = hh983_ind_read(data->client, SER_IND_PAGE_VP, SER_VP0_STS);
	n = scnprintf(buf, PAGE_SIZE, "des=%s owner=%s left_s=%lu count=%u last_end=%s off_pending=%d ser=off src_video=%s timing=%s start=%s reset_owed=%d kick_owed=%d\n",
		      data->pat_des ? data->pat_name : "off",
		      data->pat_des && data->pat_owner[0] ? data->pat_owner : "-",
		      left, data->pat_count, data->pat_last_end ? data->pat_last_end : "-",
		      data->pat_off_pending ? 1 : 0, vp < 0 ? "?" : (vp & 0x01) ? "1" : "0",
		      data->pat_des && data->pat_timing ? data->pat_timing : "-",
		      data->pat_des && data->pat_start ? data->pat_start : "-",
		      data->pat_reset_owed ? 1 : 0, data->pat_kick_held ? 1 : 0);
	mutex_unlock(&data->diag_lock);
	return n;
}

static bool hh983_owner_ok(const char *s)
{
	size_t i, n = strlen(s);

	if (n == 0 || n >= sizeof(((struct hh983_data *)0)->pat_owner))
		return false;
	for (i = 0; i < n; i++)
		if (!isalnum(s[i]) && s[i] != '-' && s[i] != '_')
			return false;
	return true;
}

static ssize_t pattern_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct hh983_data *data = i2c_get_clientdata(to_i2c_client(dev));
	struct i2c_client *client;
	char line[80], *p, *tok, *cmd, *name = NULL;
	const char *owner = "";
	bool force = false;
	int i, ret, rb;
	u8 val = 0;

	if (!data || !data->initialized)
		return -ENODEV;
	client = data->client;
	if (count >= sizeof(line))
		return -EINVAL;
	memcpy(line, buf, count);
	line[count] = '\0';
	p = strim(line);
	cmd = strsep(&p, " \t");
	if (!cmd || !*cmd)
		return -EINVAL;
	if (!strcmp(cmd, "des")) {
		name = strsep(&p, " \t");
		if (!name || !*name)
			return -EINVAL;
	} else if (!strcmp(cmd, "ser")) {
		return -EOPNOTSUPP;
	} else if (strcmp(cmd, "off") && strcmp(cmd, "extend")) {
		return -EINVAL;
	}
	while ((tok = strsep(&p, " \t")) != NULL) {
		if (!*tok)
			continue;
		if (!strncmp(tok, "owner=", 6) && hh983_owner_ok(tok + 6))
			owner = tok + 6;
		else if (!strcmp(tok, "force") && !strcmp(cmd, "off"))
			force = true;
		else
			return -EINVAL;
	}
	if (name) {
		for (i = 0; i < ARRAY_SIZE(hh983_patterns); i++)
			if (!strcmp(name, hh983_patterns[i].name))
				break;
		if (i == ARRAY_SIZE(hh983_patterns))
			return -EINVAL;
		val = hh983_patterns[i].val;
		name = (char *)hh983_patterns[i].name;
	}

	ret = hh983_diag_lock_user(data);
	if (ret)
		return ret;

	if (!strcmp(cmd, "off")) {
		if (data->pat_des && !force && strcmp(owner, data->pat_owner))
			ret = -EBUSY;
		else if (data->pat_des)
			hh983_pat_end(data, "off");
		else
			hh983_pat_link_back(data);
		goto out;
	}
	if (!strcmp(cmd, "extend")) {
		if (!data->pat_des) {
			ret = -ENOENT;          /* nothing on (ended by timeout, off or a link loss) */
		} else if (strcmp(owner, data->pat_owner)) {
			ret = -EBUSY;
		} else {
			data->pat_until = jiffies + hh983_pat_timeout() * HZ;
			mod_delayed_work(system_wq, &data->pat_work, hh983_pat_timeout() * HZ);
		}
		goto out;
	}

	/* des <name> */
	if (data->pat_des && strcmp(owner, data->pat_owner)) {
		ret = -EBUSY;
		goto out;
	}
	if (!hh983_diag_steady(data)) {
		ret = -EAGAIN;
		goto out;
	}
	if (data->pat_off_pending)
		hh983_pat_link_back(data);
	if (data->pat_off_pending || (data->mode == 1 && (data->fpd_fail || data->fpd_unreachable))) {
		ret = -ENODEV;
		goto out;
	}
	/* The first pattern: its own raster, so it does not need the source (switching patterns
	 * keeps the one already set). */
	if (!data->pat_des) {
		bool kick = data->mode == 1 && !hh983_pat_src_video(data);

		data->pat_start = kick ? "kick" : "source";
		ret = kick ? hh983_pat_kick_on(data, val) : 0;
		if (ret == 0)
			ret = hh983_pat_own_timing(data, kick);
	} else {
		ret = 0;
	}
	if (ret == 0)
		ret = hh983_deser_ind_write(client, data->deser_addr, DES_PATGEN_PAGE, DES_PATGEN_CFG,
					    DES_PATGEN_DEFAULT);
	if (ret == 0)
		ret = hh983_deser_ind_write(client, data->deser_addr, DES_PATGEN_PAGE, DES_PATGEN_CTL, val);
	rb = ret == 0 ? hh983_deser_ind_read(client, data->deser_addr, DES_PATGEN_PAGE, DES_PATGEN_CTL) : ret;
	if (ret < 0 || rb != val) {
		dev_warn(&client->dev, "test pattern %s: the deserializer did not take it (%d, read back %d)\n",
			 name, ret, rb);
		/* Leave nothing half on: the off sequence, as after any pattern. */
		data->pat_des = val;
		data->pat_name = name;
		hh983_pat_end(data, "error");
		ret = ret < 0 ? ret : -EIO;
		goto out;
	}
	data->pat_des = val;
	data->pat_name = name;
	if (data->pat_kick_held) {
		/* The 988 runs its own pattern on its own raster now: the 983 generator back. A failed
		 * write stays owed (poll, off); the pattern stays on meanwhile. */
		msleep(KICK_STEP_MS);
		if (hh983_pat_kick_off(data) < 0)
			dev_warn(&client->dev, "test pattern: the 983 generator did not go back; retried while polling\n");
	}
	strscpy(data->pat_owner, owner, sizeof(data->pat_owner));
	data->pat_count++;
	data->pat_until = jiffies + hh983_pat_timeout() * HZ;
	mod_delayed_work(system_wq, &data->pat_work, hh983_pat_timeout() * HZ);
	dev_info(&client->dev, "test pattern %s on the deserializer (owner %s, ends in %u s unless extended)\n",
		 name, owner[0] ? owner : "-", hh983_pat_timeout());
out:
	mutex_unlock(&data->diag_lock);
	return ret < 0 ? ret : count;
}

static DEVICE_ATTR_RO(timing);
static DEVICE_ATTR_RO(timing_overrides);
static DEVICE_ATTR_RW(pattern);

static struct attribute *hh983_diag_attrs[] = {
	&dev_attr_timing.attr,
	&dev_attr_timing_overrides.attr,
	&dev_attr_pattern.attr,
	NULL,
};

static const struct attribute_group hh983_diag_group = {
	.name = "diag",
	.attrs = hh983_diag_attrs,
};

/* Every mode's poll runs through here: one iteration at a time under
 * diag_lock, so a diag read never lands in the middle of one. */
static void hh983_poll_work_fn(struct work_struct *work)
{
	struct hh983_data *data = container_of(work, struct hh983_data, link_work.work);

	mutex_lock(&data->diag_lock);
	if (data->pat_kick_held)
		hh983_pat_kick_off(data);            /* a kick-start's restore that failed */
	hh983_pat_owed_reset(data);             /* before the guards look at the returned video */
	data->poll_fn(work);
	data->polls++;
	if (data->mode != 1)
		hh983_pat_link_back(data);      /* mode 1 does it after its link check */
	if (!data->pat_des && !data->pat_off_pending && data->pat_cooldown > 0)
		data->pat_cooldown--;
	mutex_unlock(&data->diag_lock);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
static int hh983_probe(struct i2c_client *client)
#else
static int hh983_probe(struct i2c_client *client, const struct i2c_device_id *id)
#endif
{
	struct hh983_data *data;
	int ret;

	dev_info(&client->dev, "HH983 FPDLink serializer probe (config_mode=%d)\n", config_mode);

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	data->deser_addr = 0x2C;  /* Default deserializer address */
	mutex_init(&data->diag_lock);
	INIT_DELAYED_WORK(&data->pat_work, hh983_pat_timeout_fn);
	data->mode = config_mode;
	i2c_set_clientdata(client, data);

	/* Skip probe-time recovery for both modes.
	 * The HPD toggle + digital reset in hh983_recover_link() tears down
	 * the DP link that vc4-kms-v3d has already established during boot,
	 * causing the display to go black seconds after boot messages appear.
	 * Recovery should only be triggered by the link monitor on actual
	 * video loss events, not unconditionally at probe.
	 */

	switch (data->mode) {
	case 0:
		ret = hh983_init_mode_984(data);
		break;
	case 1:
		ret = hh983_init_mode_988(data);
		break;
	case 2:
		ret = hh983_init_mode_988_video(data);
		break;
	default:
		dev_err(&client->dev, "Invalid config_mode %d (use 0, 1 or 2)\n", data->mode);
		return -EINVAL;
	}

	if (ret < 0) {
		dev_err(&client->dev, "Initialization failed: %d\n", ret);
		return ret;
	}

	data->initialized = true;
	hh983_check_link_status(data);

	/* Link monitoring and APB interrupt unmasking are only needed for
	 * mode 1 (988) where HDMI-switch recovery is supported.  Mode 0
	 * (984) matches the old driver behavior: configure registers and
	 * leave the existing DP link undisturbed.  Mode 2 does neither in
	 * phase 1: no delayed work is started and APB_SINK_0_INT_MASK is
	 * left at its default, so poll_interval_ms has no effect there.
	 * Whether a mode-2 monitor is needed is decided from bench evidence
	 * (does the QVue come back on its own after a Pi reboot?), not up
	 * front -- see plan 4.3.
	 */
	if (data->mode == 1) {
		hh983_detect_silicon(data);

		/* Unmask SINK_0 video interrupts so SINK_0_INT_CAUSE fires on
		 * NO_VIDEO / VIDEO_DETECT / VIDEO_MODE_CHANGE events.
		 * Default mask is 0x79 (most events masked).  CS1.0 only.
		 */
		if (data->dp_events)
			hh983_apb_write(client, APB_SINK_0_INT_MASK, 0x00);

		/* Clear any DP events from boot training before starting monitor */
		hh983_clear_dp_events(data);

		/* Start link monitoring */
		data->link_up = true;
		data->poll_fn = hh983_link_work_fn;
		INIT_DELAYED_WORK(&data->link_work, hh983_poll_work_fn);
		hh983_poll_owner = data;
		if (poll_interval_ms > 0)
			schedule_delayed_work(&data->link_work,
					      msecs_to_jiffies(poll_interval_ms));
	} else if (data->mode == 2 && dtg_check) {
		/* Mode 2 arms nothing else: no APB unmask, no SINK events, no
		 * recovery path.  The only reason it polls at all is the DTG
		 * wedge, which would otherwise leave the panel black with
		 * nothing watching. */
		data->guard_dtg_count = 0;
		data->guard_wedged = false;
		data->guard_wedge_armed = false;
		data->poll_fn = hh983_des988_dtg_work_fn;
		INIT_DELAYED_WORK(&data->link_work, hh983_poll_work_fn);
		hh983_poll_owner = data;
		if (poll_interval_ms > 0)
			schedule_delayed_work(&data->link_work,
					      msecs_to_jiffies(poll_interval_ms));
	} else if (data->mode == 0 && dp_guard) {
		/* Start in the "down" state: after a reboot the shutdown hook
		 * has left the 984 stream cut and the 984 DTG is usually wedged
		 * by the outage, so the first stable VP sync triggers a restore
		 * (DTG pulse + stream enable).  The existing DP link is not
		 * touched.
		 */
		data->guard_video_up = false;
		data->guard_up_count = 0;
		data->guard_dtg_count = 0;
		data->guard_wedged = false;
		data->guard_wedge_armed = false;
		/* Sets dp_events, which is "CS1.0" here: the guard kicks the DP
		 * RX only on later silicon. */
		hh983_detect_silicon(data);
		data->poll_fn = hh983_dp_guard_work_fn;
		INIT_DELAYED_WORK(&data->link_work, hh983_poll_work_fn);
		hh983_poll_owner = data;
		if (poll_interval_ms > 0)
			schedule_delayed_work(&data->link_work,
					      msecs_to_jiffies(poll_interval_ms));
		if (poll_interval_ms > 2000)
			dev_warn(&client->dev,
				 "dp_guard needs poll_interval_ms <= 2000 to cut the stream within the panel tolerance (~5 s)\n");
	}

	/* diag/timing, diag/timing_overrides: read on request (display-hub) */
	data->snap_timing.buf = devm_kzalloc(&client->dev, PAGE_SIZE, GFP_KERNEL);
	data->snap_overrides.buf = devm_kzalloc(&client->dev, PAGE_SIZE, GFP_KERNEL);
	if (data->snap_timing.buf && data->snap_overrides.buf &&
	    sysfs_create_group(&client->dev.kobj, &hh983_diag_group) == 0)
		data->diag_group = true;
	else
		dev_warn(&client->dev, "diag/ attributes not created\n");

	dev_info(&client->dev, "HH983 initialization successful (mode=%d, poll=%s%s%s)\n",
		 data->mode,
		 (poll_interval_ms > 0 && (data->mode == 1 ||
					   (data->mode == 0 && dp_guard) ||
					   (data->mode == 2 && dtg_check))) ? "on" : "off",
		 (data->mode == 0 && dp_guard) ? ", dp_guard" : "",
		 (dtg_check && ((data->mode == 0 && dp_guard) ||
				data->mode == 1 || data->mode == 2))
			? (dtg_recover ? ", dtg_check" : ", dtg_check(log-only)") : "");
	return 0;
}

/* System shutdown/reboot: DP video is about to disappear for tens of seconds.
 * Cut the 984 video stream now so the eDP panel idles instead of latching
 * black on the distorted timing; probe() restores it after the reboot.
 */
static void hh983_shutdown(struct i2c_client *client)
{
	struct hh983_data *data = i2c_get_clientdata(client);

	if (!data || !data->initialized)
		return;

	if (data->mode == 0 && dp_guard) {
		cancel_delayed_work_sync(&data->link_work);
		dev_info(&client->dev, "shutdown: cutting 984 video stream\n");
		mutex_lock(&data->diag_lock);
		hh983_guard_cut_stream(data);
		mutex_unlock(&data->diag_lock);
	} else if (data->mode == 2 && dtg_check) {
		/* Stop the wedge poll; mode 2 owns no stream state to unwind. */
		cancel_delayed_work_sync(&data->link_work);
	}
}

static void hh983_remove(struct i2c_client *client)
{
	struct hh983_data *data = i2c_get_clientdata(client);

	dev_info(&client->dev, "HH983 driver removed\n");

	/* No diag read may start or still run past this point (sysfs drains them) */
	if (data && data->diag_group) {
		sysfs_remove_group(&client->dev.kobj, &hh983_diag_group);
		data->diag_group = false;
	}
	/* A test pattern still on: off before the driver goes (its timeout would go with it). */
	if (data) {
		cancel_delayed_work_sync(&data->pat_work);
		if (data->initialized && (data->pat_des || data->pat_kick_held)) {
			mutex_lock(&data->diag_lock);
			hh983_pat_end(data, "remove");
			hh983_pat_kick_off(data);       /* a kick-start's owed restore, pattern or not */
			mutex_unlock(&data->diag_lock);
		}
	}

	if (data && data->initialized) {
		/* Stop link monitor before tearing down hardware
		 * (only initialized for mode 1 and for mode 0 with dp_guard)
		 */
		if (data->mode == 1 || (data->mode == 0 && dp_guard) ||
		    (data->mode == 2 && dtg_check)) {
			hh983_poll_owner = NULL;
			cancel_delayed_work_sync(&data->link_work);
		}

		/* Mode 2 armed no interrupt chain and owns no reset: it only
		 * enabled pass-through.  Tearing down what was never set up
		 * would be noise, and the digital reset below would drop a
		 * running video link on a plain module reload, so mode 2 stops
		 * here.
		 */
		if (data->mode == 2) {
			if (ib_touch) {
				/* Disarm what ib_touch armed, source end first, as
				 * mode 1 does -- but no digital reset: the video
				 * link stays up across a module reload. */
				hh983_write_deser_reg(client, data->deser_addr,
						      DES988_RX_INTN_CTL, 0x00);
				usleep_range(2000, 3000);
				hh983_write_reg(client, SER_INTERRUPT_CTL, 0x00);
				hh983_write_reg(client, SER_INTERRUPT_CTRL, 0x00);
				hh983_write_reg(client, SER_GPIO4_CONFIG, 0x00);
				hh983_write_reg(client, SER_TARGET_ALIAS2, 0x00);
				dev_info(&client->dev,
					 "Mode 2: OLED-IB touch route and interrupts disarmed, link left running\n");
				return;
			}
			dev_info(&client->dev,
				 "Mode 2: nothing to tear down, link left running\n");
			return;
		}

		/* Tear down the full interrupt chain in reverse order.
		 * Just disabling GPIO4 leaves REM_INT and INTB_IN active,
		 * which can latch an interrupt that persists across
		 * rmmod/modprobe and holds GPIO4 stuck LOW on next probe.
		 */
		if (data->mode == 1) {
			/* Disable 988 INTB_IN forwarding first (source end) */
			hh983_write_deser_reg(client, data->deser_addr,
					      DES988_RX_INTN_CTL, 0x00);
			usleep_range(2000, 3000);
		} else if (data->mode == 0) {
			/* Disable 984 INTB forwarding */
			hh983_write_deser_reg(client, data->deser_addr,
					      DES984_INTB_ENABLE, 0x00);
			usleep_range(2000, 3000);
		}

		/* Disable global INTB output */
		hh983_write_reg(client, SER_INTERRUPT_CTL, 0x00);

		/* Disable REM_INT */
		hh983_write_reg(client, SER_INTERRUPT_CTRL, 0x00);

		/* Disable GPIO4 REM_INT forwarding */
		hh983_write_reg(client, SER_GPIO4_CONFIG, 0x00);

		/* Digital reset to force a clean link state (2026-03-03, when
		 * probe() still ran a recovery -- reset + HPD toggle -- that
		 * re-established the FPD-Link and DP paths afterwards; probe no
		 * longer does, see there).
		 *
		 * Not when the 983HH's RH850 owns DP HPD (the same test as the DP
		 * kick, dp_kick_skipped): on those profiles the RH850 installed
		 * the EDID in the 983's slot and brought the DP receiver up, and a
		 * digital reset puts the 983's built-in "HH983" EDID back and
		 * drops the DP link. Nothing on the Pi restores that: the next
		 * probe does no recovery, and the DIP script sees the profile
		 * still running and skips its re-init, so the panel stayed black
		 * across a Pi reboot (.19, 983_manager v01.29, 2026-11-30). A
		 * driver reload there now leaves the 983 as the RH850 set it.
		 */
		if (hh983_rh850_owns_hpd(client)) {
			dev_info(&client->dev,
				 "RH850 owns DP HPD: no digital reset on remove, the 983 stays as the RH850 set it\n");
		} else {
			hh983_write_reg(client, SER_RESET_CTL, SER_DIGITAL_RESET_0);
			dev_info(&client->dev, "Digital reset issued for clean state on next probe\n");
		}
	}
}

static const struct i2c_device_id hh983_id[] = {
	{ "hh983-serializer", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, hh983_id);

static const struct of_device_id hh983_of_match[] = {
	{ .compatible = "ti,hh983-serializer" },
	{ }
};
MODULE_DEVICE_TABLE(of, hh983_of_match);

static struct i2c_driver hh983_driver = {
	.probe = hh983_probe,
	.remove = hh983_remove,
	.shutdown = hh983_shutdown,
	.id_table = hh983_id,
	.driver = {
		.name = "hh983-serializer",
		.of_match_table = hh983_of_match,
	},
};

module_i2c_driver(hh983_driver);

MODULE_DESCRIPTION("HH983 FPDLink Serializer Driver (983+984 / 983+988 / 983+988 video only)");
MODULE_AUTHOR("Albert David");
MODULE_LICENSE("GPL");
