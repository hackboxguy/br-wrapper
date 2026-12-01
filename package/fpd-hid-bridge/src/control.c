// SPDX-License-Identifier: GPL-2.0
/*
 * control.c: the control channel of fpd-hid-bridge (docs/hid-control-protocol.md), on its own
 * thread, off the touch path (§7.1, review R1). Everything here runs on that one thread:
 *
 *   /dev/hidgC (64-byte reports) <--> channel 0  bridge commands, backed by display-hub
 *                                     channel 1  als-dimmer JSON, passed through
 *                                     channel 2  display-hub protocol v1, under an allowlist
 *                                     channel 3  event subscriptions and unsolicited events
 *
 * The thread is synchronous: one host request at a time (§2), and while a backend call waits
 * (display-hub up to 2.5 s, als-dimmer up to 2 s) events wait in the queue and go out after
 * the reply, each as a whole message. The bridge opens no I2C device: every display access is
 * a display-hub request, under the limits of §7.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "cJSON.h"

#define CTRL_REPORT_LEN 64
#define CTRL_HDR_LEN 4
#define CTRL_PAYLOAD (CTRL_REPORT_LEN - CTRL_HDR_LEN)
#define CTRL_FIRST 0x01
#define CTRL_LAST 0x02
#define CTRL_MSG_MAX 8192

enum { CH_BRIDGE = 0, CH_ALS = 1, CH_HUB = 2, CH_EVENTS = 3 };

#define HUB_DEADLINE_MS 1500     /* §6, review S2 */
#define HUB_WAIT_MS 2500
#define ALS_WAIT_MS 2000
#define RETRY_MS 2000            /* backend reconnect attempts, at most one per 2 s */
#define INFO_FLOOR_MS 10000      /* §7: display.get_info */
#define READ_FLOOR_MS 2000       /* §7: semantic reads, get_ld_status */
#define BACKOFF_MS 5000          /* §7: after busy / flash_lock */
#define LDRESTORE_MS 10000       /* §7: ld_controls.restore at most once per 10 s */
#define LUX_HEARTBEAT_MS 10000   /* §8: a lux event at least this often while subscribed */
#define INFLIGHT_MS 3000         /* a bus request that ran into the wait may still be running */
#define LINE_CAP (64 * 1024)     /* display-hub's own line limit */
#define EVQ_MAX 32
#define ID_MAX 9007199254740991.0   /* 2^53-1: hub protocol ids */

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* ================================================================== framing */

/* Set on ESHUTDOWN from the control node (the host reset the link): every send fails at once
 * until the thread's loop has run link_recover(). */
static int link_reset;
static struct link_resets resets;

static int ctrl_send(int fd, int ch, int seq, const char *msg, size_t len)
{
	size_t off = 0;

	do {
		uint8_t r[CTRL_REPORT_LEN] = { 0 };
		size_t k = len - off > CTRL_PAYLOAD ? CTRL_PAYLOAD : len - off;
		struct pollfd p = { .fd = fd, .events = POLLOUT };

		if (link_reset)
			return -1;
		r[0] = (uint8_t)ch;
		r[1] = (uint8_t)seq;
		r[2] = (off == 0 ? CTRL_FIRST : 0) | (off + k == len ? CTRL_LAST : 0);
		r[3] = (uint8_t)k;
		memcpy(&r[4], msg + off, k);
		/* the host reads replies promptly; give it up to 1 s per fragment */
		if (poll(&p, 1, 1000) <= 0) {
			LOG("ctrl: host not reading, message dropped");
			return -1;
		}
		if (write(fd, r, sizeof(r)) == sizeof(r)) {
			link_ok("ctrl", &resets);
		} else {
			if (errno == ESHUTDOWN) {
				link_reset = 1;
			} else if (gadget_gone(errno) && !fatal) {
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

/* Sends and frees obj. A reply that would exceed the 8192-byte message limit (§2) is replaced by
 * an error in the shape of its channel. */
static int send_json(int cfd, int ch, int seq, cJSON *obj)
{
	char *s = cJSON_PrintUnformatted(obj);
	int r;

	if (s && strlen(s) > CTRL_MSG_MAX) {
		cJSON *e = cJSON_CreateObject();

		free(s);
		if (cJSON_GetObjectItemCaseSensitive(obj, "v")) {
			cJSON *id = cJSON_GetObjectItemCaseSensitive(obj, "id");
			cJSON *er = cJSON_CreateObject();

			cJSON_AddNumberToObject(e, "v", 1);
			cJSON_AddItemToObject(e, "id", id ? cJSON_Duplicate(id, 0) : cJSON_CreateNull());
			cJSON_AddFalseToObject(e, "ok");
			cJSON_AddStringToObject(er, "code", "internal");
			cJSON_AddStringToObject(er, "reason", "reply_too_long");
			cJSON_AddStringToObject(er, "message", "reply over 8192 bytes");
			cJSON_AddItemToObject(e, "error", er);
		} else {
			cJSON_AddStringToObject(e, "status", "error");
			cJSON_AddStringToObject(e, "code", "too_long");
			cJSON_AddStringToObject(e, "message", "reply over 8192 bytes");
		}
		s = cJSON_PrintUnformatted(e);
		cJSON_Delete(e);
	}
	cJSON_Delete(obj);
	if (!s)
		return -1;
	r = ctrl_send(cfd, ch, seq, s, strlen(s));
	free(s);
	return r;
}

/* {"status":"error","code":...,"message":...} plus an optional "reason" (channels 0, 1, 3). */
static cJSON *err_reply(const char *code, const char *reason, const char *msg)
{
	cJSON *e = cJSON_CreateObject();

	cJSON_AddStringToObject(e, "status", "error");
	cJSON_AddStringToObject(e, "code", code);
	if (reason)
		cJSON_AddStringToObject(e, "reason", reason);
	cJSON_AddStringToObject(e, "message", msg);
	return e;
}

static cJSON *ok_reply(cJSON *data)
{
	cJSON *e = cJSON_CreateObject();

	cJSON_AddStringToObject(e, "status", "success");
	cJSON_AddItemToObject(e, "data", data ? data : cJSON_CreateObject());
	return e;
}

/* Hub-shaped error (channel 2). id is consumed; NULL = null. */
static cJSON *hub_err_reply(cJSON *id, const char *code, const char *reason, const char *msg)
{
	cJSON *e = cJSON_CreateObject(), *er = cJSON_CreateObject();

	cJSON_AddNumberToObject(e, "v", 1);
	cJSON_AddItemToObject(e, "id", id ? id : cJSON_CreateNull());
	cJSON_AddFalseToObject(e, "ok");
	cJSON_AddStringToObject(er, "code", code);
	if (reason)
		cJSON_AddStringToObject(er, "reason", reason);
	cJSON_AddStringToObject(er, "message", msg);
	cJSON_AddItemToObject(e, "error", er);
	return e;
}

static void set_num(cJSON *obj, const char *k, double v)
{
	cJSON_DeleteItemFromObjectCaseSensitive(obj, k);
	cJSON_AddNumberToObject(obj, k, v);
}

/* An integer id (0 to 2^53-1) as JSON. cJSON prints large numbers with 15 significant digits
 * whenever its epsilon comparison calls that close enough: 2^53-1 came back as
 * 9007199254740990. Ids are integral, so they are printed exactly here. */
static cJSON *id_item(double v)
{
	char b[32];

	snprintf(b, sizeof(b), "%.0f", v);
	return cJSON_CreateRaw(b);
}

static double round1(double v) { return (double)(long long)(v * 10 + 0.5) / 10; }

/* ================================================================= backends */

/* A persistent unix-socket connection with newline framing: display-hub and als-dimmer. Down
 * backends are retried at most once per RETRY_MS, by the loop (so the bridge attaches by
 * itself when one appears later) and by requests. One log line per transition. */
enum { B_UNKNOWN, B_UP, B_DOWN };

struct backend {
	const char *name, *path;
	int fd, state;
	double next_try;
	char *buf;
	size_t n;
};

static struct backend hub = { .name = "display-hub", .fd = -1 };
static struct backend als = { .name = "als-dimmer", .fd = -1 };

static void hub_up_changed(int up);

static void be_close(struct backend *b, const char *why)
{
	if (b->fd < 0)
		return;
	close(b->fd);
	b->fd = -1;
	b->n = 0;
	if (b->state == B_UP)
		LOG("%s: connection lost (%s); retrying every 2 s", b->name, why);
	b->state = B_DOWN;
	b->next_try = now_ms();   /* one immediate reconnect, then the 2 s cadence */
	if (b == &hub)
		hub_up_changed(0);
}

/* 1 = newly connected, 0 = was connected, -1 = down. */
static int be_connect(struct backend *b)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	double t = now_ms();
	int fd;

	if (b->fd >= 0)
		return 0;
	if (t < b->next_try)
		return -1;
	b->next_try = t + RETRY_MS;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", b->path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		if (b->state != B_DOWN)
			LOG("%s: not reachable at %s (%s); retrying every 2 s", b->name, b->path,
			    strerror(errno));
		b->state = B_DOWN;
		if (fd >= 0)
			close(fd);
		return -1;
	}
	b->fd = fd;
	b->n = 0;
	b->state = B_UP;
	LOG("%s: connected (%s)", b->name, b->path);
	if (b == &hub)
		hub_up_changed(1);
	return 1;
}

static int be_send_line(struct backend *b, const char *s)
{
	size_t len = strlen(s);
	char *m = malloc(len + 1);
	ssize_t w;

	if (!m)
		return -1;
	memcpy(m, s, len);
	m[len] = '\n';
	w = send(b->fd, m, len + 1, MSG_NOSIGNAL);
	free(m);
	return w == (ssize_t)(len + 1) ? 0 : -1;
}

/* A complete line from the buffer (malloc'd), or NULL. */
static char *be_take_line(struct backend *b)
{
	char *nl = b->n ? memchr(b->buf, '\n', b->n) : NULL, *line;
	size_t k;

	if (!nl)
		return NULL;
	k = nl - b->buf;
	line = malloc(k + 1);
	if (line) {
		memcpy(line, b->buf, k);
		line[k] = 0;
	}
	b->n -= k + 1;
	memmove(b->buf, nl + 1, b->n);
	return line;
}

/* Reads what is available: >0 bytes, 0 = connection closed (and closed here), -1 = nothing. */
static int be_recv(struct backend *b)
{
	ssize_t k;

	if (b->n == LINE_CAP) {
		be_close(b, "line too long");
		return 0;
	}
	k = recv(b->fd, b->buf + b->n, LINE_CAP - b->n, MSG_DONTWAIT);
	if (k == 0 || (k < 0 && errno != EAGAIN && errno != EINTR)) {
		be_close(b, k == 0 ? "closed by the peer" : strerror(errno));
		return 0;
	}
	if (k < 0)
		return -1;
	b->n += k;
	return (int)k;
}

/* The next line before the deadline, or NULL (timeout, or the connection went away). */
static char *be_wait_line(struct backend *b, double deadline)
{
	for (;;) {
		char *line = be_take_line(b);
		struct pollfd p;
		double rem;

		if (line)
			return line;
		if (b->fd < 0)
			return NULL;
		rem = deadline - now_ms();
		if (rem <= 0)
			return NULL;
		p = (struct pollfd){ .fd = b->fd, .events = POLLIN };
		if (poll(&p, 1, (int)rem + 1) <= 0)
			continue;
		if (be_recv(b) == 0)
			return NULL;
	}
}

/* ================================================================ display-hub */

enum { H_OK, H_ERR, H_DOWN };

static double hub_next_id = 1;
static int hub_answering = 1;
static double inflight_until, inflight_id = -1;

static void hub_event(cJSON *m);

static void hub_unsolicited(cJSON *m)
{
	cJSON *id = cJSON_GetObjectItemCaseSensitive(m, "id");

	if (cJSON_GetObjectItemCaseSensitive(m, "event"))
		hub_event(m);
	else if (cJSON_IsNumber(id) && id->valuedouble == inflight_id)
		inflight_until = 0;   /* the late reply came: the bus request is done */
}

/*
 * One display-hub request. req is consumed; its "id" and "deadline_ms" are set here. *reply is
 * the hub's reply object (the caller frees it) for H_OK / H_ERR. H_DOWN: no connection, or no
 * reply within HUB_WAIT_MS. bus: the request causes I2C (a timeout then counts as in flight).
 */
static int hub_call(cJSON *req, int bus, cJSON **reply)
{
	double id, deadline;
	char *s;

	*reply = NULL;
	if (be_connect(&hub) < 0) {
		cJSON_Delete(req);
		return H_DOWN;
	}
	id = hub_next_id;
	hub_next_id = hub_next_id >= ID_MAX ? 1 : hub_next_id + 1;
	cJSON_DeleteItemFromObjectCaseSensitive(req, "id");
	cJSON_AddItemToObject(req, "id", id_item(id));
	set_num(req, "deadline_ms", HUB_DEADLINE_MS);
	s = cJSON_PrintUnformatted(req);
	cJSON_Delete(req);
	if (!s)
		return H_DOWN;
	if (be_send_line(&hub, s) < 0) {
		/* a stale connection: reconnect once (be_close allows it at once) */
		be_close(&hub, strerror(errno));
		if (be_connect(&hub) < 0 || be_send_line(&hub, s) < 0) {
			if (hub.fd >= 0)
				be_close(&hub, strerror(errno));
			free(s);
			return H_DOWN;
		}
	}
	free(s);
	deadline = now_ms() + HUB_WAIT_MS;
	for (;;) {
		char *line = be_wait_line(&hub, deadline);
		cJSON *m, *jid;

		if (!line)
			break;
		m = cJSON_Parse(line);
		free(line);
		if (!m)
			continue;
		jid = cJSON_GetObjectItemCaseSensitive(m, "id");
		if (!cJSON_GetObjectItemCaseSensitive(m, "event") && cJSON_IsNumber(jid) &&
		    jid->valuedouble == id) {
			if (!hub_answering) {
				LOG("display-hub: answering again");
				hub_answering = 1;
			}
			*reply = m;
			return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "ok")) ? H_OK : H_ERR;
		}
		hub_unsolicited(m);
		cJSON_Delete(m);
	}
	if (hub.fd >= 0) {
		if (hub_answering) {
			LOG("display-hub: no reply within %d ms", HUB_WAIT_MS);
			hub_answering = 0;
		}
		if (bus) {
			inflight_id = id;
			inflight_until = now_ms() + INFLIGHT_MS;
		}
	}
	return H_DOWN;
}

static int hub_cmd(const char *cmd, cJSON *params, int bus, cJSON **reply)
{
	cJSON *req = cJSON_CreateObject();

	cJSON_AddNumberToObject(req, "v", 1);
	cJSON_AddStringToObject(req, "cmd", cmd);
	if (params)
		cJSON_AddItemToObject(req, "params", params);
	return hub_call(req, bus, reply);
}

static int is_busy(const cJSON *err, const char *reason)
{
	const cJSON *c = cJSON_GetObjectItemCaseSensitive(err, "code");
	const cJSON *r = cJSON_GetObjectItemCaseSensitive(err, "reason");

	if (!cJSON_IsString(c) || strcmp(c->valuestring, "busy"))
		return 0;
	return !reason || (cJSON_IsString(r) && !strcmp(r->valuestring, reason));
}

/* ================================================================= als-dimmer */

enum { A_OK, A_DOWN, A_NOREPLY };

/* One als-dimmer request line; *reply is its first reply line (malloc'd) for A_OK. */
static int als_call(const char *msg, size_t len, char **reply)
{
	char *m = malloc(len + 1);
	int ok = 0;

	*reply = NULL;
	if (!m)
		return A_DOWN;
	memcpy(m, msg, len);
	m[len] = 0;
	for (int attempt = 0; attempt < 2 && !ok; attempt++) {
		if (be_connect(&als) < 0)
			break;
		als.n = 0;   /* a stale line from an earlier, timed-out request */
		if (be_send_line(&als, m) == 0)
			ok = 1;
		else
			be_close(&als, strerror(errno));   /* stale connection: reconnect once */
	}
	free(m);
	if (!ok)
		return A_DOWN;
	*reply = be_wait_line(&als, now_ms() + ALS_WAIT_MS);
	if (*reply)
		return A_OK;
	/* als-dimmer replies carry no id: close, so a late reply cannot answer the next request */
	be_close(&als, "no reply");
	return A_NOREPLY;
}

/* ===================================================================== limits */

struct cache {
	const char *cmd;
	cJSON *data;        /* the hub reply's data (channel 1: the whole als-dimmer reply) */
	double at;          /* when the bridge got it, ms */
	double hub_age_s;   /* display.get_info: the hub's own age_ms at that moment */
};

static struct cache info_c = { .cmd = "display.get_info" };
enum { R_ALS, R_THERMAL, R_LD, R_FILM, R_LIGHT, R_POWER, R_COUNT };
static struct cache read_c[R_COUNT] = {
	{ .cmd = "als.read" }, { .cmd = "thermal.read" }, { .cmd = "ld.get" },
	{ .cmd = "privacy_film.get" }, { .cmd = "privacy_light.get" }, { .cmd = "panel.get_power" },
};
static struct cache ldst_c = { .cmd = "get_ld_status" };

static double backoff_until;
static double power_t[2];    /* panel power sets: <= 2 per second */
static double ldset_t[2];    /* ld_controls.set: <= 2 per second */
static double ldrestore_at;  /* the last ld_controls.restore a host asked for */
static double alsw_t[10];    /* channel-1 writes: <= 10 per second */

static double cache_age(const struct cache *c)
{
	return (now_ms() - c->at) / 1000.0 + c->hub_age_s;
}

static void cache_store(struct cache *c, const cJSON *data, double hub_age_s)
{
	cJSON_Delete(c->data);
	c->data = cJSON_Duplicate(data, 1);
	c->at = now_ms();
	c->hub_age_s = hub_age_s;
}

static void cache_drop(struct cache *c)
{
	cJSON_Delete(c->data);
	c->data = NULL;
}

/* Sliding window: n events per second. */
static int rate_ok(double *t, int n)
{
	double now = now_ms();
	int oldest = 0;

	for (int i = 1; i < n; i++)
		if (t[i] < t[oldest])
			oldest = i;
	if (t[oldest] && now - t[oldest] < 1000)
		return 0;
	t[oldest] = now;
	return 1;
}

/* Why a bus-causing request must not go out now, or NULL. */
static const char *gate(void)
{
	double t = now_ms();

	if (t < backoff_until)
		return "backoff";
	if (t < inflight_until)
		return "in_flight";
	return NULL;
}

static void note_flash_lock(const cJSON *err)
{
	if (is_busy(err, "flash_lock")) {
		if (now_ms() >= backoff_until)
			LOG("display bus reserved (flash_lock): bus requests back off for 5 s");
		backoff_until = now_ms() + BACKOFF_MS;
	}
}

enum { RD_OK, RD_ERR, RD_DOWN, RD_GATE };

struct rd {
	int kind;
	cJSON *data;        /* RD_OK: a copy, the caller frees it */
	cJSON *err;         /* RD_ERR: the hub's error object, the caller frees it */
	const char *gate;   /* RD_GATE */
	double age_s;
	int display_busy;   /* RD_OK from the cache while the display bus is reserved (S9) */
};

static void panel_seen(int on);

static void from_cache(const struct cache *c, struct rd *r, int busy)
{
	r->kind = RD_OK;
	r->data = cJSON_Duplicate(c->data, 1);
	r->age_s = cache_age(c);
	r->display_busy = busy;
}

/* A display-hub read under the floor, the back-off and the in-flight rule (§7). */
static void cached_read(struct cache *c, double floor_ms, struct rd *r)
{
	cJSON *rep;
	const char *g;
	int h;

	memset(r, 0, sizeof(*r));
	if (c->data && now_ms() - c->at < floor_ms) {
		from_cache(c, r, 0);
		return;
	}
	g = gate();
	if (g) {
		if (c->data && !strcmp(g, "backoff")) {
			from_cache(c, r, 1);
		} else {
			r->kind = RD_GATE;
			r->gate = g;
		}
		return;
	}
	h = hub_cmd(c->cmd, NULL, 1, &rep);
	if (h == H_DOWN) {
		r->kind = RD_DOWN;
		return;
	}
	if (h == H_OK) {
		cJSON *d = cJSON_DetachItemFromObjectCaseSensitive(rep, "data");
		cJSON *am;

		if (!cJSON_IsObject(d)) {
			cJSON_Delete(d);
			d = cJSON_CreateObject();
		}
		am = cJSON_GetObjectItemCaseSensitive(d, "age_ms");
		r->kind = RD_OK;
		r->age_s = cJSON_IsNumber(am) ? am->valuedouble / 1000.0 : 0;
		cache_store(c, d, r->age_s);
		r->data = d;
		if (c == &read_c[R_POWER]) {
			cJSON *on = cJSON_GetObjectItemCaseSensitive(d, "on");

			if (cJSON_IsBool(on))
				panel_seen(cJSON_IsTrue(on));
		}
	} else {
		r->err = cJSON_DetachItemFromObjectCaseSensitive(rep, "error");
		if (!r->err)
			r->err = cJSON_CreateObject();
		note_flash_lock(r->err);
		if (is_busy(r->err, "flash_lock") && c->data) {
			cJSON_Delete(r->err);
			r->err = NULL;
			from_cache(c, r, 1);
		} else {
			r->kind = RD_ERR;
		}
	}
	cJSON_Delete(rep);
}

static double reread_due;   /* a panel.get_power 1 s after a set, for the panel_power event */
static int reread_snapshot; /* that read is the subscription's snapshot (not after a set) */
static double ldrestore_due; /* ld_controls.restore after a panel power-on this bridge made */
static int ldrestore_tries;
static unsigned sub;

/* panel.set_power: the full hub request (consumed). Returns RD_OK / RD_ERR with *reply, RD_DOWN,
 * or RD_GATE with *why. */
static int power_set(cJSON *req, cJSON **reply, const char **why)
{
	const cJSON *on = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(req, "params"), "on");
	const int power_on = cJSON_IsTrue(on) || (cJSON_IsNumber(on) && on->valuedouble != 0);
	int h;

	*reply = NULL;
	*why = gate();
	if (!*why && !rate_ok(power_t, 2))
		*why = "rate_limited";
	if (*why) {
		cJSON_Delete(req);
		return RD_GATE;
	}
	h = hub_call(req, 1, reply);
	if (h == H_OK && power_on) {
		/* The FPGA comes back at its power-up values: ask the hub to re-apply its LD record
		 * (display-hub protocol.md §6.2b) once the panel is up, as the web gateway does. */
		ldrestore_due = now_ms() + 1000;
		ldrestore_tries = 0;
	}
	if (h == H_DOWN)
		return RD_DOWN;
	if (h == H_ERR)
		note_flash_lock(cJSON_GetObjectItemCaseSensitive(*reply, "error"));
	cache_drop(&read_c[R_POWER]);   /* the next read is a real one */
	reread_due = now_ms() + 1000;
	reread_snapshot = 0;             /* the IOC just took a write: read it whatever the hub said */
	return h == H_OK ? RD_OK : RD_ERR;
}

/* ===================================================================== events */

enum { EV_BRIGHTNESS = 1, EV_MODE = 2, EV_PRIVACY = 4, EV_PANEL = 8, EV_DEVICE = 16, EV_LDC = 32, EV_LUX = 64 };
#define EV_ALS (EV_BRIGHTNESS | EV_MODE | EV_PRIVACY | EV_LUX)
#define EV_HUB (EV_PANEL | EV_DEVICE)
#define EV_HUBSUB (EV_DEVICE | EV_LDC)   /* backed by a hub.subscribe */
static const char *const ev_names[] = { "brightness", "mode", "privacy", "panel_power", "device", "ld_controls", "lux" };
#define EV_COUNT 7

static char *last[4];   /* brightness, mode, privacy, panel_power: the last value seen, printed */
static struct { const char *name; char state[16]; } devs[] = {
	{ "fpga_legacy", "" }, { "fpga_new", "" }, { "ioc", "" }, { "ser_mgr", "" }, { "hub", "" },
};
#define NDEVS (sizeof(devs) / sizeof(devs[0]))

static char *evq[EVQ_MAX];
static int evq_n;
static unsigned long ev_dropped;
/* When the last event written must have been taken by the host (0: nothing pending). hidg
 * holds one report: a host whose tool exited without unsubscribing leaves that report there,
 * and the node stays unwritable (no POLLOUT) until something opens it again. */
static double unread_check;
static double ev_sent_at;    /* when the last batch of events was written */
static double host_rx_at;    /* when the host last sent a report (any channel) */
static double als_due, hubpoll_due;
static double ldsnap_due;            /* the ld_controls snapshot after subscribing */
static double lux_sent = -1e9, lux_sent_at;   /* the last lux event: value, time */

static void ev_push(const char *name, cJSON *data)
{
	cJSON *e;

	if (evq_n == EVQ_MAX) {
		ev_dropped++;
		cJSON_Delete(data);
		return;
	}
	e = cJSON_CreateObject();
	cJSON_AddStringToObject(e, "event", name);
	cJSON_AddItemToObject(e, "data", data);
	evq[evq_n] = cJSON_PrintUnformatted(e);
	if (evq[evq_n])
		evq_n++;
	cJSON_Delete(e);
}

/* Emits event idx when data (consumed) differs from the last value seen. */
static void value_seen(int idx, cJSON *data)
{
	char *s = cJSON_PrintUnformatted(data);

	if (s && (!last[idx] || strcmp(last[idx], s))) {
		free(last[idx]);
		last[idx] = s;
		if (sub & (1u << idx)) {
			ev_push(ev_names[idx], data);
			return;
		}
	} else {
		free(s);
	}
	cJSON_Delete(data);
}

static void panel_seen(int on)
{
	cJSON *d = cJSON_CreateObject();

	cJSON_AddBoolToObject(d, "on", on);
	value_seen(3, d);
}

static void dev_seen(const char *name, const char *state)
{
	if (strcmp(state, "present") && strcmp(state, "absent"))
		return;   /* "unknown": the hub has not talked to it yet */
	for (unsigned i = 0; i < NDEVS; i++) {
		cJSON *d;

		if (strcmp(devs[i].name, name) || !strcmp(devs[i].state, state))
			continue;
		snprintf(devs[i].state, sizeof(devs[i].state), "%s", state);
		if (!(sub & EV_DEVICE))
			return;
		d = cJSON_CreateObject();
		cJSON_AddStringToObject(d, "device", name);
		cJSON_AddStringToObject(d, "state", state);
		ev_push("device", d);
		return;
	}
}

/* The hub events behind the host's subscriptions: device.state / fpga.reconfigured for "device",
 * ld_controls.changed for "ld_controls". All of the bridge's hub subscriptions are replaced. */
/* The hub's last word on the display IOC (0x66): "absent" once a transaction to it failed (the
 * 12.3" NQ1 has none). The event path's own panel.get_power reads are skipped then: each would be a
 * failed transaction on the display bus for nothing (rig, 2026-12-01). */
static int ioc_absent(void)
{
	for (unsigned i = 0; i < NDEVS; i++)
		if (!strcmp(devs[i].name, "ioc"))
			return !strcmp(devs[i].state, "absent");
	return 0;
}

static void hub_subscribe(unsigned mask)
{
	cJSON *p = cJSON_CreateObject(), *ev = cJSON_CreateArray(), *rep;

	cJSON_AddItemToArray(ev, cJSON_CreateString("*"));
	cJSON_AddItemToObject(p, "events", ev);
	if (hub_cmd("hub.unsubscribe", p, 0, &rep) != H_OK)
		DBG("display-hub: hub.unsubscribe failed");
	cJSON_Delete(rep);
	if (!(mask & EV_HUBSUB))
		return;
	p = cJSON_CreateObject();
	ev = cJSON_CreateArray();
	if (mask & EV_DEVICE) {
		cJSON_AddItemToArray(ev, cJSON_CreateString("device.state"));
		cJSON_AddItemToArray(ev, cJSON_CreateString("fpga.reconfigured"));
	}
	if (mask & EV_LDC)
		cJSON_AddItemToArray(ev, cJSON_CreateString("ld_controls.changed"));
	cJSON_AddItemToObject(p, "events", ev);
	if (hub_cmd("hub.subscribe", p, 0, &rep) != H_OK)
		DBG("display-hub: hub.subscribe failed");   /* an older hub: no ld_controls.changed */
	cJSON_Delete(rep);
}

/* The hub connection changed: a "device" event for the hub itself, and its subscription. */
static void hub_up_changed(int up)
{
	hub_answering = 1;
	inflight_until = 0;
	dev_seen("hub", up ? "present" : "absent");
	if (up && (sub & EV_HUBSUB))
		hub_subscribe(sub);
	if (up && (sub & EV_HUB))
		hubpoll_due = now_ms();
}

static void hub_event(cJSON *m)
{
	cJSON *ev = cJSON_GetObjectItemCaseSensitive(m, "event");
	cJSON *d = cJSON_GetObjectItemCaseSensitive(m, "data");

	if (!cJSON_IsString(ev))
		return;
	if (!strcmp(ev->valuestring, "device.state")) {
		cJSON *dv = cJSON_GetObjectItemCaseSensitive(d, "device");
		cJSON *st = cJSON_GetObjectItemCaseSensitive(d, "state");

		if (cJSON_IsString(dv) && cJSON_IsString(st))
			dev_seen(dv->valuestring, st->valuestring);
	} else if (!strcmp(ev->valuestring, "fpga.reconfigured") && (sub & EV_DEVICE)) {
		cJSON *o2 = cJSON_CreateObject();

		cJSON_AddStringToObject(o2, "device", "fpga");
		cJSON_AddTrueToObject(o2, "reconfigured");
		ev_push("device", o2);
	} else if (!strcmp(ev->valuestring, "ld_controls.changed") && (sub & EV_LDC) && cJSON_IsObject(d)) {
		ev_push("ld_controls", cJSON_Duplicate(d, 1));
	} else if (!strcmp(ev->valuestring, "events_dropped")) {
		cJSON *c = cJSON_GetObjectItemCaseSensitive(d, "count");

		ev_dropped += cJSON_IsNumber(c) ? (unsigned long)c->valuedouble : 1;
	}
}

static void set_subscription(unsigned mask)
{
	unsigned old = sub;

	sub = mask;
	/* the first events after (re)subscribing are a snapshot of every subscribed value */
	for (int i = 0; i < 4; i++)
		if (mask & (1u << i)) {
			free(last[i]);
			last[i] = NULL;
		}
	if (mask & EV_DEVICE) {
		for (unsigned i = 0; i < NDEVS; i++)
			devs[i].state[0] = 0;
		dev_seen("hub", hub.fd >= 0 ? "present" : "absent");
	}
	if (hub.fd >= 0 && ((mask ^ old) & EV_HUBSUB))
		hub_subscribe(mask);
	if (mask & EV_LDC)
		ldsnap_due = now_ms();   /* the snapshot: one ld_controls.get */
	else
		ldsnap_due = 0;
	if ((mask & EV_LUX) && !(old & EV_LUX))
		lux_sent = -1e9;         /* the first poll sends the snapshot */
	if (mask & EV_ALS)
		als_due = now_ms();
	if (mask & EV_HUB)
		hubpoll_due = now_ms();
	if (mask & EV_PANEL) {
		reread_due = now_ms();   /* the snapshot: a (cached) panel.get_power */
		reread_snapshot = 1;
	}
}

/* The host stopped reading (its tool exited without unsubscribing): every further event would
 * block this thread for 1 s, and the polls would go on for nobody. It subscribes again after it
 * reopens. */
static void ev_host_gone(int from)
{
	LOG("events: host not reading, subscriptions dropped");
	for (int i = from; i < evq_n; i++)
		free(evq[i]);
	evq_n = 0;
	ev_dropped = 0;
	unread_check = 0;
	set_subscription(0);
}

/* 1 s after the last event: still not taken by the host (rig, 14.6": a single unread event
 * never made a later write fail, so the subscriptions and polls stayed until the next change).
 *
 * Not a host that sent anything since: it is reading (its replies come back on this node). And
 * not on one look: f_hid holds one report, so right after any reply the node is unwritable until
 * the host's next interrupt poll, a few ms. Checked at a single instant, a host making four
 * requests a second was taken for gone about 20 s into a soak (NQ1 rig, 2026-12-01: events
 * stopped, no overflow). A host that stopped reading leaves the node unwritable for good, so
 * 250 ms of waiting tells the two apart. */
static void ev_check_unread(int cfd, double t)
{
	struct pollfd p = { .fd = cfd, .events = POLLOUT };

	if (!unread_check || t < unread_check)
		return;
	unread_check = 0;
	if (!sub || host_rx_at > ev_sent_at)
		return;
	if (poll(&p, 1, 250) == 0)
		ev_host_gone(0);
}

static void ev_flush(int cfd)
{
	int i, n = evq_n;

	for (i = 0; i < evq_n; i++) {
		if (ctrl_send(cfd, CH_EVENTS, 0, evq[i], strlen(evq[i])) < 0)
			break;
		free(evq[i]);
	}
	if (i < evq_n) {
		ev_host_gone(i);
		return;
	}
	if (n) {
		ev_sent_at = now_ms();
		unread_check = ev_sent_at + 1000;
	}
	evq_n = 0;
	if (ev_dropped && sub) {
		cJSON *d = cJSON_CreateObject();

		cJSON_AddNumberToObject(d, "dropped", (double)ev_dropped);
		ev_dropped = 0;
		ev_push("overflow", d);
		ev_flush(cfd);
	}
	ev_dropped = 0;
}

/* Once at start-up, unsolicited and outside any subscription: a host tool that kept the node open
 * across a bridge restart (the gadget stays, the host sees no device change) learns that its
 * subscription is gone and subscribes again (§8). Only when the node takes it at once: a report
 * left unread by the last run must not hold up the start by the 1 s send wait. */
static void ev_started(int cfd)
{
	struct pollfd p = { .fd = cfd, .events = POLLOUT };
	cJSON *e, *d;
	char *s;

	if (poll(&p, 1, 0) != 1 || !(p.revents & POLLOUT)) {
		DBG("events: node busy at start, no started message");
		return;
	}
	e = cJSON_CreateObject();
	d = cJSON_CreateObject();
	cJSON_AddStringToObject(e, "event", "bridge");
	cJSON_AddTrueToObject(d, "started");   /* one report (60 bytes): f_hid holds one */
	cJSON_AddItemToObject(e, "data", d);
	s = cJSON_PrintUnformatted(e);
	if (s)
		ctrl_send(cfd, CH_EVENTS, 0, s, strlen(s));
	free(s);
	cJSON_Delete(e);
}

/* The lux event (§8): from get_status's lux (no I2C of its own). When als-dimmer says its lux is
 * stale, the hub's als.read under the 2 s channel-2 floor instead: lux_age_ms above 2 s (manual
 * mode with minimal_i2c, the 12.3" NQ1), or null (no valid read since it started: it may report
 * lux 0.0 or null then, never a reading; NQ1 rig, 2026-12-01). Without the field (an older
 * als-dimmer) its lux as it is. No event when there is no reading at all. Sent when it moved by
 * more than 1 lux or 2 %, at most once per poll (1 s), and at least every 10 s. */
static void lux_seen(const cJSON *d)
{
	const cJSON *lx = cJSON_GetObjectItemCaseSensitive(d, "lux");
	const cJSON *la = cJSON_GetObjectItemCaseSensitive(d, "lux_age_ms");
	double lux = 0, age_s = -1, t = now_ms(), step;
	int have = 0;
	cJSON *e;

	if (la && (cJSON_IsNull(la) || (cJSON_IsNumber(la) && la->valuedouble > 2000))) {
		struct rd r;

		cached_read(&read_c[R_ALS], READ_FLOOR_MS, &r);
		if (r.kind == RD_OK) {
			const cJSON *hl = cJSON_GetObjectItemCaseSensitive(r.data, "lux");
			const cJSON *hv = cJSON_GetObjectItemCaseSensitive(r.data, "valid");

			if (cJSON_IsNumber(hl) && !cJSON_IsFalse(hv)) {
				lux = hl->valuedouble;
				age_s = r.age_s;
				have = 1;
			}
		}
		cJSON_Delete(r.data);
		cJSON_Delete(r.err);
	} else if (cJSON_IsNumber(lx)) {
		lux = lx->valuedouble;
		if (cJSON_IsNumber(la))
			age_s = la->valuedouble / 1000.0;
		have = 1;
	}
	if (!have)
		return;   /* no reading: no event, rather than a made-up one */
	step = lux_sent > 0 ? lux_sent * 0.02 : 0;
	if (step < 1.0)
		step = 1.0;
	if (lux_sent > -1e8 && fabs(lux - lux_sent) <= step && t - lux_sent_at < LUX_HEARTBEAT_MS)
		return;
	lux_sent = lux;
	lux_sent_at = t;
	e = cJSON_CreateObject();
	cJSON_AddNumberToObject(e, "lux", lux);
	cJSON_AddBoolToObject(e, "valid", lux >= 0);
	if (age_s >= 0)
		set_num(e, "age_s", round1(age_s));
	ev_push("lux", e);
}

/* The ld_controls snapshot after subscribing: one hub ld_controls.get (no I2C on the legacy FPGA
 * once its type is known; the hub's own 10 s floor on the Spartan-7). Tried again in 1 s while a
 * bus request is in flight. */
static void ld_snapshot(void)
{
	cJSON *rep, *d;

	if (gate() && !strcmp(gate(), "in_flight")) {
		ldsnap_due = now_ms() + 1000;
		return;
	}
	ldsnap_due = 0;
	if (hub_cmd("ld_controls.get", NULL, 1, &rep) == H_OK) {
		d = cJSON_DetachItemFromObjectCaseSensitive(rep, "data");
		if (cJSON_IsObject(d)) {
			cJSON_AddStringToObject(d, "by", "snapshot");
			ev_push("ld_controls", d);
		} else {
			cJSON_Delete(d);
		}
	}
	cJSON_Delete(rep);   /* an older hub, or a display without LD controls: no event */
}

/* ld_controls.restore after a panel power-on this bridge made (client "usb"). While the bus is
 * reserved or the hub is down: again in 5 s, 12 times at most (as the web gateway does). */
static void ld_restore_after_power_on(void)
{
	cJSON *p, *rep;
	const char *g = gate();
	int h;

	if (g) {
		ldrestore_due = ++ldrestore_tries < 12 ? now_ms() + 5000 : 0;
		return;
	}
	p = cJSON_CreateObject();
	cJSON_AddStringToObject(p, "client", "usb");
	h = hub_cmd("ld_controls.restore", p, 1, &rep);
	if (h == H_DOWN || (h == H_ERR && is_busy(cJSON_GetObjectItemCaseSensitive(rep, "error"), NULL))) {
		if (h == H_ERR)
			note_flash_lock(cJSON_GetObjectItemCaseSensitive(rep, "error"));
		ldrestore_due = ++ldrestore_tries < 12 ? now_ms() + 5000 : 0;
	} else {
		ldrestore_due = 0;   /* done, or no LD controls here / an older hub */
		if (h == H_OK)
			LOG("LD record re-applied after the panel power-on");
	}
	cJSON_Delete(rep);
}

/* als-dimmer get_status (no I2C, review M3), 1 Hz while brightness / mode / privacy / lux is
 * subscribed. Never get_ld_status. */
static void poll_als(void)
{
	static const char q[] = "{\"version\":\"1.0\",\"command\":\"get_status\"}";
	char *line;
	cJSON *m, *d, *st;

	if (als_call(q, sizeof(q) - 1, &line) != A_OK)
		return;
	m = cJSON_Parse(line);
	free(line);
	st = cJSON_GetObjectItemCaseSensitive(m, "status");
	d = cJSON_GetObjectItemCaseSensitive(m, "data");
	if (cJSON_IsString(st) && !strcmp(st->valuestring, "success") && cJSON_IsObject(d)) {
		cJSON *b = cJSON_GetObjectItemCaseSensitive(d, "brightness");
		cJSON *n = cJSON_GetObjectItemCaseSensitive(d, "nits");
		cJSON *md = cJSON_GetObjectItemCaseSensitive(d, "mode");
		cJSON *pv = cJSON_GetObjectItemCaseSensitive(d, "privacy");
		cJSON *pm = cJSON_GetObjectItemCaseSensitive(d, "privacy_mode");
		cJSON *lv = cJSON_GetObjectItemCaseSensitive(pv, "level");
		cJSON *fl = cJSON_GetObjectItemCaseSensitive(pm, "enabled");

		if (cJSON_IsNumber(b)) {
			cJSON *e = cJSON_CreateObject();
			const cJSON *cal = cJSON_GetObjectItemCaseSensitive(d, "calibrated");
			const cJSON *src = cJSON_GetObjectItemCaseSensitive(d, "calibration_source");

			cJSON_AddNumberToObject(e, "percent", b->valuedouble);
			if (cJSON_IsNumber(n))
				cJSON_AddNumberToObject(e, "nits", n->valuedouble);
			/* [0.3.0] whether nits can be trusted (§11.6): only calibration_source "measured"
			 * is this unit's calibration. Passed on when als-dimmer sends them. */
			if (cJSON_IsBool(cal))
				cJSON_AddBoolToObject(e, "calibrated", cJSON_IsTrue(cal));
			if (cJSON_IsString(src))
				cJSON_AddStringToObject(e, "calibration_source", src->valuestring);
			else if (cJSON_IsNull(src))
				cJSON_AddNullToObject(e, "calibration_source");
			value_seen(0, e);
		}
		if (cJSON_IsString(md)) {
			cJSON *e = cJSON_CreateObject();

			cJSON_AddStringToObject(e, "mode", md->valuestring);
			value_seen(1, e);
		}
		if (pv || pm) {
			cJSON *e = cJSON_CreateObject();

			cJSON_AddItemToObject(e, "level", cJSON_IsNumber(lv) ?
					      cJSON_CreateNumber(lv->valuedouble) : cJSON_CreateNull());
			cJSON_AddItemToObject(e, "film", cJSON_IsBool(fl) ?
					      cJSON_CreateBool(cJSON_IsTrue(fl)) : cJSON_CreateNull());
			value_seen(2, e);
		}
		if (sub & EV_LUX)
			lux_seen(d);
	}
	cJSON_Delete(m);
}

/* display-hub display.get_state (no I2C), every 2 s while panel_power / device is subscribed. */
static void poll_hub_state(void)
{
	cJSON *rep, *d, *devices, *regs, *it;

	if (hub_cmd("display.get_state", NULL, 0, &rep) != H_OK) {
		cJSON_Delete(rep);
		return;
	}
	d = cJSON_GetObjectItemCaseSensitive(rep, "data");
	devices = cJSON_GetObjectItemCaseSensitive(d, "devices");
	cJSON_ArrayForEach(it, devices) {
		cJSON *st = cJSON_GetObjectItemCaseSensitive(it, "state");

		if (it->string && cJSON_IsString(st))
			dev_seen(it->string, st->valuestring);
	}
	/* The hub's register map names the IOC's power state "panel_power" only if it lists it;
	 * otherwise the event comes from the bridge's own panel.get_power reads. */
	regs = cJSON_GetObjectItemCaseSensitive(d, "registers");
	cJSON_ArrayForEach(it, regs) {
		cJSON *nm = cJSON_GetObjectItemCaseSensitive(it, "name");
		cJSON *raw = cJSON_GetObjectItemCaseSensitive(it, "raw");

		if (cJSON_IsString(nm) && !strcmp(nm->valuestring, "panel_power") &&
		    cJSON_IsNumber(cJSON_GetArrayItem(raw, 0)))
			panel_seen(cJSON_GetArrayItem(raw, 0)->valuedouble != 0);
	}
	cJSON_Delete(rep);
}

/* ============================================================ local facts */

static char *read_line_file(const char *path)
{
	char b[256];
	FILE *f = fopen(path, "r");

	if (!f)
		return NULL;
	if (!fgets(b, sizeof(b), f)) {
		fclose(f);
		return NULL;
	}
	fclose(f);
	b[strcspn(b, "\r\n")] = 0;
	return strdup(b);
}

static cJSON *str_or_null(char *s)
{
	cJSON *j = s ? cJSON_CreateString(s) : cJSON_CreateNull();

	free(s);
	return j;
}

static long read_param(const char *name)
{
	char p[256];
	char *s;
	long v = -1;

	snprintf(p, sizeof(p), "%s/%s", o.sysfs_params, name);
	s = read_line_file(p);
	if (s) {
		char *end;
		long x = strtol(s, &end, 0);

		if (end != s)
			v = x;
		free(s);
	}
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

static int if_addr4(const char *ifname, struct in_addr *a)
{
	struct ifaddrs *ifs, *i;
	int found = -1;

	if (getifaddrs(&ifs) < 0)
		return -1;
	for (i = ifs; i; i = i->ifa_next)
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && !strcmp(i->ifa_name, ifname)) {
			*a = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
			found = 0;
			break;
		}
	freeifaddrs(ifs);
	return found;
}

/* The last lease in fpd-usb-dhcp's dnsmasq lease file: "<expiry> <mac> <ip> <host> <id>". */
static char *last_lease(void)
{
	char line[256], ip[64], *res = NULL;
	FILE *f = fopen(o.leases, "r");

	if (!f)
		return NULL;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%*s %*s %63s", ip) == 1) {
			free(res);
			res = strdup(ip);
		}
	fclose(f);
	return res;
}

/* Something listens on TCP web_port, on 0.0.0.0 or on the USB link's address (the gateway's
 * device-bound listener binds 0.0.0.0). */
static int web_listening(struct in_addr a)
{
	char line[256];
	FILE *f = fopen("/proc/net/tcp", "r");
	int found = 0;

	if (!f)
		return 0;
	while (!found && fgets(line, sizeof(line), f)) {
		unsigned la, lp, st;

		if (sscanf(line, " %*d: %8X:%4X %*8X:%*4X %2X", &la, &lp, &st) == 3 &&
		    st == 0x0A && (int)lp == o.web_port && (la == 0 || la == a.s_addr))
			found = 1;
	}
	fclose(f);
	return found;
}

/* =================================================================== channel 0 */

static cJSON *dup_or_null(const cJSON *j)
{
	return j ? cJSON_Duplicate(j, 1) : cJSON_CreateNull();
}

static cJSON *part_of(const cJSON *src)
{
	cJSON *p;

	if (!cJSON_IsObject(src))
		return cJSON_CreateNull();
	p = cJSON_CreateObject();
	cJSON_AddItemToObject(p, "version", dup_or_null(cJSON_GetObjectItemCaseSensitive(src, "version")));
	cJSON_AddItemToObject(p, "build", dup_or_null(cJSON_GetObjectItemCaseSensitive(src, "build")));
	return p;
}

static cJSON *serializer_of(const cJSON *src)
{
	static const char *const k[] = { "config_mode", "unique_id3", "mask_id_rev" };
	cJSON *s;

	if (!cJSON_IsObject(src))
		return cJSON_CreateNull();
	s = cJSON_CreateObject();
	for (int i = 0; i < 3; i++)
		cJSON_AddItemToObject(s, k[i], dup_or_null(cJSON_GetObjectItemCaseSensitive(src, k[i])));
	return s;
}

static cJSON *cmd_get_info(const struct touch_info *ti)
{
	cJSON *d = cJSON_CreateObject(), *t = cJSON_CreateObject(), *usb, *net, *info = NULL;
	char dt[64], p[512], *addr = NULL;
	const char *hubst = "down";
	struct in_addr a;
	struct rd r;
	double age = -1;

	cJSON_AddStringToObject(d, "bridge", BRIDGE_VERSION);
	{   /* [0.3.0] what this bridge offers, for hosts that detect by capability (§10) */
		cJSON *f = cJSON_AddArrayToObject(d, "features");

		cJSON_AddItemToArray(f, cJSON_CreateString("ld_controls"));
		cJSON_AddItemToArray(f, cJSON_CreateString("lux_event"));
	}
	display_type(dt, sizeof(dt));
	cJSON_AddStringToObject(d, "display_type", dt);
	cJSON_AddNumberToObject(t, "contacts", ti->contacts);
	cJSON_AddNumberToObject(t, "max_x", ti->max_x);
	cJSON_AddNumberToObject(t, "max_y", ti->max_y);
	cJSON_AddNumberToObject(t, "width_mm", o.width_mm);
	cJSON_AddNumberToObject(t, "height_mm", o.height_mm);
	cJSON_AddItemToObject(d, "touch", t);

	/* R3: always succeeds; the hub's parts are null, or the cached ones with their age */
	cached_read(&info_c, INFO_FLOOR_MS, &r);
	switch (r.kind) {
	case RD_OK:
		info = r.data;
		age = r.age_s;
		/* a cache hit inside the floor asks nobody: with the hub gone since, say so (rig R3) */
		hubst = r.display_busy ? "busy" : hub.fd < 0 ? "down" : "up";
		break;
	case RD_ERR:
		hubst = is_busy(r.err, NULL) ? "busy" : "up";
		cJSON_Delete(r.err);
		break;
	case RD_GATE:
		hubst = "busy";
		break;
	default:
		hubst = "down";
		break;
	}
	if (!info && info_c.data) {
		info = cJSON_Duplicate(info_c.data, 1);
		age = cache_age(&info_c);
	}
	cJSON_AddItemToObject(d, "serializer", serializer_of(cJSON_GetObjectItemCaseSensitive(info, "serializer")));
	cJSON_AddItemToObject(d, "display_mcu", part_of(cJSON_GetObjectItemCaseSensitive(info, "ioc")));
	cJSON_AddItemToObject(d, "ser_mcu", part_of(cJSON_GetObjectItemCaseSensitive(info, "ser_mgr")));
	cJSON_Delete(info);

	cJSON_AddStringToObject(d, "profile", o.profile);
	usb = cJSON_CreateObject();
	snprintf(p, sizeof(p), "%s/strings/0x409/serialnumber", o.gadget_dir);
	cJSON_AddItemToObject(usb, "serial", str_or_null(read_line_file(p)));
	snprintf(p, sizeof(p), "%s/strings/0x409/product", o.gadget_dir);
	cJSON_AddItemToObject(usb, "product", str_or_null(read_line_file(p)));
	cJSON_AddItemToObject(d, "usb", usb);
	net = cJSON_CreateObject();
	if (if_addr4(o.usb_if, &a) == 0)
		addr = strdup(inet_ntoa(a));
	cJSON_AddItemToObject(net, o.usb_if, addr ? cJSON_CreateString(addr) : cJSON_CreateNull());
	cJSON_AddItemToObject(net, "lease", str_or_null(last_lease()));
	cJSON_AddItemToObject(d, "net", net);
	if (addr && web_listening(a)) {
		if (o.web_port == 80)
			snprintf(p, sizeof(p), "http://%s/", addr);
		else
			snprintf(p, sizeof(p), "http://%s:%d/", addr, o.web_port);
		cJSON_AddStringToObject(d, "web_url", p);
	} else {
		cJSON_AddNullToObject(d, "web_url");
	}
	free(addr);
	cJSON_AddStringToObject(d, "hub", hubst);
	if (age >= 0)
		cJSON_AddNumberToObject(d, "age_s", round1(age));
	else
		cJSON_AddNullToObject(d, "age_s");
	return ok_reply(d);
}

static cJSON *cmd_link_status(void)
{
	static const char *const k[] = { "dp_kick_count", "link_lost_count", "link_retrain_count",
					 "bus_wedge_count", "bus_reset_count" };
	cJSON *d = cJSON_CreateObject(), *rep, *params = NULL;

	/* both sources read the module parameters, no I2C: no limit */
	if (hub_cmd("link.get_status", NULL, 0, &rep) == H_OK)
		params = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(rep, "data"), "params");
	for (int i = 0; i < 5; i++) {
		cJSON *v = cJSON_GetObjectItemCaseSensitive(params, k[i]);

		cJSON_AddNumberToObject(d, k[i], params ? (cJSON_IsNumber(v) ? v->valuedouble : -1)
						: read_param(k[i]));
	}
	cJSON_Delete(rep);
	return ok_reply(d);
}

/* A hub error as a channel-0 error (§4.3). */
static cJSON *ch0_hub_error(const cJSON *err, const char *iomsg)
{
	const cJSON *c = cJSON_GetObjectItemCaseSensitive(err, "code");
	const cJSON *r = cJSON_GetObjectItemCaseSensitive(err, "reason");
	const cJSON *m = cJSON_GetObjectItemCaseSensitive(err, "message");
	const char *code = cJSON_IsString(c) ? c->valuestring : "internal";

	if (!strcmp(code, "io_error"))
		return err_reply("io_error", NULL, iomsg);
	if (!strcmp(code, "busy"))
		return err_reply("busy", cJSON_IsString(r) ? r->valuestring : NULL, "display busy");
	return err_reply(code, cJSON_IsString(r) ? r->valuestring : NULL,
			 cJSON_IsString(m) ? m->valuestring : code);
}

static cJSON *gate_error(const char *why)
{
	return err_reply("busy", why, "display busy");
}

static cJSON *cmd_panel_power(const cJSON *req)
{
	const cJSON *on = cJSON_GetObjectItemCaseSensitive(req, "on");
	cJSON *d, *rep;
	struct rd r;

	if (cJSON_IsNumber(on) || cJSON_IsBool(on)) {
		cJSON *hreq = cJSON_CreateObject(), *p = cJSON_CreateObject(), *res;
		const char *why;
		int k;

		cJSON_AddNumberToObject(hreq, "v", 1);
		cJSON_AddStringToObject(hreq, "cmd", "panel.set_power");
		cJSON_AddBoolToObject(p, "on", cJSON_IsBool(on) ? cJSON_IsTrue(on) : on->valuedouble != 0);
		cJSON_AddItemToObject(hreq, "params", p);
		k = power_set(hreq, &rep, &why);
		if (k == RD_GATE)
			return gate_error(why);
		if (k == RD_DOWN)
			return err_reply("hub_down", NULL, "display-hub not reachable");
		if (k == RD_ERR) {
			res = ch0_hub_error(cJSON_GetObjectItemCaseSensitive(rep, "error"),
					    "display MCU write failed");
		} else {
			cJSON *v = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(rep, "data"), "on");

			d = cJSON_CreateObject();
			cJSON_AddNumberToObject(d, "on", cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble));
			res = ok_reply(d);
		}
		cJSON_Delete(rep);
		return res;
	}
	cached_read(&read_c[R_POWER], READ_FLOOR_MS, &r);
	if (r.kind == RD_GATE)
		return gate_error(r.gate);
	if (r.kind == RD_DOWN)
		return err_reply("hub_down", NULL, "display-hub not reachable");
	if (r.kind == RD_ERR) {
		cJSON *res = ch0_hub_error(r.err, "display MCU read failed");

		cJSON_Delete(r.err);
		return res;
	}
	d = cJSON_CreateObject();
	{
		cJSON *v = cJSON_GetObjectItemCaseSensitive(r.data, "on");

		cJSON_AddNumberToObject(d, "on", cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble));
	}
	cJSON_AddNumberToObject(d, "age_s", round1(r.age_s));
	if (r.display_busy)
		cJSON_AddTrueToObject(d, "display_busy");
	cJSON_Delete(r.data);
	return ok_reply(d);
}

static void ch0(int cfd, int seq, const char *msg, const struct touch_info *ti)
{
	cJSON *req = cJSON_Parse(msg), *res;
	const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(req, "command");
	char m[96];

	if (!cJSON_IsString(cmd))
		res = err_reply("bad_request", NULL, "no command");
	else if (!strcmp(cmd->valuestring, "get_info"))
		res = cmd_get_info(ti);
	else if (!strcmp(cmd->valuestring, "link_status"))
		res = cmd_link_status();
	else if (!strcmp(cmd->valuestring, "panel_power"))
		res = cmd_panel_power(req);
	else {
		snprintf(m, sizeof(m), "unknown command %.60s", cmd->valuestring);
		res = err_reply("unknown_command", NULL, m);
	}
	cJSON_Delete(req);
	send_json(cfd, CH_BRIDGE, seq, res);
}

/* =================================================================== channel 1 */

static void ch1(int cfd, int seq, const char *msg, size_t len)
{
	cJSON *req = cJSON_Parse(msg);
	const cJSON *c = cJSON_GetObjectItemCaseSensitive(req, "command");
	const char *cmd = cJSON_IsString(c) ? c->valuestring : NULL;
	int wr = cmd && (!strncmp(cmd, "set_", 4) || !strncmp(cmd, "adjust_", 7));
	int ld = cmd && !strcmp(cmd, "get_ld_status");
	char *line = NULL;
	const char *g;
	int k, busy = 0;

	cJSON_Delete(req);
	if (wr || ld) {
		if (ld && ldst_c.data && now_ms() - ldst_c.at < READ_FLOOR_MS)
			goto cached;
		g = gate();
		if (!g && wr && !rate_ok(alsw_t, 10))
			g = "rate_limited";
		if (g) {
			if (ld && ldst_c.data && !strcmp(g, "backoff")) {
				busy = 1;
				goto cached;
			}
			send_json(cfd, CH_ALS, seq, gate_error(g));
			return;
		}
	}
	k = als_call(msg, len, &line);
	if (k == A_DOWN) {
		send_json(cfd, CH_ALS, seq, err_reply("als_down", NULL, "als-dimmer not reachable"));
		return;
	}
	if (k == A_NOREPLY) {
		if (wr || ld)
			inflight_until = now_ms() + INFLIGHT_MS;   /* it may still run on the bus */
		send_json(cfd, CH_ALS, seq, err_reply("als_down", NULL, "no reply from als-dimmer"));
		return;
	}
	if (ld) {
		cJSON *m = cJSON_Parse(line);
		const cJSON *st = cJSON_GetObjectItemCaseSensitive(m, "status");

		if (cJSON_IsString(st) && !strcmp(st->valuestring, "success"))
			cache_store(&ldst_c, m, 0);
		cJSON_Delete(m);
	}
	if (wr && als_due > now_ms() + 300)
		als_due = now_ms() + 300;   /* the change shows in the next event soon */
	ctrl_send(cfd, CH_ALS, seq, line, strlen(line));
	free(line);
	return;
cached:
	{
		cJSON *m = cJSON_Duplicate(ldst_c.data, 1), *d = cJSON_GetObjectItemCaseSensitive(m, "data");

		if (!cJSON_IsObject(d)) {
			cJSON_DeleteItemFromObjectCaseSensitive(m, "data");
			d = cJSON_AddObjectToObject(m, "data");
		}
		set_num(d, "age_s", round1(cache_age(&ldst_c)));
		if (busy)
			cJSON_AddTrueToObject(d, "display_busy");
		send_json(cfd, CH_ALS, seq, m);
	}
}

/* =================================================================== channel 2 */

enum { K_REFUSED, K_FREE, K_INFO, K_READ, K_SETPOWER, K_LDGET, K_LDSET, K_LDRESTORE };

static int classify(const char *cmd, int *ri)
{
	static const char *const free_cmds[] = { "hub.ping", "hub.get_info", "hub.get_capabilities",
						  "display.get_state", "link.get_status" };

	for (unsigned i = 0; i < sizeof(free_cmds) / sizeof(free_cmds[0]); i++)
		if (!strcmp(cmd, free_cmds[i]))
			return K_FREE;
	if (!strcmp(cmd, "display.get_info"))
		return K_INFO;
	for (int i = 0; i < R_COUNT; i++)
		if (!strcmp(cmd, read_c[i].cmd)) {
			*ri = i;
			return K_READ;
		}
	if (!strcmp(cmd, "panel.set_power"))
		return K_SETPOWER;
	if (!strcmp(cmd, "ld_controls.get"))
		return K_LDGET;
	if (!strcmp(cmd, "ld_controls.set"))
		return K_LDSET;
	if (!strcmp(cmd, "ld_controls.restore"))
		return K_LDRESTORE;
	return K_REFUSED;   /* fpga.*, ioc.*, reg.*, hub.get_trace, hub.(un)subscribe, the rest */
}

static int valid_id(const cJSON *id)
{
	double v;

	if (!cJSON_IsNumber(id))
		return 0;
	v = id->valuedouble;
	return v >= 0 && v <= ID_MAX && (double)(uint64_t)v == v;
}

/* The hub's reply with the host's id in place of the bridge's (both consumed). */
static cJSON *with_id(cJSON *rep, cJSON *hid)
{
	cJSON_DeleteItemFromObjectCaseSensitive(rep, "id");
	cJSON_AddItemToObject(rep, "id", hid);
	return rep;
}

static cJSON *read_reply(cJSON *hid, struct rd *r)
{
	cJSON *e;

	switch (r->kind) {
	case RD_OK:
		e = cJSON_CreateObject();
		cJSON_AddNumberToObject(e, "v", 1);
		cJSON_AddItemToObject(e, "id", hid);
		cJSON_AddTrueToObject(e, "ok");
		set_num(r->data, "age_s", round1(r->age_s));
		if (r->display_busy)
			cJSON_AddTrueToObject(r->data, "display_busy");
		cJSON_AddItemToObject(e, "data", r->data);
		return e;
	case RD_ERR:
		e = cJSON_CreateObject();
		cJSON_AddNumberToObject(e, "v", 1);
		cJSON_AddItemToObject(e, "id", hid);
		cJSON_AddFalseToObject(e, "ok");
		cJSON_AddItemToObject(e, "error", r->err);
		return e;
	case RD_GATE:
		return hub_err_reply(hid, "busy", r->gate, "display busy");
	default:
		return hub_err_reply(hid, "internal", "hub_down", "display-hub not reachable");
	}
}

/* ld_controls.* (display-hub protocol.md §6.2b; §6 and §7 here). A get answers from the hub's
 * record (no I2C on the legacy FPGA), so only an outstanding bus request holds it back. A set (at
 * most 2 per second) and a restore (at most 1 per 10 s) are bus requests under the back-off and
 * the in-flight rule. The host's "client" is replaced by "usb": a host cannot pose as another
 * writer. hid is consumed. */
static cJSON *ld_call(const cJSON *req, cJSON *hid, int kind)
{
	cJSON *r = cJSON_Duplicate(req, 1), *p, *rep;
	const char *g = gate();
	int h;

	if (kind == K_LDGET) {
		if (g && !strcmp(g, "in_flight")) {
			cJSON_Delete(r);
			return hub_err_reply(hid, "busy", g, "display busy");
		}
	} else {
		if (!g && kind == K_LDSET && !rate_ok(ldset_t, 2))
			g = "rate_limited";
		if (!g && kind == K_LDRESTORE && ldrestore_at && now_ms() - ldrestore_at < LDRESTORE_MS)
			g = "rate_limited";
		if (g) {
			cJSON_Delete(r);
			return hub_err_reply(hid, "busy", g, "display busy");
		}
		if (kind == K_LDRESTORE)
			ldrestore_at = now_ms();
		p = cJSON_GetObjectItemCaseSensitive(r, "params");
		if (!cJSON_IsObject(p)) {
			cJSON_DeleteItemFromObjectCaseSensitive(r, "params");
			p = cJSON_AddObjectToObject(r, "params");
		}
		cJSON_DeleteItemFromObjectCaseSensitive(p, "client");
		cJSON_AddStringToObject(p, "client", "usb");
	}
	h = hub_call(r, 1, &rep);
	if (h == H_DOWN)
		return hub_err_reply(hid, "internal", "hub_down", "display-hub not reachable");
	if (h == H_ERR)
		note_flash_lock(cJSON_GetObjectItemCaseSensitive(rep, "error"));
	return with_id(rep, hid);
}

static void ch2(int cfd, int seq, const char *msg)
{
	cJSON *req = cJSON_Parse(msg), *hid, *res, *rep;
	const cJSON *v, *cmd;
	struct rd r;
	int ri = 0, k;

	if (!cJSON_IsObject(req)) {
		res = hub_err_reply(NULL, "bad_request", NULL, "not a JSON object");
		goto out;
	}
	if (!valid_id(cJSON_GetObjectItemCaseSensitive(req, "id"))) {
		res = hub_err_reply(NULL, "bad_request", NULL, "missing or invalid id");
		goto out;
	}
	hid = id_item(cJSON_GetObjectItemCaseSensitive(req, "id")->valuedouble);
	v = cJSON_GetObjectItemCaseSensitive(req, "v");
	cmd = cJSON_GetObjectItemCaseSensitive(req, "cmd");
	if (!cJSON_IsNumber(v) || v->valuedouble != 1) {
		cJSON *sup = cJSON_CreateArray(), *er;

		res = hub_err_reply(hid, "bad_request", NULL, "unsupported protocol version");
		er = cJSON_GetObjectItemCaseSensitive(res, "error");
		cJSON_AddItemToArray(sup, cJSON_CreateNumber(1));
		cJSON_AddItemToObject(er, "supported", sup);
		goto out;
	}
	if (!cJSON_IsString(cmd)) {
		res = hub_err_reply(hid, "bad_request", NULL, "missing cmd");
		goto out;
	}
	switch (classify(cmd->valuestring, &ri)) {
	case K_FREE:
		k = hub_call(cJSON_Duplicate(req, 1), 0, &rep);
		res = k == H_DOWN ? hub_err_reply(hid, "internal", "hub_down", "display-hub not reachable")
				  : with_id(rep, hid);
		break;
	case K_INFO:
		cached_read(&info_c, INFO_FLOOR_MS, &r);
		res = read_reply(hid, &r);
		break;
	case K_READ:
		cached_read(&read_c[ri], READ_FLOOR_MS, &r);
		res = read_reply(hid, &r);
		break;
	case K_SETPOWER: {
		const char *why;

		k = power_set(cJSON_Duplicate(req, 1), &rep, &why);
		if (k == RD_GATE)
			res = hub_err_reply(hid, "busy", why, "display busy");
		else if (k == RD_DOWN)
			res = hub_err_reply(hid, "internal", "hub_down", "display-hub not reachable");
		else
			res = with_id(rep, hid);
		break;
	}
	case K_LDGET:
	case K_LDSET:
	case K_LDRESTORE: {
		res = ld_call(req, hid, classify(cmd->valuestring, &ri));
		break;
	}
	default:
		res = hub_err_reply(hid, "unsupported", "bridge_refused", "not allowed over USB");
		break;
	}
out:
	cJSON_Delete(req);
	send_json(cfd, CH_HUB, seq, res);
}

/* =================================================================== channel 3 */

static void ch3(int cfd, int seq, const char *msg)
{
	cJSON *req = cJSON_Parse(msg), *list, *it, *arr;
	const cJSON *s = cJSON_GetObjectItemCaseSensitive(req, "subscribe");
	unsigned mask = 0;
	char m[96];

	if (!cJSON_IsArray(s)) {
		cJSON_Delete(req);
		send_json(cfd, CH_EVENTS, seq,
			  err_reply("bad_request", NULL, "expected {\"subscribe\":[names]}"));
		return;
	}
	cJSON_ArrayForEach(it, s) {
		int i;

		for (i = 0; i < EV_COUNT; i++)
			if (cJSON_IsString(it) && !strcmp(it->valuestring, ev_names[i]))
				break;
		if (i == EV_COUNT) {
			snprintf(m, sizeof(m), "unknown event %.60s",
				 cJSON_IsString(it) ? it->valuestring : "(not a string)");
			cJSON_Delete(req);
			send_json(cfd, CH_EVENTS, seq, err_reply("bad_params", NULL, m));
			return;
		}
		mask |= 1u << i;
	}
	cJSON_Delete(req);
	list = cJSON_CreateObject();
	arr = cJSON_AddArrayToObject(list, "subscribed");
	for (int i = 0; i < EV_COUNT; i++)
		if (mask & (1u << i))
			cJSON_AddItemToArray(arr, cJSON_CreateString(ev_names[i]));
	send_json(cfd, CH_EVENTS, seq, ok_reply(list));   /* the reply first, then the snapshot */
	set_subscription(mask);
}

/* ============================================================== reassembly */

struct msgbuf { char d[CTRL_MSG_MAX + 1]; size_t n; int ch, seq, active; };

static void ctrl_handle(int cfd, struct msgbuf *m, const struct touch_info *ti)
{
	m->d[m->n] = 0;
	DBG("ctrl: ch%d seq%d <- %s", m->ch, m->seq, m->d);
	switch (m->ch) {
	case CH_BRIDGE: ch0(cfd, m->seq, m->d, ti); break;
	case CH_ALS: ch1(cfd, m->seq, m->d, m->n); break;
	case CH_HUB: ch2(cfd, m->seq, m->d); break;
	case CH_EVENTS: ch3(cfd, m->seq, m->d); break;
	default:
		send_json(cfd, m->ch, m->seq, err_reply("unknown_channel", NULL, "unknown channel"));
	}
	ev_flush(cfd);
}

static void ctrl_read(int cfd, struct msgbuf *m, const struct touch_info *ti)
{
	uint8_t r[CTRL_REPORT_LEN];
	ssize_t n;

	while ((n = read(cfd, r, sizeof(r))) > 0) {
		size_t k;

		link_ok("ctrl", &resets);
		host_rx_at = now_ms();   /* the host is there and reading (ev_check_unread) */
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
			send_json(cfd, r[0], r[1], err_reply("too_long", NULL, "message too long"));
			continue;
		}
		memcpy(m->d + m->n, &r[4], k);
		m->n += k;
		if (r[2] & CTRL_LAST) {
			m->active = 0;
			ctrl_handle(cfd, m, ti);
		}
	}
	if (n < 0 && errno == ESHUTDOWN) {
		link_reset = 1;
		return;
	}
	if ((n == 0 || (n < 0 && gadget_gone(errno))) && !fatal) {
		LOG("ctrl: read: %s: the gadget is gone, exiting", n == 0 ? "end of file" : strerror(errno));
		set_fatal();
		set_stop();
	}
}

/* ================================================================== the thread */

static double min_d(double a, double b) { return a < b ? a : b; }

void *ctrl_thread(void *arg)
{
	struct ctrl_ctx *cx = arg;
	struct msgbuf *m = calloc(1, sizeof(*m));

	hub.path = o.hub_sock;
	als.path = o.als_sock;
	hub.buf = malloc(LINE_CAP);
	als.buf = malloc(LINE_CAP);
	if (!m || !hub.buf || !als.buf) {
		LOG("ctrl: out of memory");
		goto out;
	}
	ev_started(cx->cfd);
	while (!stop) {
		struct pollfd p[3];
		double t, next;
		int np = 0, ih = -1, ia = -1, r;

		/* attach by itself when a backend appears (at most one attempt per 2 s each) */
		if (hub.fd < 0)
			be_connect(&hub);
		if (als.fd < 0)
			be_connect(&als);
		t = now_ms();
		if ((sub & EV_ALS) && t >= als_due) {
			als_due = t + 1000;
			poll_als();
		}
		if ((sub & EV_HUB) && t >= hubpoll_due) {
			hubpoll_due = t + 2000;
			poll_hub_state();
		}
		if (ldsnap_due && t >= ldsnap_due && (sub & EV_LDC))
			ld_snapshot();
		if (ldrestore_due && t >= ldrestore_due)
			ld_restore_after_power_on();
		if (reread_due && t >= reread_due) {
			reread_due = 0;
			if ((sub & EV_PANEL) && !(reread_snapshot && ioc_absent())) {
				struct rd rr;

				cached_read(&read_c[R_POWER], READ_FLOOR_MS, &rr);
				cJSON_Delete(rr.data);
				cJSON_Delete(rr.err);
			}
		}
		ev_flush(cx->cfd);

		t = now_ms();
		ev_check_unread(cx->cfd, t);
		next = t + 1000;   /* the stop flag is seen within 1 s */
		if (unread_check)
			next = min_d(next, unread_check);
		if (sub & EV_ALS)
			next = min_d(next, als_due);
		if (sub & EV_HUB)
			next = min_d(next, hubpoll_due);
		if (reread_due)
			next = min_d(next, reread_due);
		if (ldsnap_due && (sub & EV_LDC))
			next = min_d(next, ldsnap_due);
		if (ldrestore_due)
			next = min_d(next, ldrestore_due);
		if (hub.fd < 0)
			next = min_d(next, hub.next_try);
		if (als.fd < 0)
			next = min_d(next, als.next_try);
		p[np++] = (struct pollfd){ .fd = cx->cfd, .events = POLLIN };
		if (hub.fd >= 0) {
			ih = np;
			p[np++] = (struct pollfd){ .fd = hub.fd, .events = POLLIN };
		}
		if (als.fd >= 0) {
			ia = np;
			p[np++] = (struct pollfd){ .fd = als.fd, .events = POLLIN };
		}
		r = poll(p, np, next > t ? (int)(next - t) + 1 : 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			LOG("ctrl: poll: %s", strerror(errno));
			break;
		}
		if (ih >= 0 && p[ih].revents && hub.fd >= 0 && be_recv(&hub) > 0) {
			char *line;

			while ((line = be_take_line(&hub))) {   /* events, late replies */
				cJSON *j = cJSON_Parse(line);

				free(line);
				if (j)
					hub_unsolicited(j);
				cJSON_Delete(j);
			}
		}
		if (ia >= 0 && p[ia].revents && als.fd >= 0 && be_recv(&als) > 0)
			als.n = 0;   /* a late reply to a request that timed out */
		if (p[0].revents & (POLLIN | POLLERR | POLLHUP))
			ctrl_read(cx->cfd, m, &cx->ti);
		if (link_reset) {
			/* the host's tools lost their nodes with the reset: they subscribe again */
			for (int i = 0; i < evq_n; i++)
				free(evq[i]);
			evq_n = 0;
			ev_dropped = 0;
			unread_check = 0;
			set_subscription(0);
			m->active = 0;
			if (link_recover("ctrl", &cx->cfd, o.hidg_ctrl_fd >= 0 ? NULL : o.hidg_ctrl,
					 cx->rdev, &resets) < 0) {
				if (!stop) {
					set_fatal();
					set_stop();
				}
				break;
			}
			link_reset = 0;
		}
	}
out:
	if (hub.fd >= 0)
		close(hub.fd);
	if (als.fd >= 0)
		close(als.fd);
	free(hub.buf);
	free(als.buf);
	free(m);
	for (int i = 0; i < evq_n; i++)
		free(evq[i]);
	for (int i = 0; i < 4; i++)
		free(last[i]);
	cache_drop(&info_c);
	cache_drop(&ldst_c);
	for (int i = 0; i < R_COUNT; i++)
		cache_drop(&read_c[i]);
	return NULL;
}
