/* SPDX-License-Identifier: GPL-2.0 */
/* Shared between the touch path (fpd-hid-bridge.c, main thread) and the control thread
 * (control.c). The touch side never includes cJSON or calls into control.c. */
#ifndef FPD_BRIDGE_H
#define FPD_BRIDGE_H

#include <stdatomic.h>
#include <stddef.h>

#define BRIDGE_VERSION "0.3.0"

struct opts {
	const char *touch_name;
	const char *touch_dev;
	const char *hidg_touch;
	const char *hidg_ctrl;
	int hidg_ctrl_fd;          /* test option: an inherited fd instead of hidg_ctrl */
	const char *als_sock;
	const char *hub_sock;
	const char *gadget_dir;    /* configfs gadget, for get_info "usb" */
	const char *usb_if;        /* the network interface of the USB link, for "net" */
	const char *leases;        /* fpd-usb-dhcp's lease file, for "net.lease" */
	int web_port;              /* display-hub-web's port, for "web_url" */
	const char *sysfs_params;  /* hh983_serializer parameters, link_status fallback */
	const char *udc_dir;       /* /sys/class/udc: the UDC's state after a host reset */
	int width_mm, height_mm;
	int swap_xy, invert_x, invert_y;
	int no_grab;
	int no_touch;
	const char *profile;
	int verbose;
};

extern struct opts o;

/* Set by either thread or the signal handler: C11 atomics (lock-free, so safe in a handler;
 * volatile sig_atomic_t is only safe within one thread - ThreadSanitizer reported the race). */
extern atomic_int stop_flag, fatal_flag;
#define stop atomic_load(&stop_flag)
#define fatal atomic_load(&fatal_flag)
#define set_stop() atomic_store(&stop_flag, 1)
#define set_fatal() atomic_store(&fatal_flag, 1)

void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) logf_(__VA_ARGS__)
#define DBG(...) do { if (o.verbose) logf_(__VA_ARGS__); } while (0)

int gadget_gone(int err);

/* A host reset of the USB link (ESHUTDOWN on a hidg node; the host re-enumerating, e.g. while it
 * boots) is not the gadget going away: the node comes back once the host has configured the
 * device again. link_recover() waits for that (no time limit: an unplugged host may come back
 * any time; stop is seen within 200 ms), then reopens path into *fd (path NULL: the fd stays,
 * tests). -1: the gadget is really gone (UDC unbound, the node missing or another device), stop,
 * or the host reset the link more than LINK_RESETS_MAX times within 30 s; the caller exits 1
 * and systemd takes over, as before. */
#define LINK_RESETS_MAX 10
/* f_hid fails a burst of reads (its aborted requests, about 10 on the rig) for one host reset:
 * ESHUTDOWNs with no report through in between are one reset (logged and counted once; at most
 * LINK_QUIET_MAX of them, about 60 s). link_ok() after every report that went through. */
#define LINK_QUIET_MAX 300
struct link_resets { double at[LINK_RESETS_MAX]; int n; int quiet; double since; };
int link_recover(const char *who, int *fd, const char *path, unsigned long rdev, struct link_resets *lr);
void link_ok(const char *who, struct link_resets *lr);
unsigned long node_rdev(int fd);

/* The touch geometry get_info reports; written once by main() before the control thread
 * starts, read-only afterwards. */
struct touch_info { int contacts, max_x, max_y; };

struct ctrl_ctx { int cfd; unsigned long rdev; struct touch_info ti; };
void *ctrl_thread(void *arg);

#endif
