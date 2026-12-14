/*
 * redfin (Pixel 5) 1305: in-kernel WCN3998 Bluetooth controller bring-up & H4/IBS/VSC bridge.
 *
 * Replaces userland btd-bridge --bridge:
 *   1. Votes WCN3998 RPMh rails (smpa4, ldoa14, ldoc2, ldoc10, honouring /private/var/local/wlan-rails.conf).
 *   2. Opens SE5 UART via sweet_geniuart KPIs (without needing btuart=1), sends 2400 Bd 0xC0 + 115200 Bd 0xFC pulses.
 *   3. Reads QCA EDL version, switches UART to 3000000 Bd, loads /private/var/local/fw/crbtfw%02x.tlv +
 *      crnv%02x[u].bin (clearing IBS NVM bits like btd), sends HCI_Reset + Read_Local_Version + Read_BD_ADDR.
 *   4. Writes "1\n" (PID 1 = launchd, 0644) to /private/var/tmp/btd-bridge.pid so stock bluetool answers bluetoothd
 *      immediately without stalling 20 s, sets kern.sweet_bt_ready = 1.
 *   5. Runs interrupt-driven RX + zero-poll TX kernel threads bridging directly with sweet_btbridge rings /
 *      com.apple.uart.bluetooth (zero periodic wakeups when idle). Disable with boot-arg sweetbtk=0.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include "sweet_msbc.h"
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);

extern int sweet_btuart_open_k(void);
extern void sweet_btuart_close_k(void);
extern int sweet_btuart_set_baud_k(uint32_t baud);
extern int sweet_btuart_set_os_k(uint32_t os);
extern void sweet_btuart_set_flow_k(bool on);
extern int sweet_btuart_drain_k(uint32_t ms);
extern void sweet_btuart_flush_k(void);
extern int sweet_btuart_read_k(uint8_t *buf, unsigned cap, unsigned *n, unsigned ms, bool nonblock);
extern int sweet_btuart_write_k(const uint8_t *buf, unsigned n);
extern uint32_t sweet_btuart_os_k(void);
extern uint32_t sweet_btuart_baud_k(void);
extern int sweet_btuart_sw_ctrl_k(void);

extern int sweet_btbridge_from_host(uint8_t *buf, unsigned cap, unsigned *n);
extern void sweet_btbridge_to_host(const uint8_t *buf, unsigned len);
extern bool sweet_btbridge_kernel_on(void);

void sweet_bt_start(void);

#define BT_SAY(fmt, ...)        printf("SWEET BT: " fmt, ##__VA_ARGS__)
#define BT_FW_DIR               "/private/var/local/fw"
#define BT_RAILS_CONF           "/private/var/local/wlan-rails.conf"
#define BT_OFF_FLAG             "/private/var/local/btk.off"
#define BT_READY_PID            "/private/var/tmp/btd-bridge.pid"
#define BT_BAUD                 3000000u

/* H4 + QCA IBS */
#define H4_CMD                  0x01u
#define H4_ACL                  0x02u
#define H4_SCO                  0x03u
#define H4_EVT                  0x04u
#define H4_ISO                  0x05u
#define H4_MAX                  (4u + 1024u + 8u)

#define IBS_WAKE_IND            0xFDu
#define IBS_SLEEP_IND           0xFEu
#define IBS_WAKE_ACK            0xFCu

#define EV_CONN_REQ             0x04u
#define EV_DISCONN_COMPLETE     0x05u
#define EV_CMD_COMPLETE         0x0Eu
#define EV_CMD_STATUS           0x0Fu
#define EV_HW_ERROR             0x10u
#define EV_NUM_COMPLETED_PKTS   0x13u
#define EV_SYNC_CONN_COMPLETE   0x2Cu
#define EV_VENDOR               0xFFu

/* 1470 (TEL-06a): HCI SCO/eSCO Link Control opcodes */
#define OP_ADD_SCO_CONN         0x0407u
#define OP_SETUP_SYNC_CONN      0x0428u
#define OP_ACCEPT_SYNC_CONN     0x0429u
#define OP_REJECT_SYNC_CONN     0x042au
#define OP_ENH_SETUP_SYNC_CONN  0x043du
#define OP_ENH_ACCEPT_SYNC_CONN 0x043eu
#define OP_HCI_RESET            0x0c03u

/* QCA EDL + TLV */
#define EDL_OP                  0xFC00u
#define EDL_VER_REQ             0x19u
#define EDL_APP_VER_RES         0x02u
#define EDL_TLV_REQ             0x1Eu
#define EDL_TLV_RES             0x04u
#define QCA_WCN3991_SOC_ID      0x40014320u

#define TLV_TYPE_PATCH          1
#define TLV_TYPE_NVM            2
#define TLV_SEG_MAX             243u
#define TLV_TAG_HCI             17u
#define TLV_TAG_DEEP_SLEEP      27u
#define TLV_SKIP_VSE            1
#define TLV_SKIP_VSE_CC         3

struct bt_h4 {
	int state;
	uint8_t type;
	uint16_t hdr, need, got;
	uint8_t data[H4_MAX];
};

struct bt_qca_ver {
	uint32_t product_id;
	uint16_t patch_ver;
	uint16_t rom_ver;
	uint32_t soc_id;
	bool cc_style;
};

struct bt_tlv_info {
	int type;
	uint32_t length;
	uint8_t dnld_mode;
	uint16_t product_id, rom_build, patch_version;
	uint32_t total_size, data_length, entry;
	int ntags, hci_tag_len;
	uint32_t nvm_off, nvm_len;
};

static LCK_GRP_DECLARE(bt_grp, "sweet-bt");
static LCK_MTX_DECLARE(bt_tx_mtx, &bt_grp);
static LCK_MTX_DECLARE(bt_mtx, &bt_grp);

static int bt_ready_state;
static int bt_vsc_mode = 1;
static int bt_compat_mode = 1;
static int bt_fwd_vendor = 0;
static int bt_sco_refuse = 1;           /* 1470 (TEL-06a): 1 refuse SCO/eSCO & drop H4_SCO (default), 0 pass through */
static int bt_sco_hci = 1;              /* 1480 (TEL-06b): 1 HFP SCO over HCI (mSBC transcode + CVSD, RX-clocked TX; default on) */
static int bt_jam_sec = 5;              /* 1470 (TEL-06a): jam watchdog timeout in seconds (0 disables) */
static int bt_trace = 0;                /* NET-04: HCI packet trace to klog (0 off, 1 summary+hex) */

static struct {
	bool ibs_on, peer_asleep, bridge_active;
	bool recovering, internal_reject_pending, le_rand_addr_set, internal_rand_pending;
	uint8_t internal_rand_st;
	int wake_chan, wd_chan, rec_chan, rand_chan;
	struct bt_h4 rx, tx;
	uint8_t rbuf[512];
	size_t rpos, rlen;
	struct bt_qca_ver ver;
	uint8_t bdaddr[6];
	uint16_t last_op, cmd_pending_op;
	uint8_t last_sub;
	bool last_has_sub;
	uint64_t cmd_pending_ms, acl_stuck_ms;
	uint32_t acl_inflight;
	uint64_t host_bytes, host_pkts, ctrl_pkts, n_tx, n_rx, n_junk, n_hwerr, diag_drop;
	uint64_t ibs_dropped[3], n_wake_ack, n_wake_tx;
	uint32_t fake_cnt, fixed_cnt, first_host_logged;
	uint32_t sco_refused_cmd, sco_refused_req, sco_dropped_tx, sco_dropped_rx;
	uint16_t sco_xlate_orig, sco_xlate_sent, sco_handle, sco_rx_len, sco_tx_len;
	bool sco_is_msbc;
	uint64_t sco_tx_pkts, sco_rx_pkts, sco_last_ms;
	uint64_t sco_tx_host_pkts, sco_tx_underflow, sco_tx_overflow, sco_rx_decoded, sco_rx_bad_crc;
	uint32_t sco_xlate_cnt, sco_trip_cnt, sco_err_cnt;
	struct sweet_msbc_enc msbc_enc;
	struct sweet_msbc_dec msbc_dec;
	uint8_t sco_rx_acc[128];
	unsigned sco_rx_acc_len;
#define SCO_TX_RING     4096u
#define SCO_TX_MAX_BUF  2400u
	uint8_t sco_tx_pcm[SCO_TX_RING];
	unsigned sco_tx_head, sco_tx_tail;
	uint32_t jam_detected, recover_req, recover_cnt, recover_fail, recover_gen;
	bool wait_host_reset;
	uint64_t recover_done_ms;
} bt;

static void bt_trigger_recover_locked(const char *why);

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

static uint64_t
bt_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
bt_sleep_ms(unsigned ms)
{
	uint64_t dl;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
	(void)assert_wait_deadline(&bt.ver, THREAD_UNINT, dl);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

/* ---- sysctls ---- */

static int
sysctl_bt_kernel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = sweet_btbridge_kernel_on() ? 1 : 0;
	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bt_kernel, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_bt_kernel, "I",
    "redfin 1305: kernel BT bridge active");

static int
sysctl_bt_ready SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = bt_ready_state;
	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bt_ready, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_bt_ready, "I",
    "redfin 1305: kernel BT readiness (0 init, 1 ready, <0 err)");

SYSCTL_INT(_kern, OID_AUTO, sweet_bt_vsc, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_vsc_mode, 0,
    "redfin 1305: BT VSC shim mode (0 off, 1 rules, 2 catch-all)");
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_compat, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_compat_mode, 0,
    "redfin 1305: BT HCI compat CC fixups (0 off, 1 on)");
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_fwd_vendor, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_fwd_vendor, 0,
    "redfin 1305: BT forward vendor cmds (0 off, 1 on)");
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_sco_refuse, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_sco_refuse, 0,
    "redfin 1470 (TEL-06a): refuse SCO/eSCO setup and drop H4_SCO packets (1 default, 0 pass through)");
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_sco, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_sco_hci, 0,
    "redfin 1480 (TEL-06b): HFP SCO over HCI via 0x043d/0x043e Data_Path=0 (1 default on, 0 off)");
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_jam_sec, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_jam_sec, 0,
    "redfin 1470 (TEL-06a): WCN3998 jam watchdog timeout in seconds (5 default, 0 off)");
SYSCTL_INT(_kern, OID_AUTO, sweet_bt_trace, CTLFLAG_RW | CTLFLAG_LOCKED, &bt_trace, 0,
    "NET-04: HCI packet trace to klog (0 off, 1 on)");

static void
bt_trace_pkt(const char *tag, uint8_t type, const uint8_t *data, unsigned len)
{
	if (!bt_trace) {
		return;
	}
	char hex[64];
	unsigned show = len > 16u ? 16u : len;
	int ho = 0;
	for (unsigned i = 0; i < show && ho + 3 < (int)sizeof(hex); i++) {
		ho += snprintf(hex + ho, sizeof(hex) - (size_t)ho, "%s%02x", i ? " " : "", data[i]);
	}
	hex[ho] = '\0';
	BT_SAY("TRACE %s t=%02x len=%u: %s%s\n", tag, type, len, hex, len > show ? " ..." : "");
}

static int
sysctl_bt_recover SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = 0, error = sysctl_handle_int(oidp, &v, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (v != 1) {
		return EINVAL;
	}
	lck_mtx_lock(&bt_mtx);
	bt_trigger_recover_locked("sysctl");
	lck_mtx_unlock(&bt_mtx);
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bt_recover, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_bt_recover, "I",
    "redfin 1470 (TEL-06a): write 1 to force WCN3998 reset and re-init without reboot");

static int
sysctl_bt_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[512];
	int n = snprintf(buf, sizeof(buf),
	    "ready %d | baud %u os %u | soc %#x rom %#x patch %#x | bd %02x:%02x:%02x:%02x:%02x:%02x | "
	    "host %lluB/%lluP ctrl %lluP fake %u fix %u | ibs fd=%llu fe=%llu fc=%llu ack=%llu wtx=%llu junk=%llu | "
	    "sco hci=%d xl=%u tx=%llu/%llu rx=%llu dec=%llu bad=%llu uf=%llu of=%llu h=%#x trip=%u err=%u ref=%u/%u drop=%u/%u | jam=%u rec=%u/%u acl=%u hwerr=%llu diag=%llu",
	    bt_ready_state, sweet_btuart_baud_k(), sweet_btuart_os_k(),
	    bt.ver.soc_id, bt.ver.rom_ver, bt.ver.patch_ver,
	    bt.bdaddr[0], bt.bdaddr[1], bt.bdaddr[2], bt.bdaddr[3], bt.bdaddr[4], bt.bdaddr[5],
	    (unsigned long long)bt.host_bytes, (unsigned long long)bt.host_pkts, (unsigned long long)bt.ctrl_pkts,
	    bt.fake_cnt, bt.fixed_cnt,
	    (unsigned long long)bt.ibs_dropped[0], (unsigned long long)bt.ibs_dropped[1],
	    (unsigned long long)bt.ibs_dropped[2], (unsigned long long)bt.n_wake_ack,
	    (unsigned long long)bt.n_wake_tx, (unsigned long long)bt.n_junk,
	    bt_sco_hci, bt.sco_xlate_cnt, (unsigned long long)bt.sco_tx_pkts, (unsigned long long)bt.sco_tx_host_pkts,
	    (unsigned long long)bt.sco_rx_pkts, (unsigned long long)bt.sco_rx_decoded, (unsigned long long)bt.sco_rx_bad_crc,
	    (unsigned long long)bt.sco_tx_underflow, (unsigned long long)bt.sco_tx_overflow,
	    bt.sco_handle, bt.sco_trip_cnt, bt.sco_err_cnt,
	    bt.sco_refused_cmd, bt.sco_refused_req, bt.sco_dropped_tx, bt.sco_dropped_rx,
	    bt.jam_detected, bt.recover_cnt, bt.recover_fail, bt.acl_inflight,
	    (unsigned long long)bt.n_hwerr, (unsigned long long)bt.diag_drop);
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_bt_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_bt_stats, "A",
    "redfin 1305: kernel BT bridge counters");

/* ---- VFS helpers ---- */

static bool
bt_vfs_exists(const char *path)
{
	if (rootvnode == NULLVP) {
		return false;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return false;
	}
	vnode_put(vp);
	return true;
}

static uint8_t *
bt_read_file(const char *path, size_t *out_len, size_t max_len)
{
	*out_len = 0;
	if (rootvnode == NULLVP) {
		return NULL;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return NULL;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size > max_len) {
		vnode_put(vp);
		return NULL;
	}
	size_t sz = (size_t)va.va_data_size;
	uint8_t *buf = kalloc_data(sz, Z_WAITOK);
	if (!buf) {
		vnode_put(vp);
		return NULL;
	}
	int left = 0;
	int e = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
	vnode_put(vp);
	if (e != 0 || left != 0) {
		kfree_data(buf, sz);
		return NULL;
	}
	*out_len = sz;
	return buf;
}

static int
bt_write_pid_file(const char *path, const char *str)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err = vnode_open(path, O_CREAT | O_TRUNC | FWRITE, 0644, 0, &vp, ctx);
	if (err) {
		return err;
	}
	(void)vnode_setsize(vp, 0, 0, ctx);
	int resid = 0;
	int len = (int)strlen(str);
	err = vn_rdwr(UIO_WRITE, vp, (caddr_t)__DECONST(char *, str), len, 0, UIO_SYSSPACE, IO_UNIT,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0644);
	(void)vnode_setattr(vp, &va, ctx);
	vnode_close(vp, FWRITE, ctx);
	return (err || resid) ? EIO : 0;
}

/* ---- RPMh rails ---- */

static uint32_t
bt_wland_mv(const char *res, uint32_t def)
{
	size_t n = 0;
	uint8_t *b = bt_read_file(BT_RAILS_CONF, &n, 4096);
	if (!b) {
		return def;
	}
	size_t rlen = strlen(res);
	for (size_t i = 0; i < n;) {
		while (i < n && (b[i] == ' ' || b[i] == '\t' || b[i] == '\r' || b[i] == '\n')) {
			i++;
		}
		if (i >= n) {
			break;
		}
		size_t s = i;
		while (i < n && b[i] > ' ') {
			i++;
		}
		size_t klen = i - s;
		while (i < n && (b[i] == ' ' || b[i] == '\t')) {
			i++;
		}
		uint32_t mv = 0;
		bool any_digit = false;
		while (i < n && b[i] >= '0' && b[i] <= '9') {
			any_digit = true;
			mv = mv * 10u + (uint32_t)(b[i] - '0');
			i++;
		}
		while (i < n && b[i] != '\n') {
			i++;
		}
		if (klen == rlen && any_digit && mv > 0 && memcmp(b + s, res, rlen) == 0) {
			def = mv;
			break;
		}
	}
	kfree_data(b, n);
	return def;
}

static int
bt_rails_on(bool quiet_err)
{
	int bad = 0;
	uint32_t off2[2] = { 0, 4 }, val2[2] = { 1800, 1 };
	int rc = sweet_rpmh_write("smpa4", 2, off2, val2);
	if (rc != 0) {
		if (!quiet_err) {
			BT_SAY("rail smpa4 (vdd-io) 1800 mV on -> %d\n", rc);
		}
		return rc;
	}
	BT_SAY("rail smpa4 (vdd-io) 1800 mV on -> %d\n", rc);

	static const struct { const char *res, *what; uint32_t mv; } ldo[] = {
		{ "ldoa14", "vdd-xtal", 1800 },
		{ "ldoc2",  "vdd-core", 1304 },
		{ "ldoc10", "vdd-pa",   3312 },
	};
	for (unsigned i = 0; i < 3; i++) {
		uint32_t mv = bt_wland_mv(ldo[i].res, ldo[i].mv);
		uint32_t off[3] = { 0, 8, 4 }, val[3] = { mv, 7, 1 };
		rc = sweet_rpmh_write(ldo[i].res, 3, off, val);
		if (!quiet_err || rc == 0) {
			BT_SAY("rail %s (%s) %u mV HPM on -> %d%s\n", ldo[i].res, ldo[i].what, mv, rc,
			    mv != ldo[i].mv ? " (from wlan-rails.conf)" : "");
		}
		bad |= rc;
	}
	return bad ? -1 : 0;
}

/* ---- H4 framing + IBS ---- */

static int
bt_h4_feed(struct bt_h4 *p, uint8_t *c)
{
	switch (p->state) {
	case 0:
		switch (*c) {
		case H4_CMD: case H4_SCO: p->hdr = 3; break;
		case H4_ACL: case H4_ISO: p->hdr = 4; break;
		case H4_EVT: p->hdr = 2; break;
		case IBS_WAKE_IND: case IBS_SLEEP_IND: case IBS_WAKE_ACK:
			return 2;
		default:
			return 3;
		}
		p->type = *c;
		p->got = 0;
		p->need = p->hdr;
		p->state = 1;
		return 0;
	case 1:
		p->data[p->got++] = *c;
		if (p->got < p->hdr) {
			return 0;
		}
		switch (p->type) {
		case H4_CMD: case H4_SCO: p->need = (uint16_t)(p->hdr + p->data[2]); break;
		case H4_ACL: p->need = (uint16_t)(p->hdr + le16(p->data + 2)); break;
		case H4_ISO: p->need = (uint16_t)(p->hdr + (le16(p->data + 2) & 0x3fffu)); break;
		case H4_EVT: p->need = (uint16_t)(p->hdr + p->data[1]); break;
		}
		if (p->need > H4_MAX) {
			p->state = 0;
			*c = p->type;
			return 3;
		}
		if (p->got == p->need) {
			p->state = 0;
			return 1;
		}
		p->state = 2;
		return 0;
	default:
		p->data[p->got++] = *c;
		if (p->got == p->need) {
			p->state = 0;
			return 1;
		}
		return 0;
	}
}

static int
bt_uart_tx(const uint8_t *buf, unsigned n)
{
	lck_mtx_lock(&bt_tx_mtx);
	int e = sweet_btuart_write_k(buf, n);
	lck_mtx_unlock(&bt_tx_mtx);
	return e;
}

static void
bt_ibs_handle_clean(uint8_t c, bool bridge)
{
	if (bridge) {
		unsigned k = c == IBS_WAKE_IND ? 0u : c == IBS_SLEEP_IND ? 1u : 2u;
		if (bt.ibs_dropped[0] + bt.ibs_dropped[1] + bt.ibs_dropped[2] == 0) {
			BT_SAY("IBS byte 0x%02x kept from host\n", c);
		}
		bt.ibs_dropped[k]++;
	}
	if (c == IBS_WAKE_IND) {
		uint8_t a = IBS_WAKE_ACK;
		(void)bt_uart_tx(&a, 1);
		lck_mtx_lock(&bt_mtx);
		bt.n_wake_ack++;
		bt.peer_asleep = false;
		wakeup(&bt.wake_chan);
		lck_mtx_unlock(&bt_mtx);
	} else if (c == IBS_SLEEP_IND) {
		lck_mtx_lock(&bt_mtx);
		bt.peer_asleep = true;
		lck_mtx_unlock(&bt_mtx);
	} else if (c == IBS_WAKE_ACK) {
		lck_mtx_lock(&bt_mtx);
		bt.peer_asleep = false;
		wakeup(&bt.wake_chan);
		lck_mtx_unlock(&bt_mtx);
	}
}

/* Wait for one packet during single-threaded bring-up (timeout ms; 0 = non-blocking poll). */
static int
bt_bringup_recv(uint8_t *ptype, uint8_t *out, uint16_t *olen, unsigned ms)
{
	uint64_t end = bt_now_ms() + ms;
	for (;;) {
		while (bt.rpos < bt.rlen) {
			uint8_t c = bt.rbuf[bt.rpos++];
			int r = bt_h4_feed(&bt.rx, &c);
			if (r == 1) {
				*ptype = bt.rx.type;
				*olen = bt.rx.got;
				memcpy(out, bt.rx.data, bt.rx.got);
				bt.n_rx++;
				return 1;
			}
			if (r == 2) {
				bt_ibs_handle_clean(c, false);
			} else if (r == 3) {
				bt.n_junk++;
			}
		}
		uint64_t now = bt_now_ms();
		if (ms && now >= end) {
			return 0;
		}
		unsigned left = ms ? (unsigned)(end - now) : 0u;
		unsigned got = 0;
		int e = sweet_btuart_read_k(bt.rbuf, sizeof(bt.rbuf), &got, left, ms == 0);
		if (e == EAGAIN) {
			return 0;
		}
		if (e != 0) {
			return -1;
		}
		bt.rpos = 0;
		bt.rlen = got;
	}
}

static int
bt_bringup_send(uint8_t type, const uint8_t *data, unsigned n)
{
	if (n > H4_MAX) {
		return -1;
	}
	uint8_t pkt[1 + H4_MAX];
	pkt[0] = type;
	memcpy(pkt + 1, data, n);
	bt.n_tx++;
	return bt_uart_tx(pkt, n + 1u);
}

static int
bt_bringup_send_cmd(uint16_t op, const uint8_t *p, uint8_t plen)
{
	uint8_t b[3 + 255];
	b[0] = (uint8_t)op;
	b[1] = (uint8_t)(op >> 8);
	b[2] = plen;
	if (plen) {
		memcpy(b + 3, p, plen);
	}
	return bt_bringup_send(H4_CMD, b, 3u + plen);
}

static void
bt_bringup_drain(unsigned ms)
{
	uint64_t end = bt_now_ms() + ms;
	uint8_t pt;
	uint16_t pl;
	uint8_t tmp[H4_MAX];
	while (bt_now_ms() < end) {
		uint64_t now = bt_now_ms();
		(void)bt_bringup_recv(&pt, tmp, &pl, (unsigned)(end - now));
	}
}

static int
bt_bringup_cmd_ev(uint16_t op, const uint8_t *p, uint8_t plen, uint8_t want_ev,
    uint8_t *rsp, size_t *rlen, unsigned ms)
{
	if (op && bt_bringup_send_cmd(op, p, plen) != 0) {
		return -2;
	}
	uint64_t end = bt_now_ms() + ms;
	uint8_t buf[H4_MAX];
	for (;;) {
		uint64_t now = bt_now_ms();
		if (now >= end) {
			return -1;
		}
		uint8_t type = 0;
		uint16_t len = 0;
		int r = bt_bringup_recv(&type, buf, &len, (unsigned)(end - now));
		if (r < 0) {
			return -1;
		}
		if (r == 0 || type != H4_EVT || len < 2) {
			continue;
		}
		const uint8_t *pl = buf + 2;
		size_t pl_len = (size_t)len - 2u;
		if (op && buf[0] == EV_CMD_COMPLETE && pl_len >= 4 && le16(pl + 1) == op) {
			if (want_ev == EV_CMD_COMPLETE || pl[3] != 0) {
				if (rsp && rlen) {
					size_t cp = MIN(pl_len - 3u, *rlen);
					memcpy(rsp, pl + 3u, cp);
					*rlen = cp;
				}
				return pl[3];
			}
			continue;
		}
		if (op && buf[0] == EV_CMD_STATUS && pl_len >= 4 && le16(pl + 2) == op) {
			if (pl[0] != 0) {
				return pl[0];
			}
			if (want_ev == EV_CMD_STATUS) {
				return 0;
			}
			continue;
		}
		if (buf[0] == want_ev && want_ev != EV_CMD_COMPLETE) {
			if (rsp && rlen) {
				size_t cp = MIN(pl_len, *rlen);
				memcpy(rsp, pl, cp);
				*rlen = cp;
			}
			return 0;
		}
	}
}

/* ---- QCA TLV + firmware download ---- */

static unsigned
qca_rom_ver(uint32_t soc_id, uint16_t rom_ver)
{
	uint32_t soc_ver = (soc_id << 16) | rom_ver;
	return ((soc_ver & 0x00000f00u) >> 4) | (soc_ver & 0x0000000fu);
}

static const uint32_t qca_bauds[] = {
	115200, 57600, 38400, 19200, 9600, 230400, 250000, 460800, 500000, 720000, 921600,
	1000000, 1250000, 2000000, 3000000, 4000000, 1600000, 3200000, 3500000,
};

static int
qca_baud_index(uint32_t baud)
{
	for (unsigned i = 0; i < sizeof(qca_bauds) / sizeof(qca_bauds[0]); i++) {
		if (qca_bauds[i] == baud) {
			return (int)i;
		}
	}
	return -1;
}

static int
tlv_parse(const uint8_t *buf, size_t n, struct bt_tlv_info *ti)
{
	memset(ti, 0, sizeof(*ti));
	ti->type = -1;
	ti->hci_tag_len = -1;
	if (n < 4) {
		return -1;
	}
	uint32_t tl = le32(buf);
	ti->length = tl >> 8;
	if ((size_t)ti->length + 4u > n) {
		return -1;
	}
	switch (tl & 0xffu) {
	case TLV_TYPE_PATCH:
		if (ti->length < 24u) {
			return -1;
		}
		ti->type = TLV_TYPE_PATCH;
		ti->total_size = le32(buf + 4);
		ti->data_length = le32(buf + 8);
		ti->dnld_mode = buf[14];
		ti->product_id = le16(buf + 16);
		ti->rom_build = le16(buf + 18);
		ti->patch_version = le16(buf + 20);
		ti->entry = le32(buf + 24);
		return 0;
	case TLV_TYPE_NVM:
	case 4: {
		ti->type = TLV_TYPE_NVM;
		ti->nvm_off = 4;
		ti->nvm_len = ti->length;
		if ((tl & 0xffu) == 4) {
			if (ti->length < 4 || (le32(buf + 4) & 0xffu) != TLV_TYPE_NVM) {
				return -1;
			}
			ti->nvm_off = 8;
			ti->nvm_len = le32(buf + 4) >> 8;
			if (ti->nvm_len + 4u > ti->length) {
				return -1;
			}
		}
		const uint8_t *d = buf + ti->nvm_off;
		uint32_t idx = 0;
		while (idx < ti->nvm_len) {
			if (idx + 12u > ti->nvm_len) {
				return -1;
			}
			uint16_t id = le16(d + idx), len = le16(d + idx + 2);
			if (id == 0xffffu) {
				break;
			}
			if (idx + 12u + len > ti->nvm_len) {
				return -1;
			}
			if (id == TLV_TAG_HCI) {
				ti->hci_tag_len = len;
			}
			ti->ntags++;
			idx += 12u + len;
		}
		return 0;
	}
	default:
		return -1;
	}
}

static void
tlv_nvm_edit(uint8_t *buf, size_t n, int baud_idx, int baud_pos, bool ibs)
{
	struct bt_tlv_info ti;
	if (tlv_parse(buf, n, &ti) != 0 || ti.type != TLV_TYPE_NVM) {
		return;
	}
	uint8_t *d = buf + ti.nvm_off;
	uint32_t idx = 0;
	while (idx < ti.nvm_len) {
		uint16_t id = le16(d + idx), len = le16(d + idx + 2);
		if (id == 0xffffu) {
			break;
		}
		uint8_t *data = d + idx + 12;
		if (id == TLV_TAG_HCI) {
			if (len >= 1) {
				data[0] = ibs ? (uint8_t)(data[0] | 0x80u) : (uint8_t)(data[0] & 0x7fu);
			}
			if (baud_idx >= 0 && baud_pos >= 0 && len > (uint16_t)baud_pos) {
				data[baud_pos] = (uint8_t)baud_idx;
			}
		} else if (id == TLV_TAG_DEEP_SLEEP) {
			if (len >= 1) {
				data[0] = ibs ? (uint8_t)(data[0] | 0x01u) : (uint8_t)(data[0] & 0xfeu);
			}
		}
		idx += 12u + len;
	}
}

static int
qca_pulse(uint32_t baud, uint8_t byte, unsigned settle_ms)
{
	if (sweet_btuart_set_baud_k(baud) != 0) {
		return -1;
	}
	sweet_btuart_set_flow_k(false);
	if (sweet_btuart_write_k(&byte, 1) != 0) {
		sweet_btuart_set_flow_k(true);
		return -1;
	}
	if (sweet_btuart_drain_k(100) != 0) {
		BT_SAY("pulse %#x at %u Bd not drained in 100 ms\n", byte, baud);
	}
	sweet_btuart_set_flow_k(true);
	bt_sleep_ms(settle_ms);
	return 0;
}

static int
qca_power_pulses(void)
{
	int sw0 = sweet_btuart_sw_ctrl_k();
	if (qca_pulse(2400u, 0xC0u, 10u) != 0 || qca_pulse(115200u, 0xFCu, 100u) != 0) {
		return -1;
	}
	sweet_btuart_flush_k();
	bt.rpos = bt.rlen = 0;
	memset(&bt.rx, 0, sizeof(bt.rx));
	BT_SAY("SW_CTRL (TLMM 73) %d before pulses, %d after\n", sw0, sweet_btuart_sw_ctrl_k());
	return 0;
}

static int
qca_read_version(struct bt_qca_ver *v, unsigned ms)
{
	uint8_t cmd = EDL_VER_REQ;
	memset(v, 0, sizeof(*v));
	if (bt_bringup_send_cmd(EDL_OP, &cmd, 1) != 0) {
		return -2;
	}
	uint64_t end = bt_now_ms() + ms;
	uint8_t buf[H4_MAX];
	while (bt_now_ms() < end) {
		uint64_t now = bt_now_ms();
		uint8_t type = 0;
		uint16_t len = 0;
		if (bt_bringup_recv(&type, buf, &len, (unsigned)(end - now)) <= 0 || type != H4_EVT || len < 2) {
			continue;
		}
		const uint8_t *pl = buf + 2, *ver = NULL;
		size_t plen = (size_t)len - 2u;
		if (buf[0] == EV_VENDOR && plen >= 14 && pl[0] == 0x00 &&
		    (pl[1] == EDL_APP_VER_RES || pl[1] == EDL_VER_REQ)) {
			ver = pl + 2;
		} else if (buf[0] == EV_CMD_COMPLETE && plen >= 4 && le16(pl + 1) == EDL_OP) {
			const uint8_t *rp = pl + 3;
			size_t rn = plen - 3u;
			if (rp[0] != 0) {
				return rp[0];
			}
			if (rn >= 15 && rp[1] == EDL_VER_REQ) {
				ver = rp + 3;
				v->cc_style = true;
			} else {
				continue;
			}
		} else {
			continue;
		}
		v->product_id = le32(ver);
		v->patch_ver = le16(ver + 4);
		v->rom_ver = le16(ver + 6);
		v->soc_id = le32(ver + 8);
		return (v->soc_id && v->rom_ver) ? 0 : -3;
	}
	return -1;
}

static int
qca_set_speed(uint32_t baud)
{
	int idx = qca_baud_index(baud);
	if (idx < 0 || idx > 17) {
		return -1;
	}
	uint8_t cmd[4] = { 0x48, 0xFC, 0x01, (uint8_t)idx };
	sweet_btuart_set_flow_k(false);
	if (bt_bringup_send(H4_CMD, cmd, sizeof(cmd)) != 0) {
		sweet_btuart_set_flow_k(true);
		return -1;
	}
	(void)sweet_btuart_drain_k(100);
	bt_sleep_ms(10);
	int r = sweet_btuart_set_baud_k(baud);
	sweet_btuart_set_flow_k(true);
	bt_bringup_drain(50);
	return r;
}

static int
qca_seg_ack(const struct bt_qca_ver *v, unsigned ms)
{
	uint64_t end = bt_now_ms() + ms;
	uint8_t buf[H4_MAX];
	while (bt_now_ms() < end) {
		uint64_t now = bt_now_ms();
		uint8_t type = 0;
		uint16_t len = 0;
		if (bt_bringup_recv(&type, buf, &len, (unsigned)(end - now)) <= 0 || type != H4_EVT || len < 2) {
			continue;
		}
		const uint8_t *pl = buf + 2;
		size_t plen = (size_t)len - 2u;
		if (!v->cc_style && buf[0] == EV_VENDOR && plen >= 3 && pl[0] == 0x00 && pl[1] == EDL_TLV_RES) {
			return pl[2];
		}
		if (buf[0] == EV_CMD_COMPLETE && plen >= 4 && le16(pl + 1) == EDL_OP) {
			if (pl[3] != 0) {
				return pl[3];
			}
			if (v->cc_style && plen >= 5 && pl[4] == EDL_TLV_REQ) {
				return 0;
			}
			continue;
		}
		if (buf[0] == EV_CMD_STATUS && plen >= 4 && le16(pl + 2) == EDL_OP && pl[0] != 0) {
			return pl[0];
		}
	}
	return -1;
}

static int
qca_download(const char *path, const struct bt_qca_ver *v, int baud_idx)
{
	size_t n = 0;
	uint8_t *buf = bt_read_file(path, &n, 8u << 20);
	if (!buf) {
		BT_SAY("missing %s\n", path);
		return -1;
	}
	struct bt_tlv_info ti;
	if (tlv_parse(buf, n, &ti) != 0) {
		BT_SAY("bad TLV header in %s\n", path);
		kfree_data(buf, n);
		return -1;
	}
	int mode = 0;
	if (ti.type == TLV_TYPE_PATCH) {
		mode = ti.dnld_mode;
		BT_SAY("%s: rampatch %zu B, mode %u, rom_build %#x, patch %#x\n",
		    path, n, mode, ti.rom_build, ti.patch_version);
	} else {
		int pos = v->cc_style ? 1 : 2;
		tlv_nvm_edit(buf, n, baud_idx, pos, false);
		BT_SAY("%s: NVM %zu B, %d tags (baud_idx %d, pos %d, IBS off)\n",
		    path, n, ti.ntags, baud_idx, pos);
	}
	bool skip = (mode == TLV_SKIP_VSE || mode == TLV_SKIP_VSE_CC);
	int rc = 0;
	unsigned segs = 0;
	uint64_t t0 = bt_now_ms();
	uint8_t tmp[H4_MAX];
	for (size_t off = 0; off < n;) {
		size_t len = MIN(n - off, (size_t)TLV_SEG_MAX);
		bool last = (off + len == n) || (len < TLV_SEG_MAX);
		bool want_ack = !skip || last;
		uint8_t cmd[3 + 2 + TLV_SEG_MAX];
		cmd[0] = (uint8_t)EDL_OP;
		cmd[1] = (uint8_t)(EDL_OP >> 8);
		cmd[2] = (uint8_t)(len + 2u);
		cmd[3] = EDL_TLV_REQ;
		cmd[4] = (uint8_t)len;
		memcpy(cmd + 5, buf + off, len);
		if (bt_bringup_send(H4_CMD, cmd, (unsigned)(5u + len)) != 0) {
			BT_SAY("%s seg %u TX failed\n", path, segs + 1);
			rc = -1;
			break;
		}
		segs++;
		if (want_ack) {
			int r = qca_seg_ack(v, 3000u);
			if (r != 0) {
				BT_SAY("%s seg %u ack err %d\n", path, segs, r);
				rc = -1;
				break;
			}
		} else {
			uint8_t pt;
			uint16_t pl;
			while (bt_bringup_recv(&pt, tmp, &pl, 0) > 0) {
			}
		}
		off += len;
	}
	if (!rc) {
		BT_SAY("%s: %u segments in %llu ms\n", path, segs, (unsigned long long)(bt_now_ms() - t0));
	}
	kfree_data(buf, n);
	return rc;
}

static int
bt_bringup(void)
{
	int rails_rc = -1;
	for (unsigned t = 0; t < 180; t++) {
		if (bt_vfs_exists(BT_OFF_FLAG)) {
			return -20;
		}
		rails_rc = bt_rails_on(t > 0);
		if (rails_rc == 0) {
			break;
		}
		if (t == 0) {
			BT_SAY("RPMh quarantined/busy (%d); retrying up to 90 s for sweetctl recover\n", rails_rc);
		}
		bt_sleep_ms(500);
	}
	if (rails_rc != 0) {
		BT_SAY("rails timed out (%d)\n", rails_rc);
		return -1;
	}
	if (sweet_btuart_open_k() != 0) {
		BT_SAY("SE5 UART open failed\n");
		return -2;
	}

	int r = -1;
	for (int attempt = 0; attempt < 3 && r != 0; attempt++) {
		if (attempt == 2) {
			uint32_t cur_os = sweet_btuart_os_k();
			uint32_t alt_os = (cur_os == 16u) ? 32u : 16u;
			BT_SAY("trying UART oversampling %u instead of %u\n", alt_os, cur_os);
			if (sweet_btuart_set_os_k(alt_os) != 0) {
				break;
			}
		}
		if (qca_power_pulses() != 0) {
			return -3;
		}
		r = qca_read_version(&bt.ver, 3000u);
		if (r != 0) {
			BT_SAY("attempt %d: no EDL version answer (%d)\n", attempt + 1, r);
		}
	}
	if (r != 0) {
		BT_SAY("EDL version failed\n");
		return -4;
	}
	BT_SAY("QCA SoC %#x ROM %#x patch %#x product %#x (os %u)\n",
	    bt.ver.soc_id, bt.ver.rom_ver, bt.ver.patch_ver, bt.ver.product_id, sweet_btuart_os_k());

	int bidx = qca_baud_index(BT_BAUD);
	if (bidx < 0 || qca_set_speed(BT_BAUD) != 0) {
		BT_SAY("baud switch to %u failed\n", BT_BAUD);
		return -5;
	}
	struct bt_qca_ver v2;
	if (qca_read_version(&v2, 2000u) != 0) {
		BT_SAY("no EDL answer after switching to %u Bd\n", BT_BAUD);
		return -6;
	}

	char fw[128], nvm[128];
	unsigned rv = qca_rom_ver(bt.ver.soc_id, bt.ver.rom_ver);
	snprintf(fw, sizeof(fw), "%s/crbtfw%02x.tlv", BT_FW_DIR, rv);
	snprintf(nvm, sizeof(nvm), "%s/crnv%02x%s.bin", BT_FW_DIR, rv,
	    bt.ver.soc_id == QCA_WCN3991_SOC_ID ? "u" : "");
	if (qca_download(fw, &bt.ver, bidx) != 0) {
		return -7;
	}
	bt_sleep_ms(10);
	if (qca_download(nvm, &bt.ver, bidx) != 0) {
		return -8;
	}

	bt.ibs_on = true;
	if (bt_bringup_cmd_ev(0x0c03u, NULL, 0, EV_CMD_COMPLETE, NULL, NULL, 5000u) != 0) {
		BT_SAY("HCI_Reset failed\n");
		return -9;
	}
	uint8_t rsp[16];
	size_t rn = sizeof(rsp);
	if (bt_bringup_cmd_ev(0x1001u, NULL, 0, EV_CMD_COMPLETE, rsp, &rn, 2000u) != 0 || rn < 9) {
		BT_SAY("Read_Local_Version failed\n");
		return -10;
	}
	unsigned manu = (unsigned)(rsp[5] | ((unsigned)rsp[6] << 8));
	rn = sizeof(rsp);
	if (bt_bringup_cmd_ev(0x1009u, NULL, 0, EV_CMD_COMPLETE, rsp, &rn, 2000u) == 0 && rn >= 7) {
		for (int i = 0; i < 6; i++) {
			bt.bdaddr[i] = rsp[6 - i];
		}
	}
	BT_SAY("UP: manufacturer %u, %u Bd, BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x\n",
	    manu, sweet_btuart_baud_k(),
	    bt.bdaddr[0], bt.bdaddr[1], bt.bdaddr[2], bt.bdaddr[3], bt.bdaddr[4], bt.bdaddr[5]);
	return 0;
}

/* ---- H4/VSC/IBS bridge ---- */

static bool
le_disallowed_ok(uint16_t op)
{
	return op == 0x2006u || op == 0x2007u || op == 0x200au || op == 0x200bu || op == 0x200cu;
}

static bool
qca_reserved(uint16_t op)
{
	return op == 0xfc00u || op == 0xfc0bu || op == 0xfc48u;
}

static void
bt_local_cc(uint16_t op, uint8_t status)
{
	uint8_t e[7] = { H4_EVT, EV_CMD_COMPLETE, 4, 1, (uint8_t)op, (uint8_t)(op >> 8), status };
	sweet_btbridge_to_host(e, sizeof(e));
}

static void
bt_local_cs(uint16_t op, uint8_t status)
{
	uint8_t e[7] = { H4_EVT, EV_CMD_STATUS, 4, status, 1, (uint8_t)op, (uint8_t)(op >> 8) };
	sweet_btbridge_to_host(e, sizeof(e));
}

static bool
bt_is_sco_cmd(uint16_t op)
{
	return op == OP_ADD_SCO_CONN || op == OP_SETUP_SYNC_CONN || op == OP_ACCEPT_SYNC_CONN ||
	    op == OP_ENH_SETUP_SYNC_CONN || op == OP_ENH_ACCEPT_SYNC_CONN;
}

/* 1480 (TEL-06b): fill the 57-byte Enhanced SCO body (after Handle or BD_ADDR) with HCI Data_Path=0x00 */
static void
bt_fill_enh_sco_body(uint8_t *dst, const uint8_t *txrx_bw, uint16_t max_lat, uint16_t voice_setting,
    uint8_t retx, uint16_t pkt_type)
{
	bool transp = (voice_setting & 0x0003u) == 0x0003u;
	uint8_t air_fmt = transp ? 0x03u : 0x02u;       /* 0x03 Transparent (mSBC), 0x02 CVSD */
	uint8_t host_fmt = transp ? 0x03u : 0x04u;      /* 0x03 Transparent, 0x04 Linear PCM */
	uint32_t host_bw = transp ? 8000u : 16000u;     /* 8000 B/s mSBC, 16000 B/s 8kHz 16-bit PCM */
	uint16_t host_bits = transp ? 8u : 16u;
	uint8_t pcm_fmt = transp ? 0x00u : 0x02u;       /* 0x02 2's complement for Linear PCM */

	memset(dst, 0, 57);
	memcpy(dst + 0, txrx_bw, 8);                    /* Transmit_Bandwidth (4B) + Receive_Bandwidth (4B) */
	dst[8] = air_fmt;                               /* Transmit_Coding_Format (5B) */
	dst[13] = air_fmt;                              /* Receive_Coding_Format (5B) */
	dst[18] = 60u; dst[19] = 0u;                    /* Transmit_Codec_Frame_Size = 60 */
	dst[20] = 60u; dst[21] = 0u;                    /* Receive_Codec_Frame_Size = 60 */
	dst[22] = (uint8_t)host_bw; dst[23] = (uint8_t)(host_bw >> 8);
	dst[24] = (uint8_t)(host_bw >> 16); dst[25] = (uint8_t)(host_bw >> 24);  /* Input_Bandwidth */
	dst[26] = (uint8_t)host_bw; dst[27] = (uint8_t)(host_bw >> 8);
	dst[28] = (uint8_t)(host_bw >> 16); dst[29] = (uint8_t)(host_bw >> 24);  /* Output_Bandwidth */
	dst[30] = host_fmt;                             /* Input_Coding_Format (5B) */
	dst[35] = host_fmt;                             /* Output_Coding_Format (5B) */
	dst[40] = (uint8_t)host_bits; dst[41] = 0u;     /* Input_Coded_Data_Size */
	dst[42] = (uint8_t)host_bits; dst[43] = 0u;     /* Output_Coded_Data_Size */
	dst[44] = pcm_fmt;                              /* Input_PCM_Data_Format */
	dst[45] = pcm_fmt;                              /* Output_PCM_Data_Format */
	dst[46] = 0x00u;                                /* Input_PCM_Sample_Payload_MSB_Position */
	dst[47] = 0x00u;                                /* Output_PCM_Sample_Payload_MSB_Position */
	dst[48] = 0x00u;                                /* Input_Data_Path = 0x00 (HCI) */
	dst[49] = 0x00u;                                /* Output_Data_Path = 0x00 (HCI) */
	dst[50] = 0x00u;                                /* Input_Transport_Unit_Size (0 for HCI) */
	dst[51] = 0x00u;                                /* Output_Transport_Unit_Size (0 for HCI) */
	dst[52] = (uint8_t)max_lat; dst[53] = (uint8_t)(max_lat >> 8);
	dst[54] = (uint8_t)pkt_type; dst[55] = (uint8_t)(pkt_type >> 8);
	dst[56] = retx;
}

static void
bt_trigger_recover_locked(const char *why)
{
	if (!bt.bridge_active || bt.recovering) {
		return;
	}
	if (bt_sco_hci && strcmp(why, "sysctl") != 0 &&
	    (bt.sco_handle != 0 || (bt.sco_last_ms != 0 && bt_now_ms() - bt.sco_last_ms < 15000ULL))) {
		bt_sco_hci = 0;
		bt.sco_trip_cnt++;
		BT_SAY("SCO over HCI triggered %s; auto-disabling kern.sweet_bt_sco -> safe refusal 0x1a (trip #%u)\n",
		    why, bt.sco_trip_cnt);
	}
	bt.recovering = true;
	bt.recover_req++;
	BT_SAY("recovery requested (%s, req #%u)\n", why, bt.recover_req);
	lck_mtx_unlock(&bt_mtx);
	sweet_btuart_close_k();
	lck_mtx_lock(&bt_mtx);
	wakeup(&bt.wd_chan);
}

static void
bt_fake_cc(uint16_t op, bool has_sub, uint8_t sub)
{
	uint8_t e[16];
	memset(e, 0, sizeof(e));
	e[0] = H4_EVT;
	e[1] = EV_CMD_COMPLETE;
	e[2] = 4;
	e[3] = 1;
	e[4] = (uint8_t)op;
	e[5] = (uint8_t)(op >> 8);
	e[6] = 0x00;
	unsigned n = 7;
	if (bt_compat_mode) {
		e[2] = 13;
		e[7] = has_sub ? sub : 0;
		n = 16;
	}
	sweet_btbridge_to_host(e, n);
	bt.fake_cnt++;
}

static void
bt_hci_send_bridge(uint8_t type, const uint8_t *data, unsigned len)
{
	if (len > H4_MAX) {
		return;
	}
	lck_mtx_lock(&bt_mtx);
	if (bt.ibs_on && bt.peer_asleep) {
		uint8_t w = IBS_WAKE_IND;
		uint64_t end = bt_now_ms() + 100u;
		while (bt.peer_asleep && bt_now_ms() < end) {
			bt.n_wake_tx++;
			lck_mtx_unlock(&bt_mtx);
			(void)bt_uart_tx(&w, 1);
			lck_mtx_lock(&bt_mtx);
			if (!bt.peer_asleep) {
				break;
			}
			uint64_t dl;
			clock_interval_to_deadline(10u, NSEC_PER_MSEC, &dl);
			(void)assert_wait_deadline(&bt.wake_chan, THREAD_UNINT, dl);
			lck_mtx_unlock(&bt_mtx);
			(void)thread_block(THREAD_CONTINUE_NULL);
			lck_mtx_lock(&bt_mtx);
		}
		if (bt.peer_asleep) {
			bt.peer_asleep = false;
		}
	}
	bt.n_tx++;
	lck_mtx_unlock(&bt_mtx);

	uint8_t pkt[1 + H4_MAX];
	pkt[0] = type;
	memcpy(pkt + 1, data, len);
	(void)bt_uart_tx(pkt, len + 1u);
}

/*
 * NET-04: Program WCN3998's LE Random Address via HCI_LE_Set_Random_Address (0x2005)
 * synchronously before returning to bluetoothd, swallowing the internal CC so host
 * command/event sequencing stays 1:1. Without 0x2005, WCN3998 rejects LE_Set_Scan_Enable
 * (0x200c) with 0x12 (Invalid HCI Command Parameters) whenever Own_Address_Type is Random (1/3).
 */
static void
bt_sync_set_le_rand_addr(const uint8_t addr[6])
{
	uint8_t cmd[9];
	cmd[0] = 0x05u;
	cmd[1] = 0x20u;
	cmd[2] = 0x06u;
	memcpy(cmd + 3, addr, 6);

	lck_mtx_lock(&bt_mtx);
	bt.internal_rand_pending = true;
	bt.internal_rand_st = 0xffu;
	lck_mtx_unlock(&bt_mtx);

	bt_hci_send_bridge(H4_CMD, cmd, sizeof(cmd));

	lck_mtx_lock(&bt_mtx);
	uint64_t end = bt_now_ms() + 300u;
	while (bt.internal_rand_pending && !bt.recovering) {
		uint64_t now = bt_now_ms();
		if (now >= end) {
			bt.internal_rand_pending = false;
			break;
		}
		uint64_t dl;
		clock_interval_to_deadline((uint32_t)(end - now), NSEC_PER_MSEC, &dl);
		(void)assert_wait_deadline(&bt.rand_chan, THREAD_UNINT, dl);
		lck_mtx_unlock(&bt_mtx);
		(void)thread_block(THREAD_CONTINUE_NULL);
		lck_mtx_lock(&bt_mtx);
	}
	uint8_t st = bt.internal_rand_st;
	if (st == 0x00u) {
		bt.le_rand_addr_set = true;
	}
	lck_mtx_unlock(&bt_mtx);
	if (bt_trace || st != 0x00u) {
		BT_SAY("internal LE_Set_Random_Address %02x:%02x:%02x:%02x:%02x:%02x -> status %#02x\n",
		    addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], st);
	}
}


/* 1480 (TEL-06b): TX PCM ring helpers (caller holds bt_mtx) */
static void
bt_sco_tx_push_locked(const uint8_t *pcm, unsigned len)
{
	len &= ~1u; /* keep 16-bit PCM sample alignment */
	if (len == 0 || bt.sco_handle == 0) {
		return;
	}
	if (len > SCO_TX_MAX_BUF) {
		pcm += (len - SCO_TX_MAX_BUF);
		len = SCO_TX_MAX_BUF;
	}
	unsigned used = bt.sco_tx_head - bt.sco_tx_tail;
	if (used + len > SCO_TX_MAX_BUF) {
		unsigned drop = ((used + len - SCO_TX_MAX_BUF) + 1u) & ~1u;
		if (drop > used) {
			drop = used;
		}
		bt.sco_tx_tail += drop;
		bt.sco_tx_overflow++;
	}
	for (unsigned i = 0; i < len; i++) {
		bt.sco_tx_pcm[(bt.sco_tx_head++) & (SCO_TX_RING - 1u)] = pcm[i];
	}
}

static bool
bt_sco_tx_pop_locked(uint8_t *dst, unsigned need)
{
	unsigned avail = bt.sco_tx_head - bt.sco_tx_tail;
	unsigned take = avail < need ? avail : need;
	for (unsigned i = 0; i < take; i++) {
		dst[i] = bt.sco_tx_pcm[(bt.sco_tx_tail++) & (SCO_TX_RING - 1u)];
	}
	if (take < need) {
		memset(dst + take, 0, need - take);
		bt.sco_tx_underflow++;
		return false;
	}
	return true;
}

/*
 * Transmit one H4_SCO packet to WCN3998 from bt_rx_loop (clocked 1:1 by incoming H4_SCO RX).
 * Never sleeps on bt.wake_chan because bt_rx_loop just received a packet so WCN3998 is awake.
 */
static void
bt_sco_send_from_rx(const uint8_t *sco_data, unsigned len)
{
	if (len > H4_MAX) {
		return;
	}
	uint8_t pkt[1 + H4_MAX];
	pkt[0] = H4_SCO;
	memcpy(pkt + 1, sco_data, len);
	lck_mtx_lock(&bt_mtx);
	bt.peer_asleep = false;
	bt.n_tx++;
	uint64_t n = ++bt.sco_tx_pkts;
	lck_mtx_unlock(&bt_mtx);
	if (n <= 4) {
		BT_SAY("SCO TX #%llu handle %#04x len %u (RX-clocked)\n", (unsigned long long)n,
		    len >= 2 ? (unsigned)(le16(sco_data) & 0x0fffu) : 0u, len);
	}
	(void)bt_uart_tx(pkt, len + 1u);
}

static void
bt_sco_handle_rx_msbc(const uint8_t *data, unsigned len)
{
	if (len < 3) {
		return;
	}
	uint16_t hdr = le16(data);
	uint16_t handle = hdr & 0x0fffu;
	uint8_t psf = (uint8_t)((hdr >> 12) & 0x03u);
	unsigned plen = data[2];
	if (3u + plen > len) {
		plen = len - 3u;
	}

	/* 1. Decode incoming 60B H2+mSBC -> 240B 16 kHz Linear PCM for bluetoothd */
	bool sent_rx = false;
	if (psf == 0 && plen > 0) {
		if (bt.sco_rx_acc_len + plen > sizeof(bt.sco_rx_acc)) {
			bt.sco_rx_acc_len = 0;
		}
		memcpy(bt.sco_rx_acc + bt.sco_rx_acc_len, data + 3, plen);
		bt.sco_rx_acc_len += plen;

		while (bt.sco_rx_acc_len >= MSBC_H2_LEN) {
			unsigned off = 0;
			bool found = false;
			for (unsigned i = 0; i + MSBC_H2_LEN <= bt.sco_rx_acc_len; i++) {
				uint8_t b1 = bt.sco_rx_acc[i + 1];
				if (bt.sco_rx_acc[i] == 0x01u &&
				    (b1 == 0x08u || b1 == 0x38u || b1 == 0xc8u || b1 == 0xf8u) &&
				    bt.sco_rx_acc[i + 2] == MSBC_SYNCWORD) {
					off = i;
					found = true;
					break;
				}
			}
			if (!found) {
				/* Keep tail bytes in case H2 header straddles the next packet */
				if (bt.sco_rx_acc_len > 2u) {
					memmove(bt.sco_rx_acc, bt.sco_rx_acc + bt.sco_rx_acc_len - 2u, 2u);
					bt.sco_rx_acc_len = 2u;
				}
				break;
			}
			int16_t pcm[MSBC_SAMPLES];
			bool ok = sweet_msbc_decode_frame(&bt.msbc_dec, bt.sco_rx_acc + off + 2u, pcm);
			unsigned consume = off + MSBC_H2_LEN;
			if (consume < bt.sco_rx_acc_len) {
				memmove(bt.sco_rx_acc, bt.sco_rx_acc + consume, bt.sco_rx_acc_len - consume);
			}
			bt.sco_rx_acc_len -= consume;

			uint8_t host_pkt[1 + 3 + MSBC_SAMPLES * 2u];
			host_pkt[0] = H4_SCO;
			if (ok) {
				host_pkt[1] = (uint8_t)(handle & 0xffu);
				host_pkt[2] = (uint8_t)((handle >> 8) & 0x0fu);
				host_pkt[3] = (uint8_t)(MSBC_SAMPLES * 2u);
				memcpy(host_pkt + 4, pcm, MSBC_SAMPLES * 2u);
				lck_mtx_lock(&bt_mtx);
				bt.sco_rx_decoded++;
				lck_mtx_unlock(&bt_mtx);
			} else {
				uint16_t eh = handle | (2u << 12); /* Packet_Status_Flag = lost/erroneous */
				host_pkt[1] = (uint8_t)(eh & 0xffu);
				host_pkt[2] = (uint8_t)(eh >> 8);
				host_pkt[3] = (uint8_t)(MSBC_SAMPLES * 2u);
				memset(host_pkt + 4, 0, MSBC_SAMPLES * 2u);
				lck_mtx_lock(&bt_mtx);
				bt.sco_rx_bad_crc++;
				lck_mtx_unlock(&bt_mtx);
			}
			sweet_btbridge_to_host(host_pkt, sizeof(host_pkt));
			sent_rx = true;
		}
	} else {
		bt.sco_rx_acc_len = 0;
		lck_mtx_lock(&bt_mtx);
		bt.sco_rx_bad_crc++;
		lck_mtx_unlock(&bt_mtx);
	}
	if (!sent_rx && psf != 0) {
		uint8_t host_pkt[1 + 3 + MSBC_SAMPLES * 2u];
		uint16_t eh = handle | (2u << 12);
		host_pkt[0] = H4_SCO;
		host_pkt[1] = (uint8_t)(eh & 0xffu);
		host_pkt[2] = (uint8_t)(eh >> 8);
		host_pkt[3] = (uint8_t)(MSBC_SAMPLES * 2u);
		memset(host_pkt + 4, 0, MSBC_SAMPLES * 2u);
		sweet_btbridge_to_host(host_pkt, sizeof(host_pkt));
	}

	/* 2. RX-clocked TX: pop 240B PCM -> encode 60B H2+mSBC -> send exact 63B H4_SCO to WCN3998 */
	int16_t tx_pcm[MSBC_SAMPLES];
	lck_mtx_lock(&bt_mtx);
	bool active = (bt.sco_handle != 0 && bt.sco_handle == handle);
	if (active) {
		(void)bt_sco_tx_pop_locked((uint8_t *)tx_pcm, sizeof(tx_pcm));
	}
	lck_mtx_unlock(&bt_mtx);
	if (active) {
		uint8_t tx_sco[3 + MSBC_H2_LEN];
		tx_sco[0] = (uint8_t)(handle & 0xffu);
		tx_sco[1] = (uint8_t)((handle >> 8) & 0x0fu);
		tx_sco[2] = (uint8_t)MSBC_H2_LEN;
		sweet_msbc_encode_h2(&bt.msbc_enc, tx_pcm, tx_sco + 3);
		bt_sco_send_from_rx(tx_sco, sizeof(tx_sco));
	}
}

static void
bt_sco_handle_rx_cvsd(const uint8_t *data, unsigned len)
{
	if (len < 3) {
		return;
	}
	uint16_t handle = le16(data) & 0x0fffu;
	unsigned plen = data[2];
	if (3u + plen > len) {
		plen = len - 3u;
	}
	/* 1. Forward controller's Linear PCM RX packet straight to bluetoothd */
	uint8_t host_pkt[1 + H4_MAX];
	host_pkt[0] = H4_SCO;
	memcpy(host_pkt + 1, data, len);
	sweet_btbridge_to_host(host_pkt, len + 1u);

	/* 2. RX-clocked TX: pop plen bytes of 8 kHz Linear PCM -> send to WCN3998 */
	unsigned chunk = (plen >= 2u && plen <= 240u) ? (plen & ~1u) : 120u;
	uint8_t tx_sco[3 + 240];
	lck_mtx_lock(&bt_mtx);
	bool active = (bt.sco_handle != 0 && bt.sco_handle == handle);
	if (active) {
		(void)bt_sco_tx_pop_locked(tx_sco + 3, chunk);
	}
	lck_mtx_unlock(&bt_mtx);
	if (active) {
		tx_sco[0] = (uint8_t)(handle & 0xffu);
		tx_sco[1] = (uint8_t)((handle >> 8) & 0x0fu);
		tx_sco[2] = (uint8_t)chunk;
		bt_sco_send_from_rx(tx_sco, 3u + chunk);
	}
}

static void
bt_handle_host_pkt(const struct bt_h4 *cp)
{
	if (cp->type == H4_SCO) {
		if (bt_sco_hci) {
			unsigned plen = cp->got > 3 ? (unsigned)(cp->got - 3u) : 0u;
			lck_mtx_lock(&bt_mtx);
			uint64_t n = ++bt.sco_tx_host_pkts;
			if (plen > 0) {
				bt_sco_tx_push_locked(cp->data + 3, plen);
			}
			lck_mtx_unlock(&bt_mtx);
			if (n <= 4) {
				BT_SAY("SCO host TX #%llu handle %#04x pcm %uB (queued)\n", (unsigned long long)n,
				    cp->got >= 2 ? (unsigned)(le16(cp->data) & 0x0fffu) : 0u, plen);
			}
			return;
		}
		if (bt_sco_refuse) {
			lck_mtx_lock(&bt_mtx);
			uint32_t d = ++bt.sco_dropped_tx;
			lck_mtx_unlock(&bt_mtx);
			if (d <= 8) {
				BT_SAY("dropped TX H4_SCO packet #%u (%u bytes)\n", d, cp->got);
			}
			return;
		}
	}
	bt_trace_pkt("TX", cp->type, cp->data, cp->got);
	if (cp->type == H4_CMD) {
		uint16_t op = le16(cp->data);
		bool vendor = (op >> 10) == 0x3fu;
		bool has_sub = cp->got > 3 && cp->data[2] > 0;
		uint8_t sub = has_sub ? cp->data[3] : 0;

		lck_mtx_lock(&bt_mtx);
		bt.last_op = op;
		bt.last_has_sub = has_sub;
		bt.last_sub = sub;
		bt.host_pkts++;
		lck_mtx_unlock(&bt_mtx);

		if (bt_sco_hci && op == OP_SETUP_SYNC_CONN && cp->got >= 20) {
			uint8_t enh[3 + 59];
			uint16_t max_lat = le16(cp->data + 3 + 10);
			uint16_t vs = le16(cp->data + 3 + 12);
			uint8_t retx = cp->data[3 + 14];
			uint16_t pt = le16(cp->data + 3 + 15);
			enh[0] = (uint8_t)OP_ENH_SETUP_SYNC_CONN;
			enh[1] = (uint8_t)(OP_ENH_SETUP_SYNC_CONN >> 8);
			enh[2] = 59u;
			enh[3] = cp->data[3];
			enh[4] = cp->data[4];
			bt_fill_enh_sco_body(enh + 5, cp->data + 5, max_lat, vs, retx, pt);
			lck_mtx_lock(&bt_mtx);
			bt.sco_xlate_orig = OP_SETUP_SYNC_CONN;
			bt.sco_xlate_sent = OP_ENH_SETUP_SYNC_CONN;
			bt.sco_xlate_cnt++;
			bt.sco_last_ms = bt_now_ms();
			bt.cmd_pending_op = OP_ENH_SETUP_SYNC_CONN;
			bt.cmd_pending_ms = bt_now_ms();
			if (bt_jam_sec > 0) {
				wakeup(&bt.wd_chan);
			}
			lck_mtx_unlock(&bt_mtx);
			BT_SAY("SCO 0x0428 -> 0x043d (HCI path=0, vs %#04x, lat %u, pt %#04x)\n", vs, max_lat, pt);
			bt_hci_send_bridge(H4_CMD, enh, sizeof(enh));
			return;
		}
		if (bt_sco_hci && op == OP_ACCEPT_SYNC_CONN && cp->got >= 24) {
			uint8_t enh[3 + 63];
			uint16_t max_lat = le16(cp->data + 3 + 14);
			uint16_t vs = le16(cp->data + 3 + 16);
			uint8_t retx = cp->data[3 + 18];
			uint16_t pt = le16(cp->data + 3 + 19);
			enh[0] = (uint8_t)OP_ENH_ACCEPT_SYNC_CONN;
			enh[1] = (uint8_t)(OP_ENH_ACCEPT_SYNC_CONN >> 8);
			enh[2] = 63u;
			memcpy(enh + 3, cp->data + 3, 6); /* BD_ADDR */
			bt_fill_enh_sco_body(enh + 9, cp->data + 9, max_lat, vs, retx, pt);
			lck_mtx_lock(&bt_mtx);
			bt.sco_xlate_orig = OP_ACCEPT_SYNC_CONN;
			bt.sco_xlate_sent = OP_ENH_ACCEPT_SYNC_CONN;
			bt.sco_xlate_cnt++;
			bt.sco_last_ms = bt_now_ms();
			bt.cmd_pending_op = OP_ENH_ACCEPT_SYNC_CONN;
			bt.cmd_pending_ms = bt_now_ms();
			if (bt_jam_sec > 0) {
				wakeup(&bt.wd_chan);
			}
			lck_mtx_unlock(&bt_mtx);
			BT_SAY("SCO 0x0429 -> 0x043e (HCI path=0, vs %#04x, lat %u, pt %#04x)\n", vs, max_lat, pt);
			bt_hci_send_bridge(H4_CMD, enh, sizeof(enh));
			return;
		}
		if (bt_sco_hci && (op == OP_ENH_SETUP_SYNC_CONN || op == OP_ENH_ACCEPT_SYNC_CONN)) {
			/* Ensure Data_Path=0x00 (HCI) even if host sends 0x043d/0x043e directly */
			uint8_t enh[H4_MAX];
			unsigned n = cp->got <= sizeof(enh) ? cp->got : (unsigned)sizeof(enh);
			memcpy(enh, cp->data, n);
			unsigned dp_off = (op == OP_ENH_SETUP_SYNC_CONN) ? (3u + 2u + 48u) : (3u + 6u + 48u);
			if (dp_off + 2u <= n) {
				enh[dp_off] = 0x00u;
				enh[dp_off + 1u] = 0x00u;
			}
			lck_mtx_lock(&bt_mtx);
			bt.sco_last_ms = bt_now_ms();
			bt.cmd_pending_op = op;
			bt.cmd_pending_ms = bt_now_ms();
			if (bt_jam_sec > 0) {
				wakeup(&bt.wd_chan);
			}
			lck_mtx_unlock(&bt_mtx);
			bt_hci_send_bridge(H4_CMD, enh, n);
			return;
		}
		if (!bt_sco_hci && bt_sco_refuse && bt_is_sco_cmd(op)) {
			char hex[196];
			unsigned plen = cp->got > 3 ? (unsigned)(cp->got - 3u) : 0u;
			unsigned show = plen > 60u ? 60u : plen;
			int ho = 0;
			for (unsigned i = 0; i < show && ho + 3 < (int)sizeof(hex); i++) {
				ho += snprintf(hex + ho, sizeof(hex) - (size_t)ho, "%s%02x", i ? " " : "", cp->data[3 + i]);
			}
			hex[ho] = '\0';
			lck_mtx_lock(&bt_mtx);
			bt.sco_refused_cmd++;
			lck_mtx_unlock(&bt_mtx);
			BT_SAY("SCO cmd %#04x len %u refused (0x1a): %s%s\n", op, plen, hex, plen > show ? " ..." : "");
			bt_local_cs(op, 0x1au); /* Unsupported Remote Feature / LMP Feature */
			return;
		}
		if (bt_vsc_mode >= 1 && op == 0x0c5bu) {
			bt_local_cc(op, 0x00);
			return;
		}
		if (bt_vsc_mode >= 1 && op == 0xfd48u) {
			if (cp->got >= 10 && cp->data[3] == 0x01u) {
				/*
				 * Apple bluetoothd sends its LE Random Address via Broadcom VSC 0xFD48 sub=0x01
				 * instead of standard 0x2005. Forward the address to WCN3998 via 0x2005 before
				 * returning 0x01 for 0xFD48 so bluetoothd avoids bcm_vsc asserts while WCN3998
				 * has a valid random address for LE_Set_Scan_Enable (0x200c).
				 */
				bt_sync_set_le_rand_addr(cp->data + 4);
			}
			bt_local_cc(op, 0x01);
			return;
		}
		if (bt_vsc_mode >= 1 && op >= 0x2035u && op <= 0x204au) {
			/*
			 * NET-04: BT 5.0+ forbids mixing Extended/Periodic LE adv/scan commands (0x2035..0x204a)
			 * with Legacy LE adv/scan commands (0x2006..0x200c). iOS 16 bluetoothd uses legacy
			 * 0x200b/0x200c for LE scanning; forwarding 0x204a at init locks WCN3998 into
			 * extended-only mode so 0x200b/0x200c fail with 0x0C (Command Disallowed).
			 */
			bt_local_cc(op, 0x01);
			return;
		}
		if (vendor && !bt_fwd_vendor && (qca_reserved(op) || bt_vsc_mode >= 2)) {
			bt_fake_cc(op, has_sub, sub);
			return;
		}
		lck_mtx_lock(&bt_mtx);
		bt.cmd_pending_op = op;
		bt.cmd_pending_ms = bt_now_ms();
		if (op == OP_HCI_RESET) {
			bt.acl_inflight = 0;
			bt.acl_stuck_ms = 0;
			bt.le_rand_addr_set = false;
			bt.internal_rand_pending = false;
		} else if (op == 0x2005u) {
			bt.le_rand_addr_set = true;
		}
		if (bt_jam_sec > 0) {
			wakeup(&bt.wd_chan);
		}
		bool need_rand = false;
		if (bt_vsc_mode >= 1 && !bt.le_rand_addr_set) {
			if ((op == 0x200bu || op == 0x2006u) && cp->got >= 9 &&
			    (cp->data[8] == 0x01u || cp->data[8] == 0x03u)) {
				need_rand = true;
			} else if (op == 0x200du && cp->got >= 16 &&
			    (cp->data[15] == 0x01u || cp->data[15] == 0x03u)) {
				need_rand = true;
			}
		}
		lck_mtx_unlock(&bt_mtx);
		if (need_rand) {
			uint8_t sra[6];
			for (int i = 0; i < 6; i++) {
				sra[i] = bt.bdaddr[5 - i];
			}
			sra[5] |= 0xc0u; /* Valid Bluetooth Static Random Address (MSBs 11) */
			bt_sync_set_le_rand_addr(sra);
		}
	} else if (cp->type == H4_ACL) {
		lck_mtx_lock(&bt_mtx);
		if (bt.acl_inflight == 0) {
			bt.acl_stuck_ms = bt_now_ms();
		}
		bt.acl_inflight++;
		if (bt_jam_sec > 0) {
			wakeup(&bt.wd_chan);
		}
		lck_mtx_unlock(&bt_mtx);
	}
	bt_hci_send_bridge(cp->type, cp->data, cp->got);
}

static void
bt_handle_ctrl_pkt(uint8_t type, const uint8_t *data, uint16_t len)
{
	bt_trace_pkt("RX", type, data, len);
	if (type == H4_ACL && len >= 2 && (le16(data) & 0x0fffu) == 0x0edcu) {
		lck_mtx_lock(&bt_mtx);
		bt.diag_drop++;
		lck_mtx_unlock(&bt_mtx);
		return;
	}
	if (type == H4_SCO) {
		if (!bt_sco_hci && bt_sco_refuse) {
			lck_mtx_lock(&bt_mtx);
			bt.sco_dropped_rx++;
			lck_mtx_unlock(&bt_mtx);
			return;
		}
		lck_mtx_lock(&bt_mtx);
		bt.n_rx++;
		bt.ctrl_pkts++;
		uint64_t n = ++bt.sco_rx_pkts;
		bool is_msbc = bt.sco_is_msbc;
		lck_mtx_unlock(&bt_mtx);
		if (n <= 4) {
			unsigned p = len > 3 ? (len - 3u) : 0u;
			BT_SAY("SCO RX #%llu handle %#04x len %u psf %u msbc %d [%02x %02x %02x %02x %02x %02x]\n",
			    (unsigned long long)n,
			    len >= 2 ? (unsigned)(le16(data) & 0x0fffu) : 0u, len,
			    len >= 2 ? (unsigned)((le16(data) >> 12) & 0x03u) : 0u, (int)is_msbc,
			    p > 0 ? data[3] : 0u, p > 1 ? data[4] : 0u, p > 2 ? data[5] : 0u,
			    p > 3 ? data[6] : 0u, p > 4 ? data[7] : 0u, p > 5 ? data[8] : 0u);
		}
		if (bt_sco_hci) {
			if (is_msbc) {
				bt_sco_handle_rx_msbc(data, len);
			} else {
				bt_sco_handle_rx_cvsd(data, len);
			}
			return;
		}
	}
	bool swallow = false;
	uint16_t rewrite_cs_op = 0;
	lck_mtx_lock(&bt_mtx);
	bt.n_rx++;
	bt.ctrl_pkts++;
	uint16_t lop = bt.last_op;
	bool lhas = bt.last_has_sub;
	uint8_t lsub = bt.last_sub;
	if (type == H4_EVT && len >= 2) {
		uint8_t ev = data[0];
		if (ev == EV_CMD_COMPLETE && len >= 5) {
			uint16_t cop = le16(data + 3);
			if (cop == 0x2005u && bt.internal_rand_pending) {
				bt.internal_rand_st = (len >= 6) ? data[5] : 0xffu;
				bt.internal_rand_pending = false;
				swallow = true;
				wakeup(&bt.rand_chan);
			} else if (bt.cmd_pending_op == cop || bt.cmd_pending_op != 0) {
				bt.cmd_pending_op = 0;
				bt.cmd_pending_ms = 0;
			}
		} else if (ev == EV_CMD_STATUS && len >= 6) {
			uint16_t cop = le16(data + 4);
			if (cop == OP_REJECT_SYNC_CONN && bt.internal_reject_pending) {
				bt.internal_reject_pending = false;
		bt.le_rand_addr_set = false;
		bt.internal_rand_pending = false;
		wakeup(&bt.rand_chan);
				swallow = true;
			} else {
				if (bt.sco_xlate_sent != 0 && cop == bt.sco_xlate_sent) {
					rewrite_cs_op = bt.sco_xlate_orig;
					bt.sco_xlate_orig = 0;
					bt.sco_xlate_sent = 0;
				}
				if (bt.cmd_pending_op == cop || bt.cmd_pending_op != 0) {
					bt.cmd_pending_op = 0;
					bt.cmd_pending_ms = 0;
				}
			}
		} else if (ev == EV_NUM_COMPLETED_PKTS && len >= 3) {
			unsigned nh = data[2];
			uint32_t done = 0;
			for (unsigned i = 0; i < nh && (3u + 4u * i + 4u) <= len; i++) {
				uint16_t h = le16(data + 3u + 4u * i) & 0x0fffu;
				if (bt.sco_handle != 0 && h == bt.sco_handle) {
					continue; /* do not let SCO completions mask ACL credit stalls */
				}
				done += le16(data + 3u + 4u * i + 2u);
			}
			if (done >= bt.acl_inflight) {
				bt.acl_inflight = 0;
				bt.acl_stuck_ms = 0;
			} else if (done > 0) {
				bt.acl_inflight -= done;
				bt.acl_stuck_ms = bt_now_ms();
			}
		} else if (ev == EV_SYNC_CONN_COMPLETE && len >= 5) {
			if (data[2] == 0x00u) {
				bt.sco_handle = le16(data + 3) & 0x0fffu;
				bt.sco_rx_len = (len >= 16) ? le16(data + 14) : 60u;
				bt.sco_tx_len = (len >= 18) ? le16(data + 16) : 60u;
				bt.sco_is_msbc = (len >= 19 && data[18] == 0x03u);
				bt.sco_tx_head = 0;
				bt.sco_tx_tail = 0;
				bt.sco_rx_acc_len = 0;
				sweet_msbc_enc_init(&bt.msbc_enc);
				sweet_msbc_dec_init(&bt.msbc_dec);
			} else {
				bt.sco_err_cnt++;
			}
		} else if (ev == EV_DISCONN_COMPLETE) {
			uint16_t dh = len >= 5 ? (le16(data + 3) & 0x0fffu) : 0u;
			if (bt.sco_handle != 0 && dh == bt.sco_handle) {
				bt.sco_handle = 0;
				bt.sco_is_msbc = false;
				bt.sco_tx_head = 0;
				bt.sco_tx_tail = 0;
				bt.sco_rx_acc_len = 0;
			} else {
				bt.acl_inflight = 0;
				bt.acl_stuck_ms = 0;
			}
		} else if (ev == EV_HW_ERROR) {
			bt.n_hwerr++;
			if (bt_jam_sec > 0) {
				bt_trigger_recover_locked("HW_ERROR");
			}
		}
	}
	lck_mtx_unlock(&bt_mtx);
	if (swallow) {
		return;
	}
	if (rewrite_cs_op != 0) {
		BT_SAY("SCO cmd_status for %#04x: status %#02x\n", rewrite_cs_op, data[2]);
	}
	if (type == H4_EVT && len >= 19 && data[0] == EV_SYNC_CONN_COMPLETE) {
		BT_SAY("SYNC_CONN_COMPLETE status %#02x handle %#04x link %u tx_int %u retx %u rx_len %u tx_len %u air %u\n",
		    data[2], le16(data + 3), data[11], data[12], data[13], le16(data + 14), le16(data + 16), data[18]);
	}
	if (!bt_sco_hci && bt_sco_refuse && type == H4_EVT && len >= 12 && data[0] == EV_CONN_REQ &&
	    (data[11] == 0x00u || data[11] == 0x02u)) {
		uint8_t rej[10];
		rej[0] = (uint8_t)OP_REJECT_SYNC_CONN;
		rej[1] = (uint8_t)(OP_REJECT_SYNC_CONN >> 8);
		rej[2] = 7u;
		memcpy(rej + 3, data + 2, 6);
		rej[9] = 0x13u; /* Remote User Terminated Connection */
		lck_mtx_lock(&bt_mtx);
		bt.sco_refused_req++;
		bt.internal_reject_pending = true;
		lck_mtx_unlock(&bt_mtx);
		BT_SAY("remote %s Connection_Request rejected (0x13)\n", data[11] == 0x02u ? "eSCO" : "SCO");
		bt_hci_send_bridge(H4_CMD, rej, sizeof(rej));
		return;
	}
	if (bt_compat_mode && type == H4_EVT && len >= 6 && data[0] == EV_CMD_COMPLETE) {
		uint16_t op = le16(data + 3);
		uint8_t st = data[5];
		if (st == 0x01 || (st == 0x0c && le_disallowed_ok(op))) {
			uint8_t e[64];
			unsigned n;
			if (st == 0x01) {
				memset(e, 0, 16);
				e[0] = H4_EVT;
				e[1] = EV_CMD_COMPLETE;
				e[2] = 13;
				e[3] = data[2];
				e[4] = data[3];
				e[5] = data[4];
				e[6] = 0;
				e[7] = (op == lop && lhas) ? lsub : 0;
				n = 16;
			} else {
				unsigned cp = MIN((unsigned)len, (unsigned)(sizeof(e) - 1));
				e[0] = H4_EVT;
				memcpy(e + 1, data, cp);
				e[6] = 0;
				n = 1u + cp;
			}
			if (bt_trace) {
				BT_SAY("TRACE FIX op=%#04x st=%#02x -> 0\n", op, st);
			}
			bt.fixed_cnt++;
			sweet_btbridge_to_host(e, n);
			return;
		}
	}
	uint8_t b[1 + H4_MAX];
	b[0] = type;
	memcpy(b + 1, data, len);
	if (rewrite_cs_op != 0 && len >= 6) {
		b[1 + 4] = (uint8_t)rewrite_cs_op;
		b[1 + 5] = (uint8_t)(rewrite_cs_op >> 8);
	}
	if (bt_vsc_mode >= 1 && type == H4_EVT && data[0] == EV_CMD_COMPLETE && data[5] == 0x00) {
		if (len >= 25 && data[3] == 0x02 && data[4] == 0x10) {
			b[1 + 6 + 18] |= 0x08u;
			if (len >= 46) {
				/* Clear Extended/Periodic LE adv/scan commands (0x2035..0x204a) */
				b[1 + 6 + 36] &= (uint8_t)~0xf0u;
				b[1 + 6 + 37] = 0x00u;
				b[1 + 6 + 38] = 0x00u;
				b[1 + 6 + 39] &= (uint8_t)~0x03u;
			}
		} else if (len >= 14 && data[3] == 0x03 && data[4] == 0x20) {
			/* Clear LE Extended Advertising (bit 12) and LE Periodic Advertising (bit 13) */
			b[1 + 6 + 1] &= (uint8_t)~(0x10u | 0x20u);
		}
	}
	sweet_btbridge_to_host(b, (unsigned)(len + 1u));
}

static void
bt_tx_thread(__unused void *param, __unused wait_result_t wr)
{
	uint8_t buf[1024];
	BT_SAY("TX bridge thread started\n");
	uint32_t seen_gen = 0;
	for (;;) {
		unsigned n = 0;
		if (sweet_btbridge_from_host(buf, sizeof(buf), &n) != 0) {
			break;
		}
		lck_mtx_lock(&bt_mtx);
		while (bt.recovering) {
			(void)assert_wait(&bt.rec_chan, THREAD_UNINT);
			lck_mtx_unlock(&bt_mtx);
			(void)thread_block(THREAD_CONTINUE_NULL);
			lck_mtx_lock(&bt_mtx);
		}
		bool stale = (bt.recover_gen != seen_gen);
		if (stale) {
			seen_gen = bt.recover_gen;
		}
		bool wait_rst = bt.wait_host_reset;
		if (wait_rst && bt_now_ms() - bt.recover_done_ms > 3000ULL) {
			bt.wait_host_reset = false;
			wait_rst = false;
		}
		lck_mtx_unlock(&bt_mtx);
		if (stale) {
			/* Discard pre-recovery bytes pulled from h2b before WCN3998 reset */
			continue;
		}
		if (!bt.first_host_logged && n > 0) {
			bt.first_host_logged = 1;
			BT_SAY("first %u bytes from host (bluetoothd)\n", n);
		}
		bt.host_bytes += n;
		for (unsigned i = 0; i < n; i++) {
			uint8_t c = buf[i];
			int r = bt_h4_feed(&bt.tx, &c);
			if (r == 1) {
				if (wait_rst) {
					if (bt.tx.type == H4_CMD && bt.tx.got >= 3 && le16(bt.tx.data) == OP_HCI_RESET) {
						lck_mtx_lock(&bt_mtx);
						bt.wait_host_reset = false;
						lck_mtx_unlock(&bt_mtx);
						wait_rst = false;
					} else {
						/* Drop stale pre-reset packet until bluetoothd sends HCI_Reset */
						continue;
					}
				}
				bt_handle_host_pkt(&bt.tx);
			} else if (r >= 2) {
				bt.n_junk++;
			}
		}
	}
}

static void
bt_wd_thread(__unused void *param, __unused wait_result_t wr)
{
	BT_SAY("jam watchdog thread started (zero-poll idle, timeout %d s)\n", bt_jam_sec);
	lck_mtx_lock(&bt_mtx);
	for (;;) {
		int sec = bt_jam_sec;
		if (sec <= 0 || bt.recovering || (bt.cmd_pending_ms == 0 && bt.acl_inflight == 0)) {
			(void)assert_wait(&bt.wd_chan, THREAD_UNINT);
			lck_mtx_unlock(&bt_mtx);
			(void)thread_block(THREAD_CONTINUE_NULL);
			lck_mtx_lock(&bt_mtx);
			continue;
		}
		uint64_t lim = (uint64_t)sec * 1000ULL;
		uint64_t now = bt_now_ms();
		uint64_t cmd_age = bt.cmd_pending_ms ? (now - bt.cmd_pending_ms) : 0;
		uint64_t acl_age = (bt.acl_inflight && bt.acl_stuck_ms) ? (now - bt.acl_stuck_ms) : 0;
		if (cmd_age >= lim || acl_age >= lim) {
			bt.jam_detected++;
			BT_SAY("jam detected (#%u: cmd %#04x age %llu ms, acl %u age %llu ms)\n",
			    bt.jam_detected, bt.cmd_pending_op, (unsigned long long)cmd_age,
			    bt.acl_inflight, (unsigned long long)acl_age);
			bt_trigger_recover_locked("jam");
			continue;
		}
		uint64_t rem = lim - (cmd_age > acl_age ? cmd_age : acl_age);
		if (rem < 50ULL) {
			rem = 50ULL;
		}
		uint64_t dl;
		clock_interval_to_deadline((uint32_t)rem, NSEC_PER_MSEC, &dl);
		(void)assert_wait_deadline(&bt.wd_chan, THREAD_UNINT, dl);
		lck_mtx_unlock(&bt_mtx);
		(void)thread_block(THREAD_CONTINUE_NULL);
		lck_mtx_lock(&bt_mtx);
	}
}

static void
bt_rx_loop(void)
{
	uint8_t buf[512];
	BT_SAY("RX bridge loop started (IRQ-driven, 0-poll idle)\n");
	for (;;) {
		if (bt.recovering) {
			BT_SAY("UART RX loop exit (recovering)\n");
			break;
		}
		while (bt.rpos < bt.rlen && !bt.recovering) {
			uint8_t c = bt.rbuf[bt.rpos++];
			int r = bt_h4_feed(&bt.rx, &c);
			if (r == 1) {
				bt_handle_ctrl_pkt(bt.rx.type, bt.rx.data, bt.rx.got);
			} else if (r == 2) {
				bt_ibs_handle_clean(c, true);
			} else if (r == 3) {
				bt.n_junk++;
			}
		}
		unsigned got = 0;
		int e = sweet_btuart_read_k(buf, sizeof(buf), &got, 0, false);
		if (e != 0) {
			BT_SAY("UART RX loop exit (%d)\n", e);
			break;
		}
		memcpy(bt.rbuf, buf, got);
		bt.rpos = 0;
		bt.rlen = got;
	}
}

static void
bt_main_thread(__unused void *param, __unused wait_result_t wr)
{
	BT_SAY("worker waiting for %s\n", BT_FW_DIR);
	bool ready = false;
	for (unsigned i = 0; i < 240; i++) {
		if (bt_vfs_exists(BT_OFF_FLAG)) {
			BT_SAY("%s present: kernel BT skipped\n", BT_OFF_FLAG);
			bt_ready_state = -2;
			return;
		}
		if (bt_vfs_exists(BT_FW_DIR)) {
			ready = true;
			break;
		}
		bt_sleep_ms(250);
	}
	if (!ready) {
		BT_SAY("timed out waiting for %s\n", BT_FW_DIR);
		bt_ready_state = -1;
		return;
	}
	if (bt_bringup() != 0) {
		bt_ready_state = -1;
		sweet_btuart_close_k();
		return;
	}
	thread_t tx_th;
	if (kernel_thread_start(bt_tx_thread, NULL, &tx_th) != KERN_SUCCESS) {
		BT_SAY("failed to start TX thread\n");
		bt_ready_state = -1;
		sweet_btuart_close_k();
		return;
	}
	thread_deallocate(tx_th);

	thread_t wd_th;
	if (kernel_thread_start(bt_wd_thread, NULL, &wd_th) == KERN_SUCCESS) {
		thread_deallocate(wd_th);
	} else {
		BT_SAY("warning: failed to start jam watchdog thread\n");
	}

	/* NET-06: bluetool checks kern.sweet_bt_ready directly (no /private/var/tmp/btd-bridge.pid). */
	bt.bridge_active = true;
	bt_ready_state = 1;
	for (;;) {
		bt_rx_loop();
		lck_mtx_lock(&bt_mtx);
		bool do_rec = bt.recovering;
		lck_mtx_unlock(&bt_mtx);
		if (!do_rec) {
			break;
		}
		BT_SAY("recovery: resetting WCN3998 and re-running bring-up\n");
		bt_ready_state = 0;
		/* Wait briefly for any in-flight TX to leave bt_uart_tx, then reset parser/state. */
		lck_mtx_lock(&bt_tx_mtx);
		lck_mtx_unlock(&bt_tx_mtx);
		lck_mtx_lock(&bt_mtx);
		memset(&bt.rx, 0, sizeof(bt.rx));
		memset(&bt.tx, 0, sizeof(bt.tx));
		bt.rpos = bt.rlen = 0;
		bt.ibs_on = false;
		bt.peer_asleep = false;
		bt.cmd_pending_op = 0;
		bt.cmd_pending_ms = 0;
		bt.acl_inflight = 0;
		bt.acl_stuck_ms = 0;
		bt.internal_reject_pending = false;
		bt.sco_xlate_orig = 0;
		bt.sco_xlate_sent = 0;
		bt.sco_handle = 0;
		bt.sco_is_msbc = false;
		bt.sco_tx_head = 0;
		bt.sco_tx_tail = 0;
		bt.sco_rx_acc_len = 0;
		lck_mtx_unlock(&bt_mtx);
		bt_sleep_ms(50);
		if (bt_bringup() == 0) {
			static const uint8_t hw_err[4] = { H4_EVT, EV_HW_ERROR, 0x01u, 0x00u };
			lck_mtx_lock(&bt_mtx);
			bt.recover_cnt++;
			bt.recover_gen++;
			bt.wait_host_reset = true;
			bt.recover_done_ms = bt_now_ms();
			bt.recovering = false;
			bt_ready_state = 1;
			wakeup(&bt.rec_chan);
			lck_mtx_unlock(&bt_mtx);
			BT_SAY("recovery #%u ok: notifying bluetoothd (EV_HW_ERROR)\n", bt.recover_cnt);
			sweet_btbridge_to_host(hw_err, sizeof(hw_err));
		} else {
			sweet_btuart_close_k();
			lck_mtx_lock(&bt_mtx);
			bt.recover_fail++;
			bt.recovering = false;
			bt_ready_state = -1;
			wakeup(&bt.rec_chan);
			lck_mtx_unlock(&bt_mtx);
			BT_SAY("recovery FAILED (#%u)\n", bt.recover_fail);
			break;
		}
	}
}

void
sweet_bt_start(void)
{
	thread_t th;
	if (kernel_thread_start(bt_main_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		BT_SAY("failed to start kernel BT thread\n");
		bt_ready_state = -1;
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
