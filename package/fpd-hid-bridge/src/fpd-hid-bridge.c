// SPDX-License-Identifier: GPL-2.0
/*
 * fpd-hid-bridge: expose the remote display's touch and control over the Pi4's
 * USB-C gadget port, for the case where a PC (not the Pi) feeds the 983's DP
 * input.
 *
 *   himax evdev (MT protocol B) --> /dev/hidgT  HID touch screen (report ID 1), this file,
 *                                               on the main thread
 *   /dev/hidgC (64-byte vendor reports) <--> the control channels 0-3, control.c, on its own
 *                                               thread (docs/hid-control-protocol.md)
 *
 * The HID report descriptors are generated here too (--print-touch-desc,
 * --print-ctrl-desc) so that the gadget script and the reports cannot drift.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"

#define MAX_CONTACTS 10
#define TOUCH_REPORT_ID 1
#define TOUCH_FEATURE_ID 2

struct opts o = {
	.touch_name = "himax-touchscreen",
	.hidg_touch = "/dev/hidg0",
	.hidg_ctrl = "/dev/hidg1",
	.hidg_ctrl_fd = -1,
	.als_sock = "/tmp/als-dimmer.sock",
	.hub_sock = "/run/display-hub/display-hub.sock",
	.gadget_dir = "/sys/kernel/config/usb_gadget/fpdhid",
	.usb_if = "usb0",
	.leases = "/run/fpd-usb-dhcp.leases",
	.web_port = 80,
	.sysfs_params = "/sys/module/hh983_serializer/parameters",
	.udc_dir = "/sys/class/udc",
	.width_mm = 323,
	.height_mm = 182,
	.profile = "pc-source",
};

atomic_int stop_flag;
/* Set when a hidg node reports the gadget gone (ENODEV, EPIPE, end of file; ESHUTDOWN once
 * link_recover() finds the gadget gone): the bridge exits 1 and systemd's Restart=on-failure
 * brings it back on the re-created gadget (0.1.0 kept stale fds after a manual
 * fpd-usb-gadget.sh down/up and stopped answering). A host reset alone (ESHUTDOWN, the gadget
 * still bound) is ridden out in place: rig, 14.6", the NUC's boot reset the link twice. */
atomic_int fatal_flag;

int gadget_gone(int err)
{
	return err == ENODEV || err == ESHUTDOWN || err == EPIPE;
}

static int read_word(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "re");
	int ok = f && fgets(buf, (int)len, f);

	if (f)
		fclose(f);
	if (!ok)
		return -1;
	buf[strcspn(buf, " \t\r\n")] = 0;
	return 0;
}

unsigned long node_rdev(int fd)
{
	struct stat st;

	return fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) ? (unsigned long)st.st_rdev : 0;
}

static double mono_s(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* 0: the gadget is still there (UDC bound, the same node); -1: gone */
static int gadget_still_there(const char *path, unsigned long rdev, char *udc, size_t len)
{
	char p[512];
	struct stat st;

	snprintf(p, sizeof(p), "%s/UDC", o.gadget_dir);
	if (read_word(p, udc, len) < 0 || !udc[0])
		return -1;
	if (path && (stat(path, &st) < 0 || (rdev && (unsigned long)st.st_rdev != rdev)))
		return -1;
	return 0;
}

int link_recover(const char *who, int *fd, const char *path, unsigned long rdev, struct link_resets *lr)
{
	double t0 = mono_s();
	char udc[128], p[512], state[64];
	int i, k = 0;

	if (lr->quiet) {   /* the same reset, f_hid's burst of failed reads */
		if (++lr->quiet > LINK_QUIET_MAX) {
			LOG("%s: no report through for %.0f s after the host reset the link, exiting",
			    who, t0 - lr->since);
			return -1;
		}
	} else {
		for (i = 0; i < lr->n; i++)   /* the resets of the last 30 s */
			if (t0 - lr->at[i] < 30)
				lr->at[k++] = lr->at[i];
		lr->n = k;
		if (lr->n >= LINK_RESETS_MAX) {
			LOG("%s: the host reset the link %d times within 30 s, exiting", who, lr->n);
			return -1;
		}
		lr->at[lr->n++] = t0;
		lr->quiet = 1;
		lr->since = t0;
		LOG("%s: the host reset the link; waiting until it configures the device again", who);
	}
	for (;;) {
		usleep(200 * 1000);   /* the UDC state is stale for a moment after the reset */
		if (stop)
			return -1;
		if (gadget_still_there(path, rdev, udc, sizeof(udc)) < 0) {
			LOG("%s: the gadget is gone, exiting", who);
			return -1;
		}
		snprintf(p, sizeof(p), "%s/%s/state", o.udc_dir, udc);
		if (read_word(p, state, sizeof(state)) == 0 && !strcmp(state, "configured"))
			break;
	}
	if (path) {
		int nfd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);

		if (nfd < 0) {
			LOG("%s: reopen %s: %s, exiting", who, path, strerror(errno));
			return -1;
		}
		close(*fd);
		*fd = nfd;
	}
	DBG("%s: node reopened", who);
	return 0;
}

void link_ok(const char *who, struct link_resets *lr)
{
	if (!lr->quiet)
		return;
	LOG("%s: link back after %.1f s (first report through)", who, mono_s() - lr->since);
	lr->quiet = 0;
}

void logf_(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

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

/*
 * The touch descriptor is 8 + 67 * slots + 48 bytes with 2-byte ranges: 726 for 10 slots (the
 * 12.3" himax), at most 856 with 4-byte ranges. It once had a 512-byte buffer: from 7 slots on,
 * the builder wrote over its own length and on past the struct, and the host saw garbage items
 * at byte 512, a short input report and -75 (EOVERFLOW) on every touch. d1 now refuses to write
 * past the end, and a descriptor that did not fit is never printed.
 */
#define DESC_MAX 1024

struct desc { int n, overflow; uint8_t b[DESC_MAX]; };

static void d1(struct desc *d, uint8_t tag, int nbytes, uint32_t v)
{
	/* short item; nbytes 0,1,2,4 */
	uint8_t sz = nbytes == 4 ? 3 : (uint8_t)nbytes;

	if (d->n + 1 + nbytes > DESC_MAX) {
		d->overflow = 1;
		return;
	}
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
	d->overflow = 0;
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

#define CTRL_REPORT_LEN 64

static void build_ctrl_desc(struct desc *d)
{
	d->n = 0;
	d->overflow = 0;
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

/* ------------------------------------------------------------------- main */

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [options]\n"
		"  --print-touch-desc      write the touch HID report descriptor to stdout\n"
		"  --print-ctrl-desc       write the control HID report descriptor to stdout\n"
		"  --print-touch-len       print the touch report length\n"
		"  --test-touch=SLOTS,MAXX,MAXY   with --print-touch-desc/-len only: use these touch\n"
		"                          limits instead of opening a device (host tests)\n"
		"  --touch-name=NAME       input device name (default himax-touchscreen)\n"
		"  --touch-dev=PATH        input device node (overrides --touch-name)\n"
		"  --hidg-touch=PATH       (default /dev/hidg0)\n"
		"  --hidg-ctrl=PATH        (default /dev/hidg1)\n"
		"  --hidg-ctrl-fd=N        use the inherited fd N as the control node (tests)\n"
		"  --als-sock=PATH         (default /tmp/als-dimmer.sock)\n"
		"  --hub-sock=PATH         (default /run/display-hub/display-hub.sock)\n"
		"  --gadget-dir=PATH       configfs gadget, for get_info (default .../usb_gadget/fpdhid)\n"
		"  --usb-if=NAME           the USB network interface (default usb0)\n"
		"  --leases=PATH           fpd-usb-dhcp's lease file (default /run/fpd-usb-dhcp.leases)\n"
		"  --web-port=N            display-hub-web's port, for web_url (default 80)\n"
		"  --sysfs-params=PATH     hh983_serializer parameters (link_status without the hub)\n"
		"  --udc-dir=PATH          the UDC class directory (default /sys/class/udc)\n"
		"  --i2c=PATH              ignored since 0.2.0 (the display is reached through display-hub)\n"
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
		{ "hidg-ctrl-fd", required_argument, 0, 18 },
		{ "hub-sock", required_argument, 0, 19 },
		{ "gadget-dir", required_argument, 0, 20 },
		{ "usb-if", required_argument, 0, 21 },
		{ "leases", required_argument, 0, 22 },
		{ "web-port", required_argument, 0, 23 },
		{ "sysfs-params", required_argument, 0, 24 },
		{ "udc-dir", required_argument, 0, 25 },
		{ "test-touch", required_argument, 0, 26 },
		{ "help", no_argument, 0, 'h' },
		{ 0, 0, 0, 0 }
	};
	struct touch t;
	struct desc d;
	struct ctrl_ctx cx;
	pthread_t ctid;
	int c, tfd = -1, cfd = -1, have_touch, have_ctrl_thread = 0;
	unsigned long trdev = 0;
	struct link_resets tresets = { .n = 0 };
	uint8_t rep[1 + 6 * MAX_CONTACTS + 3];
	const char *test_touch = NULL;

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
		case 9:
			LOG("--i2c is ignored since 0.2.0: the bridge reaches the display through display-hub");
			break;
		case 10: o.width_mm = atoi(optarg); break;
		case 11: o.height_mm = atoi(optarg); break;
		case 12: o.swap_xy = 1; break;
		case 13: o.invert_x = 1; break;
		case 14: o.invert_y = 1; break;
		case 15: o.no_grab = 1; break;
		case 16: o.no_touch = 1; break;
		case 17: o.profile = optarg; break;
		case 18: o.hidg_ctrl_fd = atoi(optarg); break;
		case 19: o.hub_sock = optarg; break;
		case 20: o.gadget_dir = optarg; break;
		case 21: o.usb_if = optarg; break;
		case 22: o.leases = optarg; break;
		case 23: o.web_port = atoi(optarg); break;
		case 24: o.sysfs_params = optarg; break;
		case 25: o.udc_dir = optarg; break;
		case 26: test_touch = optarg; break;
		case 'v': o.verbose = 1; break;
		default: usage(argv[0]); return c == 'h' ? 0 : 2;
		}
	}

	if (print == P_CTRL) {
		build_ctrl_desc(&d);
		if (d.overflow)
			return 1;
		return fwrite(d.b, 1, d.n, stdout) == (size_t)d.n ? 0 : 1;
	}
	memset(&t, 0, sizeof(t));
	t.fd = -1;
	if (test_touch) {
		if (print != P_TOUCH && print != P_LEN) {
			fprintf(stderr, "--test-touch works only with --print-touch-desc/-len\n");
			return 2;
		}
		if (sscanf(test_touch, "%d,%d,%d", &t.slots, &t.ax.max, &t.ay.max) != 3 ||
		    t.ax.max < 1 || t.ay.max < 1) {
			fprintf(stderr, "--test-touch=SLOTS,MAXX,MAXY\n");
			return 2;
		}
		if (t.slots < 1 || t.slots > MAX_CONTACTS)   /* the clamp touch_open applies */
			t.slots = t.slots < 1 ? 1 : MAX_CONTACTS;
		have_touch = 1;
	} else {
		have_touch = !o.no_touch && touch_open(&t) == 0;
	}
	if (print == P_TOUCH || print == P_LEN) {
		if (!have_touch)
			return 1;
		if (print == P_LEN) {
			printf("%d\n", touch_report_len(&t));
			return 0;
		}
		build_touch_desc(&t, &d);
		if (d.overflow) {
			LOG("touch: the report descriptor does not fit in %d bytes", DESC_MAX);
			return 1;
		}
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
		else
			trdev = node_rdev(tfd);
	}
	if (o.hidg_ctrl_fd >= 0) {
		cfd = o.hidg_ctrl_fd;
		if (fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL) | O_NONBLOCK) < 0) {
			LOG("--hidg-ctrl-fd=%d: %s (control disabled)", cfd, strerror(errno));
			cfd = -1;
		}
	} else {
		cfd = open(o.hidg_ctrl, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (cfd < 0)
			LOG("%s: %s (control disabled)", o.hidg_ctrl, strerror(errno));
	}
	if (tfd < 0 && cfd < 0)
		return 1;
	LOG("fpd-hid-bridge %s (%s): touch %s, control %s", BRIDGE_VERSION, o.profile,
	    o.no_touch ? "not used" : have_touch && tfd >= 0 ? "on" : "off", cfd >= 0 ? "on" : "off");
	if (cfd >= 0) {
		cx.cfd = cfd;
		cx.rdev = node_rdev(cfd);
		cx.ti = (struct touch_info){ have_touch ? t.slots : 0, have_touch ? out_max_x(&t) : 0,
					     have_touch ? out_max_y(&t) : 0 };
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
				link_ok("touch", &tresets);
			} else if (w < 0 && errno == EAGAIN) {
				t.eagain++;
			} else if (w < 0 && errno == ESHUTDOWN) {
				if (link_recover("touch", &tfd, o.hidg_touch, trdev, &tresets) < 0 && !stop) {
					set_fatal();
					set_stop();
				}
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
