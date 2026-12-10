/*
 * redfin (Pixel 5) 1306: in-kernel ADSP SEE sensor bridge (replaces userland sensd --daemon).
 *
 * Talks QMI service 400 (SNS) directly over sweet_adsp.c's QRTR link using integer-only NanoPB +
 * raw IEEE-754 bit patterns, derives UIDeviceOrientation from accel in integer milli-units, and
 * posts samples straight to sweet_hid_sensor().
 *
 * Demand- & interrupt-driven: SweetHID open/close/ReportInterval and SweetFramebuffer display sleep
 * wake the worker immediately via sweet_sensors_wake(); when display is off or no streaming sensor
 * is active, the thread blocks with no timer (0 wakeups/s). Boot-arg sweetsns=0 disables.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "../../iokit/Kernel/arm/hid/SweetMotion.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int redwood_qrtr_send(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length);
extern bool redwood_qrtr_server(uint32_t service, uint32_t instance, uint32_t *node, uint32_t *port, uint32_t *version);
extern bool redwood_qrtr_connected(uint32_t *peer_node);
extern void redwood_qrtr_del_client(uint32_t port);
extern volatile int sweet_display_off;

void sweet_sensors_init(void);
void sweet_sensors_wake(void);
void sweet_sensors_adsp_notify(void);
bool sweet_sensors_qrtr_deliver(uint32_t from_node, uint32_t from_port, uint32_t to_port,
    const uint8_t *data, uint32_t length);

#define SNS_SAY(fmt, ...)       printf("SWEET SNS: " fmt, ##__VA_ARGS__)

#define SNS_KPORT_BASE          0x5020u
#define SNS_NSENSORS            6u
#define SNS_IDX_GYRO            1u
#define SNS_IDX_COMPASS         4u
#define SNS_IDX_MAG_CAL         6u
#define SNS_IDX_GYRO_CAL        7u
#define SNS_NTOTAL              8u
#define SNS_RX_MAX_BYTES        (128u << 10)
#define TICKS_PER_S             19200000ULL

#define SNS_QMI_SERVICE         400u
#define SNS_QMI_CLIENT_REQ      0x20u
#define SNS_QMI_REPORT_IND      0x21u
#define SNS_QMI_JUMBO_IND       0x22u

#define QMI_REQUEST             0u
#define QMI_RESPONSE            2u
#define QMI_INDICATION          4u

#define SNS_MSG_ATTR_REQ        1u
#define SNS_MSG_DISABLE         10u
#define SNS_MSG_ATTR_EVENT      128u
#define SNS_MSG_FLUSH_EVENT     129u
#define SNS_MSG_ERROR_EVENT     130u
#define SNS_MSG_SUID_REQ        512u
#define SNS_MSG_SENSOR_CONFIG   513u
#define SNS_MSG_ONCHANGE_CONFIG 514u
#define SNS_MSG_PROX_EVENT      769u
#define SNS_MSG_SUID_EVENT      768u
#define SNS_MSG_PHYS_CFG_EVENT  768u
#define SNS_MSG_CAL_EVENT       1022u

#define SNS_PROC_APSS           1u
#define SNS_DELIVERY_WAKEUP     0u
#define SNS_DELIVERY_NO_WAKEUP  1u

#define SNS_ATTR_STREAM_TYPE    16
#define SNS_STREAM_ON_CHANGE    1

#define PB_VARINT               0
#define PB_FIXED64              1
#define PB_LEN                  2
#define PB_FIXED32              5

struct sns_suid {
	uint64_t low, high;
};
static const struct sns_suid sns_suid_lookup = { 0xababababababababULL, 0xababababababababULL };

struct sns_kind {
	const char *data_type, *alias;
	uint32_t motion_type;
	int motion_index;
	bool on_change;
	int64_t default_mhz;
};

static const struct sns_kind sns_kinds[SNS_NTOTAL] = {
	{ "accel",         "accel",    13u, SWEET_SENSOR_ACCEL,    false, 50000 },
	{ "gyro",          "gyro",     20u, SWEET_SENSOR_GYRO,     false, 50000 },
	{ "ambient_light", "als",      12u, SWEET_SENSOR_ALS,      true,  0     },
	{ "proximity",     "prox",     14u, SWEET_SENSOR_PROX,     true,  0     },
	{ "mag",           "compass",  21u, SWEET_SENSOR_COMPASS,  false, 25000 },
	{ "pressure",      "pressure", 31u, SWEET_SENSOR_PRESSURE, false, 5000  },
	{ "mag_cal",       "mag_cal",  0u,  -1,                    true,  0     },
	{ "gyro_cal",      "gyro_cal", 0u,  -1,                    true,  0     },
};

struct sns_rx_item {
	struct sns_rx_item *next;
	unsigned idx;
	uint32_t length;
	uint8_t data[];
};

struct sns_stream {
	const struct sns_kind *k;
	uint32_t kport, node, port;
	uint16_t txn;
	struct sns_suid suid;
	int have_suid;
	int stream_type;
	bool have_stream_type, have_attrs;
	bool active, orient_only;
	int64_t hz_mhz;
	uint32_t batch_us, delivery;
	uint64_t samples, last_data_ms;
	int last_error;
};

static LCK_GRP_DECLARE(ss_grp, "sweet-sensors");
static LCK_MTX_DECLARE(ss_mtx, &ss_grp);

static int ss_enabled;
static int ss_ready_cnt;
static int ss_gyro_deg = 1;     /* 1510: default deg/s for CoreMotion */
static int ss_cal_mask = 3;     /* 1510: bit 0 mag_cal, bit 1 gyro_cal */
static int ss_devmotion_en = 1; /* 1511: synthesize {0xff0c,4/8} from live gyro+accel+mag */
static int ss_mag_zflip = 1;    /* 1511: negate LIS2MDL Z-axis for right-handed NWU */
static int ss_spu_en = 1;       /* SEN-05: 1 = ADSP SEE FIFO batching + NO_WAKEUP delivery */
struct sns_cal_state {
	int64_t bias_milli[3];
	int status;
	bool valid;
	uint32_t updates;
};
static struct {
	int chan;
	bool demand_dirty, adsp_reset;
	struct sns_rx_item *rx_head, *rx_tail;
	uint32_t rx_bytes, rx_drops;
	struct sns_stream st[SNS_NTOTAL];
	struct sns_cal_state mag_cal, gyro_cal;
	int64_t acc_m[3], mag_lp_m[3], mag_bias_m[3], mag_lastu_m[3];
	int64_t q_q16[4];               /* 1511: gyro-integrated NWU attitude (R_world_from_device), Q16 */
	uint64_t gyro_last_ms;
	uint32_t last_gyro_f32[3];
	uint32_t mag_skip, mag_fit_n;
	bool have_acc, have_mag, have_gyro, mag_lp_init, mag_fit_init, q_init;
	int32_t last_hdg_mdeg;
	uint64_t dm_posted;
	int online_cnt;
	int orient_cur, orient_cand;
	uint64_t orient_cand_ts;
	bool orient_clients_seen;
	uint64_t total_posted, orient_posted, errors;
	uint64_t qrtr_rx, events_rx, flush_events;
	uint32_t resets, batch_fallbacks;
} ss;

static uint64_t
ss_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
ss_sleep_ms(unsigned ms)
{
	uint64_t dl;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
	(void)assert_wait_deadline(&ss.chan, THREAD_UNINT, dl);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

/* ---- sysctls ---- */

SYSCTL_INT(_kern, OID_AUTO, sweet_sensors_kernel, CTLFLAG_RD | CTLFLAG_LOCKED, &ss_enabled, 0,
    "redfin 1306: kernel ADSP SEE sensor bridge active");
SYSCTL_INT(_kern, OID_AUTO, sweet_sensors_ready, CTLFLAG_RD | CTLFLAG_LOCKED, &ss_ready_cnt, 0,
    "redfin 1306: online SEE sensors (0..6)");

static int
sysctl_gyro_deg SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = ss_gyro_deg, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		ss_gyro_deg = v ? 1 : 0;
		(void)sweet_hid_sensor_knob("gyrodeg", ss_gyro_deg);
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_gyro_deg, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_gyro_deg, "I", "redfin 1510: 1 = gyro HID events in deg/s (default), 0 = rad/s");

static int
sysctl_sensors_cal SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = ss_cal_mask, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		ss_cal_mask = v & 3;
		sweet_sensors_wake();
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_sensors_cal, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sensors_cal, "I", "redfin 1510: ADSP SEE cal streams (bit 0 mag_cal, bit 1 gyro_cal; default 3)");

static int
sysctl_sensors_dm SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = ss_devmotion_en, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		if (v == 2) {
			ss.mag_fit_init = false;
			ss.mag_lp_init = false;
			ss.mag_fit_n = 0;
			ss.q_init = false;
			ss_devmotion_en = 1;
		} else {
			ss_devmotion_en = v ? 1 : 0;
		}
		sweet_sensors_wake();
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_sensors_devmotion, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sensors_dm, "I", "redfin 1511: 1 = feed DeviceMotion {0xff0c,4/8} from gyro+accel+mag (2 = reset fit)");

static int
sysctl_mag_zflip SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = ss_mag_zflip, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		ss_mag_zflip = v ? 1 : 0;
		ss.mag_fit_init = false;
		ss.mag_lp_init = false;
		ss.mag_fit_n = 0;
		ss.q_init = false;
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_mag_zflip, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_mag_zflip, "I", "redfin 1511: 1 = negate LIS2MDL Z axis for right-handed frame (default 1)");

static int
sysctl_sweet_spu SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = ss_spu_en, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e == 0 && changed) {
		if (proc_suser(req->p) != 0) {
			return EPERM;
		}
		ss_spu_en = v ? 1 : 0;
		sweet_sensors_wake();
	}
	return e;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_spu, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_spu, "I", "SEN-05: 1 = ADSP SEE FIFO batching + SNS_DELIVERY_NO_WAKEUP (default 1), 0 = legacy");

static int
sysctl_sns_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[768];
	struct sweet_spu_stats spu;
	sweet_spu_get_stats(&spu);
	int at = snprintf(buf, sizeof(buf), "online %d posted %llu orient %llu drops %u resets %u |",
	    ss_ready_cnt, (unsigned long long)ss.total_posted, (unsigned long long)ss.orient_posted,
	    ss.rx_drops, ss.resets);
	for (unsigned i = 0; i < SNS_NSENSORS && at < (int)sizeof(buf) - 240; i++) {
		if (ss.st[i].active && (ss.st[i].batch_us > 0 || ss.st[i].delivery == SNS_DELIVERY_NO_WAKEUP)) {
			at += snprintf(buf + at, sizeof(buf) - (size_t)at, " %s=on(%ums,%s):%llu",
			    sns_kinds[i].alias, ss.st[i].batch_us / 1000u,
			    ss.st[i].delivery == SNS_DELIVERY_NO_WAKEUP ? "nw" : "wk",
			    (unsigned long long)ss.st[i].samples);
		} else {
			at += snprintf(buf + at, sizeof(buf) - (size_t)at, " %s=%s:%llu",
			    sns_kinds[i].alias, ss.st[i].active ? "on" : "off",
			    (unsigned long long)ss.st[i].samples);
		}
	}
	if (at < (int)sizeof(buf) - 180) {
		at += snprintf(buf + at, sizeof(buf) - (size_t)at,
		    " | zf=%d dm=%d:%llu hdg=%d fit=%u bias=(%lld,%lld,%lld)",
		    ss_mag_zflip, ss_devmotion_en, (unsigned long long)ss.dm_posted, (int)(ss.last_hdg_mdeg / 1000),
		    ss.mag_fit_n,
		    (long long)(ss.mag_bias_m[0] / 1000), (long long)(ss.mag_bias_m[1] / 1000),
		    (long long)(ss.mag_bias_m[2] / 1000));
	}
	if (at < (int)sizeof(buf) - 120) {
		at += snprintf(buf + at, sizeof(buf) - (size_t)at,
		    " | spu=%d qrtr=%llu ev=%llu fl=%llu bfb=%u tsync=%llu ts=%llu/%llu nm=%llu lag=%llu/%lluus slp=%lluus",
		    ss_spu_en, (unsigned long long)ss.qrtr_rx, (unsigned long long)ss.events_rx, (unsigned long long)ss.flush_events,
		    ss.batch_fallbacks, (unsigned long long)spu.timesync_reads,
		    (unsigned long long)spu.ts_hw_ok, (unsigned long long)spu.ts_fallback,
		    (unsigned long long)spu.ts_nonmono,
		    (unsigned long long)spu.ts_last_lag_us, (unsigned long long)spu.ts_max_lag_us,
		    (unsigned long long)spu.ts_last_sleep_us);
	}
	return SYSCTL_OUT(req, buf, (size_t)at + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_sensors_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sns_stats, "A", "redfin 1306/1510: kernel SEE sensor stats");

/* ---- integer NanoPB ---- */

struct pb_buf {
	uint8_t *b;
	size_t n, cap;
	bool err;
};

struct pb_rd {
	const uint8_t *p, *end;
};

struct pb_field {
	uint32_t num;
	int wt;
	uint64_t v;
	const uint8_t *data;
	size_t len;
};

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
pb_init(struct pb_buf *w, uint8_t *mem, size_t cap)
{
	w->b = mem;
	w->n = 0;
	w->cap = cap;
	w->err = false;
}

static size_t
pb_put_varint(uint8_t *out, uint64_t v)
{
	size_t n = 0;
	do {
		uint8_t c = (uint8_t)(v & 0x7fu);
		v >>= 7;
		out[n++] = (uint8_t)(c | (v ? 0x80u : 0));
	} while (v);
	return n;
}

static void
pb_put(struct pb_buf *w, const void *p, size_t len)
{
	if (w->err || len > w->cap - w->n) {
		w->err = true;
		return;
	}
	memcpy(w->b + w->n, p, len);
	w->n += len;
}

static void
pb_key(struct pb_buf *w, uint32_t field, int wt)
{
	uint8_t t[10];
	size_t n = pb_put_varint(t, ((uint64_t)field << 3) | (uint64_t)wt);
	pb_put(w, t, n);
}

static void
pb_varint(struct pb_buf *w, uint32_t field, uint64_t v)
{
	uint8_t t[10];
	pb_key(w, field, PB_VARINT);
	size_t n = pb_put_varint(t, v);
	pb_put(w, t, n);
}

static void
pb_fixed32(struct pb_buf *w, uint32_t field, uint32_t v)
{
	uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	pb_key(w, field, PB_FIXED32);
	pb_put(w, t, 4);
}

static void
pb_fixed64(struct pb_buf *w, uint32_t field, uint64_t v)
{
	uint8_t t[8];
	for (int i = 0; i < 8; i++) {
		t[i] = (uint8_t)(v >> (8 * i));
	}
	pb_key(w, field, PB_FIXED64);
	pb_put(w, t, 8);
}

static void
pb_bytes(struct pb_buf *w, uint32_t field, const void *p, size_t len)
{
	uint8_t t[10];
	pb_key(w, field, PB_LEN);
	size_t n = pb_put_varint(t, len);
	pb_put(w, t, n);
	pb_put(w, p, len);
}

static int
pb_get_varint(struct pb_rd *r, uint64_t *v)
{
	uint64_t x = 0;
	for (int s = 0; s < 70; s += 7) {
		if (r->p >= r->end) {
			return -1;
		}
		uint8_t c = *r->p++;
		x |= (uint64_t)(c & 0x7fu) << s;
		if (!(c & 0x80u)) {
			*v = x;
			return 0;
		}
	}
	return -1;
}

static int
pb_next(struct pb_rd *r, struct pb_field *f)
{
	uint64_t k, v;
	if (r->p >= r->end) {
		return 0;
	}
	if (pb_get_varint(r, &k) != 0 || (k >> 3) == 0 || (k >> 3) > 0x1fffffffULL) {
		return -1;
	}
	memset(f, 0, sizeof(*f));
	f->num = (uint32_t)(k >> 3);
	f->wt = (int)(k & 7u);
	switch (f->wt) {
	case PB_VARINT:
		return pb_get_varint(r, &f->v) != 0 ? -1 : 1;
	case PB_FIXED64:
		if (r->end - r->p < 8) {
			return -1;
		}
		for (int i = 7; i >= 0; i--) {
			f->v = (f->v << 8) | r->p[i];
		}
		r->p += 8;
		return 1;
	case PB_FIXED32:
		if (r->end - r->p < 4) {
			return -1;
		}
		f->v = le32(r->p);
		r->p += 4;
		return 1;
	case PB_LEN:
		if (pb_get_varint(r, &v) != 0 || v > (uint64_t)(r->end - r->p)) {
			return -1;
		}
		f->data = r->p;
		f->len = (size_t)v;
		r->p += v;
		return 1;
	default:
		return -1;
	}
}

static int64_t
pb_zigzag(uint64_t v)
{
	return (int64_t)(v >> 1) ^ -(int64_t)(v & 1u);
}

static int
pb_f32_bits(const struct pb_field *f, uint32_t *out, int count, int max)
{
	if (f->wt == PB_FIXED32) {
		if (count < max) {
			out[count++] = (uint32_t)f->v;
		}
	} else if (f->wt == PB_LEN) {
		for (size_t o = 0; o + 4 <= f->len && count < max; o += 4) {
			out[count++] = le32(f->data + o);
		}
	}
	return count;
}

/* ---- QMI + SNS encode/decode ---- */

struct sns_batch_cfg {
	uint32_t batch_period_us;
	uint32_t flush_period_us;
	bool flush_only;
	bool max_batch;
	uint32_t delivery;
};

static size_t
sns_build_qmi_req(uint8_t *out, size_t cap, uint16_t txn, const struct sns_suid *suid,
    uint32_t msg_id, const uint8_t *pl, size_t plen, const struct sns_batch_cfg *bcfg)
{
	uint8_t scb[16], bsb[40], rqb[1024], pb[1060];
	struct pb_buf sc, bs, rq, w;
	uint32_t delivery = bcfg ? bcfg->delivery : SNS_DELIVERY_WAKEUP;
	pb_init(&sc, scb, sizeof(scb));
	pb_varint(&sc, 1, SNS_PROC_APSS);
	pb_varint(&sc, 2, delivery);
	pb_init(&rq, rqb, sizeof(rqb));
	if (bcfg && (bcfg->batch_period_us > 0 || bcfg->flush_period_us > 0 ||
	    bcfg->flush_only || bcfg->max_batch)) {
		pb_init(&bs, bsb, sizeof(bsb));
		pb_varint(&bs, 1, bcfg->batch_period_us);
		if (bcfg->flush_period_us > bcfg->batch_period_us) {
			pb_varint(&bs, 2, bcfg->flush_period_us);
		}
		if (bcfg->flush_only) {
			pb_varint(&bs, 3, 1);
		}
		if (bcfg->max_batch) {
			pb_varint(&bs, 4, 1);
		}
		if (!bs.err) {
			pb_bytes(&rq, 1, bsb, bs.n);
		}
	}
	if (plen) {
		pb_bytes(&rq, 2, pl, plen);
	}
	if (rq.err) {
		return 0;
	}
	pb_init(&w, pb, sizeof(pb));
	uint8_t su[24];
	struct pb_buf in;
	pb_init(&in, su, sizeof(su));
	pb_fixed64(&in, 1, suid->low);
	pb_fixed64(&in, 2, suid->high);
	pb_bytes(&w, 1, su, in.n);
	pb_fixed32(&w, 2, msg_id);
	pb_bytes(&w, 3, scb, sc.n);
	pb_bytes(&w, 4, rqb, rq.n);
	if (w.err || w.n > 1000u) {
		return 0;
	}
	/* QMI header (7) + TLV 0x01 (3 + 2 + w.n) + TLV 0x10 jumbo (4) */
	size_t qlen = 7u + 3u + 2u + w.n + 4u;
	if (qlen > cap) {
		return 0;
	}
	uint16_t body_len = (uint16_t)(qlen - 7u);
	uint16_t tlv1_len = (uint16_t)(2u + w.n);
	uint16_t p_len = (uint16_t)w.n;
	out[0] = QMI_REQUEST;
	memcpy(out + 1, &txn, 2);
	uint16_t mid = SNS_QMI_CLIENT_REQ;
	memcpy(out + 3, &mid, 2);
	memcpy(out + 5, &body_len, 2);
	out[7] = 0x01u;
	memcpy(out + 8, &tlv1_len, 2);
	memcpy(out + 10, &p_len, 2);
	memcpy(out + 12, pb, w.n);
	size_t off = 12u + w.n;
	out[off] = 0x10u;
	uint16_t one = 1;
	memcpy(out + off + 1, &one, 2);
	out[off + 3] = 1;
	return qlen;
}

static const uint8_t *
qmi_tlv_find(const uint8_t *tlv, uint16_t tlv_len, uint8_t tag, uint16_t *len)
{
	for (uint32_t o = 0; o + 3u <= tlv_len;) {
		uint16_t l = le16(tlv + o + 1);
		if (o + 3u + l > tlv_len) {
			break;
		}
		if (tlv[o] == tag) {
			if (len) {
				*len = l;
			}
			return tlv + o + 3;
		}
		o += 3u + l;
	}
	return NULL;
}

static int
dec_suid(const uint8_t *p, size_t n, struct sns_suid *s)
{
	struct pb_rd r = { p, p + n };
	struct pb_field f;
	int rc, got = 0;
	s->low = s->high = 0;
	while ((rc = pb_next(&r, &f)) == 1) {
		if (f.num == 1 && f.wt == PB_FIXED64) {
			s->low = f.v;
			got |= 1;
		} else if (f.num == 2 && f.wt == PB_FIXED64) {
			s->high = f.v;
			got |= 2;
		}
	}
	return (rc == 0 && got == 3) ? 0 : -1;
}

/* ---- orientation in integer milli-units (matches sensor.c) ---- */

static int
sns_orientation_of(int64_t x, int64_t y, int64_t z)
{
	int64_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, az = z < 0 ? -z : z;
	int64_t m = ax > ay ? ax : ay;
	if (ax + ay < 3000 || az * 10 > 16 * m) {
		return 0;
	}
	if (ay * 10 > 13 * ax) {
		return y > 0 ? 1 : 2;
	}
	if (ax * 10 > 13 * ay) {
		return x > 0 ? 3 : 4;
	}
	return 0;
}

static int
sns_orientation_hyst(int64_t x, int64_t y, int64_t z, int cur)
{
	int64_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, az = z < 0 ? -z : z;
	int64_t m = ax > ay ? ax : ay;
	if (cur >= 5 ? (az > 4500 && az * 10 > 12 * m) : (az > 7000 && az * 10 > 16 * m)) {
		return z > 0 ? 5 : 6;
	}
	int o = sns_orientation_of(x, y, z);
	if (o && cur >= 1 && cur <= 4 && o != cur) {
		if ((cur <= 2) != (o <= 2) && (o <= 2 ? ay * 10 < 16 * ax : ax * 10 < 16 * ay)) {
			return cur;
		}
	}
	return o;
}

static void
sns_orient_filter(uint64_t ts, const uint32_t *v_bits)
{
	int64_t x = sweet_f32_to_milli(v_bits[0]);
	int64_t y = sweet_f32_to_milli(v_bits[1]);
	int64_t z = sweet_f32_to_milli(v_bits[2]);
	int o = sns_orientation_hyst(x, y, z, ss.orient_cur);
	if (!o) {
		return;
	}
	if (o != ss.orient_cand) {
		ss.orient_cand = o;
		ss.orient_cand_ts = ts;
	}
	if (o != ss.orient_cur && ts - ss.orient_cand_ts >= (TICKS_PER_S * 3ULL / 10ULL)) {
		struct sweet_motion_sample m;
		memset(&m, 0, sizeof(m));
		m.type = 10u; /* MOTION_TYPE_ORIENTATION */
		m.flags = 3u;
		m.ts_mach = ts;
		m.v[0] = sweet_milli_to_f32((int64_t)o * 1000LL);
		ss.orient_cur = o;
		if (sweet_hid_sensor(&m) == 0) {
			ss.orient_posted++;
			ss.total_posted++;
		}
	}
}

/* ---- 1511: integer 9-axis gyro-integrated NWU attitude + compass fusion -> {0xff0c,4/8} ---- */

static int64_t
ss_isqrt64(int64_t n)
{
	if (n <= 0) {
		return 0;
	}
	uint64_t x = (uint64_t)n, r = 0, bit = 1ULL << 62;
	while (bit > x) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (int64_t)r;
}

static int32_t
ss_atan2_mdeg(int64_t y, int64_t x)
{
	if (x == 0 && y == 0) {
		return 0;
	}
	int64_t ax = x < 0 ? -x : x;
	int64_t ay = y < 0 ? -y : y;
	int64_t mn = ax < ay ? ax : ay;
	int64_t mx = ax < ay ? ay : ax;
	int64_t r = (mn * 1000LL) / mx;
	int64_t deg = 45LL * r + ((r * (1000LL - r)) / 1000LL) * (14010LL + (3780LL * r) / 1000LL) / 1000LL;
	if (ay > ax) {
		deg = 90000LL - deg;
	}
	if (x < 0) {
		deg = 180000LL - deg;
	}
	if (y < 0) {
		deg = -deg;
	}
	while (deg < 0) {
		deg += 360000LL;
	}
	while (deg >= 360000LL) {
		deg -= 360000LL;
	}
	return (int32_t)deg;
}

static void
ss_quat_norm_q16(int64_t q[4])
{
	int64_t sq = (q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]) >> 16;
	int64_t n = ss_isqrt64(sq << 16);
	if (n < 100LL) {
		q[0] = q[1] = q[2] = 0;
		q[3] = 65536LL;
		return;
	}
	for (int i = 0; i < 4; i++) {
		q[i] = (q[i] << 16) / n;
	}
}

/* Integrate gyro sample (mrad/s) into Q16 quaternion q (R_world_from_device): q += 0.5 * q * (0, gx, gy, gz) * dt. */
static void
sns_gyro_integrate(int64_t gx_mrad, int64_t gy_mrad, int64_t gz_mrad, uint64_t now_ms)
{
	if (!ss.q_init) {
		ss.gyro_last_ms = now_ms;
		return;
	}
	uint64_t dt_ms = (now_ms > ss.gyro_last_ms) ? (now_ms - ss.gyro_last_ms) : 0;
	ss.gyro_last_ms = now_ms;
	if (dt_ms == 0 || dt_ms > 100u) {
		return;
	}
	/* half-angle in Q16: 0.5 * (g_mrad / 1000) * (dt_ms / 1000) * 65536 = (g_mrad * dt_ms * 32768) / 1000000 */
	int64_t ax = (gx_mrad * (int64_t)dt_ms * 32768LL) / 1000000LL;
	int64_t ay = (gy_mrad * (int64_t)dt_ms * 32768LL) / 1000000LL;
	int64_t az = (gz_mrad * (int64_t)dt_ms * 32768LL) / 1000000LL;
	int64_t qx = ss.q_q16[0], qy = ss.q_q16[1], qz = ss.q_q16[2], qw = ss.q_q16[3];
	ss.q_q16[0] = qx + (( qw * ax + qy * az - qz * ay) >> 16);
	ss.q_q16[1] = qy + (( qw * ay - qx * az + qz * ax) >> 16);
	ss.q_q16[2] = qz + (( qw * az + qx * ay - qy * ax) >> 16);
	ss.q_q16[3] = qw + ((-qx * ax - qy * ay - qz * az) >> 16);
	ss_quat_norm_q16(ss.q_q16);
}

struct __attribute__((packed)) sweet_dm_report_v2 {
	uint8_t  report_id;
	uint8_t  level;
	uint16_t status;
	uint64_t client_id;
	uint32_t pad_0c;
	uint32_t mag_raw[3];
	uint32_t quat[4];
	uint32_t gyro[3];
	uint32_t user_accel[3];
	uint32_t heading;
	uint32_t heading_acc;
	uint32_t mag_bias[3];
};

static void
sns_emit_devmotion(uint64_t ts)
{
	if (!ss_devmotion_en || !ss.have_acc || !ss.have_mag || !sweet_hid_devmotion_want(NULL)) {
		return;
	}
	int64_t bias[3] = { ss.mag_bias_m[0], ss.mag_bias_m[1], ss.mag_bias_m[2] };
	uint8_t level = (ss.mag_fit_n >= 40u) ? 3u : 2u;
	if ((ss_cal_mask & 1) && ss.mag_cal.valid && ss.mag_cal.status >= 1) {
		for (int i = 0; i < 3; i++) bias[i] = ss.mag_cal.bias_milli[i];
		if (ss_mag_zflip) bias[2] = -bias[2];
		level = (uint8_t)(ss.mag_cal.status > 3 ? 3 : ss.mag_cal.status);
	}
	int64_t mx = ss.mag_lp_m[0] - bias[0];
	int64_t my = ss.mag_lp_m[1] - bias[1];
	int64_t mz = ss.mag_lp_m[2] - bias[2];

	/* Unit Up vector from low-pass accel (milli-units, scale 1000). */
	int64_t ax = ss.acc_m[0], ay = ss.acc_m[1], az = ss.acc_m[2];
	int64_t an = ss_isqrt64(ax * ax + ay * ay + az * az);
	if (an < 1000LL) {
		return;
	}
	int64_t ux = (ax * 1000LL) / an;
	int64_t uy = (ay * 1000LL) / an;
	int64_t uz = (az * 1000LL) / an;

	/* East = mag x up, normalized (scale 1000). */
	int64_t ex = (my * uz - mz * uy) / 1000LL;
	int64_t ey = (mz * ux - mx * uz) / 1000LL;
	int64_t ez = (mx * uy - my * ux) / 1000LL;
	int64_t en = ss_isqrt64(ex * ex + ey * ey + ez * ez);
	if (en < 100LL) {
		return;
	}
	ex = (ex * 1000LL) / en;
	ey = (ey * 1000LL) / en;
	ez = (ez * 1000LL) / en;

	/* North = up x east, West = -east (unit vectors, scale 1000). */
	int64_t nx = (uy * ez - uz * ey) / 1000LL;
	int64_t ny = (uz * ex - ux * ez) / 1000LL;
	int64_t nz = (ux * ey - uy * ex) / 1000LL;
	int64_t wx = -ex, wy = -ey, wz = -ez;

	/* R_world_from_device (NWU rows: M[0]=N, M[1]=W, M[2]=U) -> reference quaternion q_ref (Q16). */
	int64_t tr = nx + wy + uz;
	int64_t rx, ry, rz, rw;
	if (tr > 0) {
		int64_t s = ss_isqrt64((tr + 1000LL) * 1000LL) * 2LL;
		if (s < 1) s = 1;
		rw = s / 4LL;
		rx = ((uy - wz) * 1000LL) / s;
		ry = ((nz - ux) * 1000LL) / s;
		rz = ((wx - ny) * 1000LL) / s;
	} else if (nx > wy && nx > uz) {
		int64_t s = ss_isqrt64((1000LL + nx - wy - uz) * 1000LL) * 2LL;
		if (s < 1) s = 1;
		rw = ((uy - wz) * 1000LL) / s;
		rx = s / 4LL;
		ry = ((ny + wx) * 1000LL) / s;
		rz = ((nz + ux) * 1000LL) / s;
	} else if (wy > uz) {
		int64_t s = ss_isqrt64((1000LL + wy - nx - uz) * 1000LL) * 2LL;
		if (s < 1) s = 1;
		rw = ((nz - ux) * 1000LL) / s;
		rx = ((ny + wx) * 1000LL) / s;
		ry = s / 4LL;
		rz = ((wz + uy) * 1000LL) / s;
	} else {
		int64_t s = ss_isqrt64((1000LL + uz - nx - wy) * 1000LL) * 2LL;
		if (s < 1) s = 1;
		rw = ((wx - ny) * 1000LL) / s;
		rx = ((nz + ux) * 1000LL) / s;
		ry = ((wz + uy) * 1000LL) / s;
		rz = s / 4LL;
	}
	int64_t qref[4] = {
		(rx * 65536LL) / 1000LL,
		(ry * 65536LL) / 1000LL,
		(rz * 65536LL) / 1000LL,
		(rw * 65536LL) / 1000LL,
	};
	ss_quat_norm_q16(qref);

	/* Complementary NLERP: gyro-integrated q_q16 pulled gently (1/16) toward accel+mag qref
	 * only when horizontal magnetic field is usable (>= 5 uT) so noise cannot drag yaw. */
	if (!ss.q_init) {
		for (int i = 0; i < 4; i++) ss.q_q16[i] = qref[i];
		ss.q_init = true;
	} else if (en >= 5000LL) {
		int64_t dot = (ss.q_q16[0] * qref[0] + ss.q_q16[1] * qref[1] +
		    ss.q_q16[2] * qref[2] + ss.q_q16[3] * qref[3]) >> 16;
		if (dot < 0) {
			for (int i = 0; i < 4; i++) qref[i] = -qref[i];
		}
		for (int i = 0; i < 4; i++) {
			ss.q_q16[i] = (ss.q_q16[i] * 15LL + qref[i]) / 16LL;
		}
		ss_quat_norm_q16(ss.q_q16);
	}

	/* Derive gimbal-lock-free magnetic heading directly from fused quaternion q_q16 (NWU).
	 * World direction of device +Y = col1 of R(q); world direction of device -Z = -col2 of R(q). */
	int64_t qx = ss.q_q16[0], qy = ss.q_q16[1], qz = ss.q_q16[2], qw = ss.q_q16[3];
	int64_t r22 = 65536LL - ((2LL * (qx * qx + qy * qy)) >> 16); /* device Z dot world Up */
	int64_t r01 = (2LL * (qx * qy - qw * qz)) >> 16;             /* device +Y dot North (+X) */
	int64_t r11 = 65536LL - ((2LL * (qx * qx + qz * qz)) >> 16); /* device +Y dot West (+Y) */
	int64_t r02 = (2LL * (qx * qz + qw * qy)) >> 16;             /* device +Z dot North (+X) */
	int64_t r12 = (2LL * (qy * qz - qw * qx)) >> 16;             /* device +Z dot West (+Y) */
	int64_t ar22 = r22 < 0 ? -r22 : r22;
	int32_t hdg = (ar22 >= 32768LL) ? ss_atan2_mdeg(-r11, r01) : ss_atan2_mdeg(r12, -r02);

	struct sweet_dm_report_v2 rep;
	memset(&rep, 0, sizeof(rep));
	rep.report_id = 2;
	rep.level = level;
	rep.status = 0x0100u;
	rep.client_id = 0;
	for (int i = 0; i < 3; i++) {
		rep.mag_raw[i] = sweet_milli_to_f32(ss.mag_lp_m[i]);
		rep.mag_bias[i] = sweet_milli_to_f32(bias[i]);
	}
	for (int i = 0; i < 4; i++) {
		rep.quat[i] = sweet_milli_to_f32((ss.q_q16[i] * 1000LL) >> 16);
	}
	if (ss.have_gyro) {
		rep.gyro[0] = ss.last_gyro_f32[0];
		rep.gyro[1] = ss.last_gyro_f32[1];
		rep.gyro[2] = ss.last_gyro_f32[2];
	}
	rep.heading = sweet_milli_to_f32(hdg);
	rep.heading_acc = sweet_milli_to_f32(level >= 3 ? 12000LL : 25000LL);

	ss.last_hdg_mdeg = hdg;
	sweet_hid_devmotion_post(ts, (const uint8_t *)&rep, (uint32_t)sizeof(rep));
	ss.dm_posted++;
	if (ss.dm_posted <= 3 || (ss.dm_posted % 500) == 0) {
		SNS_SAY("dm #%llu: hdg=%d.%01d deg lvl=%u fit=%u q=(%lld,%lld,%lld,%lld) mag=(%lld,%lld,%lld) bias=(%lld,%lld,%lld)\n",
		    (unsigned long long)ss.dm_posted, (int)(hdg / 1000), (int)((hdg % 1000) / 100),
		    (unsigned)level, ss.mag_fit_n,
		    (long long)((qx * 1000LL) >> 16), (long long)((qy * 1000LL) >> 16),
		    (long long)((qz * 1000LL) >> 16), (long long)((qw * 1000LL) >> 16),
		    (long long)(mx / 1000), (long long)(my / 1000), (long long)(mz / 1000),
		    (long long)(bias[0] / 1000), (long long)(bias[1] / 1000), (long long)(bias[2] / 1000));
	}
}

/* ---- event & sample handlers ---- */

static void
sns_post_sample(struct sns_stream *s, uint32_t msg_id, uint64_t ts, const uint8_t *p, size_t n)
{
	uint32_t d[16], v[4] = { 0, 0, 0, 0 };
	uint32_t extra_flags = 0;
	int status = 0, nd = 0, nv = 0;

	if (s->k->motion_index == SWEET_SENSOR_PROX) {
		struct pb_rd r = { p, p + n };
		struct pb_field f;
		int rc, near = 0, got = 0;
		uint32_t raw = 0;
		while ((rc = pb_next(&r, &f)) == 1) {
			if (f.num == 1 && f.wt == PB_VARINT) {
				near = f.v != 0;
				got = 1;
			} else if (f.num == 1) {
				got = -1;
				break;
			} else if (f.num == 2 && f.wt == PB_VARINT) {
				raw = (uint32_t)f.v;
			} else if (f.num == 3 && f.wt == PB_VARINT) {
				status = (int)f.v;
			}
		}
		if (got > 0 && rc == 0) {
			v[0] = sweet_milli_to_f32((int64_t)near * 1000LL);
			v[1] = sweet_milli_to_f32((int64_t)raw * 1000LL);
			nv = 2;
		} else {
			struct pb_rd rs = { p, p + n };
			nd = 0;
			status = 0;
			while (pb_next(&rs, &f) == 1) {
				if (f.num == 1 && (f.wt == PB_FIXED32 || f.wt == PB_LEN)) {
					nd = pb_f32_bits(&f, d, nd, 16);
				} else if (f.num == 2 && f.wt == PB_VARINT) {
					status = (int)f.v;
				}
			}
			if (nd <= 0) {
				return;
			}
			int nr = sweet_f32_to_milli(d[0]) >= 500 ? 1 : 0;
			v[0] = sweet_milli_to_f32((int64_t)nr * 1000LL);
			v[1] = (nd > 1) ? d[1] : d[0];
			nv = 2;
		}
	} else {
		struct pb_rd r = { p, p + n };
		struct pb_field f;
		int rc;
		while ((rc = pb_next(&r, &f)) == 1) {
			if (f.num == 1 && (f.wt == PB_FIXED32 || f.wt == PB_LEN)) {
				nd = pb_f32_bits(&f, d, nd, 16);
			} else if (f.num == 2 && f.wt == PB_VARINT) {
				status = (int)f.v;
			}
		}
		if (rc < 0 || nd <= 0) {
			return;
		}
		if (s->k->motion_index == SWEET_SENSOR_PRESSURE) {
			v[0] = sweet_milli_to_f32(sweet_f32_to_milli(d[0]) / 10LL); /* hPa -> kPa */
			nv = 1;
		} else if (s->k->motion_index == SWEET_SENSOR_ALS) {
			v[0] = d[0];
			if (nd >= 5) {
				v[1] = d[2];
				v[2] = d[3];
				v[3] = d[4];
				nv = 4;
				extra_flags |= SWEET_MOTION_ALS_RGB;
			} else {
				v[1] = (nd >= 2) ? d[1] : 0;
				nv = 2;
			}
		} else {
			nv = nd < 3 ? nd : 3;
			struct sns_cal_state *cal = NULL;
			if (s->k->motion_index == SWEET_SENSOR_COMPASS && (ss_cal_mask & 1) &&
			    ss.mag_cal.valid && ss.mag_cal.status >= 1) {
				cal = &ss.mag_cal;
			} else if (s->k->motion_index == SWEET_SENSOR_GYRO && (ss_cal_mask & 2) &&
			    ss.gyro_cal.valid && ss.gyro_cal.status >= 1) {
				cal = &ss.gyro_cal;
			}
			for (int i = 0; i < nv; i++) {
				if (cal) {
					int64_t val = sweet_f32_to_milli(d[i]) - cal->bias_milli[i];
					v[i] = sweet_milli_to_f32(val);
				} else {
					v[i] = d[i];
				}
			}
			if (cal && cal->status > status) {
				status = cal->status;
			}
			if (s->k->motion_index == SWEET_SENSOR_COMPASS && nv >= 3 && ss_mag_zflip) {
				v[2] ^= 0x80000000u; /* negate IEEE-754 f32 Z */
			}
			if (s->k->motion_index == SWEET_SENSOR_ACCEL && nv >= 3) {
				for (int i = 0; i < 3; i++) {
					int64_t am = sweet_f32_to_milli(d[i]);
					ss.acc_m[i] = ss.have_acc ? ((ss.acc_m[i] * 7LL + am) / 8LL) : am;
				}
				ss.have_acc = true;
			} else if (s->k->motion_index == SWEET_SENSOR_COMPASS && nv >= 3) {
				int64_t vm[3];
				bool sane = true;
				for (int i = 0; i < 3; i++) {
					vm[i] = sweet_f32_to_milli(d[i]);
					if (i == 2 && ss_mag_zflip) vm[i] = -vm[i];
					if (vm[i] > 300000LL || vm[i] < -300000LL) {
						sane = false;
					}
				}
				if (ss.mag_skip < 5u) {
					ss.mag_skip++;
					sane = false;
				}
				if (sane) {
					if (!ss.mag_lp_init) {
						for (int i = 0; i < 3; i++) ss.mag_lp_m[i] = vm[i];
						ss.mag_lp_init = true;
					} else {
						for (int i = 0; i < 3; i++) {
							ss.mag_lp_m[i] = (ss.mag_lp_m[i] * 3LL + vm[i]) / 4LL;
						}
					}
					if (!ss.mag_fit_init) {
						ss.mag_bias_m[0] = ss.mag_lp_m[0];
						ss.mag_bias_m[1] = ss.mag_lp_m[1] - 20000LL;
						ss.mag_bias_m[2] = ss.mag_lp_m[2] + 44000LL;
						for (int i = 0; i < 3; i++) ss.mag_lastu_m[i] = ss.mag_lp_m[i];
						ss.mag_fit_init = true;
					} else {
						int64_t move = 0;
						for (int i = 0; i < 3; i++) {
							int64_t df = ss.mag_lp_m[i] - ss.mag_lastu_m[i];
							move += df < 0 ? -df : df;
						}
						if (move >= 3000LL) {
							for (int i = 0; i < 3; i++) ss.mag_lastu_m[i] = ss.mag_lp_m[i];
							int64_t dx = ss.mag_lp_m[0] - ss.mag_bias_m[0];
							int64_t dy = ss.mag_lp_m[1] - ss.mag_bias_m[1];
							int64_t dz = ss.mag_lp_m[2] - ss.mag_bias_m[2];
							int64_t r = ss_isqrt64(dx * dx + dy * dy + dz * dz);
							if (r >= 5000LL && r <= 180000LL) {
								int64_t err = r - 48500LL;
								int64_t dd[3] = { dx, dy, dz };
								for (int i = 0; i < 3; i++) {
									int64_t step = (err * dd[i]) / (r * 20LL);
									if (step > 2500LL) step = 2500LL;
									if (step < -2500LL) step = -2500LL;
									ss.mag_bias_m[i] += step;
								}
								ss.mag_fit_n++;
							}
						}
					}
					ss.have_mag = true;
				}
			} else if (s->k->motion_index == SWEET_SENSOR_GYRO && nv >= 3) {
				int64_t gm[3];
				for (int i = 0; i < 3; i++) {
					ss.last_gyro_f32[i] = v[i];
					gm[i] = sweet_f32_to_milli(v[i]);
				}
				ss.have_gyro = true;
				uint64_t g_ms = ts ? (ts / (TICKS_PER_S / 1000ULL)) : ss_now_ms();
				sns_gyro_integrate(gm[0], gm[1], gm[2], g_ms);
			}
		}
	}

	(void)nv;
	s->samples++;
	s->last_data_ms = ss_now_ms();
	/* Raw 19.2 MHz QTimer ticks (continuous domain); 0 lets SweetHID stamp mach_absolute_time. */
	uint64_t orient_ts = ts ? ts : mach_continuous_time();

	if (!(s->orient_only && msg_id != 10u)) {
		struct sweet_motion_sample m;
		memset(&m, 0, sizeof(m));
		m.type = s->k->motion_type;
		m.flags = ((uint32_t)status & 3u) | extra_flags;
		m.ts_mach = ts;
		memcpy(m.v, v, sizeof(m.v));
		if (sweet_hid_sensor(&m) == 0) {
			ss.total_posted++;
		}
	}
	if (s->k->motion_index == SWEET_SENSOR_ACCEL) {
		sns_orient_filter(orient_ts, v);
	} else if (s->k->motion_index == SWEET_SENSOR_COMPASS) {
		sns_emit_devmotion(ts);
	}
}

static void
sns_handle_cal(struct sns_stream *s, const uint8_t *p, size_t n)
{
	uint32_t b[8];
	int nb = 0, st = 0;
	struct pb_rd r = { p, p + n };
	struct pb_field f;
	while (pb_next(&r, &f) == 1) {
		if (f.num == 1 && (f.wt == PB_FIXED32 || f.wt == PB_LEN)) {
			nb = pb_f32_bits(&f, b, nb, 8);
		} else if (f.num == 4 && f.wt == PB_VARINT) {
			st = (int)f.v;
		}
	}
	if (nb < 3) {
		return;
	}
	struct sns_cal_state *cal = (s == &ss.st[SNS_IDX_MAG_CAL]) ? &ss.mag_cal : &ss.gyro_cal;
	int prev_st = cal->status;
	bool first = !cal->valid;
	for (int i = 0; i < 3; i++) {
		cal->bias_milli[i] = sweet_f32_to_milli(b[i]);
	}
	cal->status = st;
	cal->valid = true;
	cal->updates++;
	s->samples++;
	s->last_data_ms = ss_now_ms();
	if (first || st != prev_st) {
		SNS_SAY("%s update #%u: status %d bias (%lld, %lld, %lld) milli\n",
		    s->k->alias, cal->updates, st,
		    (long long)cal->bias_milli[0], (long long)cal->bias_milli[1],
		    (long long)cal->bias_milli[2]);
	}
}

static void
sns_parse_attr(struct sns_stream *s, const uint8_t *p, size_t n)
{
	struct pb_rd r = { p, p + n };
	struct pb_field f, g, a, d;
	int rc;
	while ((rc = pb_next(&r, &f)) == 1) {
		if (f.num != 1 || f.wt != PB_LEN) {
			continue;
		}
		int64_t id = -1, sval = 0;
		bool has_int = false;
		struct pb_rd at = { f.data, f.data + f.len };
		while (pb_next(&at, &g) == 1) {
			if (g.num == 1 && g.wt == PB_VARINT) {
				id = (int64_t)(int32_t)g.v;
			} else if (g.num == 2 && g.wt == PB_LEN) {
				struct pb_rd vr = { g.data, g.data + g.len };
				while (pb_next(&vr, &a) == 1) {
					if (a.num == 1 && a.wt == PB_LEN) {
						struct pb_rd dr = { a.data, a.data + a.len };
						while (pb_next(&dr, &d) == 1) {
							if (d.num == 4 && d.wt == PB_VARINT && !has_int) {
								sval = pb_zigzag(d.v);
								has_int = true;
							}
						}
					}
				}
			}
		}
		if (id == SNS_ATTR_STREAM_TYPE && has_int) {
			s->stream_type = (int)sval;
			s->have_stream_type = true;
		}
	}
	s->have_attrs = (rc == 0);
}

static void
sns_ev_cb(struct sns_stream *s, const struct sns_suid *suid, uint32_t msg_id,
    uint64_t ts, const uint8_t *p, size_t n)
{
	bool lookup = (suid->low == sns_suid_lookup.low && suid->high == sns_suid_lookup.high);
	if (lookup && msg_id == SNS_MSG_SUID_EVENT) {
		struct pb_rd r = { p, p + n };
		struct pb_field f;
		char dt[64];
		dt[0] = 0;
		struct sns_suid found;
		bool got_suid = false;
		while (pb_next(&r, &f) == 1) {
			if (f.num == 1 && f.wt == PB_LEN) {
				size_t l = MIN(f.len, sizeof(dt) - 1u);
				memcpy(dt, f.data, l);
				dt[l] = 0;
			} else if (f.num == 2 && f.wt == PB_LEN && !got_suid) {
				if (dec_suid(f.data, f.len, &found) == 0) {
					got_suid = true;
				}
			}
		}
		if (strcmp(dt, s->k->data_type) == 0) {
			if (got_suid) {
				s->suid = found;
				s->have_suid = 1;
			} else {
				s->have_suid = -1;
			}
		}
		return;
	}
	if (s->have_suid > 0 && (suid->low != s->suid.low || suid->high != s->suid.high)) {
		return;
	}
	if (msg_id == SNS_MSG_ATTR_EVENT) {
		sns_parse_attr(s, p, n);
		return;
	}
	if (msg_id == SNS_MSG_ERROR_EVENT) {
		ss.errors++;
		return;
	}
	if (msg_id == SNS_MSG_FLUSH_EVENT) {
		ss.flush_events++;
		return;
	}
	if (msg_id == SNS_MSG_PHYS_CFG_EVENT) {
		return;
	}
	if (msg_id == SNS_MSG_CAL_EVENT && s->k->motion_index < 0) {
		sns_handle_cal(s, p, n);
		return;
	}
	if (s->k->motion_index >= 0 &&
	    (msg_id >= 1024u || (msg_id == SNS_MSG_PROX_EVENT && s->k->motion_index == SWEET_SENSOR_PROX))) {
		sns_post_sample(s, msg_id, ts, p, n);
	}
}

static void
sns_handle_qmi(struct sns_stream *s, const uint8_t *d, size_t n)
{
	if (n < 7) {
		return;
	}
	uint8_t type = d[0];
	uint16_t mid = le16(d + 3);
	uint16_t tlv_len = le16(d + 5);
	if (tlv_len > n - 7u) {
		tlv_len = (uint16_t)(n - 7u);
	}
	if (type != QMI_INDICATION || (mid != SNS_QMI_REPORT_IND && mid != SNS_QMI_JUMBO_IND)) {
		return;
	}
	uint16_t l = 0;
	const uint8_t *t = qmi_tlv_find(d + 7, tlv_len, 0x02u, &l);
	if (!t || l < 2) {
		return;
	}
	uint16_t plen = le16(t);
	if (plen > l - 2u) {
		return;
	}
	const uint8_t *p = t + 2;

	/* First extract SUID (field 1), then iterate events (field 2). */
	struct pb_rd r = { p, p + plen };
	struct pb_field f, g;
	struct sns_suid suid = { 0, 0 };
	while (pb_next(&r, &f) == 1) {
		if (f.num == 1 && f.wt == PB_LEN && dec_suid(f.data, f.len, &suid) != 0) {
			return;
		}
	}
	r.p = p;
	r.end = p + plen;
	while (pb_next(&r, &f) == 1) {
		if (f.num != 2 || f.wt != PB_LEN) {
			continue;
		}
		uint32_t msg_id = 0;
		uint64_t ts = 0;
		const uint8_t *ep = NULL;
		size_t eplen = 0;
		struct pb_rd er = { f.data, f.data + f.len };
		while (pb_next(&er, &g) == 1) {
			if (g.num == 1 && g.wt == PB_FIXED32) {
				msg_id = (uint32_t)g.v;
			} else if (g.num == 2 && g.wt == PB_FIXED64) {
				ts = g.v;
			} else if (g.num == 3 && g.wt == PB_LEN) {
				ep = g.data;
				eplen = g.len;
			}
		}
		ss.events_rx++;
		sns_ev_cb(s, &suid, msg_id, ts, ep ? ep : (const uint8_t *)"", eplen);
	}
}

/* ---- QRTR RX delivery + request engine ---- */

bool
sweet_sensors_qrtr_deliver(uint32_t from_node __unused, uint32_t from_port __unused, uint32_t to_port,
    const uint8_t *data, uint32_t length)
{
	if (!ss_enabled || to_port < SNS_KPORT_BASE || to_port >= SNS_KPORT_BASE + SNS_NTOTAL) {
		return false;
	}
	unsigned idx = to_port - SNS_KPORT_BASE;
	struct sns_rx_item *it = kalloc_data(sizeof(*it) + length, Z_WAITOK);
	lck_mtx_lock(&ss_mtx);
	if (!it || ss.rx_bytes + length > SNS_RX_MAX_BYTES) {
		ss.rx_drops++;
		lck_mtx_unlock(&ss_mtx);
		if (it) {
			kfree_data(it, sizeof(*it) + length);
		}
		return true;
	}
	it->next = NULL;
	it->idx = idx;
	it->length = length;
	memcpy(it->data, data, length);
	if (ss.rx_tail) {
		ss.rx_tail->next = it;
	} else {
		ss.rx_head = it;
	}
	ss.rx_tail = it;
	ss.rx_bytes += length;
	ss.qrtr_rx++;
	wakeup(&ss.chan);
	lck_mtx_unlock(&ss_mtx);
	return true;
}

static struct sns_rx_item *
ss_rx_pop(void)
{
	lck_mtx_lock(&ss_mtx);
	struct sns_rx_item *it = ss.rx_head;
	if (it) {
		ss.rx_head = it->next;
		if (!ss.rx_head) {
			ss.rx_tail = NULL;
		}
		ss.rx_bytes -= it->length;
	}
	lck_mtx_unlock(&ss_mtx);
	return it;
}

static void
ss_rx_flush(void)
{
	struct sns_rx_item *it;
	while ((it = ss_rx_pop()) != NULL) {
		kfree_data(it, sizeof(*it) + it->length);
	}
}

static int
ss_drain(int wait_idx, uint16_t wait_txn, bool *got_resp)
{
	int rc = 0;
	struct sns_rx_item *it;
	while ((it = ss_rx_pop()) != NULL) {
		unsigned idx = it->idx;
		if (idx < SNS_NTOTAL && wait_idx >= 0 && (unsigned)idx == (unsigned)wait_idx &&
		    it->length >= 7 && it->data[0] == QMI_RESPONSE &&
		    le16(it->data + 3) == SNS_QMI_CLIENT_REQ && le16(it->data + 1) == wait_txn) {
			uint16_t tlv_len = le16(it->data + 5);
			if (tlv_len > it->length - 7u) {
				tlv_len = (uint16_t)(it->length - 7u);
			}
			uint16_t rl = 0;
			const uint8_t *rt = qmi_tlv_find(it->data + 7, tlv_len, 0x02u, &rl);
			if (!rt || rl < 4 || le16(rt) != 0) {
				rc = -1;
			}
			*got_resp = true;
			kfree_data(it, sizeof(*it) + it->length);
			return rc;
		}
		if (idx < SNS_NTOTAL) {
			sns_handle_qmi(&ss.st[idx], it->data, it->length);
		}
		kfree_data(it, sizeof(*it) + it->length);
	}
	return 0;
}

static int
ss_request_ex(struct sns_stream *s, uint32_t msg_id, const uint8_t *pl, size_t plen,
    const struct sns_batch_cfg *bcfg)
{
	uint8_t qmi[1100];
	uint16_t txn = s->txn++;
	const struct sns_suid *dst = (msg_id == SNS_MSG_SUID_REQ) ? &sns_suid_lookup : &s->suid;
	size_t ql = sns_build_qmi_req(qmi, sizeof(qmi), txn, dst, msg_id, pl, plen, bcfg);
	if (!ql) {
		return -1;
	}
	int e = redwood_qrtr_send(1u /* QRTR_DATA */, s->kport, s->node, s->port, qmi, (uint32_t)ql);
	if (e != 0) {
		return -1;
	}
	uint64_t end = ss_now_ms() + 3000u;
	bool got_resp = false;
	for (;;) {
		int rc = ss_drain((int)(s - ss.st), txn, &got_resp);
		if (got_resp) {
			return rc;
		}
		uint64_t now = ss_now_ms();
		if (now >= end || ss.adsp_reset) {
			return -1;
		}
		uint64_t dl;
		clock_interval_to_deadline((unsigned)MIN(end - now, 250ULL), NSEC_PER_MSEC, &dl);
		(void)assert_wait_deadline(&ss.chan, THREAD_UNINT, dl);
		lck_mtx_lock(&ss_mtx);
		bool more = (ss.rx_head != NULL) || ss.adsp_reset;
		lck_mtx_unlock(&ss_mtx);
		if (!more) {
			(void)thread_block(THREAD_CONTINUE_NULL);
		} else {
			(void)clear_wait(current_thread(), THREAD_AWAKENED);
		}
	}
}

static int
ss_request(struct sns_stream *s, uint32_t msg_id, const uint8_t *pl, size_t plen)
{
	return ss_request_ex(s, msg_id, pl, plen, NULL);
}

static int
ss_wait_flag(struct sns_stream *s, volatile int *flag)
{
	uint64_t end = ss_now_ms() + 3000u;
	bool dummy = false;
	(void)s;
	while (!*flag) {
		(void)ss_drain(-1, 0, &dummy);
		if (*flag) {
			return 0;
		}
		uint64_t now = ss_now_ms();
		if (now >= end || ss.adsp_reset) {
			return -1;
		}
		uint64_t dl;
		clock_interval_to_deadline((unsigned)MIN(end - now, 250ULL), NSEC_PER_MSEC, &dl);
		(void)assert_wait_deadline(&ss.chan, THREAD_UNINT, dl);
		lck_mtx_lock(&ss_mtx);
		bool more = (ss.rx_head != NULL) || ss.adsp_reset;
		lck_mtx_unlock(&ss_mtx);
		if (!more) {
			(void)thread_block(THREAD_CONTINUE_NULL);
		} else {
			(void)clear_wait(current_thread(), THREAD_AWAKENED);
		}
	}
	return 0;
}

static int
ss_setup_sensor(struct sns_stream *s, unsigned idx, uint32_t node, uint32_t port)
{
	memset(s, 0, sizeof(*s));
	s->k = &sns_kinds[idx];
	s->kport = SNS_KPORT_BASE + idx;
	s->node = node;
	s->port = port;
	s->txn = 1;

	struct pb_buf w;
	uint8_t pl[64];
	pb_init(&w, pl, sizeof(pl));
	size_t dtl = strlen(s->k->data_type);
	pb_bytes(&w, 1, s->k->data_type, dtl);
	pb_varint(&w, 2, 1);
	pb_varint(&w, 3, 1);
	if (w.err || ss_request(s, SNS_MSG_SUID_REQ, pl, w.n) != 0) {
		redwood_qrtr_del_client(s->kport);
		return -1;
	}
	if (ss_wait_flag(s, &s->have_suid) != 0 || s->have_suid <= 0) {
		redwood_qrtr_del_client(s->kport);
		return -1;
	}

	uint8_t apl[8];
	pb_init(&w, apl, sizeof(apl));
	pb_varint(&w, 1, 0);
	int attr_flag = 0;
	if (ss_request(s, SNS_MSG_ATTR_REQ, apl, w.n) == 0) {
		uint64_t end = ss_now_ms() + 1500u;
		bool dummy = false;
		while (!s->have_attrs && ss_now_ms() < end && !ss.adsp_reset) {
			(void)ss_drain(-1, 0, &dummy);
			if (!s->have_attrs) {
				ss_sleep_ms(20);
			}
		}
	}
	(void)attr_flag;
	return 0;
}

static int
ss_start_sensor(struct sns_stream *s, int64_t hz_mhz, const struct sns_batch_cfg *bcfg)
{
	bool on_change = s->k->on_change || (s->have_stream_type && s->stream_type == SNS_STREAM_ON_CHANGE);
	struct sns_batch_cfg eff;
	memset(&eff, 0, sizeof(eff));
	if (bcfg) {
		eff = *bcfg;
	} else {
		eff.delivery = SNS_DELIVERY_WAKEUP;
	}
	if (on_change) {
		if (ss_request_ex(s, SNS_MSG_ONCHANGE_CONFIG, NULL, 0, &eff) != 0) {
			if (eff.batch_period_us > 0 || eff.delivery != SNS_DELIVERY_WAKEUP) {
				ss.batch_fallbacks++;
				SNS_SAY("%s batch/nw rejected, falling back to legacy\n", s->k->alias);
				memset(&eff, 0, sizeof(eff));
				eff.delivery = SNS_DELIVERY_WAKEUP;
				if (ss_request_ex(s, SNS_MSG_ONCHANGE_CONFIG, NULL, 0, &eff) != 0) {
					return -1;
				}
			} else {
				return -1;
			}
		}
		s->hz_mhz = 0;
	} else {
		if (hz_mhz <= 0) {
			hz_mhz = s->k->default_mhz;
		}
		uint8_t pl[8];
		struct pb_buf w;
		pb_init(&w, pl, sizeof(pl));
		pb_fixed32(&w, 1, sweet_milli_to_f32(hz_mhz));
		if (w.err) {
			return -1;
		}
		if (ss_request_ex(s, SNS_MSG_SENSOR_CONFIG, pl, w.n, &eff) != 0) {
			if (eff.batch_period_us > 0 || eff.delivery != SNS_DELIVERY_WAKEUP) {
				ss.batch_fallbacks++;
				SNS_SAY("%s batch/nw (%u us) rejected, falling back to legacy\n",
				    s->k->alias, eff.batch_period_us);
				memset(&eff, 0, sizeof(eff));
				eff.delivery = SNS_DELIVERY_WAKEUP;
				if (ss_request_ex(s, SNS_MSG_SENSOR_CONFIG, pl, w.n, &eff) != 0) {
					return -1;
				}
			} else {
				return -1;
			}
		}
		s->hz_mhz = hz_mhz;
	}
	s->active = true;
	s->batch_us = eff.batch_period_us;
	s->delivery = eff.delivery;
	s->last_data_ms = ss_now_ms();
	return 0;
}

static int
ss_stop_sensor(struct sns_stream *s)
{
	if (!s->active) {
		return 0;
	}
	s->active = false;
	s->batch_us = 0;
	s->delivery = SNS_DELIVERY_WAKEUP;
	return ss_request(s, SNS_MSG_DISABLE, NULL, 0);
}

static int
ss_apply_demand(void)
{
	struct sweet_motion_want w;
	struct sweet_motion_batch b;
	sweet_hid_sensor_want(&w);
	sweet_hid_sensor_batch(&b);
	bool orient_want = (w.present & (1u << SWEET_SENSOR_ORIENT)) != 0 &&
	    w.clients[SWEET_SENSOR_ORIENT] > 0;
	uint32_t dm_ivl = 20000u, dm_batch_us = 0;
	bool dm_want = ss_devmotion_en && (sweet_hid_devmotion_want_ex(&dm_ivl, &dm_batch_us) != 0);
	if (orient_want && !ss.orient_clients_seen) {
		ss.orient_cur = ss.orient_cand = 0;
	}
	ss.orient_clients_seen = orient_want;

	for (unsigned i = 0; i < SNS_NSENSORS; i++) {
		struct sns_stream *s = &ss.st[i];
		if (!s->node) {
			continue;
		}
		int idx = s->k->motion_index;
		int64_t hz_mhz = s->k->default_mhz;
		bool on = false;
		bool orient_only = false;
		if (w.present & (1u << idx)) {
			if (w.clients[idx] == 0) {
				on = false;
			} else if (w.interval_set[idx]) {
				on = (w.interval_us[idx] != 0);
				if (on && !s->k->on_change) {
					hz_mhz = 1000000000LL / (int64_t)w.interval_us[idx];
					if (hz_mhz < 1000) {
						hz_mhz = 1000;
					}
					if (hz_mhz > 200000) {
						hz_mhz = 200000;
					}
				}
			} else {
				on = true;
			}
		}
		if (!on && dm_want && (idx == SWEET_SENSOR_ACCEL || idx == SWEET_SENSOR_GYRO || idx == SWEET_SENSOR_COMPASS)) {
			on = true;
			hz_mhz = dm_ivl ? (1000000000LL / (int64_t)dm_ivl) : 50000LL;
			if (hz_mhz < 25000) hz_mhz = 25000;
			if (hz_mhz > 50000) hz_mhz = 50000;
		} else if (!on && orient_want && idx == SWEET_SENSOR_ACCEL) {
			on = orient_only = true;
			hz_mhz = 15000; /* 15 Hz */
		}
		s->orient_only = orient_only;

		struct sns_batch_cfg bcfg;
		memset(&bcfg, 0, sizeof(bcfg));
		bcfg.delivery = SNS_DELIVERY_WAKEUP;
		if (on && ss_spu_en) {
			uint32_t bus = b.batch_us[idx];
			if (!s->k->on_change && hz_mhz > 0) {
				if (bus == 0 && b.max_fifo[idx] > 0) {
					uint64_t est = ((uint64_t)b.max_fifo[idx] * 1000000000ULL) / (uint64_t)hz_mhz;
					if (est > 10000000ULL) {
						est = 10000000ULL;
					}
					bus = (uint32_t)est;
				}
				if (dm_want && dm_batch_us > 0 &&
				    (idx == SWEET_SENSOR_ACCEL || idx == SWEET_SENSOR_GYRO || idx == SWEET_SENSOR_COMPASS)) {
					if (bus == 0 || dm_batch_us < bus) {
						bus = dm_batch_us;
					}
				}
				if (orient_only && bus < 200000u) {
					bus = 200000u; /* 200 ms FIFO batching for background orientation */
				}
				if (sweet_display_off && idx != SWEET_SENSOR_PROX) {
					bcfg.delivery = SNS_DELIVERY_NO_WAKEUP;
					if (bus < 1000000u) {
						bus = 1000000u;
					}
				} else if (bus >= 100000u && idx != SWEET_SENSOR_PROX) {
					bcfg.delivery = SNS_DELIVERY_NO_WAKEUP;
				}
				uint64_t sp_us = 1000000000ULL / (uint64_t)hz_mhz;
				if (bus <= sp_us) {
					bus = 0; /* batch_period <= sample_period cannot group samples */
				}
				if (bus > 10000000u) {
					bus = 10000000u;
				}
				if (bus > 0) {
					bcfg.batch_period_us = bus;
				}
			} else if (idx != SWEET_SENSOR_PROX) {
				if (sweet_display_off) {
					bcfg.delivery = SNS_DELIVERY_NO_WAKEUP;
				}
				if (bus > 0) {
					if (bus > 10000000u) {
						bus = 10000000u;
					}
					bcfg.batch_period_us = bus;
				}
			}
		}

		bool need_reconf = false;
		if (on && !s->active) {
			need_reconf = true;
		} else if (on && !s->k->on_change && s->hz_mhz > 0 &&
		    (hz_mhz < s->hz_mhz * 9 / 10 || hz_mhz > s->hz_mhz * 11 / 10)) {
			need_reconf = true;
		} else if (on && (bcfg.batch_period_us != s->batch_us || bcfg.delivery != s->delivery)) {
			need_reconf = true;
		}
		if (need_reconf) {
			if (ss_start_sensor(s, hz_mhz, &bcfg) != 0) {
				return -1;
			}
		} else if (!on && s->active) {
			if (ss_stop_sensor(s) != 0) {
				return -1;
			}
		}
	}
	/* 1510: best-effort on-change calibration streams only while compass/gyro are active (0 idle wakeups). */
	const struct { unsigned cal_idx, phys_idx; int bit; } cals[2] = {
		{ SNS_IDX_MAG_CAL,  SNS_IDX_COMPASS, 1 },
		{ SNS_IDX_GYRO_CAL, SNS_IDX_GYRO,    2 },
	};
	for (unsigned c = 0; c < 2; c++) {
		struct sns_stream *cs = &ss.st[cals[c].cal_idx];
		if (!cs->node) {
			continue;
		}
		bool want_cal = (ss_cal_mask & cals[c].bit) != 0 && ss.st[cals[c].phys_idx].active;
		struct sns_batch_cfg cbcfg;
		memset(&cbcfg, 0, sizeof(cbcfg));
		cbcfg.delivery = ss_spu_en ? SNS_DELIVERY_NO_WAKEUP : SNS_DELIVERY_WAKEUP;
		if (want_cal && (!cs->active || cs->delivery != cbcfg.delivery)) {
			(void)ss_start_sensor(cs, 0, &cbcfg);
		} else if (!want_cal && cs->active) {
			(void)ss_stop_sensor(cs);
		}
	}
	return 0;
}

static void
ss_close_all(void)
{
	for (unsigned i = 0; i < SNS_NTOTAL; i++) {
		if (ss.st[i].node) {
			(void)ss_stop_sensor(&ss.st[i]);
			redwood_qrtr_del_client(ss.st[i].kport);
			ss.st[i].node = 0;
		}
	}
	ss_ready_cnt = 0;
	ss_rx_flush();
}

static void
ss_thread(__unused void *param, __unused wait_result_t wr)
{
	SNS_SAY("kernel SEE worker up (waiting for ADSP SNS service 400)\n");
	for (;;) {
		uint32_t node = 0, port = 0, ver = 0;
		if (!redwood_qrtr_connected(NULL) || !redwood_qrtr_server(SNS_QMI_SERVICE, 0, &node, &port, &ver)) {
			lck_mtx_lock(&ss_mtx);
			ss.adsp_reset = false;
			(void)assert_wait(&ss.chan, THREAD_UNINT);
			lck_mtx_unlock(&ss_mtx);
			if (!redwood_qrtr_connected(NULL) || !redwood_qrtr_server(SNS_QMI_SERVICE, 0, &node, &port, &ver)) {
				(void)thread_block(THREAD_CONTINUE_NULL);
			} else {
				(void)clear_wait(current_thread(), THREAD_AWAKENED);
			}
			continue;
		}

		ss.adsp_reset = false;
		int found = 0;
		for (unsigned i = 0; i < SNS_NSENSORS; i++) {
			if (ss_setup_sensor(&ss.st[i], i, node, port) == 0) {
				found++;
				SNS_SAY("+%s online (%d/%u)\n", sns_kinds[i].alias, found, SNS_NSENSORS);
			} else {
				ss.st[i].node = 0;
			}
		}
		ss_ready_cnt = found;
		for (unsigned i = SNS_NSENSORS; i < SNS_NTOTAL; i++) {
			if (ss_setup_sensor(&ss.st[i], i, node, port) == 0) {
				SNS_SAY("+%s online (cal)\n", sns_kinds[i].alias);
			} else {
				ss.st[i].node = 0;
			}
		}
		SNS_SAY("ADSP SNS ready at node %u port %u (%d/%u sensors)\n", node, port, found, SNS_NSENSORS);
		if (found == 0) {
			ss_close_all();
			ss_sleep_ms(2000);
			continue;
		}

		if (ss_apply_demand() != 0) {
			ss.resets++;
			ss_close_all();
			ss_sleep_ms(1000);
			continue;
		}

		uint64_t retry_until = ss_now_ms() + 30000ULL;
		uint64_t next_probe = ss_now_ms() + 2000ULL;

		for (;;) {
			bool dummy = false;
			(void)ss_drain(-1, 0, &dummy);

			lck_mtx_lock(&ss_mtx);
			bool dirty = ss.demand_dirty;
			bool rst = ss.adsp_reset;
			ss.demand_dirty = false;
			lck_mtx_unlock(&ss_mtx);

			if (rst || !redwood_qrtr_connected(NULL)) {
				ss.resets++;
				ss_close_all();
				break;
			}

			uint64_t now = ss_now_ms();
			if (ss_ready_cnt < (int)SNS_NSENSORS && now >= next_probe && now < retry_until) {
				int added = 0;
				for (unsigned i = 0; i < SNS_NSENSORS; i++) {
					if (ss.st[i].node != 0) {
						continue;
					}
					if (ss_setup_sensor(&ss.st[i], i, node, port) == 0) {
						ss_ready_cnt++;
						added++;
						SNS_SAY("+%s online (%d/%u)\n", sns_kinds[i].alias, ss_ready_cnt, SNS_NSENSORS);
					} else {
						ss.st[i].node = 0;
					}
				}
				if (added > 0) {
					dirty = true;
				}
				next_probe = ss_now_ms() + 2000ULL;
			}

			if (dirty && ss_apply_demand() != 0) {
				ss.resets++;
				ss_close_all();
				break;
			}

			/* Watchdog only when a streaming sensor is active; 0 wakeups when asleep/on-change idle. */
			bool any_stream = false;
			now = ss_now_ms();
			bool stale = false;
			for (unsigned i = 0; i < SNS_NSENSORS; i++) {
				if (ss.st[i].node && ss.st[i].active && !ss.st[i].k->on_change && ss.st[i].hz_mhz > 0) {
					if (ss.st[i].delivery == SNS_DELIVERY_NO_WAKEUP && sweet_display_off) {
						continue; /* ADSP buffers in FIFO while display is off */
					}
					any_stream = true;
					uint64_t stale_ms = 15000ULL + ((uint64_t)ss.st[i].batch_us / 500ULL);
					if (now - ss.st[i].last_data_ms > stale_ms) {
						SNS_SAY("%s stale (>%llus), restarting SEE client\n",
						    ss.st[i].k->alias, (unsigned long long)(stale_ms / 1000ULL));
						stale = true;
						break;
					}
				}
			}
			if (stale) {
				ss.resets++;
				ss_close_all();
				ss_sleep_ms(1000);
				break;
			}

			uint64_t wait_ms = 0;
			if (ss_ready_cnt < (int)SNS_NSENSORS && now < retry_until) {
				wait_ms = (next_probe > now) ? (next_probe - now) : 50u;
			}
			if (any_stream && (wait_ms == 0 || wait_ms > 5000u)) {
				wait_ms = 5000u;
			}

			lck_mtx_lock(&ss_mtx);
			bool have_work = (ss.rx_head != NULL) || ss.demand_dirty || ss.adsp_reset;
			if (!have_work) {
				if (wait_ms > 0) {
					uint64_t dl;
					clock_interval_to_deadline((unsigned)wait_ms, NSEC_PER_MSEC, &dl);
					(void)assert_wait_deadline(&ss.chan, THREAD_UNINT, dl);
				} else {
					(void)assert_wait(&ss.chan, THREAD_UNINT);
				}
			}
			lck_mtx_unlock(&ss_mtx);
			if (!have_work) {
				(void)thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
}

void
sweet_sensors_wake(void)
{
	if (!ss_enabled) {
		return;
	}
	lck_mtx_lock(&ss_mtx);
	ss.demand_dirty = true;
	wakeup(&ss.chan);
	lck_mtx_unlock(&ss_mtx);
}

void
sweet_sensors_adsp_notify(void)
{
	if (!ss_enabled) {
		return;
	}
	lck_mtx_lock(&ss_mtx);
	if (!redwood_qrtr_connected(NULL)) {
		ss.adsp_reset = true;
	}
	wakeup(&ss.chan);
	lck_mtx_unlock(&ss_mtx);
}

void
sweet_sensors_init(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweetsns", &on, sizeof(on));
	if (!on || !sweet_motion_mask()) {
		ss_enabled = 0;
		SNS_SAY("off (sweetsns=%u)\n", on);
		return;
	}
	ss_enabled = 1;
	thread_t th;
	if (kernel_thread_start(ss_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		SNS_SAY("failed to start worker thread\n");
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
