/*
 * KMV-01: Shared dual-transport helper for Venus userland clients
 * (vtvenus.c, vtvenc.c, venusc.c).
 *
 * When kern.sweet_venus_kernel != 0 (and VENUS_FORCE_SOCK != 1), opens the
 * in-kernel IOKit service "SweetVenus" (SweetVenusUserClient) and exchanges
 * struct venusd_msg messages via IOConnectCallMethod. Otherwise falls back
 * transparently to the Unix domain socket /var/run/venusd.sock.
 */
#ifndef VENUS_XPORT_H
#define VENUS_XPORT_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include "venus_proto.h"

#define SVENUS_SERVICE_NAME  "SweetVenus"
#define SVENUS_SEL_SEND      0u
#define SVENUS_SEL_RECV      1u
#define SVENUS_SEL_SHUTDOWN  2u
#define SVENUS_SEL_INFO      3u

struct venus_xport {
	int          fd;
	io_connect_t conn;
	int          is_kern;
};

#define VENUS_XPORT_INIT { -1, 0, 0 }

static inline int
vx_valid(const struct venus_xport *x)
{
	return x->is_kern ? (x->conn != 0) : (x->fd >= 0);
}

static inline double
vx_mono_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static inline int
vx_kernel_wanted(void)
{
	const char *f = getenv("VENUS_FORCE_SOCK");
	if (f && atoi(f) != 0) {
		return 0;
	}
	int v = 0;
	size_t sz = sizeof(v);
	return sysctlbyname("kern.sweet_venus_kernel", &v, &sz, NULL, 0) == 0 && v != 0;
}

static inline int
vx_connect(struct venus_xport *x, const char *sock_path)
{
	x->fd = -1;
	x->conn = 0;
	x->is_kern = 0;

	if (vx_kernel_wanted()) {
		CFMutableDictionaryRef match = IOServiceMatching(SVENUS_SERVICE_NAME);
		if (match) {
			io_service_t svc = IOServiceGetMatchingService(0, match);
			if (svc) {
				io_connect_t conn = 0;
				kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
				IOObjectRelease(svc);
				if (kr == kIOReturnSuccess && conn != 0) {
					x->conn = conn;
					x->is_kern = 1;
					return 0;
				}
			}
		}
		/* Kernel driver enabled but refused/unavailable -> fall through to socket if present */
	}

	const char *sp = sock_path ? sock_path : VENUSD_SOCK;
	struct sockaddr_un a;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", sp);
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct timeval tv = { 2, 0 };
	int sz = 4 << 20, one = 1;
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	if (connect(fd, (struct sockaddr *)&a, sizeof(a))) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	x->fd = fd;
	x->is_kern = 0;
	return 0;
}

static inline void
vx_shutdown(struct venus_xport *x)
{
	if (x->is_kern) {
		if (x->conn) {
			(void)IOConnectCallMethod(x->conn, SVENUS_SEL_SHUTDOWN,
			    NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
		}
	} else if (x->fd >= 0) {
		shutdown(x->fd, SHUT_RDWR);
	}
}

static inline void
vx_close(struct venus_xport *x)
{
	if (x->is_kern) {
		if (x->conn) {
			IOServiceClose(x->conn);
			x->conn = 0;
		}
		x->is_kern = 0;
	} else if (x->fd >= 0) {
		close(x->fd);
		x->fd = -1;
	}
}

static inline int
vx_sock_wr(int fd, const void *b, size_t n, int ms)
{
	const uint8_t *p = (const uint8_t *)b;
	double t0 = vx_mono_s();
	while (n) {
		ssize_t k = write(fd, p, n);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && (vx_mono_s() - t0) * 1e3 < ms) {
			struct pollfd q = { .fd = fd, .events = POLLOUT };
			poll(&q, 1, 50);
			continue;
		}
		if (k <= 0)
			return -1;
		p += k;
		n -= (size_t)k;
	}
	return 0;
}

static inline int
vx_sock_rd(int fd, void *b, size_t n, int ms)
{
	uint8_t *p = (uint8_t *)b;
	double t0 = vx_mono_s();
	while (n) {
		ssize_t k = read(fd, p, n);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && (vx_mono_s() - t0) * 1e3 < ms) {
			struct pollfd q = { .fd = fd, .events = POLLIN };
			poll(&q, 1, 50);
			continue;
		}
		if (k <= 0)
			return -1;
		p += k;
		n -= (size_t)k;
	}
	return 0;
}

static inline int
vx_send(struct venus_xport *x, const struct venusd_msg *m, const void *payload, int timeout_ms)
{
	if (!vx_valid(x)) {
		errno = EPIPE;
		return -1;
	}
	int tmo = timeout_ms > 0 ? timeout_ms : 2000;
	if (x->is_kern) {
		uint64_t in[3] = {
			(uint64_t)(uintptr_t)(m->len ? payload : NULL),
			(uint64_t)m->len,
			(uint64_t)tmo,
		};
		kern_return_t kr = IOConnectCallMethod(x->conn, SVENUS_SEL_SEND,
		    in, 3, m, sizeof(*m), NULL, NULL, NULL, NULL);
		if (kr == kIOReturnSuccess)
			return 0;
		errno = (kr == kIOReturnTimeout) ? ETIMEDOUT : EIO;
		return -1;
	}
	if (vx_sock_wr(x->fd, m, sizeof(*m), tmo) != 0)
		return -1;
	if (m->len && vx_sock_wr(x->fd, payload, m->len, tmo) != 0)
		return -1;
	return 0;
}

/*
 * Receive one message. Returns:
 *   1  message received (header in *m, payload in *buf grown if needed)
 *   0  poll_ms elapsed with no message yet
 *  -1  connection closed, bad message, or error
 */
static inline int
vx_recv(struct venus_xport *x, struct venusd_msg *m, uint8_t **buf, size_t *cap,
    size_t max_len, int poll_ms, int io_ms)
{
	if (!vx_valid(x))
		return -1;
	memset(m, 0, sizeof(*m));
	if (x->is_kern) {
		for (int attempt = 0; attempt < 2; attempt++) {
			uint64_t in[3] = {
				(uint64_t)(uintptr_t)(*buf),
				(uint64_t)(*cap),
				(uint64_t)(attempt == 0 ? poll_ms : (io_ms > 0 ? io_ms : 2000)),
			};
			uint64_t needed = 0;
			uint32_t out_cnt = 1;
			size_t m_sz = sizeof(*m);
			kern_return_t kr = IOConnectCallMethod(x->conn, SVENUS_SEL_RECV,
			    in, 3, NULL, 0, &needed, &out_cnt, m, &m_sz);
			if (kr == kIOReturnSuccess) {
				if (m_sz != sizeof(*m) || m->magic != VENUSD_MAGIC || m->len > max_len)
					return -1;
				return 1;
			}
			if (kr == kIOReturnTimeout)
				return 0;
			if (kr == kIOReturnNoSpace && attempt == 0 && needed > 0 && needed <= max_len) {
				uint8_t *nb = (uint8_t *)realloc(*buf, (size_t)needed);
				if (!nb)
					return -1;
				*buf = nb;
				*cap = (size_t)needed;
				continue;
			}
			return -1;
		}
		return -1;
	}

	struct pollfd p = { .fd = x->fd, .events = POLLIN };
	int r = poll(&p, 1, poll_ms);
	if (r == 0 || (r < 0 && errno == EINTR))
		return 0;
	if (r < 0)
		return -1;
	int ms = io_ms > 0 ? io_ms : 2000;
	if (vx_sock_rd(x->fd, m, sizeof(*m), ms) != 0 || m->magic != VENUSD_MAGIC || m->len > max_len)
		return -1;
	if (m->len > *cap) {
		uint8_t *nb = (uint8_t *)realloc(*buf, m->len);
		if (!nb)
			return -1;
		*buf = nb;
		*cap = m->len;
	}
	if (m->len && vx_sock_rd(x->fd, *buf, m->len, ms) != 0)
		return -1;
	return 1;
}

#endif /* VENUS_XPORT_H */
