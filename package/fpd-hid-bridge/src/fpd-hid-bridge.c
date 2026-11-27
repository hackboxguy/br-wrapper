// SPDX-License-Identifier: GPL-2.0
/*
 * fpd-hid-bridge: expose the remote display's touch and control over the Pi4's
 * USB-C gadget port, for the case where a PC (not the Pi) feeds the 983's DP
 * input.
 *
 *   himax evdev (MT protocol B) --> /dev/hidgT  HID touch screen (report ID 1)
 *   /dev/hidgC (64-byte vendor reports) <--> JSON commands:
 *       channel 0: bridge commands (get_info, link_status, panel_power, ...)
 *       channel 1: als-dimmer JSON, forwarded verbatim to its unix socket
 *
 * Control framing, both directions, one 64-byte report per fragment:
 *   [0] channel  [1] sequence  [2] flags (bit0 first, bit1 last)  [3] length
 *   [4..63] payload (up to 60 bytes)
 * A message is the concatenation of fragments from "first" to "last"; the
 * reply carries the request's sequence number.
 *
 * The HID report descriptors are generated here too (--print-touch-desc,
 * --print-ctrl-desc) so that the gadget script and the reports cannot drift.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define BRIDGE_VERSION "0.2.0-pre"

#define MAX_CONTACTS 10
#define TOUCH_REPORT_ID 1
#define TOUCH_FEATURE_ID 2
#define CTRL_REPORT_LEN 64
#define CTRL_HDR_LEN 4
#define CTRL_PAYLOAD (CTRL_REPORT_LEN - CTRL_HDR_LEN)
#define CTRL_FIRST 0x01
#define CTRL_LAST 0x02
#define CTRL_MSG_MAX 8192

enum { CH_BRIDGE = 0, CH_ALS = 1 };

struct opts {
	const char *touch_name;
	const char *touch_dev;
	const char *hidg_touch;
	const char *hidg_ctrl;
	const char *als_sock;
	const char *i2c_dev;
	int width_mm, height_mm;
	int swap_xy, invert_x, invert_y;
	int no_grab;
	int no_touch;
	const char *profile;
	int verbose;
};

static struct opts o = {
	.touch_name = "himax-touchscreen",
	.hidg_touch = "/dev/hidg0",
	.hidg_ctrl = "/dev/hidg1",
	.als_sock = "/tmp/als-dimmer.sock",
	.i2c_dev = "/dev/i2c-1",
	.width_mm = 323,
	.height_mm = 182,
	.profile = "pc-source",
};

/* Shared by the two threads and set from the signal handler: C11 atomics (lock-free, so safe in
 * a handler; volatile sig_atomic_t is only safe within one thread - ThreadSanitizer reported
 * the race). */
static atomic_int stop_flag;
/* Set when a hidg node reports the gadget gone (ENODEV, ESHUTDOWN, EPIPE): the bridge exits 1
 * and systemd's Restart=on-failure brings it back on the re-created gadget (0.1.0 kept stale
 * fds after a manual fpd-usb-gadget.sh down/up and stopped answering). */
static atomic_int fatal_flag;
#define stop atomic_load(&stop_flag)
#define fatal atomic_load(&fatal_flag)
#define set_stop() atomic_store(&stop_flag, 1)
#define set_fatal() atomic_store(&fatal_flag, 1)

static int gadget_gone(int err)
{
	return err == ENODEV || err == ESHUTDOWN || err == EPIPE;
}

static void logf_(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}
#define LOG(...) logf_(__VA_ARGS__)
#define DBG(...) do { if (o.verbose) logf_(__VA_ARGS__); } while (0)

/* ------------------------------------------------------------------ touch */

struct axis { int min, max; };

struct touch {
	int fd;
	int slots;
	struct axis ax, ay;
	int cur_slot;
	struct {
		int active;      /* finger down in the latest evdev frame */
		int reported;    /* host has seen it down and not yet up */
		int x, y;
	} c[MAX_CONTACTS];
	int dirty;           /* a frame waits for the host */
	unsigned long frames, sent, werr, eagain;
};

static int find_touch_dev(char *path, size_t len)
{
	char p[128], name[128];

	for (int i = 0; i < 32; i++) {
		FILE *f;

		snprintf(p, sizeof(p), "/sys/class/input/event%d/device/name", i);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (fgets(name, sizeof(name), f)) {
			name[strcspn(name, "\n")] = 0;
			if (!strcmp(name, o.touch_name)) {
				fclose(f);
				snprintf(path, len, "/dev/input/event%d", i);
				return 0;
			}
		}
		fclose(f);
	}
	return -1;
}

static int touch_open(struct touch *t)
{
	char path[64];
	struct input_absinfo ai;

	memset(t, 0, sizeof(*t));
	if (o.touch_dev)
		snprintf(path, sizeof(path), "%s", o.touch_dev);
	else if (find_touch_dev(path, sizeof(path))) {
		LOG("touch: no input device named \"%s\"", o.touch_name);
		return -1;
	}
	t->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (t->fd < 0) {
		LOG("touch: %s: %s", path, strerror(errno));
		return -1;
	}
	if (ioctl(t->fd, EVIOCGABS(ABS_MT_SLOT), &ai) == 0)
		t->slots = ai.maximum + 1;
	if (t->slots < 1 || t->slots > MAX_CONTACTS)
		t->slots = t->slots < 1 ? 1 : MAX_CONTACTS;
	if (ioctl(t->fd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0)
		t->ax = (struct axis){ ai.minimum, ai.maximum };
	if (ioctl(t->fd, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0)
		t->ay = (struct axis){ ai.minimum, ai.maximum };
	if (t->ax.max <= t->ax.min || t->ay.max <= t->ay.min) {
		LOG("touch: %s has no usable MT X/Y range", path);
		close(t->fd);
		return -1;
	}
	DBG("touch: %s slots=%d x=%d..%d y=%d..%d", path, t->slots,
	    t->ax.min, t->ax.max, t->ay.min, t->ay.max);
	return 0;
}

/* Logical ranges the host sees, after an optional swap. */
static int out_max_x(const struct touch *t)
{
	return o.swap_xy ? t->ay.max - t->ay.min : t->ax.max - t->ax.min;
}

static int out_max_y(const struct touch *t)
{
	return o.swap_xy ? t->ax.max - t->ax.min : t->ay.max - t->ay.min;
}

/* ---- descriptor builder */

struct desc { uint8_t b[512]; int n; };

static void d1(struct desc *d, uint8_t tag, int nbytes, uint32_t v)
{
	/* short item; nbytes 0,1,2,4 */
	uint8_t sz = nbytes == 4 ? 3 : (uint8_t)nbytes;

	d->b[d->n++] = (uint8_t)(tag | sz);
	for (int i = 0; i < nbytes; i++)
		d->b[d->n++] = (uint8_t)(v >> (8 * i));
}

/* Main/global/local item tags (size bits cleared). */
#define USAGE_PAGE   0x04
#define USAGE        0x08
#define COLLECTION   0xA0
#define END_COLL     0xC0
#define REPORT_ID    0x84
#define LOG_MIN      0x14
#define LOG_MAX      0x24
#define PHYS_MIN     0x34
#define PHYS_MAX     0x44
#define UNIT_EXP     0x54
#define UNIT         0x64
#define REP_SIZE     0x74
#define REP_COUNT    0x94
#define INPUT        0x80
#define OUTPUT       0x90
#define FEATURE      0xB0

static int nb(uint32_t v) { return v <= 0x7F ? 1 : v <= 0x7FFF ? 2 : 4; }

static void build_touch_desc(const struct touch *t, struct desc *d)
{
	int mx = out_max_x(t), my = out_max_y(t);
	int pw = o.swap_xy ? o.height_mm : o.width_mm;
	int ph = o.swap_xy ? o.width_mm : o.height_mm;

	d->n = 0;
	d1(d, USAGE_PAGE, 1, 0x0D);          /* Digitizer */
	d1(d, USAGE, 1, 0x04);               /* Touch Screen */
	d1(d, COLLECTION, 1, 0x01);          /* Application */
	d1(d, REPORT_ID, 1, TOUCH_REPORT_ID);
	for (int i = 0; i < t->slots; i++) {
		d1(d, USAGE_PAGE, 1, 0x0D);
		d1(d, USAGE, 1, 0x22);       /* Finger */
		d1(d, COLLECTION, 1, 0x02);  /* Logical */
		d1(d, UNIT_EXP, 1, 0);
		d1(d, UNIT, 1, 0);
		d1(d, PHYS_MIN, 1, 0);
		d1(d, PHYS_MAX, 1, 0);
		d1(d, LOG_MIN, 1, 0);
		d1(d, LOG_MAX, 1, 1);
		d1(d, REP_SIZE, 1, 1);
		d1(d, REP_COUNT, 1, 1);
		d1(d, USAGE, 1, 0x42);       /* Tip Switch */
		d1(d, INPUT, 1, 0x02);
		d1(d, REP_SIZE, 1, 7);
		d1(d, INPUT, 1, 0x03);       /* padding */
		d1(d, REP_SIZE, 1, 8);
		d1(d, LOG_MAX, 1, MAX_CONTACTS - 1);
		d1(d, USAGE, 1, 0x51);       /* Contact Identifier */
		d1(d, INPUT, 1, 0x02);
		d1(d, USAGE_PAGE, 1, 0x01);  /* Generic Desktop */
		d1(d, REP_SIZE, 1, 16);
		d1(d, UNIT_EXP, 1, 0x0E);    /* 10^-2 */
		d1(d, UNIT, 1, 0x11);        /* cm -> 0.1 mm per count */
		d1(d, LOG_MAX, nb(mx), mx);
		d1(d, PHYS_MAX, nb(pw * 10), pw * 10);
		d1(d, USAGE, 1, 0x30);       /* X */
		d1(d, INPUT, 1, 0x02);
		d1(d, LOG_MAX, nb(my), my);
		d1(d, PHYS_MAX, nb(ph * 10), ph * 10);
		d1(d, USAGE, 1, 0x31);       /* Y */
		d1(d, INPUT, 1, 0x02);
		d1(d, END_COLL, 0, 0);
	}
	d1(d, USAGE_PAGE, 1, 0x0D);
	d1(d, UNIT_EXP, 1, 0x0C);            /* 10^-4 */
	d1(d, UNIT, 2, 0x1001);              /* seconds -> 100 us */
	d1(d, PHYS_MAX, 4, 0xFFFF);
	d1(d, LOG_MAX, 4, 0xFFFF);
	d1(d, REP_SIZE, 1, 16);
	d1(d, REP_COUNT, 1, 1);
	d1(d, USAGE, 1, 0x56);               /* Scan Time */
	d1(d, INPUT, 1, 0x02);
	d1(d, UNIT_EXP, 1, 0);
	d1(d, UNIT, 1, 0);
	d1(d, PHYS_MAX, 1, 0);
	d1(d, LOG_MAX, 1, MAX_CONTACTS);
	d1(d, REP_SIZE, 1, 8);
	d1(d, USAGE, 1, 0x54);               /* Contact Count */
	d1(d, INPUT, 1, 0x02);
	d1(d, REPORT_ID, 1, TOUCH_FEATURE_ID);
	d1(d, LOG_MAX, 1, MAX_CONTACTS);
	d1(d, USAGE, 1, 0x55);               /* Contact Count Maximum */
	d1(d, FEATURE, 1, 0x02);
	d1(d, END_COLL, 0, 0);
}

static void build_ctrl_desc(struct desc *d)
{
	d->n = 0;
	d1(d, USAGE_PAGE, 2, 0xFF00);        /* vendor */
	d1(d, USAGE, 1, 0x01);
	d1(d, COLLECTION, 1, 0x01);
	d1(d, LOG_MIN, 1, 0);
	d1(d, LOG_MAX, 2, 0xFF);
	d1(d, REP_SIZE, 1, 8);
	d1(d, REP_COUNT, 1, CTRL_REPORT_LEN);
	d1(d, USAGE, 1, 0x02);
	d1(d, INPUT, 1, 0x02);
	d1(d, USAGE, 1, 0x03);
	d1(d, OUTPUT, 1, 0x02);
	d1(d, END_COLL, 0, 0);
}

static int touch_report_len(const struct touch *t)
{
	return 1 + 6 * t->slots + 2 + 1;
}

static int scale(int v, struct axis a, int invert)
{
	if (v < a.min)
		v = a.min;
	if (v > a.max)
		v = a.max;
	v -= a.min;
	return invert ? (a.max - a.min) - v : v;
}

/*
 * Build the next report: every contact that is down, plus every contact the
 * host still believes is down but which has lifted (sent once with tip 0).
 */
static int touch_build(const struct touch *t, uint8_t *r)
{
	struct timespec ts;
	int n = 0, len = touch_report_len(t);
	uint16_t scan;

	memset(r, 0, len);
	r[0] = TOUCH_REPORT_ID;
	for (int i = 0; i < t->slots; i++) {
		int x, y;
		uint8_t *e;

		if (!t->c[i].active && !t->c[i].reported)
			continue;
		x = scale(t->c[i].x, t->ax, o.invert_x);
		y = scale(t->c[i].y, t->ay, o.invert_y);
		if (o.swap_xy) {
			int tmp = x;

			x = y;
			y = tmp;
		}
		e = &r[1 + 6 * n++];
		e[0] = t->c[i].active ? 1 : 0;
		e[1] = (uint8_t)i;
		e[2] = (uint8_t)x;
		e[3] = (uint8_t)(x >> 8);
		e[4] = (uint8_t)y;
		e[5] = (uint8_t)(y >> 8);
	}
	clock_gettime(CLOCK_MONOTONIC, &ts);
	scan = (uint16_t)((ts.tv_sec * 10000ull) + ts.tv_nsec / 100000);
	r[1 + 6 * t->slots] = (uint8_t)scan;
	r[2 + 6 * t->slots] = (uint8_t)(scan >> 8);
	r[3 + 6 * t->slots] = (uint8_t)n;
	return len;
}

static void touch_sent(struct touch *t)
{
	for (int i = 0; i < t->slots; i++)
		t->c[i].reported = t->c[i].active;
	t->dirty = 0;
}

/* After SYN_DROPPED: re-read the whole MT state from the kernel. */
static void touch_resync(struct touch *t)
{
	struct { uint32_t code; int32_t v[MAX_CONTACTS]; } req;
	int codes[] = { ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y };
	struct input_absinfo ai;

	for (unsigned k = 0; k < 3; k++) {
		req.code = codes[k];
		if (ioctl(t->fd, EVIOCGMTSLOTS(sizeof(req)), &req) < 0)
			return;
		for (int i = 0; i < t->slots; i++) {
			if (k == 0)
				t->c[i].active = req.v[i] >= 0;
			else if (k == 1)
				t->c[i].x = req.v[i];
			else
				t->c[i].y = req.v[i];
		}
	}
	if (ioctl(t->fd, EVIOCGABS(ABS_MT_SLOT), &ai) == 0)
		t->cur_slot = ai.value;
	t->dirty = 1;
}

/* Returns -1 when the device went away. */
static int touch_read(struct touch *t)
{
	struct input_event ev[64];
	ssize_t n;
	static int dropped;

	while ((n = read(t->fd, ev, sizeof(ev))) > 0) {
		for (size_t i = 0; i < n / sizeof(ev[0]); i++) {
			struct input_event *e = &ev[i];

			if (e->type == EV_SYN && e->code == SYN_DROPPED) {
				dropped = 1;
				continue;
			}
			if (dropped) {
				if (e->type == EV_SYN && e->code == SYN_REPORT) {
					dropped = 0;
					touch_resync(t);
				}
				continue;
			}
			if (e->type == EV_ABS) {
				int s = t->cur_slot;

				switch (e->code) {
				case ABS_MT_SLOT:
					t->cur_slot = e->value;
					break;
				case ABS_MT_TRACKING_ID:
					if (s >= 0 && s < t->slots)
						t->c[s].active = e->value >= 0;
					break;
				case ABS_MT_POSITION_X:
					if (s >= 0 && s < t->slots)
						t->c[s].x = e->value;
					break;
				case ABS_MT_POSITION_Y:
					if (s >= 0 && s < t->slots)
						t->c[s].y = e->value;
					break;
				}
			} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
				t->dirty = 1;
				t->frames++;
			}
		}
	}
	if (n < 0 && errno == ENODEV)
		return -1;
	return 0;
}

/* ---------------------------------------------------------------- control */

struct msgbuf { char d[CTRL_MSG_MAX + 1]; size_t n; int ch, seq, active; };

static int ctrl_send(int fd, int ch, int seq, const char *msg, size_t len)
{
	size_t off = 0;

	do {
		uint8_t r[CTRL_REPORT_LEN] = { 0 };
		size_t k = len - off > CTRL_PAYLOAD ? CTRL_PAYLOAD : len - off;
		struct pollfd p = { .fd = fd, .events = POLLOUT };

		r[0] = (uint8_t)ch;
		r[1] = (uint8_t)seq;
		r[2] = (off == 0 ? CTRL_FIRST : 0) | (off + k == len ? CTRL_LAST : 0);
		r[3] = (uint8_t)k;
		memcpy(&r[4], msg + off, k);
		/* the host reads replies promptly; give it up to 1 s per fragment */
		if (poll(&p, 1, 1000) <= 0) {
			LOG("ctrl: host not reading, reply dropped");
			return -1;
		}
		if (write(fd, r, sizeof(r)) != sizeof(r)) {
			if (gadget_gone(errno) && !fatal) {
				LOG("ctrl: write: %s: the gadget is gone, exiting", strerror(errno));
				set_fatal();
				set_stop();
			} else {
				LOG("ctrl: write: %s", strerror(errno));
			}
			return -1;
		}
		off += k;
	} while (off < len);
	return 0;
}

static int ctrl_replyf(int fd, int ch, int seq, const char *fmt, ...)
{
	char buf[CTRL_MSG_MAX];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return -1;
	if ((size_t)n >= sizeof(buf))
		n = sizeof(buf) - 1;
	return ctrl_send(fd, ch, seq, buf, n);
}

/* ---- tiny JSON helpers: the bridge's own commands are flat objects */

static int json_str(const char *j, const char *key, char *out, size_t len)
{
	char pat[64];
	const char *p, *e;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(j, pat);
	if (!p)
		return -1;
	p = strchr(p + strlen(pat), ':');
	if (!p)
		return -1;
	p = strchr(p, '"');
	if (!p)
		return -1;
	e = strchr(++p, '"');
	if (!e || (size_t)(e - p) >= len)
		return -1;
	memcpy(out, p, e - p);
	out[e - p] = 0;
	return 0;
}

static int json_int(const char *j, const char *key, long *out)
{
	char pat[64], *end;
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(j, pat);
	if (!p)
		return -1;
	p = strchr(p + strlen(pat), ':');
	if (!p)
		return -1;
	p++;
	while (*p == ' ')
		p++;
	if (!strncmp(p, "true", 4)) {
		*out = 1;
		return 0;
	}
	if (!strncmp(p, "false", 5)) {
		*out = 0;
		return 0;
	}
	*out = strtol(p, &end, 0);
	return end == p ? -1 : 0;
}

/* ---- I2C to the remote display, through the 983/988 pass-through */

/*
 * Only the display-side devices the bridge needs. The serializer (0x18), the
 * deserializer (0x2C) and the touch controller (0x48) belong to the kernel
 * drivers and are never addressed from here.
 */
#define ADDR_DISP_MCU 0x66
#define ADDR_983_MCU  0x67

static int i2c_xfer(uint8_t addr, const uint8_t *w, int wn, uint8_t *r, int rn)
{
	struct i2c_msg m[2];
	struct i2c_rdwr_ioctl_data x = { .msgs = m, .nmsgs = 0 };
	int fd, ret;

	if (addr != ADDR_DISP_MCU && addr != ADDR_983_MCU)
		return -EPERM;
	fd = open(o.i2c_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (wn > 0)
		m[x.nmsgs++] = (struct i2c_msg){ addr, 0, (uint16_t)wn, (uint8_t *)w };
	if (rn > 0)
		m[x.nmsgs++] = (struct i2c_msg){ addr, I2C_M_RD, (uint16_t)rn, r };
	ret = ioctl(fd, I2C_RDWR, &x) < 0 ? -errno : 0;
	close(fd);
	return ret;
}

/* RH850 register interface: 16-bit big-endian sub-address. */
static int mcu_read(uint8_t addr, uint16_t reg, uint8_t *r, int n)
{
	uint8_t w[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };

	return i2c_xfer(addr, w, 2, r, n);
}

static int mcu_write1(uint8_t addr, uint16_t reg, uint8_t v)
{
	uint8_t w[3] = { (uint8_t)(reg >> 8), (uint8_t)reg, v };

	return i2c_xfer(addr, w, 3, NULL, 0);
}

static const char *fmt_mcu_version(uint8_t addr, char *buf, size_t len)
{
	uint8_t v[8];

	/* page 0x00: [0..1] firmware version BCD-ish, [2..7] build date/time */
	if (mcu_read(addr, 0x0000, v, sizeof(v)) < 0) {
		snprintf(buf, len, "null");
		return buf;
	}
	snprintf(buf, len,
		 "{\"version\":\"%x.%02x\",\"build\":\"%02x%02x-%02x-%02x %02x:%02x\"}",
		 v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
	return buf;
}

static long read_param(const char *name)
{
	char p[128], b[32];
	FILE *f;
	long v = -1;

	snprintf(p, sizeof(p), "/sys/module/hh983_serializer/parameters/%s", name);
	f = fopen(p, "r");
	if (!f)
		return -1;
	if (fgets(b, sizeof(b), f))
		v = strtol(b, NULL, 0);
	fclose(f);
	return v;
}

static void display_type(char *out, size_t len)
{
	const char *files[] = { "/boot/firmware/micropanel-display.txt",
				"/boot/firmware/config.txt" };
	char line[256];

	snprintf(out, len, "unknown");
	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		FILE *f = fopen(files[i], "r");

		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			const char *k = strstr(line, "micropanel-display-type:");

			if (k) {
				k += strlen("micropanel-display-type:");
				while (*k == ' ')
					k++;
				snprintf(out, len, "%s", k);
				out[strcspn(out, "\r\n ")] = 0;
				fclose(f);
				return;
			}
		}
		fclose(f);
	}
}

static void bridge_cmd(int cfd, int seq, const char *msg, const struct touch *t)
{
	char cmd[48], dt[64], v1[96], v2[96];
	long on;

	if (json_str(msg, "command", cmd, sizeof(cmd))) {
		ctrl_replyf(cfd, CH_BRIDGE, seq,
			    "{\"status\":\"error\",\"message\":\"no command\"}");
		return;
	}
	if (!strcmp(cmd, "get_info")) {
		display_type(dt, sizeof(dt));
		ctrl_replyf(cfd, CH_BRIDGE, seq,
			    "{\"status\":\"success\",\"data\":{\"bridge\":\"%s\","
			    "\"display_type\":\"%s\",\"touch\":{\"contacts\":%d,"
			    "\"max_x\":%d,\"max_y\":%d,\"width_mm\":%d,\"height_mm\":%d},"
			    "\"serializer\":{\"config_mode\":%ld,\"unique_id3\":%ld,"
			    "\"mask_id_rev\":%ld},\"display_mcu\":%s,\"ser_mcu\":%s,"
			    "\"profile\":\"%s\"}}",
			    BRIDGE_VERSION, dt, t ? t->slots : 0,
			    t ? out_max_x(t) : 0, t ? out_max_y(t) : 0,
			    o.width_mm, o.height_mm, read_param("config_mode"),
			    read_param("ser_unique_id3"), read_param("ser_mask_id_rev"),
			    fmt_mcu_version(ADDR_DISP_MCU, v1, sizeof(v1)),
			    fmt_mcu_version(ADDR_983_MCU, v2, sizeof(v2)), o.profile);
	} else if (!strcmp(cmd, "link_status")) {
		ctrl_replyf(cfd, CH_BRIDGE, seq,
			    "{\"status\":\"success\",\"data\":{\"dp_kick_count\":%ld,"
			    "\"link_lost_count\":%ld,\"link_retrain_count\":%ld,"
			    "\"bus_wedge_count\":%ld,\"bus_reset_count\":%ld}}",
			    read_param("dp_kick_count"), read_param("link_lost_count"),
			    read_param("link_retrain_count"), read_param("bus_wedge_count"),
			    read_param("bus_reset_count"));
	} else if (!strcmp(cmd, "panel_power")) {
		uint8_t st;

		if (json_int(msg, "on", &on) == 0) {
			if (mcu_write1(ADDR_DISP_MCU, 0x0200, on ? 1 : 0) < 0) {
				ctrl_replyf(cfd, CH_BRIDGE, seq,
					    "{\"status\":\"error\",\"message\":\"display MCU write failed\"}");
				return;
			}
		}
		if (mcu_read(ADDR_DISP_MCU, 0x0100, &st, 1) < 0)
			ctrl_replyf(cfd, CH_BRIDGE, seq,
				    "{\"status\":\"error\",\"message\":\"display MCU read failed\"}");
		else
			ctrl_replyf(cfd, CH_BRIDGE, seq,
				    "{\"status\":\"success\",\"data\":{\"on\":%d}}", st);
	} else {
		ctrl_replyf(cfd, CH_BRIDGE, seq,
			    "{\"status\":\"error\",\"message\":\"unknown command %s\"}", cmd);
	}
}

/* ---- als-dimmer tunnel: one request in flight, one reply line back */

static int als_fd = -1;

static int als_connect(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };

	if (als_fd >= 0)
		return 0;
	als_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (als_fd < 0)
		return -1;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", o.als_sock);
	if (connect(als_fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(als_fd);
		als_fd = -1;
		return -1;
	}
	return 0;
}

static void als_cmd(int cfd, int seq, const char *msg, size_t len)
{
	char reply[CTRL_MSG_MAX];
	size_t n = 0;

	for (int attempt = 0; attempt < 2; attempt++) {
		struct timespec t0, now;

		if (als_connect()) {
			ctrl_replyf(cfd, CH_ALS, seq,
				    "{\"status\":\"error\",\"message\":\"als-dimmer not reachable\"}");
			return;
		}
		if (send(als_fd, msg, len, MSG_NOSIGNAL) != (ssize_t)len ||
		    send(als_fd, "\n", 1, MSG_NOSIGNAL) != 1) {
			close(als_fd);
			als_fd = -1;
			continue;   /* stale connection: reconnect once */
		}
		n = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			struct pollfd p = { .fd = als_fd, .events = POLLIN };
			ssize_t k;
			char *nl;

			clock_gettime(CLOCK_MONOTONIC, &now);
			if ((now.tv_sec - t0.tv_sec) * 1000 +
			    (now.tv_nsec - t0.tv_nsec) / 1000000 > 2000)
				break;
			if (poll(&p, 1, 200) <= 0)
				continue;
			k = recv(als_fd, reply + n, sizeof(reply) - 1 - n, 0);
			if (k <= 0)
				break;
			n += k;
			reply[n] = 0;
			nl = memchr(reply, '\n', n);
			if (nl) {
				ctrl_send(cfd, CH_ALS, seq, reply, nl - reply);
				return;
			}
			if (n == sizeof(reply) - 1)
				break;
		}
		close(als_fd);
		als_fd = -1;
		break;
	}
	ctrl_replyf(cfd, CH_ALS, seq,
		    "{\"status\":\"error\",\"message\":\"no reply from als-dimmer\"}");
}

static void ctrl_handle(int cfd, struct msgbuf *m, const struct touch *t)
{
	m->d[m->n] = 0;
	DBG("ctrl: ch%d seq%d <- %s", m->ch, m->seq, m->d);
	if (m->ch == CH_BRIDGE)
		bridge_cmd(cfd, m->seq, m->d, t);
	else if (m->ch == CH_ALS)
		als_cmd(cfd, m->seq, m->d, m->n);
	else
		ctrl_replyf(cfd, m->ch, m->seq,
			    "{\"status\":\"error\",\"message\":\"unknown channel\"}");
}

static void ctrl_read(int cfd, struct msgbuf *m, const struct touch *t)
{
	uint8_t r[CTRL_REPORT_LEN];
	ssize_t n;

	while ((n = read(cfd, r, sizeof(r))) > 0) {
		size_t k;

		if (stop)
			return;
		if (n < CTRL_HDR_LEN)
			continue;
		k = r[3];
		if (k > (size_t)n - CTRL_HDR_LEN)
			k = n - CTRL_HDR_LEN;
		if (r[2] & CTRL_FIRST) {
			m->n = 0;
			m->ch = r[0];
			m->seq = r[1];
			m->active = 1;
		} else if (!m->active || r[0] != m->ch || r[1] != m->seq) {
			continue;   /* fragment of a message we did not see start */
		}
		if (m->n + k > CTRL_MSG_MAX) {
			m->active = 0;
			ctrl_replyf(cfd, r[0], r[1],
				    "{\"status\":\"error\",\"message\":\"message too long\"}");
			continue;
		}
		memcpy(m->d + m->n, &r[4], k);
		m->n += k;
		if (r[2] & CTRL_LAST) {
			m->active = 0;
			ctrl_handle(cfd, m, t);
		}
	}
	if (n < 0 && gadget_gone(errno) && !fatal) {
		LOG("ctrl: read: %s: the gadget is gone, exiting", strerror(errno));
		set_fatal();
		set_stop();
	}
}

/* ---- control thread: all control work off the touch path (review R1). The touch loop in
 * main() never waits for a control request (the als-dimmer tunnel alone may take 2 s). The
 * thread reads only the touch geometry, which main() writes once before starting it. */
struct ctrl_ctx { int cfd; const struct touch *t; };

static void *ctrl_thread(void *arg)
{
	struct ctrl_ctx *cx = arg;
	struct msgbuf *m = calloc(1, sizeof(*m));

	if (!m) {
		LOG("ctrl: out of memory");
		return NULL;
	}
	while (!stop) {
		struct pollfd p = { .fd = cx->cfd, .events = POLLIN };
		int r = poll(&p, 1, 1000);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			LOG("ctrl: poll: %s", strerror(errno));
			break;
		}
		if (r > 0 && (p.revents & (POLLIN | POLLERR | POLLHUP)))
			ctrl_read(cx->cfd, m, cx->t);
	}
	free(m);
	return NULL;
}

/* ------------------------------------------------------------------- main */

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [options]\n"
		"  --print-touch-desc      write the touch HID report descriptor to stdout\n"
		"  --print-ctrl-desc       write the control HID report descriptor to stdout\n"
		"  --print-touch-len       print the touch report length\n"
		"  --touch-name=NAME       input device name (default himax-touchscreen)\n"
		"  --touch-dev=PATH        input device node (overrides --touch-name)\n"
		"  --hidg-touch=PATH       (default /dev/hidg0)\n"
		"  --hidg-ctrl=PATH        (default /dev/hidg1)\n"
		"  --als-sock=PATH         (default /tmp/als-dimmer.sock)\n"
		"  --i2c=PATH              (default /dev/i2c-1)\n"
		"  --width-mm=N --height-mm=N   active area (default 323 x 182)\n"
		"  --swap-xy --invert-x --invert-y\n"
		"  --no-grab               leave the touch device to local readers too\n"
		"  --no-touch              control only: no touch device, no touch gadget node (service profile)\n"
		"  --profile=NAME          pc-source | service, reported by get_info (default pc-source)\n"
		"  -v                      verbose\n", p);
}

static void on_sig(int s) { (void)s; set_stop(); }

int main(int argc, char **argv)
{
	enum { P_NONE, P_TOUCH, P_CTRL, P_LEN } print = P_NONE;
	static const struct option lo[] = {
		{ "print-touch-desc", no_argument, 0, 1 },
		{ "print-ctrl-desc", no_argument, 0, 2 },
		{ "print-touch-len", no_argument, 0, 3 },
		{ "touch-name", required_argument, 0, 4 },
		{ "touch-dev", required_argument, 0, 5 },
		{ "hidg-touch", required_argument, 0, 6 },
		{ "hidg-ctrl", required_argument, 0, 7 },
		{ "als-sock", required_argument, 0, 8 },
		{ "i2c", required_argument, 0, 9 },
		{ "width-mm", required_argument, 0, 10 },
		{ "height-mm", required_argument, 0, 11 },
		{ "swap-xy", no_argument, 0, 12 },
		{ "invert-x", no_argument, 0, 13 },
		{ "invert-y", no_argument, 0, 14 },
		{ "no-grab", no_argument, 0, 15 },
		{ "no-touch", no_argument, 0, 16 },
		{ "profile", required_argument, 0, 17 },
		{ "help", no_argument, 0, 'h' },
		{ 0, 0, 0, 0 }
	};
	struct touch t;
	struct desc d;
	struct ctrl_ctx cx;
	pthread_t ctid;
	int c, tfd = -1, cfd = -1, have_touch, have_ctrl_thread = 0;
	uint8_t rep[1 + 6 * MAX_CONTACTS + 3];

	while ((c = getopt_long(argc, argv, "vh", lo, NULL)) != -1) {
		switch (c) {
		case 1: print = P_TOUCH; break;
		case 2: print = P_CTRL; break;
		case 3: print = P_LEN; break;
		case 4: o.touch_name = optarg; break;
		case 5: o.touch_dev = optarg; break;
		case 6: o.hidg_touch = optarg; break;
		case 7: o.hidg_ctrl = optarg; break;
		case 8: o.als_sock = optarg; break;
		case 9: o.i2c_dev = optarg; break;
		case 10: o.width_mm = atoi(optarg); break;
		case 11: o.height_mm = atoi(optarg); break;
		case 12: o.swap_xy = 1; break;
		case 13: o.invert_x = 1; break;
		case 14: o.invert_y = 1; break;
		case 15: o.no_grab = 1; break;
		case 16: o.no_touch = 1; break;
		case 17: o.profile = optarg; break;
		case 'v': o.verbose = 1; break;
		default: usage(argv[0]); return c == 'h' ? 0 : 2;
		}
	}

	if (print == P_CTRL) {
		build_ctrl_desc(&d);
		return fwrite(d.b, 1, d.n, stdout) == (size_t)d.n ? 0 : 1;
	}
	memset(&t, 0, sizeof(t));
	t.fd = -1;
	have_touch = !o.no_touch && touch_open(&t) == 0;
	if (print == P_TOUCH || print == P_LEN) {
		if (!have_touch)
			return 1;
		if (print == P_LEN) {
			printf("%d\n", touch_report_len(&t));
			return 0;
		}
		build_touch_desc(&t, &d);
		return fwrite(d.b, 1, d.n, stdout) == (size_t)d.n ? 0 : 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	if (have_touch && !o.no_grab && ioctl(t.fd, EVIOCGRAB, 1) < 0)
		LOG("touch: EVIOCGRAB: %s (local readers keep receiving touches)",
		    strerror(errno));
	if (!o.no_touch) {
		tfd = open(o.hidg_touch, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (tfd < 0)
			LOG("%s: %s (touch disabled)", o.hidg_touch, strerror(errno));
	}
	cfd = open(o.hidg_ctrl, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (cfd < 0)
		LOG("%s: %s (control disabled)", o.hidg_ctrl, strerror(errno));
	if (tfd < 0 && cfd < 0)
		return 1;
	LOG("fpd-hid-bridge %s (%s): touch %s, control %s", BRIDGE_VERSION, o.profile,
	    o.no_touch ? "not used" : have_touch && tfd >= 0 ? "on" : "off", cfd >= 0 ? "on" : "off");
	if (cfd >= 0) {
		cx.cfd = cfd;
		cx.t = have_touch ? &t : NULL;
		if (pthread_create(&ctid, NULL, ctrl_thread, &cx) == 0)
			have_ctrl_thread = 1;
		else
			LOG("ctrl: cannot start the control thread (control disabled)");
	}

	while (!stop) {
		struct pollfd p[2];
		int np = 0, it = -1, ih = -1;

		if (have_touch && tfd >= 0) {
			it = np;
			p[np++] = (struct pollfd){ .fd = t.fd, .events = POLLIN };
			if (t.dirty) {
				ih = np;
				p[np++] = (struct pollfd){ .fd = tfd, .events = POLLOUT };
			}
		}
		/*
		 * While the host is not reading (suspended, unplugged) POLLOUT
		 * never comes; the frame stays dirty and the newest state goes
		 * out when it does. Poll with a timeout so a stuck write path
		 * cannot starve the control channel.
		 */
		if (poll(p, np, 1000) < 0) {
			if (errno == EINTR)
				continue;
			LOG("poll: %s", strerror(errno));
			break;
		}
		if (it >= 0 && (p[it].revents & (POLLIN | POLLERR | POLLHUP))) {
			if (touch_read(&t) < 0) {
				LOG("touch: device removed");
				have_touch = 0;
			}
		}
		if (have_touch && t.dirty && ih >= 0 && (p[ih].revents & POLLOUT)) {
			int len = touch_build(&t, rep);
			ssize_t w = write(tfd, rep, len);

			if (w == len) {
				touch_sent(&t);
				t.sent++;
			} else if (w < 0 && errno == EAGAIN) {
				t.eagain++;
			} else if (w < 0 && gadget_gone(errno)) {
				LOG("touch: write: %s: the gadget is gone, exiting", strerror(errno));
				set_fatal();
				set_stop();
			} else {
				t.werr++;
				DBG("touch: write: %s", w < 0 ? strerror(errno) : "short");
			}
		}
		if (o.verbose && have_touch) {
			static time_t last;
			time_t now = time(NULL);

			if (now - last >= 5) {
				last = now;
				if (t.frames || t.werr)
					DBG("touch: frames %lu sent %lu eagain %lu errors %lu",
					    t.frames, t.sent, t.eagain, t.werr);
			}
		}
	}
	set_stop();
	if (have_ctrl_thread)
		pthread_join(ctid, NULL);   /* within 1 s, plus a request in flight (<= 3 s) */
	if (have_touch)
		ioctl(t.fd, EVIOCGRAB, 0);
	LOG("fpd-hid-bridge: exit%s", fatal ? " (gadget gone)" : "");
	return fatal ? 1 : 0;
}
