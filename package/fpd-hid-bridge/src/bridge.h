/* SPDX-License-Identifier: GPL-2.0 */
/* Shared between the touch path (fpd-hid-bridge.c, main thread) and the control thread
 * (control.c). The touch side never includes cJSON or calls into control.c. */
#ifndef FPD_BRIDGE_H
#define FPD_BRIDGE_H

#include <stdatomic.h>
#include <stddef.h>

#define BRIDGE_VERSION "0.2.0"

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

/* The touch geometry get_info reports; written once by main() before the control thread
 * starts, read-only afterwards. */
struct touch_info { int contacts, max_x, max_y; };

struct ctrl_ctx { int cfd; struct touch_info ti; };
void *ctrl_thread(void *arg);

#endif
