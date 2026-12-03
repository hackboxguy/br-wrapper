# himax-touch

Himax TDDI touch driver (`himax_mmi.ko`, HX8318x/HX8319x) for the FPDLink
displays; see `src/Makefile` for the chips built in.

## Touch-latency instrumentation (optional, off by default)

`src/himax_latency.[ch]` (identical in himax-touch, himax-touch-oled and
himax-touch-oledib) timestamps each touch report at the stages of the
driver. Off by default: then the only change is a primary IRQ handler that
does what the kernel's default one does (wake the IRQ thread) after one
flag test, and every hook returns after one flag test.

```sh
M=himax_mmi   # himax_oled / himax_oledib in the sibling packages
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
