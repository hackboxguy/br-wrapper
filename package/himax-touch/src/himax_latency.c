// SPDX-License-Identifier: GPL-2.0
/*
 * Optional touch-latency instrumentation for the Himax touch drivers.
 * See himax_latency.h.
 */
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "himax_latency.h"

static bool latency_trace;
module_param(latency_trace, bool, 0644);
MODULE_PARM_DESC(latency_trace, "Record per-report touch latency timestamps (default 0)");

static bool latency_irq_timestamp;
module_param(latency_irq_timestamp, bool, 0644);
MODULE_PARM_DESC(latency_irq_timestamp,
		 "Stamp input events with the touch IRQ time instead of input_sync time (default 0)");

#define HX_LAT_RING  2048U /* power of two; ~5 records per tap */
#define HX_LAT_LINE  96U

struct hx_lat_rec {
	u64 irq, thread, read, pre, post;
	u32 seq;
	u8  fingers;
};

static DEFINE_SPINLOCK(hx_lat_lock);
static struct hx_lat_rec hx_lat_ring[HX_LAT_RING];
static unsigned int hx_lat_head, hx_lat_tail; /* free-running */
static u32 hx_lat_seq, hx_lat_lost;

/* Current report (only the IRQ thread / polling work writes these). */
static u64 hx_lat_irq_ns; /* written by the hard IRQ, consumed by the thread */
static struct hx_lat_rec hx_lat_cur;
static bool hx_lat_active;

static struct proc_dir_entry *hx_lat_proc;

irqreturn_t himax_lat_hardirq(int irq, void *dev_id)
{
	(void)irq;
	(void)dev_id;
	if (READ_ONCE(latency_trace) || READ_ONCE(latency_irq_timestamp))
		WRITE_ONCE(hx_lat_irq_ns, ktime_get_ns());
	return IRQ_WAKE_THREAD; /* same as the kernel's default primary handler */
}

void himax_lat_thread_start(void)
{
	/* Level-triggered + IRQF_ONESHOT: the line stays masked until the
	 * thread returns, so the hard IRQ cannot overwrite hx_lat_irq_ns
	 * while this report is processed. Polling mode has no IRQ: irq = 0.
	 */
	u64 irq = READ_ONCE(hx_lat_irq_ns);

	WRITE_ONCE(hx_lat_irq_ns, 0);
	hx_lat_active = READ_ONCE(latency_trace);
	if (!hx_lat_active) {
		hx_lat_cur.irq = irq; /* still needed for latency_irq_timestamp */
		return;
	}
	memset(&hx_lat_cur, 0, sizeof(hx_lat_cur));
	hx_lat_cur.irq = irq;
	hx_lat_cur.thread = ktime_get_ns();
}

void himax_lat_read_done(void)
{
	if (hx_lat_active)
		hx_lat_cur.read = ktime_get_ns();
}

void himax_lat_report_begin(struct input_dev *dev, unsigned int fingers)
{
	if (READ_ONCE(latency_irq_timestamp) && hx_lat_cur.irq != 0 && dev != NULL)
		input_set_timestamp(dev, ns_to_ktime(hx_lat_cur.irq));
	if (!hx_lat_active)
		return;
	hx_lat_cur.fingers = fingers > 255U ? 255U : (u8)fingers;
	hx_lat_cur.pre = ktime_get_ns();
}

void himax_lat_report_end(void)
{
	unsigned long flags;

	if (!hx_lat_active)
		return;
	hx_lat_cur.post = ktime_get_ns();
	hx_lat_active = false;

	spin_lock_irqsave(&hx_lat_lock, flags);
	hx_lat_cur.seq = hx_lat_seq++;
	if (hx_lat_head - hx_lat_tail >= HX_LAT_RING) {
		hx_lat_tail++; /* drop the oldest */
		hx_lat_lost++;
	}
	hx_lat_ring[hx_lat_head % HX_LAT_RING] = hx_lat_cur;
	hx_lat_head++;
	spin_unlock_irqrestore(&hx_lat_lock, flags);
}

/* /proc/<module>_latency: open() drains the ring into a text snapshot. */
struct hx_lat_snap {
	size_t len;
	char   buf[];
};

static int hx_lat_open(struct inode *inode, struct file *file)
{
	size_t cap = (HX_LAT_RING + 2U) * HX_LAT_LINE;
	struct hx_lat_snap *s = vmalloc(sizeof(*s) + cap);
	struct hx_lat_rec *recs;
	unsigned int n = 0, i;
	unsigned long flags;
	u32 lost;

	(void)inode;
	if (s == NULL)
		return -ENOMEM;
	recs = kmalloc_array(HX_LAT_RING, sizeof(*recs), GFP_KERNEL);
	if (recs == NULL) {
		vfree(s);
		return -ENOMEM;
	}

	spin_lock_irqsave(&hx_lat_lock, flags);
	while (hx_lat_tail != hx_lat_head && n < HX_LAT_RING) {
		recs[n++] = hx_lat_ring[hx_lat_tail % HX_LAT_RING];
		hx_lat_tail++;
	}
	lost = hx_lat_lost;
	hx_lat_lost = 0;
	spin_unlock_irqrestore(&hx_lat_lock, flags);

	s->len = scnprintf(s->buf, cap, "# trace=%d irq_ts=%d lost=%u\n# seq fingers irq thread read pre post\n",
			   READ_ONCE(latency_trace) ? 1 : 0,
			   READ_ONCE(latency_irq_timestamp) ? 1 : 0, lost);
	for (i = 0; i < n; i++)
		s->len += scnprintf(s->buf + s->len, cap - s->len,
				    "%u %u %llu %llu %llu %llu %llu\n", recs[i].seq,
				    recs[i].fingers, recs[i].irq, recs[i].thread,
				    recs[i].read, recs[i].pre, recs[i].post);
	kfree(recs);
	file->private_data = s;
	return 0;
}

static ssize_t hx_lat_read(struct file *file, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct hx_lat_snap *s = file->private_data;

	return simple_read_from_buffer(ubuf, count, ppos, s->buf, s->len);
}

static int hx_lat_release(struct inode *inode, struct file *file)
{
	(void)inode;
	vfree(file->private_data);
	return 0;
}

static const struct proc_ops hx_lat_proc_ops = {
	.proc_open    = hx_lat_open,
	.proc_read    = hx_lat_read,
	.proc_release = hx_lat_release,
	.proc_lseek   = default_llseek,
};

int himax_lat_init(void)
{
	/* Per-module name, so two Himax variants can never collide. */
	hx_lat_proc = proc_create(KBUILD_MODNAME "_latency", 0444, NULL, &hx_lat_proc_ops);
	if (hx_lat_proc == NULL)
		pr_warn(KBUILD_MODNAME ": cannot create /proc/" KBUILD_MODNAME "_latency\n");
	return 0; /* instrumentation is optional: never fail the driver */
}

void himax_lat_exit(void)
{
	proc_remove(hx_lat_proc);
	hx_lat_proc = NULL;
}
