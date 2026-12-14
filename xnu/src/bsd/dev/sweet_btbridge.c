/*
 * redfin 0983: a byte pipe between iOS's Bluetooth stack and phone/bt/btd, so bluetoothd/BlueTool can be
 * driven over the WCN3998's HCI without an Apple transport kext. Made only with boot-arg btbridge=1:
 *
 *   /dev/cu.bluetooth, /dev/uart.bluetooth   the H4 serial port bluetoothd opens (two names, one pipe:
 *                                            the daemon tries cu first, then uart). Bytes written here go
 *                                            to /dev/btbridge; reads return bytes btd wrote.
 *   /dev/btbridge                            btd --bridge opens this: it reads the host's H4 bytes,
 *                                            forwards HCI to the controller and writes replies back.
 *   /dev/btwake                              the H4 wake line bluetoothd pokes; a dummy that accepts
 *                                            everything (reads return one 0 byte) so it does not block.
 *
 * Two 16 KiB rings: h2b (host -> bridge) and b2h (bridge -> host). Blocking reads (PCATCH), O_NONBLOCK
 * honoured, select()/poll() supported. The host side is one opener at a time; opening btbridge resets both
 * rings so each btd run starts clean. Nothing is interpreted here: btd owns H4. "SWEET BTBR:" log lines,
 * quiet once bytes flow. Default off: no nodes, nothing touched.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/select.h>
#include <miscfs/devfs/devfs.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#if CONFIG_NEXUS_KERNEL_PIPE
#include <skywalk/os_skywalk_private.h>
#include <skywalk/nexus/kpipe/nx_kernel_pipe.h>
#endif

void sweet_btbridge_init(void);
int sweet_btbridge_from_host(uint8_t *buf, unsigned cap, unsigned *n);
void sweet_btbridge_to_host(const uint8_t *buf, unsigned len);
bool sweet_btbridge_kernel_on(void);
extern void sweet_bt_start(void);
static void br_ctl_drain(void);
static void br_ctl_init(void);
static void br_sk_ctl_init(void);
static void br_sk_notify_rx(void);
static void br_sk_notify_tx(void);

#define MINOR_HOST      0       /* cu.bluetooth / uart.bluetooth */
#define MINOR_BRIDGE    1       /* btbridge */
#define MINOR_WAKE      2       /* btwake */
#define BR_RING         16384u

static LCK_GRP_DECLARE(br_grp, "sweet-btbridge");
static LCK_MTX_DECLARE(br_lock, &br_grp);

struct ring {
	uint8_t buf[BR_RING];
	uint32_t head, tail;            /* head - tail = bytes present */
	struct selinfo sel;
};

static bool br_kernel_mode;
static struct {
	bool host_open, bridge_open;
	struct ring h2b, b2h;           /* h2b: host writes / bridge reads; b2h: the reverse */
	uint64_t host_rx, host_tx;
	uint32_t wake_writes, wake_reads, dropped;
} br;

static uint32_t
ring_used(const struct ring *r)
{
	return r->head - r->tail;
}

static uint32_t
ring_space(const struct ring *r)
{
	return BR_RING - (r->head - r->tail);
}

/* copy out of a ring into a uio; lock held; returns bytes moved, -errno on uiomove failure */
static int
ring_to_uio(struct ring *r, struct uio *uio)
{
	int moved = 0;
	while (ring_used(r) && uio_resid(uio) > 0) {
		uint32_t off = r->tail % BR_RING;
		uint32_t run = BR_RING - off;
		if (run > ring_used(r)) {
			run = ring_used(r);
		}
		if (run > (uint32_t)uio_resid(uio)) {
			run = (uint32_t)uio_resid(uio);
		}
		lck_mtx_unlock(&br_lock);
		int e = uiomove((caddr_t)(r->buf + off), (int)run, uio);
		lck_mtx_lock(&br_lock);
		if (e) {
			return -e;
		}
		r->tail += run;
		moved += run;
	}
	return moved;
}

/* copy a uio into a ring; lock held; bytes moved, -errno on failure */
static int
uio_to_ring(struct ring *r, struct uio *uio)
{
	int moved = 0;
	while (ring_space(r) && uio_resid(uio) > 0) {
		uint32_t off = r->head % BR_RING;
		uint32_t run = BR_RING - off;
		if (run > ring_space(r)) {
			run = ring_space(r);
		}
		if (run > (uint32_t)uio_resid(uio)) {
			run = (uint32_t)uio_resid(uio);
		}
		lck_mtx_unlock(&br_lock);
		int e = uiomove((caddr_t)(r->buf + off), (int)run, uio);
		lck_mtx_lock(&br_lock);
		if (e) {
			return -e;
		}
		r->head += run;
		moved += run;
	}
	return moved;
}

static int
br_open(dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	int m = minor(dev);
	lck_mtx_lock(&br_lock);
	if (m == MINOR_BRIDGE) {
		if (br.bridge_open) {
			lck_mtx_unlock(&br_lock);
			return EBUSY;
		}
		br.bridge_open = true;
		br.h2b.head = br.h2b.tail = br.b2h.head = br.b2h.tail = 0;   /* a fresh btd run */
		printf("SWEET BTBR: /dev/btbridge opened by btd; rings cleared\n");
	} else if (m == MINOR_HOST) {
		if (br.host_open) {
			lck_mtx_unlock(&br_lock);
			return EBUSY;
		}
		br.host_open = true;
		printf("SWEET BTBR: host serial port opened%s\n", br.bridge_open ? "" : " (no btd yet)");
	}
	lck_mtx_unlock(&br_lock);
	return 0;
}

static int
br_close(dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	int m = minor(dev);
	lck_mtx_lock(&br_lock);
	if (m == MINOR_BRIDGE) {
		br.bridge_open = false;
	} else if (m == MINOR_HOST) {
		br.host_open = false;
	}
	/* wake the other side so a blocked read returns */
	wakeup(&br.h2b);
	wakeup(&br.b2h);
	selwakeup(&br.h2b.sel);
	selwakeup(&br.b2h.sel);
	lck_mtx_unlock(&br_lock);
	return 0;
}

/* host reads b2h, bridge reads h2b; btwake returns one zero byte */
static int
br_read(dev_t dev, struct uio *uio, int ioflag)
{
	int m = minor(dev);
	if (m == MINOR_WAKE) {
		uint8_t z = 0;
		lck_mtx_lock(&br_lock);
		br.wake_reads++;
		lck_mtx_unlock(&br_lock);
		return uio_resid(uio) > 0 ? uiomove((caddr_t)&z, 1, uio) : 0;
	}
	struct ring *r = m == MINOR_HOST ? &br.b2h : &br.h2b;
	lck_mtx_lock(&br_lock);
	while (ring_used(r) == 0) {
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&br_lock);
			return EWOULDBLOCK;
		}
		int e = msleep(r, &br_lock, PZERO | PCATCH, "btbrrd", NULL);
		if (e) {
			lck_mtx_unlock(&br_lock);
			return e;
		}
	}
	int n = ring_to_uio(r, uio);
	if (n >= 0 && m == MINOR_HOST) {
		br.host_rx += (uint32_t)n;
	}
	/* a read freed space in this ring: a writer may be waiting */
	wakeup(r);
	selwakeup(&r->sel);
	lck_mtx_unlock(&br_lock);
	return n < 0 ? -n : 0;
}

static int
br_write(dev_t dev, struct uio *uio, int ioflag)
{
	int m = minor(dev);
	if (m == MINOR_WAKE) {
		lck_mtx_lock(&br_lock);
		if (br.wake_writes++ < 8) {
			printf("SWEET BTBR: /dev/btwake write %lld bytes\n", (long long)uio_resid(uio));
		}
		lck_mtx_unlock(&br_lock);
		uio_update(uio, uio_resid(uio));        /* accept and discard */
		return 0;
	}
	struct ring *r = m == MINOR_HOST ? &br.h2b : &br.b2h;
	lck_mtx_lock(&br_lock);
	int total = 0;
	while (uio_resid(uio) > 0) {
		while (ring_space(r) == 0) {
			if (ioflag & IO_NDELAY) {
				lck_mtx_unlock(&br_lock);
				return total ? 0 : EWOULDBLOCK;
			}
			int e = msleep(r, &br_lock, PZERO | PCATCH, "btbrwr", NULL);
			if (e) {
				lck_mtx_unlock(&br_lock);
				return total ? 0 : e;
			}
		}
		int n = uio_to_ring(r, uio);
		if (n < 0) {
			lck_mtx_unlock(&br_lock);
			return -n;
		}
		total += n;
		if (m == MINOR_HOST) {
			br.host_tx += (uint32_t)n;
		}
		/* data arrived for the reader of this ring */
		wakeup(r);
		selwakeup(&r->sel);
		if (m == MINOR_BRIDGE) {
			/* 1015: btd's bytes for a kernel-control client (bluetoothd) go to its socket */
			lck_mtx_unlock(&br_lock);
			br_ctl_drain();
			br_sk_notify_rx();
			lck_mtx_lock(&br_lock);
		}
	}
	lck_mtx_unlock(&br_lock);
	return 0;
}

static int
br_select(dev_t dev, int which, void * wql, proc_t p)
{
	int m = minor(dev);
	if (m == MINOR_WAKE) {
		return 1;       /* always ready */
	}
	/* a side reads one ring and writes the other */
	struct ring *rd = m == MINOR_HOST ? &br.b2h : &br.h2b;
	struct ring *wr = m == MINOR_HOST ? &br.h2b : &br.b2h;
	int ready = 0;
	lck_mtx_lock(&br_lock);
	if (which == FREAD) {
		if (ring_used(rd)) {
			ready = 1;
		} else {
			selrecord(p, &rd->sel, wql);
		}
	} else if (which == FWRITE) {
		if (ring_space(wr)) {
			ready = 1;
		} else {
			selrecord(p, &wr->sel, wql);
		}
	}
	lck_mtx_unlock(&br_lock);
	return ready;
}

static int
br_ioctl(dev_t dev, u_long cmd, __unused caddr_t data, __unused int fflag, __unused proc_t p)
{
	/* a serial port gets plenty of termios/TIOC* ioctls; accept them so the daemon proceeds */
	if (minor(dev) == MINOR_WAKE || ((cmd >> 8) & 0xff) == 't') {
		return 0;
	}
	return 0;
}

static const struct cdevsw br_cdevsw = {
	.d_open       = br_open,
	.d_close      = br_close,
	.d_read       = br_read,
	.d_write      = br_write,
	.d_ioctl      = br_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = br_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

void
sweet_btbridge_init(void)
{
	uint32_t on = 0;
	PE_parse_boot_argn("btbridge", &on, sizeof(on));
	if (!on) {
		return;
	}
	int major = cdevsw_add(-1, &br_cdevsw);
	if (major < 0) {
		printf("SWEET BTBR: cdevsw_add failed (%d)\n", major);
		return;
	}
	uint32_t btk = 1;
	PE_parse_boot_argn("sweetbtk", &btk, sizeof(btk));
	br_kernel_mode = (btk != 0);
	void *a = devfs_make_node(makedev(major, MINOR_HOST), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "cu.bluetooth");
	void *b = devfs_make_node(makedev(major, MINOR_HOST), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "uart.bluetooth");
	/* When XNU owns Bluetooth, omit /dev/btbridge so userland btd-bridge exits 0 cleanly without racing SE5. */
	void *c = br_kernel_mode ? NULL : devfs_make_node(makedev(major, MINOR_BRIDGE), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "btbridge");
	void *d = devfs_make_node(makedev(major, MINOR_WAKE), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "btwake");
	printf("SWEET BTBR: /dev/cu.bluetooth %s, /dev/uart.bluetooth %s, /dev/btbridge %s, /dev/btwake %s (major %d)\n",
	    a ? "ok" : "failed", b ? "ok" : "failed", br_kernel_mode ? "kernel" : (c ? "ok" : "failed"),
	    d ? "ok" : "failed", major);
	if (br_kernel_mode) {
		lck_mtx_lock(&br_lock);
		br.bridge_open = true;
		lck_mtx_unlock(&br_lock);
	}
	if (!(on & 2)) {
		br_ctl_init();
		br_sk_ctl_init();
	}
	if (br_kernel_mode) {
		sweet_bt_start();
	}
}

/*
 * ---- redfin 1015: the kernel control com.apple.uart.bluetooth --------------------------------------------
 *
 * iOS 16's bluetoothd and BlueTool do not read a tty: they open a PF_SYSTEM kernel control named
 * com.apple.uart[.sk].bluetooth (AppleOnboardSerial's, absent here), set termios through
 * getsockopt/setsockopt(SYSPROTO_CONTROL, TIOCGETA 0x40487413 / TIOCSETA 0x80487414) and then stream H4
 * bytes (ios-asteroids docs/BT_IOS_TRANSPORT.md, from disassembly; their Poco F1 WCN3990 works this way).
 * This control is the same pipe as /dev/cu.bluetooth: what the client sends goes to h2b (btd reads it on
 * /dev/btbridge), what btd writes to b2h is queued on the client's socket. Not privileged (bluetoothd runs as
 * mobile), one client at a time (a new one replaces the old). bluetoothd's default is the Skywalk name
 * (.sk.), which needs a channel we do not have: its launchd job gets
 * BT_HCI_TRANSPORT=H4BC:POSIX:com.apple.uart.bluetooth,3000000 (tools-claude/bt-launchd.py).
 * termios is kept and given back, nothing reaches the UART (btd owns its speed). btbridge=3: no control.
 */
static kern_ctl_ref br_ctl_ref;
static uint32_t br_ctl_unit;            /* 0: no client */
static bool br_ctl_draining;
static uint8_t br_termios[72];          /* struct termios as userland passes it (iOS: 72 bytes) */
static uint32_t br_ctl_opts_said, br_ctl_sent, br_ctl_queued;
static uint32_t br_ctl_hex_said, br_ctl_err_said;  /* diag: client bytes in hex, enqueue errors */

static errno_t
br_ctl_connect(__unused kern_ctl_ref ref, struct sockaddr_ctl *sac, void **unitinfo)
{
	char who[32] = "?";
	proc_selfname(who, sizeof(who));
	lck_mtx_lock(&br_lock);
	uint32_t old = br_ctl_unit;
	br_ctl_unit = sac->sc_unit;
	br.b2h.head = br.b2h.tail = 0;          /* a new client starts clean (as a fresh open would) */
	if (br_kernel_mode) {
		br.h2b.head = br.h2b.tail = 0;
	}
	lck_mtx_unlock(&br_lock);
	*unitinfo = NULL;
	printf("SWEET BTBR: kernel control connected by %s (unit %u%s)%s\n", who, sac->sc_unit, old ? ", replaces the last" : "",
	    br.bridge_open ? "" : ", no btd yet");
	return 0;
}

static errno_t
br_ctl_disconnect(__unused kern_ctl_ref ref, u_int32_t unit, __unused void *unitinfo)
{
	lck_mtx_lock(&br_lock);
	if (br_ctl_unit == unit) {
		br_ctl_unit = 0;
	}
	lck_mtx_unlock(&br_lock);
	printf("SWEET BTBR: kernel control unit %u gone (%u bytes in, %u out; unread by btd %u, unsent to client %u, btd %s)\n",
	    unit, br_ctl_sent, br_ctl_queued, br.h2b.head - br.h2b.tail, br.b2h.head - br.b2h.tail,
	    br.bridge_open ? "open" : "not open");
	return 0;
}

/* client -> btd: into h2b, waiting up to 2 s for room */
static errno_t
br_ctl_send(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo, mbuf_t m, __unused int flags)
{
	errno_t error = 0;
	lck_mtx_lock(&br_lock);
	for (mbuf_t n = m; n != NULL && error == 0; n = mbuf_next(n)) {
		const uint8_t *p = mbuf_data(n);
		size_t len = mbuf_len(n);
		if (len > 0 && br_ctl_hex_said < 24) {      /* diag: what the client sends */
			br_ctl_hex_said++;
			printf("SWEET BTBR: client sends %zu bytes (btd %s, h2b unread %u):", len, br.bridge_open ? "open" : "not open",
			    br.h2b.head - br.h2b.tail);
			for (size_t i = 0; i < len && i < 32; i++) {
				printf(" %02x", p[i]);
			}
			printf("\n");
		}
		while (len > 0) {
			if (ring_space(&br.h2b) == 0) {
				struct timespec ts = { 2, 0 };
				if (msleep(&br.h2b, &br_lock, PZERO, "btbrctl", &ts) == EWOULDBLOCK) {
					br.dropped += (uint32_t)len;
					error = ENOBUFS;
					break;
				}
				continue;
			}
			uint32_t at = br.h2b.head % BR_RING, run = BR_RING - at;
			if (run > ring_space(&br.h2b)) {
				run = ring_space(&br.h2b);
			}
			if (run > len) {
				run = (uint32_t)len;
			}
			memcpy(br.h2b.buf + at, p, run);
			br.h2b.head += run;
			p += run;
			len -= run;
			br_ctl_sent += run;
			wakeup(&br.h2b);
			selwakeup(&br.h2b.sel);
		}
	}
	lck_mtx_unlock(&br_lock);
	mbuf_freem(m);
	return error;
}

/* btd -> client: what fits in the socket now; the rest when the client reads (br_ctl_rcvd) */
static void
br_ctl_drain(void)
{
	uint8_t chunk[1024];
	lck_mtx_lock(&br_lock);
	if (br_ctl_draining || br_ctl_unit == 0) {
		lck_mtx_unlock(&br_lock);
		return;
	}
	br_ctl_draining = true;
	while (br_ctl_unit != 0 && ring_used(&br.b2h) != 0) {
		uint32_t unit = br_ctl_unit, at = br.b2h.tail % BR_RING, run = BR_RING - at;
		if (run > ring_used(&br.b2h)) {
			run = ring_used(&br.b2h);
		}
		if (run > sizeof(chunk)) {
			run = sizeof(chunk);
		}
		memcpy(chunk, br.b2h.buf + at, run);
		lck_mtx_unlock(&br_lock);
		errno_t e = ctl_enqueuedata(br_ctl_ref, unit, chunk, run, 0);
		lck_mtx_lock(&br_lock);
		if (e != 0) {
			if (br_ctl_err_said++ < 8) {
				printf("SWEET BTBR: ctl_enqueuedata unit %u, %u bytes -> %d\n", unit, run, e);
			}
			break;                  /* the socket is full: br_ctl_rcvd drains again */
		}
		if (br_ctl_queued == 0) {
			printf("SWEET BTBR: first %u bytes from btd to the client\n", run);
		}
		br.b2h.tail += run;
		br_ctl_queued += run;
		wakeup(&br.b2h);                /* room for btd's writes */
		selwakeup(&br.b2h.sel);
	}
	br_ctl_draining = false;
	lck_mtx_unlock(&br_lock);
}

static void
br_ctl_rcvd(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo, __unused int flags)
{
	br_ctl_drain();
}

static errno_t
br_ctl_setopt(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo, int opt, void *data, size_t len)
{
	if ((uint32_t)opt == 0x80487414u && data != NULL && len <= sizeof(br_termios)) {      /* TIOCSETA */
		memcpy(br_termios, data, len);
	}
	if (br_ctl_opts_said++ < 24) {
		/* struct termios (arm64): c_iflag, c_oflag, c_cflag, c_lflag (8 bytes each), c_cc[20], c_ispeed, c_ospeed */
		uint64_t cflag = 0, ospeed = 0;
		if (len >= 72 && data != NULL) {
			memcpy(&cflag, (uint8_t *)data + 16, 8);
			memcpy(&ospeed, (uint8_t *)data + 64, 8);
		}
		printf("SWEET BTBR: control setopt %#x (%zu bytes)%s c_cflag %#llx speed %llu\n", (uint32_t)opt, len,
		    (uint32_t)opt == 0x80487414u ? " termios:" : "", cflag, ospeed);
	}
	return 0;
}

static errno_t
br_ctl_getopt(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo, int opt, void *data, size_t *len)
{
	if (br_ctl_opts_said++ < 24) {
		printf("SWEET BTBR: control getopt %#x (%zu bytes)\n", (uint32_t)opt, len ? *len : 0);
	}
	if ((uint32_t)opt == 0x40487413u) {                    /* TIOCGETA */
		if (data != NULL && len != NULL) {
			size_t n = *len < sizeof(br_termios) ? *len : sizeof(br_termios);
			memcpy(data, br_termios, n);
			*len = n;
		}
		return 0;
	}
	if (data != NULL && len != NULL) {
		bzero(data, *len);
	}
	return 0;
}

static void
br_ctl_init(void)
{
	struct kern_ctl_reg reg;
	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, "com.apple.uart.bluetooth", sizeof(reg.ctl_name));
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM | CTL_FLAG_REG_EXTENDED;
	reg.ctl_sendsize = 64 * 1024;
	reg.ctl_recvsize = 64 * 1024;
	reg.ctl_connect = br_ctl_connect;
	reg.ctl_disconnect = br_ctl_disconnect;
	reg.ctl_send = br_ctl_send;
	reg.ctl_setopt = br_ctl_setopt;
	reg.ctl_getopt = br_ctl_getopt;
	reg.ctl_rcvd = br_ctl_rcvd;
	/* termios defaults: 3 Mbaud raw (8N1, CREAD, CRTS_IFLOW|CCTS_OFLOW = 0x38b00) until the client sets its own */
	uint64_t cflag = 0x38b00, speed = 3000000;
	memcpy(br_termios + 16, &cflag, 8);
	memcpy(br_termios + 56, &speed, 8);
	memcpy(br_termios + 64, &speed, 8);
	errno_t e = ctl_register(&reg, &br_ctl_ref);
	printf("SWEET BTBR: kernel control com.apple.uart.bluetooth -> %d (id %u)\n", e, reg.ctl_id);
}

bool
sweet_btbridge_kernel_on(void)
{
	return br_kernel_mode;
}

int
sweet_btbridge_from_host(uint8_t *buf, unsigned cap, unsigned *n)
{
	*n = 0;
	lck_mtx_lock(&br_lock);
	while (ring_used(&br.h2b) == 0) {
		if (!br_kernel_mode) {
			lck_mtx_unlock(&br_lock);
			return ENXIO;
		}
		(void)msleep(&br.h2b, &br_lock, PZERO, "btkh2b", NULL);
	}
	unsigned got = 0;
	while (ring_used(&br.h2b) && got < cap) {
		uint32_t off = br.h2b.tail % BR_RING;
		uint32_t run = BR_RING - off;
		if (run > ring_used(&br.h2b)) {
			run = ring_used(&br.h2b);
		}
		if (run > cap - got) {
			run = cap - got;
		}
		memcpy(buf + got, br.h2b.buf + off, run);
		br.h2b.tail += run;
		got += run;
	}
	*n = got;
	wakeup(&br.h2b);
	selwakeup(&br.h2b.sel);
	lck_mtx_unlock(&br_lock);
	if (got > 0) {
		br_sk_notify_tx();
	}
	return 0;
}

void
sweet_btbridge_to_host(const uint8_t *buf, unsigned len)
{
	unsigned off = 0;
	lck_mtx_lock(&br_lock);
	for (unsigned tries = 0; off < len && tries < 200;) {
		if (ring_space(&br.b2h) == 0) {
			lck_mtx_unlock(&br_lock);
			br_ctl_drain();
			lck_mtx_lock(&br_lock);
			if (ring_space(&br.b2h) == 0) {
				struct timespec ts = { 0, 1000000 };
				(void)msleep(&br.b2h, &br_lock, PZERO, "btkb2h", &ts);
				tries++;
				continue;
			}
		}
		uint32_t at = br.b2h.head % BR_RING;
		uint32_t run = BR_RING - at;
		if (run > ring_space(&br.b2h)) {
			run = ring_space(&br.b2h);
		}
		if (run > len - off) {
			run = len - off;
		}
		memcpy(br.b2h.buf + at, buf + off, run);
		br.b2h.head += run;
		off += run;
		wakeup(&br.b2h);
		selwakeup(&br.b2h.sel);
	}
	lck_mtx_unlock(&br_lock);
	br_ctl_drain();
	br_sk_notify_rx();
}

/*
 * ---- NET-06: native Skywalk kernel control com.apple.uart.sk.bluetooth -----------------------------------
 *
 * When BT_HCI_TRANSPORT is unset in com.apple.bluetoothd.plist, bluetoothd reads transport-encoding (3=H4BC)
 * from the "bluetooth" / "marconi-bt" IOKit nub and opens PF_SYSTEM/SYSPROTO_CONTROL "com.apple.uart.sk.bluetooth":
 *   1. setsockopt(SYSPROTO_CONTROL, 0x800c5414, { uint32_t buf_size, rx_slots, tx_slots }, 12)
 *   2. getsockopt(SYSPROTO_CONTROL, 0x40105412, &nexus_uuid, &16)
 *   3. os_channel_create(nexus_uuid, 0) -> NEXUS_TYPE_KERNEL_PIPE channel for H4 TX/RX frames.
 *
 * Opt-out via boot-arg sweetbtsk=0 (or kern.sweet_bt_skywalk=0 before connect); POSIX com.apple.uart.bluetooth
 * stays registered as a fallback.
 */
static int bt_skywalk_on = 1;
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_skywalk, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_skywalk_on, 0,
    "NET-06: native Skywalk com.apple.uart.sk.bluetooth transport (1 default on, 0 off)");

#if CONFIG_NEXUS_KERNEL_PIPE
#define BT_SK_OPT_SETUP         0x800c5414u
#define BT_SK_OPT_GET_UUID      0x40105412u

struct bt_sk_cfg {
	uint32_t buf_size;
	uint32_t rx_slots;
	uint32_t tx_slots;
};

static LCK_MTX_DECLARE(br_sk_ctl_mtx, &br_grp);
static LCK_MTX_DECLARE(br_sk_ring_mtx, &br_grp);

static struct {
	kern_ctl_ref ctl_ref;
	uint32_t ctl_unit;
	bool dom_ready;
	uuid_t dom_prov_uuid;
	nexus_controller_t ncd;
	uuid_t prov_uuid;
	uuid_t nx_uuid;
	uint32_t bufsz;
	uint32_t rx_slots;
	uint32_t tx_slots;
	kern_pbufpool_t tx_pp;
	kern_pbufpool_t rx_pp;
	kern_channel_ring_t txring;
	kern_channel_ring_t rxring;
	bool ch_open;
	uint32_t ctl_conns, ch_conns, opts_said, errs;
	uint64_t tx_slots_cnt, tx_bytes, rx_slots_cnt, rx_bytes;
} br_sk;

static int
sysctl_bt_sk_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	int n = snprintf(buf, sizeof(buf),
	    "on=%d ctl=%u ch=%u open=%d buf=%u slots=%u/%u tx=%lluB/%lluS rx=%lluB/%lluS err=%u",
	    bt_skywalk_on, br_sk.ctl_conns, br_sk.ch_conns, br_sk.ch_open ? 1 : 0,
	    br_sk.bufsz, br_sk.rx_slots, br_sk.tx_slots,
	    (unsigned long long)br_sk.tx_bytes, (unsigned long long)br_sk.tx_slots_cnt,
	    (unsigned long long)br_sk.rx_bytes, (unsigned long long)br_sk.rx_slots_cnt,
	    br_sk.errs);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bt_sk_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_bt_sk_stats, "A", "NET-06: Skywalk com.apple.uart.sk.bluetooth counters");

static errno_t
br_sk_dom_init(__unused kern_nexus_domain_provider_t domprov)
{
	return 0;
}

static void
br_sk_dom_fini(__unused kern_nexus_domain_provider_t domprov)
{
}

static errno_t
br_sk_pre_connect(__unused kern_nexus_provider_t nxprov, __unused proc_t p, kern_nexus_t nexus,
    __unused nexus_port_t nexus_port, __unused kern_channel_t channel, void **ch_ctx)
{
	kern_pbufpool_t tpp = NULL, rpp = NULL;
	errno_t err = kern_nexus_get_pbufpool(nexus, &tpp, &rpp);
	if (err != 0 || tpp == NULL || rpp == NULL) {
		br_sk.errs++;
		printf("SWEET BTBR: skywalk pre_connect pbufpool err %d\n", err);
		return err ? err : ENOMEM;
	}
	lck_mtx_lock(&br_sk_ring_mtx);
	br_sk.tx_pp = tpp;
	br_sk.rx_pp = rpp;
	lck_mtx_unlock(&br_sk_ring_mtx);
	*ch_ctx = nexus;
	return 0;
}

static errno_t
br_sk_connected(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	br_sk.ch_open = true;
	br_sk.ch_conns++;
	uint32_t cn = br_sk.ch_conns;
	lck_mtx_unlock(&br_sk_ring_mtx);
	printf("SWEET BTBR: skywalk channel #%u connected (buf %u, rx %u, tx %u)\n",
	    cn, br_sk.bufsz, br_sk.rx_slots, br_sk.tx_slots);
	br_sk_notify_rx();
	return 0;
}

static void
br_sk_pre_disconnect(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	br_sk.ch_open = false;
	lck_mtx_unlock(&br_sk_ring_mtx);
}

static void
br_sk_disconnected(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	br_sk.ch_open = false;
	br_sk.tx_pp = NULL;
	br_sk.rx_pp = NULL;
	br_sk.txring = NULL;
	br_sk.rxring = NULL;
	lck_mtx_unlock(&br_sk_ring_mtx);
	printf("SWEET BTBR: skywalk channel disconnected (tx %lluB/%lluS, rx %lluB/%lluS)\n",
	    (unsigned long long)br_sk.tx_bytes, (unsigned long long)br_sk.tx_slots_cnt,
	    (unsigned long long)br_sk.rx_bytes, (unsigned long long)br_sk.rx_slots_cnt);
}

static errno_t
br_sk_ring_init(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_t channel,
    kern_channel_ring_t ring, boolean_t is_tx_ring, void **ring_ctx)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	if (is_tx_ring) {
		br_sk.txring = ring;
	} else {
		br_sk.rxring = ring;
	}
	lck_mtx_unlock(&br_sk_ring_mtx);
	*ring_ctx = ring;
	return 0;
}

static void
br_sk_ring_fini(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, kern_channel_ring_t ring)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	if (br_sk.txring == ring) {
		br_sk.txring = NULL;
	}
	if (br_sk.rxring == ring) {
		br_sk.rxring = NULL;
	}
	lck_mtx_unlock(&br_sk_ring_mtx);
}

static errno_t
br_sk_slot_init(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_ring_t ring,
    __unused channel_slot_t slot, __unused uint32_t slot_id, struct kern_slot_prop **slot_prop_addr, void **pslot_ctx)
{
	*slot_prop_addr = NULL;
	*pslot_ctx = NULL;
	return 0;
}

static void
br_sk_slot_fini(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus, __unused kern_channel_ring_t ring,
    __unused channel_slot_t slot, __unused uint32_t slot_id)
{
}

static errno_t
br_sk_sync_tx(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus,
    kern_channel_ring_t ring, __unused uint32_t flags)
{
	kern_channel_slot_t ts = kern_channel_get_next_slot(ring, NULL, NULL);
	kern_channel_slot_t last_ts = NULL;
	struct kern_channel_ring_stat_increment stats;
	bzero(&stats, sizeof(stats));

	while (ts != NULL) {
		kern_packet_t ph = kern_channel_slot_get_packet(ring, ts);
		if (ph == 0) {
			break;
		}
		kern_buflet_t buf = kern_packet_get_next_buflet(ph, NULL);
		if (buf == NULL) {
			break;
		}
		const uint8_t *baddr = (const uint8_t *)kern_buflet_get_data_address(buf);
		uint16_t doff = kern_buflet_get_data_offset(buf);
		uint16_t dlen = kern_buflet_get_data_length(buf);

		if (dlen > 0 && baddr != NULL) {
			lck_mtx_lock(&br_lock);
			if (ring_space(&br.h2b) < dlen) {
				lck_mtx_unlock(&br_lock);
				break; /* leave this slot for next sync once bt_tx_thread drains h2b */
			}
			const uint8_t *p = baddr + doff;
			if (br_ctl_hex_said < 24) {
				br_ctl_hex_said++;
				printf("SWEET BTBR: skywalk TX %u bytes (btd %s, h2b unread %u):",
				    (unsigned)dlen, br.bridge_open ? "open" : "not open", br.h2b.head - br.h2b.tail);
				for (unsigned i = 0; i < dlen && i < 32; i++) {
					printf(" %02x", p[i]);
				}
				printf("\n");
			}
			uint32_t rem = dlen;
			while (rem > 0) {
				uint32_t at = br.h2b.head % BR_RING;
				uint32_t run = BR_RING - at;
				if (run > rem) {
					run = rem;
				}
				memcpy(br.h2b.buf + at, p, run);
				br.h2b.head += run;
				p += run;
				rem -= run;
			}
			wakeup(&br.h2b);
			selwakeup(&br.h2b.sel);
			lck_mtx_unlock(&br_lock);
		}

		(void)kern_channel_slot_detach_packet(ring, ts, ph);
		kern_pbufpool_free(br_sk.tx_pp, ph);
		stats.kcrsi_slots_transferred++;
		stats.kcrsi_bytes_transferred += dlen;
		br_sk.tx_slots_cnt++;
		br_sk.tx_bytes += dlen;
		last_ts = ts;
		ts = kern_channel_get_next_slot(ring, ts, NULL);
	}

	if (last_ts != NULL) {
		kern_channel_advance_slot(ring, last_ts);
		kern_channel_increment_ring_stats(ring, &stats);
	}
	(void)kern_channel_reclaim(ring);
	return 0;
}

static errno_t
br_sk_sync_rx(__unused kern_nexus_provider_t nxprov, __unused kern_nexus_t nexus,
    kern_channel_ring_t ring, __unused uint32_t flags)
{
	(void)kern_channel_reclaim(ring);

	kern_pbufpool_t rpp = br_sk.rx_pp;
	if (rpp == NULL) {
		return 0;
	}
	uint32_t max_chunk = br_sk.bufsz ? br_sk.bufsz : 1024u;
	kern_channel_slot_t rs = kern_channel_get_next_slot(ring, NULL, NULL);
	kern_channel_slot_t last_rs = NULL;
	struct kern_channel_ring_stat_increment stats;
	bzero(&stats, sizeof(stats));

	while (rs != NULL) {
		lck_mtx_lock(&br_lock);
		uint32_t avail = ring_used(&br.b2h);
		lck_mtx_unlock(&br_lock);
		if (avail == 0) {
			break;
		}
		uint32_t want = avail < max_chunk ? avail : max_chunk;

		kern_packet_t ph = kern_channel_slot_get_packet(ring, rs);
		if (ph != 0) {
			(void)kern_channel_slot_detach_packet(ring, rs, ph);
			kern_pbufpool_free(rpp, ph);
			ph = 0;
		}
		if (kern_pbufpool_alloc_nosleep(rpp, 1, &ph) != 0 || ph == 0) {
			break;
		}
		kern_buflet_t buf = kern_packet_get_next_buflet(ph, NULL);
		uint8_t *baddr = buf ? (uint8_t *)kern_buflet_get_data_address(buf) : NULL;
		if (baddr == NULL) {
			kern_pbufpool_free(rpp, ph);
			br_sk.errs++;
			break;
		}

		lck_mtx_lock(&br_lock);
		uint32_t cur = ring_used(&br.b2h);
		uint32_t n = cur < want ? cur : want;
		uint32_t moved = 0;
		while (moved < n) {
			uint32_t at = br.b2h.tail % BR_RING;
			uint32_t run = BR_RING - at;
			if (run > n - moved) {
				run = n - moved;
			}
			memcpy(baddr + moved, br.b2h.buf + at, run);
			br.b2h.tail += run;
			moved += run;
		}
		if (moved > 0) {
			wakeup(&br.b2h);
			selwakeup(&br.b2h.sel);
		}
		lck_mtx_unlock(&br_lock);

		if (moved == 0) {
			kern_pbufpool_free(rpp, ph);
			break;
		}
		(void)kern_buflet_set_data_offset(buf, 0);
		(void)kern_buflet_set_data_length(buf, (uint16_t)moved);
		(void)kern_packet_finalize(ph);
		if (kern_channel_slot_attach_packet(ring, rs, ph) != 0) {
			kern_pbufpool_free(rpp, ph);
			br_sk.errs++;
			break;
		}
		if (br_sk.rx_bytes == 0) {
			printf("SWEET BTBR: skywalk first %u bytes from btd to client\n", moved);
		}
		stats.kcrsi_slots_transferred++;
		stats.kcrsi_bytes_transferred += moved;
		br_sk.rx_slots_cnt++;
		br_sk.rx_bytes += moved;
		last_rs = rs;
		rs = kern_channel_get_next_slot(ring, rs, NULL);
	}

	if (last_rs != NULL) {
		kern_channel_advance_slot(ring, last_rs);
		kern_channel_increment_ring_stats(ring, &stats);
	}
	return 0;
}

static void
br_sk_notify_rx(void)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	kern_channel_ring_t r = br_sk.ch_open ? br_sk.rxring : NULL;
	if (r != NULL) {
		kern_channel_notify(r, 0);
	}
	lck_mtx_unlock(&br_sk_ring_mtx);
}

static void
br_sk_notify_tx(void)
{
	lck_mtx_lock(&br_sk_ring_mtx);
	kern_channel_ring_t r = br_sk.ch_open ? br_sk.txring : NULL;
	if (r != NULL) {
		kern_channel_notify(r, 0);
	}
	lck_mtx_unlock(&br_sk_ring_mtx);
}

static void
br_sk_instance_free_locked(void)
{
	if (br_sk.ncd != NULL && !uuid_is_null(br_sk.nx_uuid)) {
		(void)kern_nexus_controller_free_provider_instance(br_sk.ncd, br_sk.nx_uuid);
		uuid_clear(br_sk.nx_uuid);
	}
	if (br_sk.ncd != NULL && !uuid_is_null(br_sk.prov_uuid)) {
		(void)kern_nexus_controller_deregister_provider(br_sk.ncd, br_sk.prov_uuid);
		uuid_clear(br_sk.prov_uuid);
	}
}

static errno_t
br_sk_setup_locked(uint32_t req_bufsz, uint32_t req_rx, uint32_t req_tx)
{
	errno_t err = 0;
	if (!br_sk.dom_ready) {
		struct kern_nexus_domain_provider_init dom_init = {
			.nxdpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,
			.nxdpi_flags = 0,
			.nxdpi_init = br_sk_dom_init,
			.nxdpi_fini = br_sk_dom_fini,
		};
		err = kern_nexus_register_domain_provider(NEXUS_TYPE_KERNEL_PIPE,
		    (const uint8_t *)"sweet_bt_kpipe", &dom_init, sizeof(dom_init), &br_sk.dom_prov_uuid);
		if (err != 0) {
			printf("SWEET BTBR: skywalk register_domain_provider -> %d\n", err);
			br_sk.errs++;
			return err;
		}
		err = kern_nexus_controller_create(&br_sk.ncd);
		if (err != 0) {
			printf("SWEET BTBR: skywalk controller_create -> %d\n", err);
			br_sk.errs++;
			return err;
		}
		br_sk.dom_ready = true;
	}

	br_sk_instance_free_locked();

	uint32_t bufsz = req_bufsz < 256u ? 256u : (req_bufsz > 4096u ? 4096u : req_bufsz);
	/* Skywalk ring has 1 sentinel slot; adding 1 for 63 -> 64 gives 63 usable slots and a clean power-of-2 */
	uint32_t rx_slots = req_rx < 16u ? 64u : (req_rx > 256u ? 256u : ((req_rx & 1u) ? req_rx + 1u : req_rx));
	uint32_t tx_slots = req_tx < 16u ? 64u : (req_tx > 256u ? 256u : ((req_tx & 1u) ? req_tx + 1u : req_tx));

	nexus_attr_t nxa = NULL;
	err = kern_nexus_attr_create(&nxa);
	if (err != 0) {
		br_sk.errs++;
		return err;
	}
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_ANONYMOUS, 1);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_TX_RINGS, 1);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_RX_RINGS, 1);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_TX_SLOTS, tx_slots);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_RX_SLOTS, rx_slots);
	(void)kern_nexus_attr_set(nxa, NEXUS_ATTR_SLOT_BUF_SIZE, bufsz);

	struct kern_nexus_provider_init prov_init = {
		.nxpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,
		.nxpi_flags = NXPIF_VIRTUAL_DEVICE,
		.nxpi_pre_connect = br_sk_pre_connect,
		.nxpi_connected = br_sk_connected,
		.nxpi_pre_disconnect = br_sk_pre_disconnect,
		.nxpi_disconnected = br_sk_disconnected,
		.nxpi_ring_init = br_sk_ring_init,
		.nxpi_ring_fini = br_sk_ring_fini,
		.nxpi_slot_init = br_sk_slot_init,
		.nxpi_slot_fini = br_sk_slot_fini,
		.nxpi_sync_tx = br_sk_sync_tx,
		.nxpi_sync_rx = br_sk_sync_rx,
		.nxpi_tx_doorbell = NULL,
	};

	err = kern_nexus_controller_register_provider(br_sk.ncd, br_sk.dom_prov_uuid,
	    (const uint8_t *)"com.apple.nexus.sweet_bt", &prov_init, sizeof(prov_init), nxa, &br_sk.prov_uuid);
	kern_nexus_attr_destroy(nxa);
	if (err != 0) {
		printf("SWEET BTBR: skywalk register_provider -> %d\n", err);
		br_sk.errs++;
		return err;
	}

	struct kern_nexus_init nx_init = {
		.nxi_version = KERN_NEXUS_CURRENT_VERSION,
		.nxi_flags = 0,
		.nxi_tx_pbufpool = NULL,
		.nxi_rx_pbufpool = NULL,
	};
	err = kern_nexus_controller_alloc_provider_instance(br_sk.ncd, br_sk.prov_uuid,
	    &br_sk, NULL, &br_sk.nx_uuid, &nx_init);
	if (err != 0) {
		printf("SWEET BTBR: skywalk alloc_provider_instance -> %d\n", err);
		(void)kern_nexus_controller_deregister_provider(br_sk.ncd, br_sk.prov_uuid);
		uuid_clear(br_sk.prov_uuid);
		br_sk.errs++;
		return err;
	}
	br_sk.bufsz = bufsz;
	br_sk.rx_slots = rx_slots;
	br_sk.tx_slots = tx_slots;
	uuid_string_t ustr;
	uuid_unparse_upper(br_sk.nx_uuid, ustr);
	printf("SWEET BTBR: skywalk nexus %s ready (buf %u, rx %u, tx %u)\n", ustr, bufsz, rx_slots, tx_slots);
	return 0;
}

static errno_t
br_sk_ctl_connect(__unused kern_ctl_ref ref, struct sockaddr_ctl *sac, void **unitinfo)
{
	if (!bt_skywalk_on) {
		return ENOTSUP;
	}
	char who[32] = "?";
	proc_selfname(who, sizeof(who));
	lck_mtx_lock(&br_lock);
	br.b2h.head = br.b2h.tail = 0;
	if (br_kernel_mode) {
		br.h2b.head = br.h2b.tail = 0;
	}
	lck_mtx_unlock(&br_lock);
	lck_mtx_lock(&br_sk_ctl_mtx);
	br_sk.ctl_unit = sac->sc_unit;
	br_sk.ctl_conns++;
	lck_mtx_unlock(&br_sk_ctl_mtx);
	*unitinfo = NULL;
	printf("SWEET BTBR: skywalk control connected by %s (unit %u)\n", who, sac->sc_unit);
	return 0;
}

static errno_t
br_sk_ctl_disconnect(__unused kern_ctl_ref ref, u_int32_t unit, __unused void *unitinfo)
{
	lck_mtx_lock(&br_sk_ctl_mtx);
	if (br_sk.ctl_unit == unit) {
		br_sk.ctl_unit = 0;
	}
	lck_mtx_unlock(&br_sk_ctl_mtx);
	printf("SWEET BTBR: skywalk control unit %u closed (ch %s)\n", unit, br_sk.ch_open ? "open" : "closed");
	return 0;
}

static errno_t
br_sk_ctl_setopt(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo,
    int opt, void *data, size_t len)
{
	uint32_t uopt = (uint32_t)opt;
	if (uopt == BT_SK_OPT_SETUP) {
		uint32_t bufsz = 1024, rx_slots = 63, tx_slots = 63;
		if (data != NULL && len >= sizeof(struct bt_sk_cfg)) {
			struct bt_sk_cfg cfg;
			memcpy(&cfg, data, sizeof(cfg));
			bufsz = cfg.buf_size;
			rx_slots = cfg.rx_slots;
			tx_slots = cfg.tx_slots;
		}
		lck_mtx_lock(&br_sk_ctl_mtx);
		errno_t err = br_sk_setup_locked(bufsz, rx_slots, tx_slots);
		lck_mtx_unlock(&br_sk_ctl_mtx);
		return err;
	}
	if (uopt == 0x80487414u && data != NULL && len <= sizeof(br_termios)) {
		memcpy(br_termios, data, len);
		return 0;
	}
	if (br_sk.opts_said++ < 16) {
		printf("SWEET BTBR: skywalk setopt %#x (%zu bytes)\n", uopt, len);
	}
	return 0;
}

static errno_t
br_sk_ctl_getopt(__unused kern_ctl_ref ref, __unused u_int32_t unit, __unused void *unitinfo,
    int opt, void *data, size_t *len)
{
	uint32_t uopt = (uint32_t)opt;
	if (uopt == BT_SK_OPT_GET_UUID) {
		if (data == NULL || len == NULL || *len < sizeof(uuid_t)) {
			return EINVAL;
		}
		lck_mtx_lock(&br_sk_ctl_mtx);
		errno_t err = 0;
		if (uuid_is_null(br_sk.nx_uuid)) {
			err = br_sk_setup_locked(1024, 63, 63);
		}
		if (err == 0) {
			memcpy(data, br_sk.nx_uuid, sizeof(uuid_t));
			*len = sizeof(uuid_t);
		}
		lck_mtx_unlock(&br_sk_ctl_mtx);
		return err;
	}
	if (uopt == 0x40487413u && data != NULL && len != NULL) {
		size_t n = *len < sizeof(br_termios) ? *len : sizeof(br_termios);
		memcpy(data, br_termios, n);
		*len = n;
		return 0;
	}
	if (br_sk.opts_said++ < 16) {
		printf("SWEET BTBR: skywalk getopt %#x (%zu bytes)\n", uopt, len ? *len : 0);
	}
	if (data != NULL && len != NULL) {
		bzero(data, *len);
	}
	return 0;
}

static void
br_sk_ctl_init(void)
{
	uint32_t sk = 1;
	if (PE_parse_boot_argn("sweetbtsk", &sk, sizeof(sk))) {
		bt_skywalk_on = (sk != 0);
	}
	if (!bt_skywalk_on) {
		printf("SWEET BTBR: skywalk control com.apple.uart.sk.bluetooth disabled (sweetbtsk=0)\n");
		return;
	}
	struct kern_ctl_reg reg;
	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(reg.ctl_name));
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM | CTL_FLAG_REG_EXTENDED;
	reg.ctl_sendsize = 16 * 1024;
	reg.ctl_recvsize = 16 * 1024;
	reg.ctl_connect = br_sk_ctl_connect;
	reg.ctl_disconnect = br_sk_ctl_disconnect;
	reg.ctl_setopt = br_sk_ctl_setopt;
	reg.ctl_getopt = br_sk_ctl_getopt;
	errno_t e = ctl_register(&reg, &br_sk.ctl_ref);
	printf("SWEET BTBR: kernel control com.apple.uart.sk.bluetooth -> %d (id %u)\n", e, reg.ctl_id);
}
#else
static void br_sk_ctl_init(void) {}
static void br_sk_notify_rx(void) {}
static void br_sk_notify_tx(void) {}
#endif /* CONFIG_NEXUS_KERNEL_PIPE */
#endif /* ARM64_BOARD_CONFIG_SWEET */
