# himax-touch-oled

Single-IC Linux touchscreen driver for the **Himax HX8530(C)** TDDI on the
**OLED-OTS 17.3"** panel, reached over a TI DS90UB983 serializer + DS90UB984
deserializer (FPD-Link IV) from a Raspberry Pi 4.

## Why a separate package (not part of himax-touch)

`himax-touch` builds `himax_mmi.ko` as a *multi-chip* driver (HX83180/81/92/93).
HX8530 is deliberately excluded from that build: it needs chip-specific struct
members and PRODUCT_TYPE validation that conflict with the HX831xx cores. This
package builds HX8530 as the **only** IC, so those defines are consistent.

To let the two coexist on one image, this package uses a distinct module name
(`himax_oled`) and DT compatible (`himax,hxoled`). Only the board whose overlay
is enabled loads its driver.

## Hardware path

The HX8530 sits on the **984's second local I2C bus (Port 1)**, physically at
**0x49**. Plain FPD-Link I2C pass-through only reaches the 984's Port 0, so the
touch is invisible by default. The `hh983-serializer` driver, in **mode 0**
(983+984) with **`ots_touch=1`**, programs a 983 target-alias that hops the
transaction to the deserializer's I2C Port 1 and remaps physical 0x49 to the
host-visible **0x48** this driver probes. Proven on the bench: the driver reads
the chip ID back as `HX8530C`.

It is a multi-die part (master + slave). All dies are reached through the single
external address via a SID prefix byte (`0xC0|device`); there is only ever one
I2C address on the bus.

## Enabling on the OTS-OLED board (only)

In `/boot/firmware/config.txt`:

```
dtoverlay=hh983-serializer
dtoverlay=himax-touch-oled
```

In `/etc/modprobe.d/` (note: config_mode=0, not the 1 used by the 988 boards):

```
options hh983-serializer config_mode=0 ots_touch=1
```

Do **not** also enable `dtoverlay=himax-touch` or force-load `himax_mmi` on this
board; the two touch drivers are mutually exclusive per board.

## 17" OLED-IB board

The OLED-IB carries the same HX8530 at the same physical 0x49 on the
deserializer's I2C Port 1, but behind a **988** that the 983HH's RH850 aliases
from its strapped 0x38 to 0x2C in 983 target slot 0. Mode 1 would overwrite
that slot, so the board runs mode 2 with `ib_touch=1`, which routes the touch
through slot 2 instead:

```
dtoverlay=himax-touch-oled
options hh983-serializer config_mode=2 ib_touch=1
```

(`pi-config-txt.sh --type=oled-ib-17` writes both.) On the first OLED-IB unit
(2026-10-20) the route and the chip ID (`HX8530C`) were fine but the
controller's config block held power-up SRAM noise -- its touch firmware/config
had not loaded -- so probe now refuses implausible touch information instead of
sizing its buffers from it.

## Touch-latency instrumentation (optional, off by default)

`src/himax_latency.[ch]` (identical in himax-touch, himax-touch-oled and
himax-touch-oledib) timestamps each touch report at the stages of the
driver. Off by default: then the only change is a primary IRQ handler that
does what the kernel's default one does (wake the IRQ thread) after one
flag test, and every hook returns after one flag test.

```sh
M=himax_oled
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

## Files

- `src/` – HX8530-only build (`obj-m := himax_oled.o`, `CONFIG_TOUCHSCREEN_HIMAX_IC_HX8530`).
- `dts/himax-touch-oled-overlay.dts` – binds `himax,hxoled` at 0x48, IRQ GPIO17.
- `himax-touch-oled.mk`, `Config.in` – Buildroot metadata (misc-tools builds it
  through `custom-pi-kernel-builder` when `KERNEL=1`).
