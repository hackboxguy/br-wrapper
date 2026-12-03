# himax-touch-oledib

Linux touchscreen driver for the **Himax HX8530** on the **17" OLED-IB**
(2560x1440), reached over a TI DS90UH983 serializer + DS90UH988 deserializer
(FPD-Link IV) from a Raspberry Pi 4. Built from Himax's sample code **A09.23**
(`Sample_code_A09.23_HX8530_Harman_SDC17_20260602`) as `himax_oledib.ko`, DT
compatible `himax,hxoledib`.

## Why not himax-touch-oled

The OLED-IB's controller shipped without valid firmware; Himax provided
`HX8530-LC118 HARMAN SDC_1700 20261022` (255 KB), flashed on 2026-10-23 through
this driver's debug node (`echo t <file> > /proc/android_touch/debug`, file in
`/lib/firmware`; 22.6 s, both CRCs pass, survives a power cycle). The
A09.21-based `himax_oled` reads that firmware's touch information from the
wrong addresses (16704 x 61022, 128 TX) and refuses it. The OTS-OLED keeps
`himax_oled`, which carries its register map and mirrored axes.

`himax_oled`, `himax_mmi` and this module register the same i2c driver name
and the same `/proc/android_touch`: exactly one may be loaded. micropanel's
`pi-config-txt.sh` selects this one for display type `oled-ib-17`.

## Changes to the Himax sample code

- `himax_ic_HX8530.c`: `hx8530_cascaded_arch_check()` falls off its end
  without `return ret;`; `strlcpy` -> `strscpy` (gone from 6.12).
- `himax_platform.c`: compatible `himax,hxoledib` (was `himax,hxcommon`);
  the I2C platform variant is the one built (`himax_platform_I2C.*`).
  It also binds `himax,hxoled`, the himax-touch-oled node: the display file
  that names the overlay is device-owned and survives an A/B update, so an
  OLED-IB updated in place keeps that node. Without `himax,display-coords`
  in the DT (that node has none) the panel's 2560x1440 is used. micropanel
  loads this module only for `oled-ib-17`, so the OTS-OLED, whose node this
  also is, never gets it.
- `himax_common.c`: **sense on after probe when there is no reset line.**
  The board routes no RESX to the controller. The flash check leaves the chip
  in safe mode (`0x900000A8 = 0x0C`) and the driver's reset cannot take it out,
  so it never senses. With no `himax,RESX` in the DT the driver now calls
  `fp_sense_on()` (what `echo senseonoff,1 > /proc/android_touch/debug` does):
  `0x0C` -> `0x05`, touches reported.
- `himax_common.c`: **`fixed_touch_size` module parameter, default 64.** The
  20261022 firmware reports each contact's real size (one finger ~56, five
  fingers median 129, up to 225, past the declared 0..200). The driver sends it
  as touch major, width major and pressure, and Qt draws a touch that many
  pixels wide, so lines were thick and uneven. Every contact now reports 64,
  as `himax_oled` does on the OTS-OLED (59a82dc; that firmware sends no real
  contact size). `0` reports the chip's own size, clamped to
  200. Changeable at run time:
  `echo 0 | sudo tee /sys/module/himax_oledib/parameters/fixed_touch_size`.
- `himax_debug.c`: **reading `/proc/android_touch/vendor` no longer resets the
  chip**, as in `himax_oled` (53edb4c). The read ran config_reload_enable,
  power_on_init, read_FW_ver and touch_information; with Display Settings open
  (it polled the file every 10 s) the HX8530 was re-initialised every 10 s and
  a touch firmware flash beside it failed. The file now prints what the probe
  read.

## Known

- `echo v > /proc/android_touch/debug` reports all-zero versions ("FW fail
  reload done"): the reload flag the driver polls never appears. Touch is not
  affected; asked of Himax.
- Orientation not yet verified corner by corner; A09.23 does not parse
  `touchscreen-inverted-x/y`.

## Hardware path and config

As `himax-touch-oled`'s OLED-IB section: `dtoverlay=himax-touch-oledib`,
`options hh983-serializer config_mode=2 ib_touch=1`,
`softdep himax_oledib pre: hh983-serializer`.

## Touch-latency instrumentation (optional, off by default)

`src/himax_latency.[ch]` (identical in himax-touch, himax-touch-oled and
himax-touch-oledib) timestamps each touch report at the stages of the
driver. Off by default: then the only change is a primary IRQ handler that
does what the kernel's default one does (wake the IRQ thread) after one
flag test, and every hook returns after one flag test.

```sh
M=himax_oledib
echo 1 > /sys/module/$M/parameters/latency_trace
cat /proc/${M}_latency        # drains: seq fingers irq thread read pre post (CLOCK_MONOTONIC ns)
```

| Field | Taken at |
|---|---|
| `irq` | primary IRQ handler: the controller asserted INT |
| `thread` | IRQ thread enters `himax_ts_work()` (0 for irq in polling mode) |
| `read` | `himax_touch_get()` returned (I2C read of the report) |
| `pre` / `post` | around `himax_finger_report/leave()`, i.e. around `input_sync()` |

`latency_irq_timestamp=1` additionally stamps the input events with the INT
time (`input_set_timestamp()`, as upstream recommends) instead of the
`input_sync()` time; Android's input statistics then include the I2C read.

The tapster USB touch actuator (github.com/hackboxguy/tapster) reads this
with `tapsterctl latency --evdev=… --driver-trace=/proc/${M}_latency` and
splits the tap → touch-event latency into controller / IRQ / I2C / input
stages. First result on display-pi4 (himax_mmi, 2026-12-03, 100 taps):
tip → INT 27.0 ms median, INT → thread 0.02 ms, **I2C read 7.14 ms (every
frame)**, read → input_sync 0.05 ms; total 34.4 ms. Verified on that unit:
no change in touch behaviour or latency with the trace off. himax_oled and
himax_oledib are build-tested only (same hooks; no new compiler warnings).
