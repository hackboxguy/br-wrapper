// SPDX-License-Identifier: GPL-2.0
/*
 * LD_PRELOAD shim for the host tests (in place of strace, which the build host may not have):
 * appends every path the bridge opens, and every unix-socket path it connects to, with a
 * monotonic timestamp, to $OPENLOG:
 *     open <ms> <path>
 *     connect <ms> <path>
 * Covers open, open64, openat, openat64, fopen, fopen64 (glibc's fopen opens internally, not
 * through the interposable open) and connect.
 *
 * Also a host reset for the tests: while the file $FAKE_ESHUTDOWN_TRIGGER exists, reads on fd
 * $FAKE_ESHUTDOWN_FD fail with ESHUTDOWN, as f_hid does when the host resets the link (the data
 * stays queued for a later read). The file holds how many reads in a row fail (empty: 1; f_hid
 * fails a burst, its aborted requests); the last one removes it.
 *
 * And f_hid's one-report buffer: with $FAKE_HIDG_FD and $FAKE_HIDG_HOLD_MS set, a write on that fd
 * leaves it unwritable (no POLLOUT) for the hold time, as a report written to f_hid stays queued
 * until the host's next interrupt poll. A socketpair is writable at once, which hid the rig's
 * event loss (2026-12-01) from the host tests.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static void note(const char *what, const char *path)
{
	static int (*real_open)(const char *, int, ...);
	const char *log = getenv("OPENLOG");
	struct timespec t;
	char line[600];
	int fd, n;

	if (!log || !path)
		return;
	if (!real_open)
		real_open = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open");
	clock_gettime(CLOCK_MONOTONIC, &t);
	n = snprintf(line, sizeof(line), "%s %.1f %s\n", what, t.tv_sec * 1e3 + t.tv_nsec / 1e6, path);
	pthread_mutex_lock(&mu);
	fd = real_open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
	if (fd >= 0) {
		if (write(fd, line, n) < 0) { /* best effort */ }
		close(fd);
	}
	pthread_mutex_unlock(&mu);
}

#define VA_MODE(flags, mode) \
	do { if ((flags) & (O_CREAT | O_TMPFILE)) { va_list ap; va_start(ap, flags); \
	     mode = va_arg(ap, int); va_end(ap); } } while (0)

int open(const char *p, int flags, ...)
{
	static int (*real)(const char *, int, ...);
	int mode = 0;

	VA_MODE(flags, mode);
	if (!real)
		real = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open");
	note("open", p);
	return real(p, flags, mode);
}

int open64(const char *p, int flags, ...)
{
	static int (*real)(const char *, int, ...);
	int mode = 0;

	VA_MODE(flags, mode);
	if (!real)
		real = (int (*)(const char *, int, ...))dlsym(RTLD_NEXT, "open64");
	note("open", p);
	return real(p, flags, mode);
}

int openat(int dir, const char *p, int flags, ...)
{
	static int (*real)(int, const char *, int, ...);
	int mode = 0;

	VA_MODE(flags, mode);
	if (!real)
		real = (int (*)(int, const char *, int, ...))dlsym(RTLD_NEXT, "openat");
	note("open", p);
	return real(dir, p, flags, mode);
}

int openat64(int dir, const char *p, int flags, ...)
{
	static int (*real)(int, const char *, int, ...);
	int mode = 0;

	VA_MODE(flags, mode);
	if (!real)
		real = (int (*)(int, const char *, int, ...))dlsym(RTLD_NEXT, "openat64");
	note("open", p);
	return real(dir, p, flags, mode);
}

FILE *fopen(const char *p, const char *m)
{
	static FILE *(*real)(const char *, const char *);

	if (!real)
		real = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, "fopen");
	note("open", p);
	return real(p, m);
}

FILE *fopen64(const char *p, const char *m)
{
	static FILE *(*real)(const char *, const char *);

	if (!real)
		real = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, "fopen64");
	note("open", p);
	return real(p, m);
}

int connect(int fd, const struct sockaddr *a, socklen_t len)
{
	static int (*real)(int, const struct sockaddr *, socklen_t);

	if (!real)
		real = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "connect");
	if (a && a->sa_family == AF_UNIX)
		note("connect", ((const struct sockaddr_un *)a)->sun_path);
	return real(fd, a, len);
}

ssize_t read(int fd, void *buf, size_t n)
{
	static ssize_t (*real)(int, void *, size_t);
	const char *tfd = getenv("FAKE_ESHUTDOWN_FD"), *trig = getenv("FAKE_ESHUTDOWN_TRIGGER");

	if (!real)
		real = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT, "read");
	if (tfd && trig && fd == atoi(tfd)) {
		FILE *f = fopen(trig, "r+");

		if (f) {
			int left = 1;

			if (fscanf(f, "%d", &left) != 1)
				left = 1;
			if (left <= 1) {
				fclose(f);
				unlink(trig);
			} else {
				rewind(f);
				fprintf(f, "%d\n", left - 1);
				fclose(f);
			}
			errno = ESHUTDOWN;
			return -1;
		}
	}
	return real(fd, buf, n);
}

static long long hidg_hold_until;   /* CLOCK_MONOTONIC us, atomic */

static long long mono_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static int hidg_fd(void)
{
	const char *f = getenv("FAKE_HIDG_FD"), *h = getenv("FAKE_HIDG_HOLD_MS");

	return f && h ? atoi(f) : -1;
}

ssize_t write(int fd, const void *buf, size_t n)
{
	static ssize_t (*real)(int, const void *, size_t);
	ssize_t r;

	if (!real)
		real = (ssize_t (*)(int, const void *, size_t))dlsym(RTLD_NEXT, "write");
	r = real(fd, buf, n);
	if (r > 0 && fd >= 0 && fd == hidg_fd())
		__atomic_store_n(&hidg_hold_until, mono_us() + (long long)(atof(getenv("FAKE_HIDG_HOLD_MS")) * 1000),
				 __ATOMIC_RELAXED);
	return r;
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
	static int (*real)(struct pollfd *, nfds_t, int);
	int hf = hidg_fd(), held = -1, r;
	long long left;

	if (!real)
		real = (int (*)(struct pollfd *, nfds_t, int))dlsym(RTLD_NEXT, "poll");
	if (hf >= 0)
		for (nfds_t i = 0; i < nfds; i++)
			if (fds[i].fd == hf && (fds[i].events & POLLOUT))
				held = (int)i;
	if (held < 0)
		return real(fds, nfds, timeout);
	left = __atomic_load_n(&hidg_hold_until, __ATOMIC_RELAXED) - mono_us();
	if (left > 0 && timeout != 0) {
		/* the report goes out at the host's next poll: wait for it (within the timeout) */
		long long w = timeout < 0 || left < (long long)timeout * 1000 ? left : (long long)timeout * 1000;

		usleep((useconds_t)w);
		if (timeout > 0)
			timeout = timeout - (int)(w / 1000) > 0 ? timeout - (int)(w / 1000) : 0;
		left = __atomic_load_n(&hidg_hold_until, __ATOMIC_RELAXED) - mono_us();
	}
	r = real(fds, nfds, timeout);
	if (r > 0 && left > 0 && (fds[held].revents & POLLOUT)) {
		fds[held].revents &= ~POLLOUT;
		if (!fds[held].revents)
			r--;
	}
	return r;
}
