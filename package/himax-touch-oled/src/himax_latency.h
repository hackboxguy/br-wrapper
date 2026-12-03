/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Optional touch-latency instrumentation for the Himax touch drivers.
 *
 * Off by default: with latency_trace=0 every hook returns after one
 * READ_ONCE() and the primary IRQ handler behaves exactly like the kernel's
 * default (wake the IRQ thread). Enable at runtime:
 *
 *   echo 1 > /sys/module/<module>/parameters/latency_trace
 *   cat /proc/<module>_latency      # drains the records collected so far
 *
 * One record per touch report (input frame), CLOCK_MONOTONIC ns:
 *   irq     primary (hard) IRQ handler — the touch controller asserted INT
 *   thread  IRQ thread started (himax_ts_work)
 *   read    touch data read over I2C
 *   pre     just before the input events are reported
 *   post    just after input_sync() (evdev timestamps lie in [pre, post])
 *
 * latency_irq_timestamp=1 additionally stamps the input events with the
 * INT time (input_set_timestamp), as recommended for touch drivers; the
 * default keeps the existing behaviour (stamped at input_sync()).
 */
#ifndef HIMAX_LATENCY_H
#define HIMAX_LATENCY_H

#include <linux/input.h>
#include <linux/interrupt.h>

int  himax_lat_init(void);
void himax_lat_exit(void);

irqreturn_t himax_lat_hardirq(int irq, void *dev_id);
void himax_lat_thread_start(void);
void himax_lat_read_done(void);
void himax_lat_report_begin(struct input_dev *dev, unsigned int fingers);
void himax_lat_report_end(void);

#endif /* HIMAX_LATENCY_H */
