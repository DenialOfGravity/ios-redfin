/*
 * redfin (Pixel 5) 1308: in-kernel WCN3990 Wi-Fi driver (replaces userland wland).
 *
 * Moves WLFW (QMI 0x45 over QRTR), Apps SMMU translation-off stream setup (0xc0/0x1),
 * RPMh rail voting (LDOA1/A14/C2/C10/C11), hyp_assign MSA memory via sweet_smc, BDF
 * download from /private/var/local/fw/modem/bdwlan-redfin.bin, Copy Engines (0x18a40000),
 * HTC, WMI (TLV), HTT 64-bit host RX/TX rings, passive scan, STA auth/assoc (HT20+WMM),
 * and WPA2-PSK 4-way handshake (BearSSL SHA-1 + AES-128 key unwrap) directly into XNU,
 * driving bsd/dev/flame_wlan.c directly without /dev/wlan or userland wakeups.
 *
 * Boot-arg: sweetwlank=1 (default 1; 0 disables kernel Wi-Fi and leaves userland wland).
 * Sysctls:  kern.sweet_wlan_kernel (RO), kern.sweet_wlan_stats (RO).
 * 1309:     poll tuning (RW): kern.sweet_wlan_hold_ms / busy_ms / up_ms / off_ms / act_mode.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/redwood_net.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/flame_wlan.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include "sweet_bb.h"
#include "sweet_stall.h"    /* 1311 */
#include "../../libkern/crypto/sweet_bearssl/inc/bearssl_block.h"
#include "../../libkern/crypto/sweet_bearssl/inc/bearssl_hash.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
extern void sweet_smc(uint64_t x[8]);
extern int sweet_qmp_send(const char *msg);
extern volatile int sweet_display_off;
extern bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
extern void sweet_spi_mask(uint32_t intid, bool masked);

/* Exported by flame_wlan.c */
extern void flame_wlan_kern_hello(const uint8_t addr[6]);
extern void flame_wlan_kern_bss_begin(void);
extern void flame_wlan_kern_bss(const struct fw_bss *b);
extern void flame_wlan_kern_scan_done(int32_t status);
extern void flame_wlan_kern_join_done(int32_t status);
extern void flame_wlan_kern_left(int32_t status);
extern void flame_wlan_kern_link(bool up, const struct fw_link *info);
extern void flame_wlan_kern_rssi(int16_t rssi, uint16_t tx_rate, const uint8_t bssid[6]);
extern void flame_wlan_kern_rx(const uint8_t *frame, size_t len);

/* Exported by sweet_bb.c */
extern bool sbb_srv_lookup(uint32_t svc, uint32_t *node_out, uint32_t *port_out);

#define WLOG(fmt, ...)  printf("SWEET WLAN: " fmt "\n", ##__VA_ARGS__)
#ifndef MIN
#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#endif

/* ---- Boot-arg & Sysctls ---- */

static int sw_enabled = -1;
static volatile bool sw_started;
static bool sw_smmu_ok;
static bool sw_rails_ok;
static bool sw_crypto_ok;
static bool sw_hello_sent;

static uint64_t sw_wake_count;
static uint32_t sw_last_sleep_ms;

static uint64_t
now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
sleep_us(uint32_t us)
{
	if (us == 0) {
		return;
	}
	delay_for_interval(us, NSEC_PER_USEC);
}

static uint32_t
parse_hex_u32(const char *s, bool *ok)
{
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
		s++;
	}
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	uint32_t v = 0;
	bool any = false;
	for (; *s; s++) {
		char c = *s;
		uint32_t d;
		if (c >= '0' && c <= '9') {
			d = (uint32_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (uint32_t)(c - 'a' + 10);
		} else if (c >= 'A' && c <= 'F') {
			d = (uint32_t)(c - 'A' + 10);
		} else {
			break;
		}
		v = (v << 4) | d;
		any = true;
	}
	*ok = any;
	return v;
}

static uint32_t
parse_dec_u32(const char **sp, bool *ok)
{
	const char *s = *sp;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
		s++;
	}
	uint32_t v = 0;
	bool any = false;
	for (; *s >= '0' && *s <= '9'; s++) {
		v = v * 10u + (uint32_t)(*s - '0');
		any = true;
	}
	*sp = s;
	*ok = any;
	return v;
}

/* ---- MMIO & DMA Pool Mapping ---- */

#define SMMU_PA         0x15000000ULL
#define SMMU_SIZE       0x00100000U
#define WLAN_SID        0xc0U
#define WLAN_SID_MASK   0x1U
#define CB_CBAR         0x0001f000U
#define CB_CBA2R        0x00000001U
#define CB_SCTLR        0x000000e0U

#define WLAN_PA         0x18800000ULL
#define WLAN_MAP_SIZE   0x00280000U
#define CE_PA           (WLAN_PA + 0x240000ULL)
#define SHADOW_PA       (WLAN_PA + 0x32000ULL)

#define POOL_PA         0xE0000000ULL
#define POOL_SIZE       0x01000000ULL

static vm_offset_t smmu_va;
static vm_offset_t wlan_va;
static vm_offset_t pool_va;
static uint64_t pool_next = POOL_PA;

static volatile uint32_t *
pa_ptr32(uint64_t pa)
{
	if (pool_va && pa >= POOL_PA && pa + 4ULL <= POOL_PA + POOL_SIZE) {
		return (volatile uint32_t *)(pool_va + (pa - POOL_PA));
	}
	if (wlan_va && pa >= WLAN_PA && pa + 4ULL <= WLAN_PA + WLAN_MAP_SIZE) {
		return (volatile uint32_t *)(wlan_va + (pa - WLAN_PA));
	}
	if (smmu_va && pa >= SMMU_PA && pa + 4ULL <= SMMU_PA + SMMU_SIZE) {
		return (volatile uint32_t *)(smmu_va + (pa - SMMU_PA));
	}
	return NULL;
}

static uint32_t
rd32(uint64_t pa)
{
	volatile uint32_t *p = pa_ptr32(pa);
	if (!p) {
		return 0;
	}
	bool mmio = !(pool_va && pa >= POOL_PA && pa + 4ULL <= POOL_PA + POOL_SIZE);
	if (mmio) {
		const char *tag = (pa >= SMMU_PA && pa < SMMU_PA + SMMU_SIZE) ? "wl_smmu" : "wlan_rd";
		sweet_mmio_enter(tag, pa);
	}
	uint32_t v = *p;
	__asm__ volatile("dmb oshld" ::: "memory");
	if (mmio) {
		sweet_mmio_exit();
	}
	return v;
}

static void
wr32(uint64_t pa, uint32_t v)
{
	volatile uint32_t *p = pa_ptr32(pa);
	if (!p) {
		return;
	}
	bool mmio = !(pool_va && pa >= POOL_PA && pa + 4ULL <= POOL_PA + POOL_SIZE);
	if (mmio) {
		const char *tag = (pa >= SMMU_PA && pa < SMMU_PA + SMMU_SIZE) ? "wl_smmu" : "wlan_wr";
		sweet_mmio_enter(tag, pa);
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*p = v;
	__asm__ volatile("dsb oshst" ::: "memory");
	if (mmio) {
		sweet_mmio_exit();
	}
}

static void
mem_rd(uint64_t pa, void *buf, uint32_t len)
{
	volatile uint32_t *src = pa_ptr32(pa);
	if (!src || !len) {
		return;
	}
	uint8_t *dst = (uint8_t *)buf;
	__asm__ volatile("dmb oshld" ::: "memory");
	uint32_t words = len >> 2;
	for (uint32_t i = 0; i < words; i++) {
		uint32_t w = src[i];
		memcpy(dst + (size_t)i * 4, &w, 4);
	}
	if (len & 3u) {
		uint32_t w = src[words];
		memcpy(dst + (size_t)words * 4, &w, len & 3u);
	}
}

static void
mem_wr(uint64_t pa, const void *buf, uint32_t len)
{
	volatile uint32_t *dst = pa_ptr32(pa);
	if (!dst || !len) {
		return;
	}
	const uint8_t *src = (const uint8_t *)buf;
	uint32_t words = len >> 2;
	for (uint32_t i = 0; i < words; i++) {
		uint32_t w;
		memcpy(&w, src + (size_t)i * 4, 4);
		dst[i] = w;
	}
	if (len & 3u) {
		uint32_t w = 0;
		memcpy(&w, src + (size_t)words * 4, len & 3u);
		dst[words] = w;
	}
	__asm__ volatile("dsb oshst" ::: "memory");
}

static uint64_t
pool_alloc(uint64_t size)
{
	size = (size + 0xfffULL) & ~0xfffULL;
	if (pool_next + size > POOL_PA + POOL_SIZE || !pool_va) {
		return 0;
	}
	uint64_t pa = pool_next;
	pool_next += size;
	volatile uint32_t *p = (volatile uint32_t *)(pool_va + (pa - POOL_PA));
	uint64_t words = size >> 2;
	for (uint64_t i = 0; i < words; i++) {
		p[i] = 0;
	}
	__asm__ volatile("dsb oshst" ::: "memory");
	return pa;
}

/* ---- VFS helpers (called unlocked on sweetwlan thread) ---- */

static uint8_t *
sw_vfs_read(const char *path, size_t *out_len, size_t max_len)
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
	uint8_t *buf = kalloc_data(sz + 1, Z_WAITOK);
	if (!buf) {
		vnode_put(vp);
		return NULL;
	}
	int left = 0;
	int e = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &left, current_proc());
	vnode_put(vp);
	if (e != 0 || left == (int)sz) {
		kfree_data(buf, sz + 1);
		return NULL;
	}
	sz -= (size_t)left;
	buf[sz] = 0;
	*out_len = sz;
	return buf;
}

static void
sw_vfs_free(uint8_t *buf, size_t len)
{
	if (buf) {
		kfree_data(buf, len + 1);
	}
}

/* ---- Config caches (read once rootfs is mounted, before radio bringup) ---- */

static bool sw_cfg_read;
static int sw_cfg_ht = 0;
static uint32_t sw_cfg_steps = 0x7f;
static uint32_t sw_cfg_sf[64];
static uint32_t sw_cfg_nsf = 0;

struct sw_rail {
	char res[16];
	uint32_t mv;
};
static struct sw_rail sw_cfg_rails[8];
static uint32_t sw_cfg_nrails = 0;
static char sw_cfg_rfclk[16] = "rfclka2";

static int
str_case_prefix(const char *s, const char *p)
{
	while (*p) {
		char a = *s++, b = *p++;
		if (a >= 'A' && a <= 'Z') {
			a = (char)(a + ('a' - 'A'));
		}
		if (b >= 'A' && b <= 'Z') {
			b = (char)(b + ('a' - 'A'));
		}
		if (a != b) {
			return 0;
		}
	}
	return 1;
}

static void
sw_read_configs(void)
{
	if (sw_cfg_read || rootvnode == NULLVP) {
		return;
	}
	sw_cfg_read = true;
	size_t n = 0;

	uint8_t *b = sw_vfs_read("/private/var/local/wland.conf", &n, 4096);
	if (b) {
		const char *p = (const char *)b;
		while (*p) {
			while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
				p++;
			}
			if (str_case_prefix(p, "ht=")) {
				const char *q = p + 3;
				bool ok = false;
				uint32_t v = parse_dec_u32(&q, &ok);
				if (ok) {
					sw_cfg_ht = v != 0 ? 1 : 0;
				}
			}
			while (*p && *p != '\n') {
				p++;
			}
		}
		sw_vfs_free(b, n);
	}

	b = sw_vfs_read("/private/var/local/wlan-steps.conf", &n, 256);
	if (b) {
		bool ok = false;
		uint32_t v = parse_hex_u32((const char *)b, &ok);
		if (ok) {
			sw_cfg_steps = v;
		}
		sw_vfs_free(b, n);
	}

	b = sw_vfs_read("/private/var/local/wlan-scan.conf", &n, 4096);
	if (b) {
		const char *p = (const char *)b;
		while (*p && sw_cfg_nsf < 64) {
			bool ok = false;
			uint32_t v = parse_dec_u32(&p, &ok);
			if (ok) {
				sw_cfg_sf[sw_cfg_nsf++] = v;
			} else {
				while (*p && *p != '\n') {
					p++;
				}
			}
		}
		sw_vfs_free(b, n);
	}

	b = sw_vfs_read("/private/var/local/wlan-rails.conf", &n, 1024);
	if (b) {
		const char *p = (const char *)b;
		while (*p && sw_cfg_nrails < 8) {
			while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
				p++;
			}
			if (!*p) {
				break;
			}
			char name[16];
			size_t k = 0;
			while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && k < sizeof(name) - 1) {
				name[k++] = *p++;
			}
			name[k] = 0;
			bool ok = false;
			uint32_t mv = parse_dec_u32(&p, &ok);
			if (k && ok) {
				strlcpy(sw_cfg_rails[sw_cfg_nrails].res, name, sizeof(sw_cfg_rails[0].res));
				sw_cfg_rails[sw_cfg_nrails].mv = mv;
				sw_cfg_nrails++;
			}
			while (*p && *p != '\n') {
				p++;
			}
		}
		sw_vfs_free(b, n);
	}

	b = sw_vfs_read("/private/var/local/wlan-rfclk", &n, 128);
	if (b) {
		const char *p = (const char *)b;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		size_t k = 0;
		char clk[16];
		while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && k < sizeof(clk) - 1) {
			clk[k++] = *p++;
		}
		clk[k] = 0;
		if (k > 0) {
			strlcpy(sw_cfg_rfclk, clk, sizeof(sw_cfg_rfclk));
		}
		sw_vfs_free(b, n);
	}

	WLOG("cfg: ht=%d steps=%#x scan_ovr=%u rails_ovr=%u", sw_cfg_ht, sw_cfg_steps, sw_cfg_nsf, sw_cfg_nrails);
}

/* ---- Apps SMMU translation-off stream for WCN3990 ---- */

static int
sid_match(uint32_t smr, uint32_t sid, uint32_t mask)
{
	uint32_t id = smr & 0x7fffU, m = (smr >> 16) & 0x7fffU;
	return ((id ^ sid) & ~(m | mask) & 0x7fffU) == 0;
}

static int
smmu_stream_identity(uint32_t sid, uint32_t smask, const char *label)
{
	if (!smmu_va) {
		return -1;
	}
	uint64_t s = SMMU_PA;
	uint32_t id0 = rd32(s + 0x20), id1 = rd32(s + 0x24);
	uint32_t nsmr = id0 & 0xffU, ncb = id1 & 0xffU;
	uint32_t psize = (id1 >> 31) ? 0x10000U : 0x1000U;
	uint32_t npage = 1U << (((id1 >> 28) & 7U) + 1U);
	uint64_t used[4] = { 0 };
	int slot = -1, cb = -1;

	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		if (!(smr >> 31)) {
			if (slot < 0) {
				slot = (int)i;
			}
			continue;
		}
		if (((s2cr >> 16) & 3) == 0) {
			used[(s2cr & 0xff) / 64] |= 1ULL << ((s2cr & 0xff) % 64);
		}
		if (sid_match(smr, sid, smask)) {
			uint32_t c = s2cr & 0xff;
			uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
			int ok = ((s2cr >> 16) & 3) == 0 && !(rd32(cbp) & 1U);
			WLOG("smmu: %s SMR%u %08x matches %#x -> CB%u SCTLR %08x (%s)",
			    label, i, smr, sid, c, rd32(cbp), ok ? "ok" : "bad");
			return ok ? 0 : -1;
		}
	}
	for (uint32_t c = 0; c < ncb && c < 256; c++) {
		uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
		if (!(used[c / 64] & (1ULL << (c % 64))) && !(rd32(cbp) & 1U) && rd32(s + psize + 4 * c) == 0) {
			cb = (int)c;
			break;
		}
	}
	if (slot < 0 || cb < 0 || (uint64_t)(npage + (uint32_t)cb + 1U) * psize > SMMU_SIZE) {
		WLOG("smmu: no free SMR/bank (%d, %d)", slot, cb);
		return -1;
	}
	uint64_t gr1 = s + psize, cbp = s + (uint64_t)npage * psize + (uint64_t)cb * psize;
	wr32(cbp + 0x58, 0xffffffffU);
	wr32(cbp + 0x20, 0);
	wr32(cbp + 0x24, 0);
	wr32(cbp + 0x30, 0);
	wr32(cbp + 0x10, 0);
	wr32(cbp + 0x38, 0);
	wr32(cbp + 0x3c, 0);
	wr32(gr1 + 0x800 + 4 * (uint32_t)cb, CB_CBA2R);
	wr32(gr1 + 4 * (uint32_t)cb, CB_CBAR);
	wr32(cbp, CB_SCTLR);
	wr32(s + 0xc00 + 4 * (uint32_t)slot, (uint32_t)cb);
	wr32(s + 0x800 + 4 * (uint32_t)slot, (1U << 31) | (smask << 16) | sid);
	wr32(s + 0x70, 0);
	for (int i = 0; i < 1000 && (rd32(s + 0x74) & 1U); i++) {
		sleep_us(1000);
	}
	uint32_t smr = rd32(s + 0x800 + 4 * (uint32_t)slot);
	uint32_t s2cr = rd32(s + 0xc00 + 4 * (uint32_t)slot);
	int ok = (smr >> 31) && sid_match(smr, sid, smask) && ((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)cb;
	WLOG("smmu: %s %#x/%#x -> CB%d SMR%d SCTLR %08x -> %s", label, sid, smask, cb, slot, rd32(cbp), ok ? "ok" : "FAIL");
	return ok ? 0 : -1;
}

/* ---- WCN3990 RPMh power rails + QDSS clock ---- */

static int
wlan_power_up(void)
{
	static const struct sw_rail def_rails[5] = {
		{ "ldoa1", 0 }, { "ldoa14", 1800 }, { "ldoc2", 1304 }, { "ldoc11", 3312 }, { "ldoc10", 3312 },
	};
	const struct sw_rail *rails = sw_cfg_nrails ? sw_cfg_rails : def_rails;
	uint32_t n = sw_cfg_nrails ? sw_cfg_nrails : 5;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t off[3] = { 0, 8, 4 };
		uint32_t val[3] = { rails[i].mv, 7, 1 };
		int rc = rails[i].mv ? sweet_rpmh_write(rails[i].res, 3, off, val)
		    : sweet_rpmh_write(rails[i].res, 2, off + 1, val + 1);
		if (rc != 0) {
			WLOG("power: %s (%u mV) -> %d", rails[i].res, rails[i].mv, rc);
			return rc;
		}
	}
	{
		uint32_t off = 4, val = 1;
		(void)sweet_rpmh_write(sw_cfg_rfclk, 1, &off, &val);
	}
	if (sweet_qmp_send("{class: clock, res: qdss, val: 1}") != 0) {
		WLOG("power: qdss qmp note: non-fatal fail (continuing)");
	}
	WLOG("power: %u rails on", n);
	return 0;
}

/* ---- BearSSL SHA-1, HMAC-SHA1, PRF, PBKDF2-HMAC-SHA1, AES-128 Key Unwrap ---- */

static void
sha1_oneshot(const void *d, size_t len, uint8_t out[20])
{
	br_sha1_context ctx;
	br_sha1_init(&ctx);
	br_sha1_update(&ctx, d, len);
	br_sha1_out(&ctx, out);
}

static void
hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *d, size_t dlen, uint8_t out[20])
{
	uint8_t kh[20], kpad[64];
	if (klen > 64) {
		sha1_oneshot(key, klen, kh);
		key = kh;
		klen = 20;
	}
	memset(kpad, 0x36, 64);
	for (size_t i = 0; i < klen; i++) {
		kpad[i] ^= key[i];
	}
	br_sha1_context ctx;
	br_sha1_init(&ctx);
	br_sha1_update(&ctx, kpad, 64);
	br_sha1_update(&ctx, d, dlen);
	uint8_t inner[20];
	br_sha1_out(&ctx, inner);

	memset(kpad, 0x5c, 64);
	for (size_t i = 0; i < klen; i++) {
		kpad[i] ^= key[i];
	}
	br_sha1_init(&ctx);
	br_sha1_update(&ctx, kpad, 64);
	br_sha1_update(&ctx, inner, 20);
	br_sha1_out(&ctx, out);
}

static void
prf_sha1(const uint8_t *key, size_t klen, const char *label, const uint8_t *data, size_t dlen, uint8_t *out, size_t olen)
{
	uint8_t buf[128], h[20];
	size_t ll = strlen(label);
	if (ll + 2 + dlen > sizeof(buf)) {
		return;
	}
	for (uint8_t i = 0; olen > 0; i++) {
		memcpy(buf, label, ll);
		buf[ll] = 0;
		memcpy(buf + ll + 1, data, dlen);
		buf[ll + 1 + dlen] = i;
		hmac_sha1(key, klen, buf, ll + 2 + dlen, h);
		size_t take = MIN(olen, (size_t)20);
		memcpy(out, h, take);
		out += take;
		olen -= take;
	}
}

static void
pbkdf2_pmk(const char *pass, size_t plen, const uint8_t *ssid, size_t slen, uint8_t pmk[32])
{
	uint8_t kh[20], ipad[64], opad[64];
	const uint8_t *k = (const uint8_t *)pass;
	size_t kl = plen;
	if (kl > 64) {
		sha1_oneshot(k, kl, kh);
		k = kh;
		kl = 20;
	}
	memset(ipad, 0x36, 64);
	memset(opad, 0x5c, 64);
	for (size_t i = 0; i < kl; i++) {
		ipad[i] ^= k[i];
		opad[i] ^= k[i];
	}
	br_sha1_context base_in, base_out;
	br_sha1_init(&base_in);
	br_sha1_update(&base_in, ipad, 64);
	br_sha1_init(&base_out);
	br_sha1_update(&base_out, opad, 64);

	for (uint32_t blk = 1; blk <= 2; blk++) {
		uint8_t sbuf[36], u[20], t[20];
		if (slen > 32) {
			slen = 32;
		}
		memcpy(sbuf, ssid, slen);
		sbuf[slen + 0] = 0;
		sbuf[slen + 1] = 0;
		sbuf[slen + 2] = 0;
		sbuf[slen + 3] = (uint8_t)blk;

		br_sha1_context ci = base_in, co = base_out;
		br_sha1_update(&ci, sbuf, slen + 4);
		br_sha1_out(&ci, u);
		br_sha1_update(&co, u, 20);
		br_sha1_out(&co, u);
		memcpy(t, u, 20);

		for (uint32_t c = 1; c < 4096; c++) {
			ci = base_in;
			co = base_out;
			br_sha1_update(&ci, u, 20);
			br_sha1_out(&ci, u);
			br_sha1_update(&co, u, 20);
			br_sha1_out(&co, u);
			for (int j = 0; j < 20; j++) {
				t[j] ^= u[j];
			}
		}
		size_t off = (size_t)(blk - 1) * 20;
		size_t take = MIN((size_t)20, (size_t)(32 - off));
		memcpy(pmk + off, t, take);
	}
}

static int
aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t len, uint8_t *out)
{
	if (len < 24 || (len & 7u) != 0) {
		return 0;
	}
	size_t n = (len - 8) / 8;
	if (n > 64) {
		return 0;
	}
	br_aes_ct_cbcdec_keys dk;
	br_aes_ct_cbcdec_init(&dk, kek, 16);

	uint8_t a[8];
	memcpy(a, in, 8);
	memcpy(out, in + 8, n * 8);

	for (int j = 5; j >= 0; j--) {
		for (int i = (int)n; i >= 1; i--) {
			uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
			uint8_t blk[16], iv[16];
			memcpy(blk, a, 8);
			for (int k = 0; k < 8; k++) {
				blk[7 - k] ^= (uint8_t)(t & 0xffU);
				t >>= 8;
			}
			memcpy(blk + 8, out + (size_t)(i - 1) * 8, 8);
			memset(iv, 0, sizeof(iv));
			br_aes_ct_cbcdec_run(&dk, iv, blk, 16);
			memcpy(a, blk, 8);
			memcpy(out + (size_t)(i - 1) * 8, blk + 8, 8);
		}
	}
	static const uint8_t rfc3394_iv[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };
	return memcmp(a, rfc3394_iv, 8) == 0;
}

static int
crypto_selftest(void)
{
	static const uint8_t kek[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	static const uint8_t ct[24] = {
		0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47,
		0xae, 0xf3, 0x4b, 0xd8, 0xfb, 0x5a, 0x7b, 0x82,
		0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5,
	};
	static const uint8_t pt[16] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
	};
	static const uint8_t pmk_ref[4] = { 0xf4, 0x2c, 0x6f, 0xc5 };
	uint8_t out[16], pmk[32];
	int a = aes_unwrap(kek, ct, 24, out) && memcmp(out, pt, 16) == 0;
	pbkdf2_pmk("password", 8, (const uint8_t *)"IEEE", 4, pmk);
	int b = memcmp(pmk, pmk_ref, 4) == 0;
	WLOG("crypto selftest: key unwrap %s, pbkdf2 %s", a ? "ok" : "FAILED", b ? "ok" : "FAILED");
	return a && b;
}

/* ---- hyp_assign via sweet_smc ---- */

#define VMID_HLOS       0x3U
#define VMID_MSS_MSA    0xfU
#define VMID_WLAN       0x18U
#define VMID_WLAN_CE    0x19U

static int
wlan_hyp_assign(uint64_t pa, uint64_t size, const uint32_t *src, uint32_t nsrc, const uint32_t *dst, uint32_t ndst)
{
	if (nsrc == 0 || nsrc > 2 || ndst == 0 || ndst > 4) {
		return -1;
	}
	vm_offset_t scratch_va = 0;
	if (kmem_alloc_contig(kernel_map, &scratch_va, PAGE_SIZE, PAGE_MASK, 0, 0, KMA_DATA | KMA_ZERO,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return -1;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)scratch_va);
	if (pn == 0) {
		kmem_free(kernel_map, scratch_va, PAGE_SIZE);
		return -1;
	}
	uint64_t t = ptoa_64(pn);
	uint8_t *vp = (uint8_t *)scratch_va;
	bzero(vp, PAGE_SIZE);

	uint64_t mem[2] = { pa, size };
	struct {
		uint32_t vm, perm;
		uint64_t ctx;
		uint32_t ctx_size, pad;
	} dst_arr[4];
	bzero(dst_arr, sizeof(dst_arr));
	for (uint32_t i = 0; i < ndst; i++) {
		dst_arr[i].vm = dst[i];
		dst_arr[i].perm = 6;
	}
	uint32_t dst_sz = ndst * (uint32_t)sizeof(dst_arr[0]);
	uint64_t ext[4] = { 4ULL, t + 128ULL, dst_sz, 0 };

	memcpy(vp, mem, sizeof(mem));
	memcpy(vp + 64, src, nsrc * sizeof(uint32_t));
	memcpy(vp + 128, dst_arr, dst_sz);
	memcpy(vp + 512, ext, sizeof(ext));
	flush_dcache64((addr64_t)t, PAGE_SIZE, TRUE);

	uint64_t x[8] = {
		0x42000000ULL | (0xcU << 8) | 0x16ULL,
		7ULL | (1ULL << 4) | (1ULL << 8) | (1ULL << 12),
		t, sizeof(mem), t + 64, t + 512, 0, 0,
	};
	sweet_smc(x);
	kmem_free(kernel_map, scratch_va, PAGE_SIZE);
	return x[0] == 0 ? 0 : -1;
}

/* ---- QRTR RX Ring & QMI WLFW (0x45) ---- */

#define WLFW_SERVICE        0x45U
#define WLFW_IND_REGISTER   0x20U
#define WLFW_FW_READY_IND   0x21U
#define WLFW_WLAN_MODE      0x22U
#define WLFW_WLAN_CFG       0x23U
#define WLFW_CAP            0x24U
#define WLFW_BDF_DOWNLOAD   0x25U
#define WLFW_CAL_REPORT     0x26U
#define WLFW_MSA_READY_IND  0x2bU
#define WLFW_PIN_RESULT_IND 0x2cU
#define WLFW_MSA_INFO       0x2dU
#define WLFW_MSA_READY      0x2eU
#define WLFW_MAC_ADDR       0x33U
#define WLFW_HOST_CAP       0x34U
#define WLFW_FW_INIT_IND    0x38U

#define WLFW_CLIENT_ID      0x4b4e454cU
#define MSA_PA              0x8ba00000ULL
#define MSA_SIZE            0x00200000U
#define BDF_PATH            "/private/var/local/fw/modem/bdwlan-redfin.bin"

static LCK_GRP_DECLARE(sw_grp, "sweet_wlan");
static LCK_MTX_DECLARE(sw_q_lock, &sw_grp);
static LCK_MTX_DECLARE(sw_lock, &sw_grp);

static int sw_wake_tok;
static volatile uint32_t sw_woken;

static void
sw_kick(void)
{
	os_atomic_store(&sw_woken, 1u, release);
	thread_wakeup(&sw_wake_tok);
}

static bool
sw_wait_ms(uint32_t sl_ms)
{
	bool kicked = (os_atomic_xchg(&sw_woken, 0u, acq_rel) != 0);
	if (!kicked) {
		uint64_t dl;
		clock_interval_to_deadline(sl_ms, NSEC_PER_MSEC, &dl);
		if (assert_wait_deadline(&sw_wake_tok, THREAD_UNINT, dl) == THREAD_WAITING) {
			if (os_atomic_xchg(&sw_woken, 0u, acq_rel) != 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				kicked = true;
			} else {
				thread_block(THREAD_CONTINUE_NULL);
				kicked = (os_atomic_xchg(&sw_woken, 0u, acq_rel) != 0);
			}
		}
	}
	return kicked;
}

#define SW_Q_CAP    16
#define SW_Q_MAX    2048
struct sw_qslot {
	struct sbb_qrtr_hdr h;
	uint32_t len;
	uint8_t data[SW_Q_MAX];
};
static struct sw_qslot sw_q[SW_Q_CAP];
static uint32_t sw_q_head, sw_q_tail, sw_q_count, sw_q_drop;

void sweet_wlan_qrtr_enqueue(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n);
void sweet_wlan_wake(void);

void
sweet_wlan_qrtr_enqueue(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	if (!sw_enabled || sw_enabled == 0) {
		return;
	}
	if (n > SW_Q_MAX) {
		lck_mtx_lock(&sw_q_lock);
		sw_q_drop++;
		lck_mtx_unlock(&sw_q_lock);
		return;
	}
	lck_mtx_lock(&sw_q_lock);
	if (sw_q_count >= SW_Q_CAP) {
		sw_q_drop++;
		lck_mtx_unlock(&sw_q_lock);
		return;
	}
	struct sw_qslot *s = &sw_q[sw_q_tail];
	s->h = *h;
	s->len = n;
	if (n) {
		memcpy(s->data, d, n);
	}
	sw_q_tail = (sw_q_tail + 1) % SW_Q_CAP;
	sw_q_count++;
	lck_mtx_unlock(&sw_q_lock);
	sw_kick();
}

void
sweet_wlan_wake(void)
{
	if (sw_enabled == 1) {
		sw_kick();
	}
}

struct qmi_buf {
	uint8_t b[7168];
	uint32_t len;
};

static void
qmi_start(struct qmi_buf *q, uint8_t type, uint16_t txn, uint16_t id)
{
	q->b[0] = type;
	memcpy(q->b + 1, &txn, 2);
	memcpy(q->b + 3, &id, 2);
	q->len = 7;
}

static void
qmi_tlv(struct qmi_buf *q, uint8_t tag, const void *val, uint16_t len)
{
	if (q->len + 3 + len > sizeof(q->b)) {
		return;
	}
	q->b[q->len++] = tag;
	memcpy(q->b + q->len, &len, 2);
	q->len += 2;
	if (len) {
		memcpy(q->b + q->len, val, len);
		q->len += len;
	}
}

static void qmi_tlv_u8(struct qmi_buf *q, uint8_t tag, uint8_t v) { qmi_tlv(q, tag, &v, 1); }
static void qmi_tlv_u32(struct qmi_buf *q, uint8_t tag, uint32_t v) { qmi_tlv(q, tag, &v, 4); }
static void qmi_tlv_u64(struct qmi_buf *q, uint8_t tag, uint64_t v) { qmi_tlv(q, tag, &v, 8); }

static uint32_t
qmi_finish(struct qmi_buf *q)
{
	uint16_t plen = (uint16_t)(q->len - 7);
	memcpy(q->b + 5, &plen, 2);
	return q->len;
}

static const uint8_t *
qmi_find(const uint8_t *buf, uint32_t n, uint8_t want_tag, uint16_t *out_len)
{
	if (n < 7) {
		return NULL;
	}
	uint16_t plen;
	memcpy(&plen, buf + 5, 2);
	if (7u + plen > n) {
		plen = (uint16_t)(n - 7u);
	}
	uint32_t o = 7;
	uint32_t end = 7u + plen;
	while (o + 3 <= end) {
		uint8_t tag = buf[o];
		uint16_t tl;
		memcpy(&tl, buf + o + 1, 2);
		if (o + 3u + tl > end) {
			break;
		}
		if (tag == want_tag) {
			if (out_len) {
				*out_len = tl;
			}
			return buf + o + 3;
		}
		o += 3u + tl;
	}
	return NULL;
}

static uint32_t wlfw_node, wlfw_port;
static bool wlfw_up, wlfw_started, wlfw_done, wlfw_fw_ready, wlfw_msa_ready;
static uint32_t wlfw_chip_id, wlfw_chip_fam, wlfw_fw_ver;
static struct {
	uint16_t txn, id;
	bool waiting, done;
	uint8_t buf[SW_Q_MAX];
	uint32_t n;
} wlfw_pend;

/* 1560 (NET-02): Wi-Fi watchdogs & WLFW mode OFF/ON Wi-Fi-only recovery */
#define SW_SCAN_TMO_MS   20000ULL
#define SW_WMI_TMO_MS    10000ULL
#define SW_CE_TMO_MS     15000ULL
#define SW_RECOVER_MIN_MS 5000ULL
#define WLFW_MODE_MISSION 0U
#define WLFW_MODE_OFF     4U

static volatile int sw_recover_req;
static const char *sw_recover_reason = "none";
static uint32_t sw_recover_cnt, sw_bmiss_cnt, sw_kickout_cnt;
static uint32_t sw_wd_scan_tmo, sw_wd_wmi_tmo, sw_wd_ce_tmo;
static uint32_t sw_scan_consec_tmo;
static uint64_t sw_last_recover_ms;
static uint64_t scan_start_ms;
static uint64_t wmi_tx_wait_ms, ce_tx_stuck_ms;

static void wlfw_reset_state(void);
static void wlfw_reset_state_soft(void);

static void
sw_qrtr_process_one(const struct sw_qslot *s)
{
	if (s->h.type == SBB_QRTR_NEW_SERVER && s->len >= 20) {
		uint32_t w[5];
		memcpy(w, s->data, 20);
		if (w[1] == WLFW_SERVICE && !wlfw_up) {
			wlfw_node = w[3];
			wlfw_port = w[4];
			wlfw_up = true;
			WLOG("wlfw: server %#x at %u:%x", WLFW_SERVICE, wlfw_node, wlfw_port);
		}
		return;
	}
	if ((s->h.type == SBB_QRTR_DEL_SERVER && s->len >= 20)) {
		uint32_t w[5];
		memcpy(w, s->data, 20);
		if (w[3] == wlfw_node && w[4] == wlfw_port) {
			WLOG("wlfw: server gone (DEL_SERVER)");
			wlfw_reset_state();
		}
		return;
	}
	if (s->h.type == SBB_QRTR_BYE && s->h.src_node == wlfw_node) {
		WLOG("wlfw: node %u BYE", wlfw_node);
		wlfw_reset_state();
		return;
	}
	if (s->h.type != SBB_QRTR_DATA || s->len < 7) {
		return;
	}
	if (s->h.confirm_rx) {
		uint32_t rt[5] = { SBB_QRTR_RESUME_TX, SBB_NODE_APPS, s->h.dst_port, 0, 0 };
		(void)sbb_qrtr_send(SBB_QRTR_RESUME_TX, s->h.dst_port, s->h.src_node, s->h.src_port, rt, sizeof(rt));
	}
	uint8_t type = s->data[0];
	uint16_t txn, id;
	memcpy(&txn, s->data + 1, 2);
	memcpy(&id, s->data + 3, 2);
	if (type == 0x02U) {
		if (wlfw_pend.waiting && txn == wlfw_pend.txn && s->len <= sizeof(wlfw_pend.buf)) {
			memcpy(wlfw_pend.buf, s->data, s->len);
			wlfw_pend.n = s->len;
			wlfw_pend.done = true;
		}
		return;
	}
	if (type == 0x04U) {
		if (id == WLFW_FW_READY_IND) {
			WLOG("wlfw: < FW READY");
			wlfw_fw_ready = true;
		} else if (id == WLFW_MSA_READY_IND) {
			WLOG("wlfw: < MSA READY");
			wlfw_msa_ready = true;
		} else if (id == WLFW_FW_INIT_IND) {
			WLOG("wlfw: < FW INIT DONE");
		}
	}
}

static void
sw_qrtr_drain(void)
{
	struct sw_qslot slot;
	for (;;) {
		lck_mtx_lock(&sw_q_lock);
		if (sw_q_count == 0) {
			lck_mtx_unlock(&sw_q_lock);
			break;
		}
		slot = sw_q[sw_q_head];
		sw_q_head = (sw_q_head + 1) % SW_Q_CAP;
		sw_q_count--;
		lck_mtx_unlock(&sw_q_lock);
		sw_qrtr_process_one(&slot);
	}
}

static int
wlfw_request(struct qmi_buf *q, uint8_t *resp_buf, uint32_t *resp_n, unsigned ms)
{
	static uint16_t txn = 1;
	uint16_t id;
	memcpy(&id, q->b + 3, 2);
	wlfw_pend.txn = txn;
	memcpy(q->b + 1, &txn, 2);
	txn++;
	if (txn == 0) {
		txn = 1;
	}
	wlfw_pend.id = id;
	wlfw_pend.done = false;
	wlfw_pend.waiting = true;
	uint32_t pkt_len = qmi_finish(q);
	int se = sbb_qrtr_send(SBB_QRTR_DATA, SBB_WLFW_PORT, wlfw_node, wlfw_port, q->b, pkt_len);
	if (se != 0) {
		wlfw_pend.waiting = false;
		WLOG("wlfw: qrtr_send(%#x) failed (%d)", id, se);
		return -1;
	}
	uint64_t deadline = now_ms() + ms;
	while (!wlfw_pend.done && now_ms() < deadline) {
		sw_qrtr_drain();
		if (wlfw_pend.done) {
			break;
		}
		(void)sw_wait_ms(2);
	}
	wlfw_pend.waiting = false;
	if (!wlfw_pend.done) {
		WLOG("wlfw: request %#x timed out", id);
		return -1;
	}
	if (resp_buf && resp_n) {
		memcpy(resp_buf, wlfw_pend.buf, wlfw_pend.n);
		*resp_n = wlfw_pend.n;
	}
	uint16_t rl = 0, result = 0, error = 0;
	const uint8_t *res = qmi_find(wlfw_pend.buf, wlfw_pend.n, 2, &rl);
	if (res && rl >= 4) {
		memcpy(&result, res, 2);
		memcpy(&error, res + 2, 2);
	}
	if (result) {
		WLOG("wlfw: req %#x -> result %u err %u", id, result, error);
		return error ? (int)error : 1;
	}
	return 0;
}

static const uint32_t wlfw_tgt_ce[12][5] = {
	{ 0, 2, 32, 2048, 0 },  { 1, 1, 32, 2048, 0 },  { 2, 1, 64, 2048, 0 },  { 3, 2, 32, 2048, 0 },
	{ 4, 2, 256, 256, 8 },  { 5, 2, 1024, 64, 8 },  { 6, 3, 32, 16384, 0 }, { 7, 4, 0, 0, 8 },
	{ 8, 1, 32, 2048, 0 },  { 9, 1, 32, 2048, 0 },  { 10, 1, 32, 2048, 0 }, { 11, 1, 32, 2048, 0 },
};
static const uint32_t wlfw_svc_map[21][3] = {
	{ 0x104, 2, 3 }, { 0x104, 1, 2 }, { 0x102, 2, 3 }, { 0x102, 1, 2 }, { 0x101, 2, 3 }, { 0x101, 1, 2 },
	{ 0x103, 2, 3 }, { 0x103, 1, 2 }, { 0x100, 2, 3 }, { 0x100, 1, 2 }, { 0x001, 2, 0 }, { 0x001, 1, 2 },
	{ 0xfe00, 2, 0 }, { 0xfe00, 1, 2 }, { 0x300, 2, 4 }, { 0x300, 1, 1 }, { 0xfe00, 2, 5 }, { 0x301, 1, 9 },
	{ 0x302, 1, 10 }, { 0x600, 1, 11 }, { 0, 0, 0 },
};
static const uint16_t wlfw_shadow[12][2] = {
	{ 0, 0x3c }, { 3, 0x3c }, { 4, 0x3c }, { 5, 0x3c }, { 7, 0x3c }, { 1, 0x40 },
	{ 2, 0x40 }, { 7, 0x40 }, { 8, 0x40 }, { 9, 0x40 }, { 10, 0x40 }, { 11, 0x40 },
};

static int
wlfw_bdf_download(void)
{
	size_t len = 0;
	uint8_t *bdf = sw_vfs_read(BDF_PATH, &len, 256U * 1024U);
	if (!bdf) {
		WLOG("wlfw: missing %s", BDF_PATH);
		return -1;
	}
	uint32_t seg = 0;
	int rc = 0;
	struct qmi_buf *q = kalloc_data(sizeof(*q), Z_WAITOK);
	uint8_t *data = kalloc_data(2 + 6144, Z_WAITOK);
	if (!q || !data) {
		if (q) kfree_data(q, sizeof(*q));
		if (data) kfree_data(data, 2 + 6144);
		sw_vfs_free(bdf, len);
		return -1;
	}
	for (size_t off = 0; off < len; seg++) {
		uint16_t chunk = (uint16_t)((len - off > 6144u) ? 6144u : (len - off));
		qmi_start(q, 0x00, 0, WLFW_BDF_DOWNLOAD);
		qmi_tlv_u8(q, 0x01, 1);
		qmi_tlv_u32(q, 0x10, 0);
		qmi_tlv_u32(q, 0x11, (uint32_t)len);
		qmi_tlv_u32(q, 0x12, seg);
		memcpy(data, &chunk, 2);
		memcpy(data + 2, bdf + off, chunk);
		qmi_tlv(q, 0x13, data, (uint16_t)(2 + chunk));
		int end = (off + chunk >= len) ? 1 : 0;
		qmi_tlv_u8(q, 0x14, (uint8_t)end);
		int e = wlfw_request(q, NULL, NULL, end ? 15000U : 10000U);
		if (e && !(end && e == 1)) {
			WLOG("wlfw: BDF seg %u err %d", seg, e);
			rc = -1;
			break;
		}
		off += chunk;
	}
	kfree_data(q, sizeof(*q));
	kfree_data(data, 2 + 6144);
	sw_vfs_free(bdf, len);
	if (rc == 0) {
		WLOG("wlfw: board data sent (%zu bytes, %u segs)", len, seg);
	}
	return rc;
}

static const uint8_t radio_mac[6] = { 0x02, 0x50, 0x49, 0x58, 0x45, 0x4c };

static int
wlfw_start(void)
{
	wlfw_started = true;
	struct qmi_buf *q = kalloc_data(sizeof(*q), Z_WAITOK);
	uint8_t *rbuf = kalloc_data(SW_Q_MAX, Z_WAITOK);
	if (!q || !rbuf) {
		if (q) kfree_data(q, sizeof(*q));
		if (rbuf) kfree_data(rbuf, SW_Q_MAX);
		return -1;
	}
	uint32_t rlen = 0;
	int rc = -1;

	qmi_start(q, 0x00, 0, WLFW_IND_REGISTER);
	qmi_tlv_u8(q, 0x10, 1);
	qmi_tlv_u8(q, 0x13, 1);
	qmi_tlv_u8(q, 0x14, 1);
	qmi_tlv_u32(q, 0x15, WLFW_CLIENT_ID);
	if (wlfw_request(q, rbuf, &rlen, 5000) != 0) {
		goto out;
	}
	uint16_t l = 0;
	const uint8_t *p = qmi_find(rbuf, rlen, 0x10, &l);
	uint64_t fw_status = 0;
	if (p && l >= 8) {
		memcpy(&fw_status, p, 8);
	}
	WLOG("wlfw: ind registered, fw status %#llx", (unsigned long long)fw_status);
	if (fw_status & 2ULL) {
		wlfw_fw_ready = true;
	}
	if (!wlfw_fw_ready) {
		qmi_start(q, 0x00, 0, WLFW_HOST_CAP);
		qmi_tlv_u32(q, 0x10, 0);
		int e = wlfw_request(q, rbuf, &rlen, 5000);
		if (e && e != 0x5e) {
			goto out;
		}
		qmi_start(q, 0x00, 0, WLFW_MSA_INFO);
		qmi_tlv_u64(q, 0x01, MSA_PA);
		qmi_tlv_u32(q, 0x02, MSA_SIZE);
		if (wlfw_request(q, rbuf, &rlen, 5000) != 0) {
			goto out;
		}
		p = qmi_find(rbuf, rlen, 0x03, &l);
		uint32_t nreg = (p && l) ? p[0] : 0;
		for (uint32_t i = 0; i < nreg && 1 + 13 * (i + 1) <= l; i++) {
			uint64_t a;
			uint32_t sz;
			memcpy(&a, p + 1 + 13 * i, 8);
			memcpy(&sz, p + 1 + 13 * i + 8, 4);
			uint8_t sec = p[1 + 13 * i + 12];
			if (a < MSA_PA || a + sz > MSA_PA + MSA_SIZE) {
				goto out;
			}
			sleep_us(20000);
			static const uint32_t src[1] = { VMID_HLOS };
			static const uint32_t dst[3] = { VMID_MSS_MSA, VMID_WLAN, VMID_WLAN_CE };
			int he = wlan_hyp_assign(a, sz, src, 1, dst, sec ? 2U : 3U);
			WLOG("wlfw: MSA %u %llx+%x%s -> %s", i, (unsigned long long)a, sz,
			    sec ? " sec" : "", he ? "already" : "assigned");
		}
		qmi_start(q, 0x00, 0, WLFW_MSA_READY);
		if (wlfw_request(q, rbuf, &rlen, 5000) != 0) {
			goto out;
		}
	}

	qmi_start(q, 0x00, 0, WLFW_CAP);
	if (wlfw_request(q, rbuf, &rlen, 5000) != 0) {
		goto out;
	}
	if ((p = qmi_find(rbuf, rlen, 0x10, &l)) && l >= 8) {
		memcpy(&wlfw_chip_id, p, 4);
		memcpy(&wlfw_chip_fam, p + 4, 4);
	}
	if ((p = qmi_find(rbuf, rlen, 0x13, &l)) && l >= 4) {
		memcpy(&wlfw_fw_ver, p, 4);
	}
	WLOG("wlfw: chip %#x fam %#x fw %#x", wlfw_chip_id, wlfw_chip_fam, wlfw_fw_ver);

	if (!wlfw_fw_ready) {
		uint64_t dl = now_ms() + 5000;
		while (!wlfw_msa_ready && now_ms() < dl) {
			sw_qrtr_drain();
			sleep_us(1000);
		}
		if (wlfw_bdf_download() != 0) {
			goto out;
		}
		qmi_start(q, 0x00, 0, WLFW_MAC_ADDR);
		qmi_tlv(q, 0x10, radio_mac, 6);
		if (wlfw_request(q, rbuf, &rlen, 5000) != 0) {
			goto out;
		}
		qmi_start(q, 0x00, 0, WLFW_CAL_REPORT);
		uint8_t none = 0;
		qmi_tlv(q, 0x01, &none, 1);
		if (wlfw_request(q, rbuf, &rlen, 10000) != 0) {
			goto out;
		}
		dl = now_ms() + 15000ULL;
		while (!wlfw_fw_ready && now_ms() < dl) {
			sw_qrtr_drain();
			if (wlfw_fw_ready) {
				break;
			}
			(void)sw_wait_ms(5);
		}
		if (!wlfw_fw_ready) {
			WLOG("wlfw: no FW READY");
			goto out;
		}
	}

	{
		uint8_t b[1 + 24 * 21];
		qmi_start(q, 0x00, 0, WLFW_WLAN_CFG);
		b[0] = 12;
		for (int i = 0; i < 12; i++) {
			memcpy(b + 1 + 20 * i, wlfw_tgt_ce[i], 20);
		}
		qmi_tlv(q, 0x11, b, 1 + 20 * 12);
		b[0] = 21;
		for (int i = 0; i < 21; i++) {
			memcpy(b + 1 + 12 * i, wlfw_svc_map[i], 12);
		}
		qmi_tlv(q, 0x12, b, 1 + 12 * 21);
		b[0] = 12;
		for (int i = 0; i < 12; i++) {
			memcpy(b + 1 + 4 * i, wlfw_shadow[i], 4);
		}
		qmi_tlv(q, 0x13, b, 1 + 4 * 12);
		if (wlfw_request(q, rbuf, &rlen, 10000) != 0) {
			goto out;
		}
		qmi_start(q, 0x00, 0, WLFW_WLAN_MODE);
		qmi_tlv_u32(q, 0x01, 0);
		qmi_tlv_u8(q, 0x10, 0);
		if (wlfw_request(q, rbuf, &rlen, 10000) != 0) {
			goto out;
		}
		WLOG("wlfw: mission mode on");
		rc = 0;
	}
out:
	kfree_data(q, sizeof(*q));
	kfree_data(rbuf, SW_Q_MAX);
	return rc;
}

static int
wlfw_mode_off(void)
{
	if (!wlfw_up) {
		return -1;
	}
	struct qmi_buf *q = kalloc_data(sizeof(*q), Z_WAITOK);
	uint8_t *rbuf = kalloc_data(SW_Q_MAX, Z_WAITOK);
	if (!q || !rbuf) {
		if (q) kfree_data(q, sizeof(*q));
		if (rbuf) kfree_data(rbuf, SW_Q_MAX);
		return -1;
	}
	uint32_t rlen = 0;
	qmi_start(q, 0x00, 0, WLFW_WLAN_MODE);
	qmi_tlv_u32(q, 0x01, WLFW_MODE_OFF);
	qmi_tlv_u8(q, 0x10, 0);
	int rc = wlfw_request(q, rbuf, &rlen, 5000);
	WLOG("wlfw: mode OFF -> rc %d", rc);
	kfree_data(q, sizeof(*q));
	kfree_data(rbuf, SW_Q_MAX);
	return rc;
}

/* ---- Copy Engines, HTC, WMI, HTT, STA, WPA2 ---- */

#define CE_COUNT        12
#define SR_BASE_LO      0x00U
#define SR_BASE_HI      0x04U
#define SR_SIZE         0x08U
#define DR_BASE_LO      0x0cU
#define DR_BASE_HI      0x10U
#define DR_SIZE         0x14U
#define CTRL1           0x18U
#define CE_HOST_IE      0x2cU
#define CE_HOST_IS      0x30U
#define CE_MISC_IE      0x34U
#define CE_MISC_IS      0x38U
#define CE_HOST_IE_CC   0x01U
#define CE_HOST_IS_ALL  0x1fU
#define CE_MISC_IS_ALL  0x3e0U
#define SR_WR_IDX       0x3cU
#define DR_WR_IDX       0x40U
#define CUR_DRRI        0x48U
#define SRC_WM          0x4cU
#define DST_WM          0x50U
#define WRAP_RRI_LO     0xc004U
#define WRAP_RRI_HI     0xc008U
#define CTRL1_DMAX      0x0000ffffU
#define CTRL1_SRC_SWAP  (1U << 17)
#define CTRL1_DST_SWAP  (1U << 18)
#define CTRL1_RRI_UPD   (1U << 19)
#define ADDR_HI_MASK    0x1fU
#define ATTR_DIS_INTR   0x08U
#define RX_BUF_SIZE     2048U
#define RX_POST         32U
#define TX_SLOTS_MAX    64U
#define CE_DESC         16U

struct ce_attr { uint16_t src_n, src_max, dst_n, flags; };
static const struct ce_attr ce_attr[CE_COUNT] = {
	{ 16, 2048, 0, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 64, 0 }, { 32, 2048, 0, 0 },
	{ 2048, 256, 0, ATTR_DIS_INTR }, { 0, 512, 512, 0 }, { 0, 0, 0, 0 }, { 2, 2048, 2, 0 },
	{ 0, 2048, 128, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 512, 0 }, { 0, 2048, 512, 0 },
};

struct ce_state {
	uint64_t src_pa, dst_pa, rx_pa, tx_pa;
	uint32_t src_n, dst_n, src_wr, dst_wr, dst_sw;
	uint32_t rx, tx, tx_full;
};
static struct ce_state ce[CE_COUNT];
static uint64_t rri_pa;
static bool ce_up;

/* NET-03: SM7250 WCN3990 CE0..CE11 GIC SPI INTIDs (32 + SPI from live.dtb qcom,icnss@18800000). */
static const uint32_t ce_intid[CE_COUNT] = {
	164, 113, 447, 448, 449, 118, 126, 128, 114, 151, 152, 119,
};
static int sw_irq_cfg = 1;
static uint32_t sw_irq_attached_mask;
static uint32_t sw_irq_armed_mask;
static volatile uint32_t sw_irq_pending_mask;
static volatile uint64_t sw_irq_count;

static int ce_host_rx(uint32_t c) { return ce_attr[c].dst_n != 0 && c != 7; }
static int ce_host_tx(uint32_t c) { return c == 0 || c == 3 || c == 4; }
static uint32_t ce_tx_slots(uint32_t c) { return MIN(ce[c].src_n, (uint32_t)TX_SLOTS_MAX); }
static uint32_t ce_tx_sz(uint32_t c) { return ce_attr[c].src_max; }
static uint32_t ce_pow2(uint32_t n) { uint32_t p = 1; while (p < n) p <<= 1; return p; }
static uint32_t ce_rd(uint32_t c, uint32_t o) { return rd32(CE_PA + (uint64_t)c * 0x1000ULL + o); }
static void ce_wr(uint32_t c, uint32_t o, uint32_t v) { wr32(CE_PA + (uint64_t)c * 0x1000ULL + o, v); }

static void
sw_ce_irq(void *arg)
{
	uint32_t c = (uint32_t)(uintptr_t)arg;
	if (c < CE_COUNT) {
		sweet_spi_mask(ce_intid[c], true);
		os_atomic_or(&sw_irq_pending_mask, 1u << c, release);
	}
	os_atomic_inc(&sw_irq_count, relaxed);
	sw_kick();
}

static void
sw_ce_irq_attach_once(void)
{
	if (sw_irq_attached_mask != 0) {
		return;
	}
	uint32_t mask = 0;
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		if (!ce_host_rx(c)) {
			continue;
		}
		ce_wr(c, CE_HOST_IE, 0);
		ce_wr(c, CE_MISC_IE, 0);
		ce_wr(c, CE_HOST_IS, CE_HOST_IS_ALL);
		ce_wr(c, CE_MISC_IS, CE_MISC_IS_ALL);
		if (sweet_spi_attach(ce_intid[c], false, sw_ce_irq, (void *)(uintptr_t)c)) {
			sweet_spi_mask(ce_intid[c], true);
			mask |= (1u << c);
		}
	}
	sw_irq_attached_mask = mask;
	sw_irq_armed_mask = 0;
	WLOG("ce: attached RX CE IRQs mask=%#x", mask);
}

static void
sw_ce_irq_disarm(void)
{
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		if (sw_irq_attached_mask & (1u << c)) {
			sweet_spi_mask(ce_intid[c], true);
		}
		if (ce_up && ce_host_rx(c)) {
			ce_wr(c, CE_HOST_IE, 0);
			ce_wr(c, CE_HOST_IS, CE_HOST_IS_ALL);
		}
	}
	sw_irq_armed_mask = 0;
}

static void
sw_ce_irq_arm(void)
{
	if (!ce_up || sw_irq_attached_mask == 0) {
		return;
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		if (!(sw_irq_attached_mask & (1u << c))) {
			continue;
		}
		ce_wr(c, CE_HOST_IS, CE_HOST_IS_ALL);
		ce_wr(c, CE_MISC_IS, CE_MISC_IS_ALL);
		ce_wr(c, CE_HOST_IE, CE_HOST_IE_CC);
		(void)ce_rd(c, CE_HOST_IE);
	}
	/* Re-check RRI after clearing HOST_IS to close any race before unmasking GIC SPIs. */
	uint32_t rri[CE_COUNT];
	mem_rd(rri_pa, rri, sizeof(rri));
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		if (!(sw_irq_attached_mask & (1u << c))) {
			continue;
		}
		if (((rri[c] >> 16) & (ce[c].dst_n - 1)) != ce[c].dst_sw) {
			sw_kick();
			return;
		}
	}
	os_atomic_store(&sw_irq_pending_mask, 0u, relaxed);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		if (sw_irq_attached_mask & (1u << c)) {
			sweet_spi_mask(ce_intid[c], false);
		}
	}
	sw_irq_armed_mask = sw_irq_attached_mask;
}

static void
desc_put(uint64_t pa, uint64_t addr, uint16_t nbytes, uint16_t flags)
{
	uint32_t w[4] = { (uint32_t)addr, (uint32_t)(addr >> 32) & ADDR_HI_MASK, (uint32_t)nbytes | ((uint32_t)flags << 16), 0 };
	mem_wr(pa, w, sizeof(w));
}

static void
ce_post(uint32_t c)
{
	struct ce_state *s = &ce[c];
	uint32_t slot = s->dst_wr;
	desc_put(s->dst_pa + (uint64_t)slot * CE_DESC, s->rx_pa + (uint64_t)(slot % RX_POST) * RX_BUF_SIZE, 0, 0);
	s->dst_wr = (slot + 1) & (s->dst_n - 1);
}

static int
ce_start(void)
{
	if (ce_up) {
		return 0;
	}
	if (!sw_smmu_ok) {
		WLOG("ce: SMMU not ready");
		return -1;
	}
	rri_pa = pool_alloc(0x1000);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		s->src_n = ce_attr[c].src_n ? ce_pow2(ce_attr[c].src_n) : 0;
		s->dst_n = ce_attr[c].dst_n ? ce_pow2(ce_attr[c].dst_n) : 0;
		if (s->src_n) s->src_pa = pool_alloc((uint64_t)s->src_n * CE_DESC);
		if (s->dst_n) s->dst_pa = pool_alloc((uint64_t)s->dst_n * CE_DESC);
		if (ce_host_rx(c)) s->rx_pa = pool_alloc(RX_POST * RX_BUF_SIZE);
		if (ce_host_tx(c)) s->tx_pa = pool_alloc((uint64_t)ce_tx_slots(c) * ce_tx_sz(c));
		if ((s->src_n && !s->src_pa) || (s->dst_n && !s->dst_pa) ||
		    (ce_host_rx(c) && !s->rx_pa) || (ce_host_tx(c) && !s->tx_pa) || !rri_pa) {
			WLOG("ce: out of pool memory");
			return -1;
		}
	}
	wr32(CE_PA + WRAP_RRI_LO, (uint32_t)rri_pa);
	wr32(CE_PA + WRAP_RRI_HI, (uint32_t)(rri_pa >> 32) & ADDR_HI_MASK);
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		ce_wr(c, CTRL1, ce_rd(c, CTRL1) | CTRL1_RRI_UPD);
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (s->src_n) {
			s->src_wr = ce_rd(c, SR_WR_IDX) & (s->src_n - 1);
			ce_wr(c, SR_BASE_LO, (uint32_t)s->src_pa);
			ce_wr(c, SR_BASE_HI, (uint32_t)(s->src_pa >> 32) & ADDR_HI_MASK);
			ce_wr(c, SR_SIZE, s->src_n);
			ce_wr(c, CTRL1, (ce_rd(c, CTRL1) & ~(CTRL1_DMAX | CTRL1_SRC_SWAP)) | ce_attr[c].src_max);
			ce_wr(c, SRC_WM, s->src_n);
		}
		if (s->dst_n) {
			s->dst_sw = ce_rd(c, CUR_DRRI) & (s->dst_n - 1);
			s->dst_wr = ce_rd(c, DR_WR_IDX) & (s->dst_n - 1);
			ce_wr(c, DR_BASE_LO, (uint32_t)s->dst_pa);
			ce_wr(c, DR_BASE_HI, (ce_rd(c, DR_BASE_HI) & ~ADDR_HI_MASK) | ((uint32_t)(s->dst_pa >> 32) & ADDR_HI_MASK));
			ce_wr(c, DR_SIZE, s->dst_n);
			ce_wr(c, CTRL1, ce_rd(c, CTRL1) & ~CTRL1_DST_SWAP);
			ce_wr(c, DST_WM, s->dst_n);
		}
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		if (!ce_host_rx(c)) {
			continue;
		}
		for (uint32_t i = 0; i < RX_POST; i++) {
			ce_post(c);
		}
		ce_wr(c, DR_WR_IDX, ce[c].dst_wr);
	}
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		ce_wr(c, CE_HOST_IE, 0);
		ce_wr(c, CE_MISC_IE, 0);
		ce_wr(c, CE_HOST_IS, CE_HOST_IS_ALL);
		ce_wr(c, CE_MISC_IS, CE_MISC_IS_ALL);
	}
	sw_ce_irq_attach_once();
	ce_up = true;
	WLOG("ce: %u rings programmed", CE_COUNT);
	return 0;
}

static int
ce_send(uint32_t c, const void *data, uint32_t len, uint32_t transfer_id)
{
	if (!ce_up || c >= CE_COUNT || !ce_host_tx(c) || len > ce_tx_sz(c)) {
		return -1;
	}
	struct ce_state *s = &ce[c];
	uint32_t mask = s->src_n - 1;
	uint32_t sw = rd32(rri_pa + 4ULL * c) & 0xffffU;
	if (((sw - 1 - s->src_wr) & mask) == 0 || ((s->src_wr - sw) & mask) >= ce_tx_slots(c) - 1) {
		s->tx_full++;
		if (!ce_tx_stuck_ms) {
			ce_tx_stuck_ms = now_ms();
		}
		return -1;
	}
	ce_tx_stuck_ms = 0;
	uint32_t slot = s->src_wr;
	uint64_t bpa = s->tx_pa + (uint64_t)(slot % ce_tx_slots(c)) * ce_tx_sz(c);
	mem_wr(bpa, data, len);
	desc_put(s->src_pa + (uint64_t)slot * CE_DESC, bpa, (uint16_t)len, (uint16_t)((transfer_id << 4) & 0xfff0U));
	s->src_wr = (slot + 1) & mask;
	s->tx++;
	wr32(SHADOW_PA + 4ULL * c, s->src_wr);
	return 0;
}

/* ---- HTC ---- */

#define HTC_MSG_READY             1
#define HTC_MSG_CONNECT           2
#define HTC_MSG_CONNECT_RESP      3
#define HTC_MSG_SETUP_COMPLETE_EX 5
#define HTC_FLAG_NEED_CREDIT_UPD  0x01
#define HTC_FLAG_TRAILER          0x02
#define HTC_CONN_NO_CREDIT_FLOW   0x0008
#define SVC_RSVD_CTRL             0x0001
#define SVC_WMI_CONTROL           0x0100
#define SVC_HTT_DATA              0x0300
#define EP_MAX                    8

struct htc_hdr {
	uint8_t eid, flags;
	uint16_t len;
	uint8_t trailer, seq;
	uint16_t pad;
} __attribute__((packed));

struct htc_ep {
	uint16_t svc, max_msg;
	uint8_t ul, dl, seq, credits, up, credit_flow;
	uint32_t rx;
};
static struct htc_ep ep[EP_MAX];
static uint8_t wmi_eid = 0xff, htt_eid = 0xff;
static int htc_ready, htc_setup;

static int
htc_send(uint8_t eid, const void *payload, uint32_t len)
{
	static uint8_t b[2048];
	struct htc_hdr *h = (struct htc_hdr *)b;
	if (eid >= EP_MAX || len + sizeof(*h) > sizeof(b)) {
		return -1;
	}
	struct htc_ep *e = &ep[eid];
	if (e->credit_flow) {
		if (e->credits == 0) {
			return -1;
		}
		e->credits--;
	}
	memset(h, 0, sizeof(*h));
	h->eid = eid;
	h->len = (uint16_t)len;
	h->flags = e->credit_flow ? HTC_FLAG_NEED_CREDIT_UPD : 0;
	h->seq = e->seq++;
	memcpy(b + sizeof(*h), payload, len);
	if (ce_send(e->ul, b, (uint32_t)sizeof(*h) + len, eid)) {
		return -1;
	}
	return 0;
}

static void
htc_connect(uint16_t svc)
{
	uint8_t m[8] = { 0 };
	uint16_t id = HTC_MSG_CONNECT;
	uint16_t flags = (svc == SVC_WMI_CONTROL) ? (uint16_t)(1U << 8) : HTC_CONN_NO_CREDIT_FLOW;
	memcpy(m, &id, 2);
	memcpy(m + 2, &svc, 2);
	memcpy(m + 4, &flags, 2);
	htc_send(0, m, sizeof(m));
}

#define WMIQ_LEN 32
#define WMIQ_MAX 2040
static uint8_t wmiq[WMIQ_LEN][WMIQ_MAX];
static uint16_t wmiq_len[WMIQ_LEN];
static uint32_t wmiq_head, wmiq_tail;

static void
wmiq_pump(void)
{
	while (wmiq_head != wmiq_tail && wmi_eid != 0xff && ep[wmi_eid].credits != 0) {
		uint32_t i = wmiq_head % WMIQ_LEN;
		if (htc_send(wmi_eid, wmiq[i], wmiq_len[i])) {
			break;
		}
		wmiq_head++;
	}
}

static int
htc_wmi_send(const void *data, uint32_t len)
{
	if (wmi_eid == 0xff || len > WMIQ_MAX) {
		return -1;
	}
	if (wmiq_head == wmiq_tail && ep[wmi_eid].credits != 0) {
		return htc_send(wmi_eid, data, len);
	}
	if (wmiq_tail - wmiq_head >= WMIQ_LEN) {
		return -1;
	}
	if (!wmi_tx_wait_ms) {
		wmi_tx_wait_ms = now_ms();
	}
	uint32_t i = wmiq_tail++ % WMIQ_LEN;
	memcpy(wmiq[i], data, len);
	wmiq_len[i] = (uint16_t)len;
	return 0;
}

static void wmi_rx(const uint8_t *d, uint32_t len);
static void htt_rx(const uint8_t *p, uint32_t len);

static void
htc_rx(uint32_t c, const uint8_t *d, uint32_t len)
{
	struct htc_hdr h;
	if (len < sizeof(h)) {
		return;
	}
	memcpy(&h, d, sizeof(h));
	const uint8_t *p = d + sizeof(h);
	uint32_t plen = MIN((uint32_t)h.len, len - (uint32_t)sizeof(h));
	if ((h.flags & HTC_FLAG_TRAILER) && h.trailer <= plen) {
		const uint8_t *t = p + plen - h.trailer;
		for (uint32_t o = 0; o + 2 <= h.trailer && o + 2 + t[o + 1] <= h.trailer; o += 2 + t[o + 1]) {
			if (t[o] != 1) {
				continue;
			}
			for (uint32_t i = 0; i + 1 < t[o + 1]; i += 2) {
				if (t[o + 2 + i] < EP_MAX) {
					ep[t[o + 2 + i]].credits = (uint8_t)(ep[t[o + 2 + i]].credits + t[o + 3 + i]);
				}
			}
		}
		plen -= h.trailer;
		wmiq_pump();
	}
	if (h.eid < EP_MAX) {
		ep[h.eid].rx++;
	}
	if (h.eid == 0) {
		uint16_t msg = 0;
		if (plen >= 2) {
			memcpy(&msg, p, 2);
		}
		if (msg == HTC_MSG_READY && plen >= 8) {
			htc_ready = 1;
			ep[0].svc = SVC_RSVD_CTRL;
			ep[0].ul = 0;
			ep[0].dl = 2;
			ep[0].up = 1;
			WLOG("htc: READY on ce%u", c);
			htc_connect(SVC_HTT_DATA);
		} else if (msg == HTC_MSG_CONNECT_RESP && plen >= 8) {
			uint16_t svc, max;
			memcpy(&svc, p + 2, 2);
			memcpy(&max, p + 6, 2);
			uint8_t status = p[4], eid = p[5];
			if (status != 0 || eid >= EP_MAX) {
				return;
			}
			ep[eid].svc = svc;
			ep[eid].max_msg = max;
			ep[eid].ul = (svc == SVC_WMI_CONTROL) ? 3 : 4;
			ep[eid].dl = (svc == SVC_WMI_CONTROL) ? 2 : 1;
			ep[eid].up = 1;
			ep[eid].credit_flow = (svc == SVC_WMI_CONTROL);
			ep[eid].credits = ep[eid].credit_flow ? 1 : 0;
			if (svc == SVC_HTT_DATA) {
				htt_eid = eid;
				htc_connect(SVC_WMI_CONTROL);
			} else if (svc == SVC_WMI_CONTROL) {
				wmi_eid = eid;
				uint8_t m[12] = { 0 };
				uint16_t id = HTC_MSG_SETUP_COMPLETE_EX;
				memcpy(m, &id, 2);
				htc_setup = !htc_send(0, m, sizeof(m));
			}
		}
	} else if (h.eid == wmi_eid) {
		wmi_rx(p, plen);
	} else if (h.eid == htt_eid) {
		htt_rx(p, plen);
	}
}

/* ---- WMI (TLV) ---- */

#define WMI_EV_SERVICE_READY     0x1U
#define WMI_EV_READY             0x2U
#define WMI_EV_SERVICE_AVAILABLE 0x3U
#define WMI_EV_SCAN              0x3001U
#define WMI_EV_MGMT_RX           0x7001U
#define WMI_CMD_INIT             0x1U
#define CMD_START_SCAN           0x3001U
#define CMD_SCAN_CHAN_LIST       0x3003U
#define CMD_VDEV_CREATE          0x5001U
#define TAG_ARRAY_UINT32         0x10U
#define TAG_ARRAY_BYTE           0x11U
#define TAG_ARRAY_STRUCT         0x12U
#define TAG_ARRAY_FIXED_STRUCT   0x13U
#define TAG_SERVICE_READY        0x20U
#define TAG_HOST_MEM_REQ         0x22U
#define TAG_READY_EVENT          0x23U
#define TAG_SCAN_EVENT           0x24U
#define TAG_MGMT_RX_HDR          0x2cU
#define TAG_INIT_CMD             0x4aU
#define TAG_RESOURCE_CONFIG      0x4bU
#define TAG_HOST_MEM_CHUNK       0x4cU
#define TAG_START_SCAN_CMD       0x4dU
#define TAG_SCAN_CHAN_LIST_CMD   0x4fU
#define TAG_CHANNEL              0x50U
#define TAG_VDEV_CREATE_CMD      0x56U
#define TAG_SERVICE_AVAILABLE    0x22fU
#define ABI_VER0                 0x01000000U
#define ABI_VER1                 53U
#define ABI_NS0                  0x5f414351U
#define ABI_NS1                  0x00004c4dU
#define SVC_RX_FULL_REORDER      65U
#define SVC_EXTEND_ADDRESS       179U
#define NUM_PEERS                33U
#define NUM_VDEVS                4U
#define MAX_MEM_REQS             8U
#define MAX_MEM_TOTAL            (4U << 20)

struct wmi_mem_req { uint32_t req_id, unit_size, num_unit_info, num_units; };
static uint32_t wmi_svc_map[32], wmi_svc_ext[4], wmi_nreq;
static struct wmi_mem_req wmi_req[MAX_MEM_REQS];
static int wmi_init_sent, wmi_ready, wmi_seen_bmap, wmi_seen_reqs;
static uint32_t wmi_eeprom_rd = 0xffffffffU;
static uint8_t wmi_mac[6];
static uint32_t wmi_rf_chains, wmi_ht_cap_info;

static int wmi_svc(uint32_t bit)
{
	if (bit < 128) {
		return (wmi_svc_map[bit / 4] & (1U << (bit % 4))) != 0;
	}
	bit -= 128;
	return bit < 128 && (wmi_svc_ext[bit / 32] & (1U << (bit % 32))) != 0;
}

static uint8_t *put_tlv(uint8_t *p, uint16_t tag, uint32_t len)
{
	uint16_t l = (uint16_t)len;
	memcpy(p, &l, 2);
	memcpy(p + 2, &tag, 2);
	return p + 4;
}
static uint8_t *put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); return p + 2; }
static uint8_t *put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); return p + 4; }
static uint8_t *put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); return p + 8; }

static int
wmi_send(uint32_t cmd, const void *tlvs, uint32_t len)
{
	static uint8_t m[2048];
	if (len + 4 > sizeof(m)) {
		return -1;
	}
	put32(m, cmd & 0xffffffU);
	memcpy(m + 4, tlvs, len);
	return htc_wmi_send(m, len + 4);
}

static void
wmi_svc_ready(const uint8_t *p, uint32_t len)
{
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, p + o, 2);
		memcpy(&tag, p + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		const uint8_t *v = p + o + 4;
		if (tag == TAG_SERVICE_READY && l >= 40) {
			memcpy(&wmi_rf_chains, v + 36, 4);
			if (l >= 44) {
				memcpy(&wmi_ht_cap_info, v + 40, 4);
			}
		} else if (tag == 0x21U && l >= 4) {
			memcpy(&wmi_eeprom_rd, v, 4);
		} else if (tag == TAG_ARRAY_UINT32 && !wmi_seen_bmap) {
			wmi_seen_bmap = 1;
			memcpy(wmi_svc_map, v, MIN((uint32_t)l, (uint32_t)sizeof(wmi_svc_map)));
		} else if (tag == TAG_ARRAY_STRUCT && !wmi_seen_reqs) {
			wmi_seen_reqs = 1;
			for (uint32_t q = 0; q + 4 <= l;) {
				uint16_t ql, qt;
				memcpy(&ql, v + q, 2);
				memcpy(&qt, v + q + 2, 2);
				if (q + 4 + ql > l) {
					break;
				}
				if (qt == TAG_HOST_MEM_REQ && ql >= sizeof(struct wmi_mem_req) && wmi_nreq < MAX_MEM_REQS) {
					memcpy(&wmi_req[wmi_nreq++], v + q + 4, sizeof(struct wmi_mem_req));
				}
				q += 4 + ql;
			}
		}
		o += 4 + l;
	}
}

static void
wmi_send_init(void)
{
	static uint8_t m[1024];
	uint8_t *p = m;
	uint32_t total = 0, n = wmi_nreq, len[MAX_MEM_REQS];
	uint64_t pa = 0;

	for (uint32_t i = 0; i < n; i++) {
		uint32_t units = wmi_req[i].num_units;
		if (wmi_req[i].num_unit_info & 6U) {
			units = NUM_PEERS + 1;
		} else if (wmi_req[i].num_unit_info & 1U) {
			units = NUM_VDEVS + 1;
		}
		len[i] = units * ((wmi_req[i].unit_size + 3U) & ~3U);
		total += (len[i] + 0xfffU) & ~0xfffU;
	}
	if (total && (total > MAX_MEM_TOTAL || !(pa = pool_alloc(total)))) {
		n = 0;
	}
	memset(m, 0, sizeof(m));
	p = put_tlv(p, TAG_INIT_CMD, 28);
	p = put32(p, ABI_VER0);
	p = put32(p, ABI_VER1);
	p = put32(p, ABI_NS0);
	p = put32(p, ABI_NS1);
	p = put32(p, 0);
	p = put32(p, 0);
	p = put32(p, n);
	uint32_t rc[44] = { 0 };
	rc[0] = NUM_VDEVS;
	rc[1] = NUM_PEERS;
	if (wmi_svc(SVC_RX_FULL_REORDER)) {
		rc[2] = NUM_VDEVS;
		rc[3] = NUM_VDEVS;
	}
	rc[4] = 2;
	rc[5] = 33 * 2;
	rc[6] = 16;
	rc[7] = 0x7;
	rc[8] = 0x7;
	rc[9] = 0x64; rc[10] = 0x64; rc[11] = 0x64; rc[12] = 0x28;
	rc[13] = 1;
	rc[14] = 4;
	rc[15] = NUM_VDEVS;
	rc[16] = NUM_VDEVS;
	rc[17] = 8;
	rc[21] = 0x400;
	rc[22] = 2;
	rc[27] = 2;
	rc[28] = 1024 + 32;
	rc[29] = 2;
	rc[30] = 1;
	rc[31] = 0x20;
	rc[32] = 2;
	rc[33] = 5;
	rc[34] = 22;
	rc[35] = 6;
	rc[37] = 1;
	rc[38] = 1;
	rc[43] = 1U << 9;
	p = put_tlv(p, TAG_RESOURCE_CONFIG, sizeof(rc));
	memcpy(p, rc, sizeof(rc));
	p += sizeof(rc);
	p = put_tlv(p, TAG_ARRAY_STRUCT, n * 20);
	for (uint32_t i = 0, off = 0; i < n; i++) {
		uint64_t cpa = pa + off;
		off += (len[i] + 0xfffU) & ~0xfffU;
		uint8_t *c = put_tlv(p, TAG_HOST_MEM_CHUNK, 16);
		c = put32(c, wmi_req[i].req_id);
		c = put32(c, (uint32_t)cpa);
		c = put32(c, len[i]);
		put32(c, wmi_svc(SVC_EXTEND_ADDRESS) ? (uint32_t)(cpa >> 32) : 0);
		p += 20;
	}
	wmi_init_sent = !wmi_send(WMI_CMD_INIT, m, (uint32_t)(p - m));
	WLOG("wmi: INIT (%u chunks, %u B) %s", n, total, wmi_init_sent ? "ok" : "FAIL");
}

/* ---- Passive scan & BSS list ---- */

static const uint16_t scan_freqs[] = {
	2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
	5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
	5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
	5745, 5765, 5785, 5805, 5825,
};
#define NFREQ ((uint32_t)(sizeof(scan_freqs) / sizeof(scan_freqs[0])))
#define NBSS  64

struct sw_bss {
	uint8_t bssid[6];
	uint8_t raw_ssid[32], raw_ssid_len;
	uint8_t chan;
	int8_t rssi;
	uint16_t seen, capab, freq, bintval, ie_len;
	uint8_t ie[768];
	uint64_t last_ms;
};
static struct sw_bss bss[NBSS];
static uint32_t nbss, scans, scan_frames;
static int scan_started, scanning;
static uint64_t next_scan_ms;

static int w_pdev_param(uint32_t param, uint32_t value);

static int
scan_send_start(void)
{
	static uint8_t m[512];
	uint8_t *p = m, *c;
	uint32_t nsf = sw_cfg_nsf ? sw_cfg_nsf : NFREQ;

	memset(m, 0, sizeof(m));
	c = put_tlv(p, TAG_START_SCAN_CMD, 100);
	c = put32(c, 0xa000U | (scans + 1));
	c = put32(c, 0xa000U | 1U);
	c = put32(c, 0);
	c = put32(c, 1);
	c = put32(c, 0x001 | 0x002 | 0x004 | 0x008 | 0x100 | 0x010);
	c = put32(c, 50);
	c = put32(c, 150);
	c = put32(c, 50);
	c = put32(c, 500);
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 20000);
	c = put32(c, 5);
	c = put32(c, (0x01 | 0x10) ^ 0x20);
	c = put32(c, 0);
	c = put32(c, nsf);
	c = put32(c, 1);
	c = put32(c, 0);
	c = put32(c, 0);
	c = put32(c, 3);
	p = c + 16;
	c = put_tlv(p, TAG_ARRAY_UINT32, nsf * 4);
	for (uint32_t i = 0; i < nsf; i++) {
		c = put32(c, sw_cfg_nsf ? sw_cfg_sf[i] : scan_freqs[i]);
	}
	p = put_tlv(c, TAG_ARRAY_FIXED_STRUCT, 0);
	c = put_tlv(p, TAG_ARRAY_FIXED_STRUCT, 8);
	memset(c, 0xff, 6);
	p = put_tlv(c + 8, TAG_ARRAY_BYTE, 0);
	return wmi_send(CMD_START_SCAN, m, (uint32_t)(p - m));
}

static void
scan_start(void)
{
	static uint8_t m[1536];
	uint8_t *p = m, *c;

	if (scan_started) {
		return;
	}
	scan_started = 1;
	if (!(sw_cfg_steps & 0x200U)) {
		uint8_t rd[4 + 24] = { 0 }, *q = put_tlv(rd, 0x51, 24);
		uint32_t code = (wmi_eeprom_rd != 0xffffffffU) ? (wmi_eeprom_rd & 0xffffU) : 0;
		q = put32(q, 0);
		q = put32(q, code);
		q = put32(q, code);
		q = put32(q, code);
		q = put32(q, 0x10);
		put32(q, 0x10);
		(void)wmi_send(0x4001, rd, sizeof(rd));

		uint32_t mask = (wmi_rf_chains >= 1 && wmi_rf_chains <= 3) ? (1U << wmi_rf_chains) - 1U : 3U;
		static const uint32_t pp[][2] = { { 0x22, 1 }, { 0x0a, 1 }, { 0x2c, 1 }, { 0x23, 0 }, { 0x25, 1 } };
		for (uint32_t i = 0; i < sizeof(pp) / sizeof(pp[0]); i++) {
			w_pdev_param(pp[i][0], pp[i][1]);
		}
		w_pdev_param(1, mask);
		w_pdev_param(2, mask);

		p = put32(put_tlv(p, TAG_SCAN_CHAN_LIST_CMD, 4), NFREQ);
		p = put_tlv(p, TAG_ARRAY_STRUCT, NFREQ * (4 + 24));
		for (uint32_t i = 0; i < NFREQ; i++) {
			uint32_t mode = scan_freqs[i] < 4000 ? 1 : 0;
			int tx_ok = (scan_freqs[i] >= 2412 && scan_freqs[i] <= 2462) ||
			    (scan_freqs[i] >= 5180 && scan_freqs[i] <= 5240);
			uint32_t flags = mode | (tx_ok ? 0 : (1U << 7)) | (1U << 11) |
			    (scan_freqs[i] < 4000 ? 0 : (1U << 12));
			c = put_tlv(p, TAG_CHANNEL, 24);
			c = put32(c, scan_freqs[i]);
			c = put32(c, scan_freqs[i]);
			c = put32(c, 0);
			c = put32(c, flags);
			c = put32(c, (40U << 8) | (40U << 16));
			p = put32(c, 40U << 8);
		}
		(void)wmi_send(CMD_SCAN_CHAN_LIST, m, (uint32_t)(p - m));
	}

	uint8_t v[4 + 20] = { 0 };
	c = put_tlv(v, TAG_VDEV_CREATE_CMD, 20);
	c = put32(c, 0);
	c = put32(c, 2);
	c = put32(c, 0);
	memcpy(c, radio_mac, 6);
	(void)wmi_send(CMD_VDEV_CREATE, v, sizeof(v));

	{
		uint32_t nss = (wmi_rf_chains >= 1 && wmi_rf_chains <= 3) ? wmi_rf_chains : 2;
		uint8_t vp[4 + 12], *q = put_tlv(vp, 0x5f, 12);
		q = put32(q, 0);
		q = put32(q, 0x22);
		put32(q, nss);
		(void)wmi_send(0x5008, vp, sizeof(vp));
	}
	if (sw_cfg_steps & 1U) {
		uint8_t ka[4 + 16 + 4 + 16] = { 0 }, *q = put_tlv(ka, 0x7f, 16);
		q = put32(q, 0);
		q = put32(q, 1);
		q = put32(q, 1);
		q = put32(q, 0);
		put_tlv(q, 0x80, 16);
		(void)wmi_send(0x1c005, ka, sizeof(ka));
	}
	if (sw_cfg_steps & 2U) {
		static const uint32_t ps[3][2] = { { 0, 0 }, { 1, 1 }, { 2, 0 } };
		for (int i = 0; i < 3; i++) {
			uint8_t pm[4 + 12], *q = put_tlv(pm, 0x6d, 12);
			q = put32(q, 0);
			q = put32(q, ps[i][0]);
			put32(q, ps[i][1]);
			(void)wmi_send(0x9002, pm, sizeof(pm));
		}
	}
	if (sw_cfg_steps & 4U) {
		uint8_t rm[4 + 12], *q = put_tlv(rm, 0x5f, 12);
		q = put32(q, 0);
		q = put32(q, 1);
		put32(q, 0xffffffffU);
		(void)wmi_send(0x5008, rm, sizeof(rm));
	}
	scanning = !scan_send_start();
	scan_start_ms = scanning ? now_ms() : 0;
	WLOG("scan: vdev 0 + initial passive scan %s", scanning ? "started" : "FAIL");
}

static bool sw_hello_pend;

static void
scan_event(const uint8_t *t, uint32_t len)
{
	uint16_t tag;
	uint32_t e[6];
	if (len < 4 + sizeof(e)) {
		return;
	}
	memcpy(&tag, t + 2, 2);
	if (tag != TAG_SCAN_EVENT) {
		return;
	}
	memcpy(e, t + 4, sizeof(e));
	if (e[0] == 0x008 || e[0] == 0x100 || e[0] == 0x004) {
		return;
	}
	if (e[0] == 0x002 || e[0] == 0x040 || e[0] == 0x010) {
		scanning = 0;
		scan_start_ms = 0;
		sw_scan_consec_tmo = 0;
		scans++;
		if (!sw_hello_sent) {
			sw_hello_pend = true;
		}
		next_scan_ms = scans < 3 ? now_ms() + 10000ULL : 0;
		WLOG("scan %u done (ev %#x): %u bss, %u frames", scans, e[0], nbss, scan_frames);
	}
}

/* ---- HTT ---- */

#define H2T_VERSION_REQ         0
#define H2T_RX_RING_CFG         2
#define H2T_AGGR_CFG            5
#define H2T_FRAG_DESC_BANK_CFG  6
#define T2H_VERSION_CONF        0x00
#define T2H_PEER_MAP            0x03
#define T2H_PEER_UNMAP          0x04
#define T2H_TX_COMPL_IND        0x07
#define T2H_RX_IN_ORD_PADDR_IND 0x12
#define HTT_RING_SIZE           256U
#define HTT_BUF_SIZE            2048U
#define HTT_MAX_PENDING_TX      (1024U + 32U)
#define HTT_EXT_DESC_SIZE       72U
#define OFF_ATTENTION           1
#define OFF_FRAG_INFO           2
#define OFF_MPDU_START          4
#define OFF_MSDU_START          7
#define OFF_MSDU_END            12
#define OFF_MPDU_END            26
#define OFF_PPDU_START          27
#define OFF_PPDU_END            37
#define OFF_HDR_STATUS          74
#define OFF_MSDU_PAYLOAD        90

static uint64_t htt_ring_pa, htt_idx_pa, htt_bank_pa, htt_buf_pa;
static uint32_t htt_alloc, htt_state, htt_msgs, htt_msdus;
static uint64_t htt_req_ms;

static int htt_send(const void *d, uint32_t len) { return htt_eid == 0xff ? -1 : htc_send(htt_eid, d, len); }

static void
htt_post(uint64_t pa)
{
	wr32(pa + 4 * OFF_ATTENTION, 0);
	mem_wr(htt_ring_pa + 8ULL * htt_alloc, &pa, 8);
	htt_alloc = (htt_alloc + 1) & (HTT_RING_SIZE - 1);
}

static void htt_publish(void) { wr32(htt_idx_pa, htt_alloc); }

static void
htt_configure(const char *why)
{
	uint8_t m[64] = { 0 }, *p = m;
	htt_state = 2;
	*p++ = H2T_FRAG_DESC_BANK_CFG;
	*p++ = 0;
	*p++ = 1;
	*p++ = HTT_EXT_DESC_SIZE;
	p = put64(p, htt_bank_pa);
	p += 3 * 8;
	p = put16(p, 0);
	p = put16(p, HTT_MAX_PENDING_TX - 1);
	p += 3 * 4 + 4 + 2 + 2;
	*p++ = 1;
	*p++ = 0;
	(void)htt_send(m, sizeof(m));

	for (uint32_t i = 0; i < HTT_RING_SIZE - 1; i++) {
		htt_post(htt_buf_pa + (uint64_t)i * HTT_BUF_SIZE);
	}
	uint8_t r[48] = { 0 };
	p = r;
	*p++ = H2T_RX_RING_CFG;
	*p++ = 1;
	p = put16(p, 0);
	p = put64(p, htt_idx_pa);
	p = put64(p, htt_ring_pa);
	p = put16(p, HTT_RING_SIZE);
	p = put16(p, HTT_BUF_SIZE);
	p = put16(p, 0xffff);
	p = put16(p, 0);
	p = put16(p, OFF_HDR_STATUS);
	p = put16(p, OFF_MSDU_PAYLOAD);
	p = put16(p, OFF_PPDU_START);
	p = put16(p, OFF_PPDU_END);
	p = put16(p, OFF_MPDU_START);
	p = put16(p, OFF_MPDU_END);
	p = put16(p, OFF_MSDU_START);
	p = put16(p, OFF_MSDU_END);
	p = put16(p, OFF_ATTENTION);
	p = put16(p, OFF_FRAG_INFO);
	htt_publish();
	(void)htt_send(r, sizeof(r));
	uint8_t g[4] = { H2T_AGGR_CFG, 64, 3, 0 };
	(void)htt_send(g, sizeof(g));
	WLOG("htt (%s): configured", why);
	scan_start();
}

static void
htt_start(void)
{
	uint32_t ring = (HTT_RING_SIZE * 8 + 64 + 0xfffU) & ~0xfffU;
	uint32_t bank = (HTT_MAX_PENDING_TX * HTT_EXT_DESC_SIZE + 0xfffU) & ~0xfffU;
	uint64_t pa;
	if (htt_state != 0) {
		return;
	}
	if (sw_cfg_steps & 0x100U) {
		htt_state = 2;
		scan_start();
		return;
	}
	if (!(pa = pool_alloc(ring + bank + (uint64_t)HTT_RING_SIZE * HTT_BUF_SIZE))) {
		scan_start();
		return;
	}
	htt_ring_pa = pa;
	htt_idx_pa = pa + HTT_RING_SIZE * 8;
	htt_bank_pa = pa + ring;
	htt_buf_pa = pa + ring + bank;
	htt_state = 1;
	htt_req_ms = now_ms();
	uint8_t m[4] = { H2T_VERSION_REQ, 0, 0, 0 };
	(void)htt_send(m, sizeof(m));
}

/* ---- STA / 4-way handshake / Data path ---- */

#define CMD_VDEV_DELETE      0x5002U
#define CMD_VDEV_START       0x5003U
#define CMD_VDEV_UP          0x5005U
#define CMD_VDEV_STOP        0x5006U
#define CMD_VDEV_DOWN        0x5007U
#define CMD_VDEV_SET_PARAM   0x5008U
#define CMD_VDEV_INSTALL_KEY 0x5009U
#define CMD_PEER_CREATE      0x6001U
#define CMD_PEER_DELETE      0x6002U
#define CMD_PEER_SET_PARAM   0x6004U
#define CMD_PEER_ASSOC       0x6005U
#define CMD_BCN_TMPL         0x7003U
#define CMD_PRB_TMPL         0x7007U
#define CMD_MGMT_TX_SEND     0x7008U
#define CMD_STA_PS_MODE      0x9001U
#define CMD_STA_PS_PARAM     0x9002U
#define EV_VDEV_START_RESP   0x5001U
#define EV_VDEV_STOPPED      0x5002U
#define EV_PEER_STA_KICKOUT  0x6001U
#define EV_ROAM              0xb001U
#define TAG_VDEV_DELETE      0x57U
#define TAG_VDEV_START       0x58U
#define TAG_VDEV_UP          0x5cU
#define TAG_VDEV_STOP        0x5dU
#define TAG_VDEV_DOWN        0x5eU
#define TAG_VDEV_SET_PARAM   0x5fU
#define TAG_VDEV_INSTALL_KEY 0x60U
#define TAG_PEER_CREATE      0x61U
#define TAG_PEER_DELETE      0x62U
#define TAG_PEER_SET_PARAM   0x64U
#define TAG_PEER_ASSOC       0x65U
#define TAG_VHT_RATE_SET     0x66U
#define TAG_BCN_TMPL         0x67U
#define TAG_PRB_TMPL         0x68U
#define TAG_BCN_PRB_INFO     0x69U
#define AP_VDEV_ID           1U
#define WMI_VDEV_TYPE_AP     1U
#define WMI_VDEV_START_HIDDEN_SSID 1U
#define FC_REASSOC_REQ       0x20U
#define FC_REASSOC_RESP      0x30U
#define FC_PROBE_REQ         0x40U
#define FC_PROBE_RESP        0x50U
#define FC_BEACON            0x80U
#define TAG_STA_PS_MODE      0x6cU
#define TAG_STA_PS_PARAM     0x6dU
#define VDEV_PARAM_LISTEN_INTERVAL  0x04U
#define STA_PS_PARAM_RX_WAKE_POLICY 0U
#define STA_PS_PARAM_TX_WAKE_THRESH 1U
#define STA_PS_PARAM_PSPOLL_COUNT   2U
#define STA_PS_PARAM_INACT_TIME_MS  3U
#define TAG_MGMT_TX          0x1a6U

#define PEER_FLAG_AUTH          0x1U
#define PEER_FLAG_QOS           0x2U
#define PEER_FLAG_NEED_PTK_4WAY 0x4U
#define PEER_FLAG_HT            0x1000U
#define PEER_FLAG_STBC          0x8000U
#define PEER_PARAM_SMPS_STATE   1U
#define PEER_PARAM_AUTHORIZE    3U
#define RC_SGI                  0x04U
#define RC_HT                   0x08U
#define RC_TX_STBC              0x20U
#define HTCAP_SGI20             0x0020U
#define HTCAP_TX_STBC           0x0080U
#define HTCAP_RX_STBC           0x0300U
#define HTCAP_SM_PS_OFF         0x000cU
#define HTCAP_PEER_MASK         0x1073U
#define WMI_CIPHER_TKIP         2U
#define WMI_CIPHER_CCMP         4U
#define FC_ASSOC_REQ            0x00U
#define FC_ASSOC_RESP           0x10U
#define FC_DISASSOC             0xa0U
#define FC_AUTH                 0xb0U
#define FC_DEAUTH               0xc0U
#define TX_SLOTS                64U
#define TX_SLOT_SIZE            2048U
#define H2T_TX_FRM              1U
#define TXF0_MAC_HDR            0x01U
#define TXF0_NO_ENCRYPT         0x04U
#define TXF0_NATIVE             (1U << 5)
#define TXF1_TID(t)             ((uint32_t)(t) << 6)
#define TID_NONQOS              16U
#define TXF1_POSTPONED          (1U << 11)
#define PREFETCH_LEN            50U

enum sta_state { S_IDLE = 0, S_START, S_AUTH, S_ASSOC, S_4WAY, S_UP };
static enum sta_state s_state;
static int s_join_asked, s_result = -1;
static uint8_t s_ssid[32], s_ssid_len, s_bssid[6], s_want_bssid[6], s_want_any_bssid, s_pmk[32];
static uint8_t s_body[768];
static uint32_t s_body_len, s_freq, s_aid, s_tries, s_desc, s_msg1s, s_kicks;
static uint64_t s_deadline;
static int s_rsn, s_start_resp, s_ptk_set, s_ht, s_qos, s_ht_refused;
static int32_t s_start_status;
static uint8_t s_assoc_req[512];
static uint32_t s_assoc_req_len;
static uint8_t s_rsn_ie[22];
static uint8_t s_ptk[48], s_anonce[32], s_snonce[32], s_group_cipher;
static uint64_t s_replay, s_mgmt_pa, tx_pool_pa, tx_busy;
static uint32_t tx_sent, tx_done, tx_fail, rx_up;
static uint64_t sw_last_act_ms;
/*
 * 1309: poll tuning. The thread has no interrupt and polls; after any "activity" it polls every
 * sw_busy_ms for sw_hold_ms, else sw_up_ms (display on) / sw_off_ms (display off) while associated.
 * sw_act_mode 0 (= 1308): any CE rx counts as activity. 1 (default since wake-combo): only the data path counts
 * (HTT tx send, tx completion, unicast data / EAPOL rx; any data rx while not S_UP), not WMI events,
 * other HTC endpoints / HTT messages, nor broadcast/multicast data rx'd while S_UP.
 */
static int sw_hold_ms = 50, sw_busy_ms = 2, sw_up_ms = 15, sw_off_ms = 50, sw_act_mode = 1;
static int sw_ps_cfg = 1, sw_ps_cur = 0, sw_ps_listen = 3;
static uint32_t sw_ps_toggles = 0;
enum { SW_BK_BUSY = 0, SW_BK_UP, SW_BK_OFF, SW_BK_SETUP, SW_BK_N };
static uint32_t sw_last_bucket = SW_BK_SETUP;
static uint64_t sw_wake_kick, sw_wake_tmo, sw_wake_bk[SW_BK_N];

struct sw_ev_frame {
	uint16_t len;
	uint8_t data[FW_FRAME_MAX];
};
#define SW_RX_RING 256
static struct sw_ev_frame sw_rxq[SW_RX_RING];
static uint32_t sw_rx_head, sw_rx_tail, sw_rx_cnt, sw_rx_drop;

static bool ev_scan_done_pend;
static int32_t ev_scan_status;
static bool ev_join_done_pend;
static int32_t ev_join_status;
static bool ev_left_pend;
static int32_t ev_left_status;
static bool ev_link_pend;
static struct fw_link ev_link_info;
static bool ev_rssi_pend;
static int16_t ev_rssi_val;
static uint16_t ev_rssi_rate;
static uint8_t ev_rssi_bssid[6];

static bool req_scan_pend;
static bool req_join_pend;
static bool req_leave_pend;

/* ---- TEL-08: SoftAP (vdev 1 / ap1) state & client table ---- */
enum ap_state_e { AP_IDLE = 0, AP_START, AP_UP };
#define MAX_AP_STAS 8U
#define AP_STA_IE_MAX 512U
struct ap_sta_entry {
	bool     used;
	bool     peer_created;
	bool     peer_mapped;
	bool     associated;
	bool     assoc_pending;
	bool     assoc_reassoc;
	bool     arrive_pending;
	bool     authorized;
	bool     has_ptk;
	bool     ht;
	bool     qos;
	uint16_t aid;
	uint16_t peer_id;
	uint16_t caps;
	uint16_t listen_intval;
	uint8_t  mac[6];
	uint16_t ie_len;
	uint8_t  ie[AP_STA_IE_MAX];
	uint8_t  rates[16];
	uint8_t  nrates;
	uint8_t  ht_cap_ie[28];
	uint64_t last_seen_ms;
	uint64_t assoc_deadline_ms;
	uint64_t arrive_at_ms;
};

static int sw_ap_cfg = 1;               /* kern.sweet_wlan_ap (0=off, 1=on) */
static enum ap_state_e ap_state;
static bool ap_if_created;
static bool ap_vdev_created;
static bool ap_gtk_set;
static bool ap_rsn;
static uint8_t ap_mac[6];
static uint8_t ap_ssid[32], ap_ssid_len, ap_hidden;
static uint16_t ap_channel, ap_freq, ap_auth_lower, ap_auth_upper;
static uint16_t ap_extra_ie_len;
static uint8_t ap_extra_ie[512];
static uint16_t ap_mgmt_seq;
static int ap_start_resp;
static int32_t ap_start_status;
static uint64_t ap_start_deadline;
static bool ap_stop_pend, sta_stop_pend;
static uint64_t ap_stop_deadline, sta_stop_deadline;
static struct ap_sta_entry ap_stas[MAX_AP_STAS];
static uint32_t ap_tx_pkts, ap_rx_pkts, ap_rx_drop;

static bool ap_req_start, ap_req_stop, ap_req_bcn_refresh;
static struct sweet_ap_start_cfg ap_req_cfg;
static int ap_req_result;
static int ap_req_wait_chan;

#define SW_AP_RX_RING 128
static struct sw_ev_frame sw_ap_rxq[SW_AP_RX_RING];
static uint32_t sw_ap_rx_head, sw_ap_rx_tail, sw_ap_rx_cnt;

#define SW_AP_EV_RING 32
struct sw_ap_ev {
	uint32_t code;
	uint32_t len;
	uint8_t  data[96];
};
static struct sw_ap_ev sw_ap_evq[SW_AP_EV_RING];
static uint32_t sw_ap_ev_head, sw_ap_ev_tail, sw_ap_ev_cnt;

static void
ap_queue_event(uint32_t code, const void *data, uint32_t len)
{
	if (sw_ap_ev_cnt >= SW_AP_EV_RING || len > sizeof(sw_ap_evq[0].data)) {
		return;
	}
	struct sw_ap_ev *e = &sw_ap_evq[sw_ap_ev_tail];
	e->code = code;
	e->len = len;
	bzero(e->data, sizeof(e->data));
	if (len && data) {
		memcpy(e->data, data, len);
	}
	sw_ap_ev_tail = (sw_ap_ev_tail + 1) % SW_AP_EV_RING;
	sw_ap_ev_cnt++;
}
static struct fw_join req_join_data;

static uint8_t *put_mac(uint8_t *p, const uint8_t *mac) { memset(p, 0, 8); memcpy(p, mac, 6); return p + 8; }

static uint8_t *
w_channel(uint8_t *p, uint32_t freq)
{
	uint8_t *c = put_tlv(p, TAG_CHANNEL, 24);
	c = put32(c, freq);
	c = put32(c, freq);
	c = put32(c, 0);
	c = put32(c, (sw_cfg_steps & 8U) ? (freq < 4000 ? 5 : 4) : (freq < 4000 ? 1 : 0));
	c = put32(c, (40U << 8) | (40U << 16));
	return put32(c, 40U << 8);
}

static const uint8_t *
find_ie(const uint8_t *ies, uint32_t len, uint8_t id)
{
	for (uint32_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2 + ies[o + 1]) {
		if (ies[o] == id) {
			return ies + o;
		}
	}
	return NULL;
}

static const uint8_t *
find_wmm(const uint8_t *ies, uint32_t len)
{
	for (uint32_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2 + ies[o + 1]) {
		if (ies[o] == 221 && ies[o + 1] >= 7 && ies[o + 2] == 0x00 && ies[o + 3] == 0x50 &&
		    ies[o + 4] == 0xf2 && ies[o + 5] == 2 && ies[o + 6] <= 1) {
			return ies + o;
		}
	}
	return NULL;
}

static int
htt_tx_frame_vid(uint32_t vid, const uint8_t *f, uint32_t len, int clear, uint32_t tid)
{
	uint8_t m[20 + 52] = { 0 }, ext[HTT_EXT_DESC_SIZE] = { 0 }, *p = m;
	uint32_t id, pf = (MIN(len, PREFETCH_LEN) + 3U) & ~3U;
	if (!tx_pool_pa) {
		tx_pool_pa = pool_alloc((uint64_t)TX_SLOTS * TX_SLOT_SIZE);
	}
	if (!tx_pool_pa || !htt_bank_pa || htt_state != 2 || len > TX_SLOT_SIZE) {
		return -1;
	}
	for (id = 0; id < TX_SLOTS && (tx_busy & (1ULL << id)); id++) {
	}
	if (id == TX_SLOTS) {
		return -1;
	}
	uint64_t pa = tx_pool_pa + (uint64_t)id * TX_SLOT_SIZE;
	mem_wr(pa, f, len);
	uint32_t lo = (uint32_t)pa;
	uint16_t hi = (uint16_t)(pa >> 32), l16 = (uint16_t)len;
	memcpy(ext + 24, &lo, 4);
	memcpy(ext + 28, &hi, 2);
	memcpy(ext + 30, &l16, 2);
	mem_wr(htt_bank_pa + (uint64_t)id * HTT_EXT_DESC_SIZE, ext, sizeof(ext));
	*p++ = H2T_TX_FRM;
	*p++ = (uint8_t)(TXF0_MAC_HDR | TXF0_NATIVE | (clear ? TXF0_NO_ENCRYPT : 0));
	p = put16(p, (uint16_t)((vid & 0x3fU) | TXF1_TID(tid) | TXF1_POSTPONED));
	p = put16(p, (uint16_t)len);
	p = put16(p, (uint16_t)id);
	p = put64(p, htt_bank_pa + (uint64_t)id * HTT_EXT_DESC_SIZE);
	p = put32(p, 0xffffU);
	memcpy(p, f, MIN(len, pf));
	if (htt_send(m, 20 + pf)) {
		return -1;
	}
	tx_busy |= 1ULL << id;
	tx_sent++;
	sw_last_act_ms = now_ms();
	return 0;
}

static int
htt_tx_frame(const uint8_t *f, uint32_t len, int clear, uint32_t tid)
{
	return htt_tx_frame_vid(0, f, len, clear, tid);
}

static void
htt_tx_compl(const uint8_t *p, uint32_t len)
{
	uint32_t n = p[2], st = p[1] & 7U;
	for (uint32_t i = 0; i < n && 4 + 2 * (i + 1) <= len; i++) {
		uint16_t id;
		memcpy(&id, p + 4 + 2 * i, 2);
		if (id < TX_SLOTS) {
			tx_busy &= ~(1ULL << id);
		}
	}
	tx_done += n;
	if (st != 0) {
		tx_fail += n;
	}
	sw_last_act_ms = now_ms();
}

static int
w_pdev_param(uint32_t param, uint32_t value)
{
	uint8_t m[4 + 12], *p = put_tlv(m, 0x52, 12);
	p = put32(p, 0);
	p = put32(p, param);
	put32(p, value);
	return wmi_send(0x4003, m, sizeof(m));
}

static int
w_vdev_wmm_vid(uint32_t vid)
{
	static const uint32_t ac[4][6] = {
		{ 15, 1023, 3, 0, 0, 0 },
		{ 15, 1023, 7, 0, 0, 0 },
		{ 7, 15, 2, 94, 0, 0 },
		{ 3, 7, 2, 47, 0, 0 },
	};
	uint8_t m[4 + 4 + 4 * 28] = { 0 }, *p = put_tlv(m, 0xc7, 4 + 4 * 28);
	p = put32(p, vid);
	for (int i = 0; i < 4; i++) {
		p = put32(p, 0);
		for (int j = 0; j < 6; j++) {
			p = put32(p, ac[i][j]);
		}
	}
	return wmi_send(0x500d, m, sizeof(m));
}

static int w_vdev_wmm(void) { return w_vdev_wmm_vid(0); }

static int
w_vdev_start_vid(uint32_t vid, uint32_t freq, uint32_t bcn, uint32_t dtim,
    const uint8_t *ssid, uint32_t ssid_len, uint32_t flags)
{
	uint8_t m[4 + 72 + 4 + 24 + 4] = { 0 }, *p;
	p = put_tlv(m, TAG_VDEV_START, 72);
	p = put32(p, vid);
	p = put32(p, 0);
	p = put32(p, bcn);
	p = put32(p, dtim);
	p = put32(p, flags);
	if (ssid && ssid_len > 0) {
		uint32_t sl = MIN(ssid_len, 32U);
		p = put32(p, sl);
		memcpy(p, ssid, sl);
		p += 32;
	} else {
		p += 36;
	}
	p += 16; /* bcn_tx_rate, bcn_tx_power, num_noa, disable_hw_ack */
	p = w_channel(p, freq);
	put_tlv(p, TAG_ARRAY_STRUCT, 0);
	return wmi_send(CMD_VDEV_START, m, sizeof(m));
}

static int
w_vdev_start(uint32_t freq, uint32_t bcn, uint32_t dtim)
{
	return w_vdev_start_vid(0, freq, bcn, dtim, NULL, 0, 0);
}

static int
w_vdev_simple_vid(uint32_t vid, uint32_t cmd, uint16_t tag)
{
	uint8_t m[8], *p = put_tlv(m, tag, 4);
	put32(p, vid);
	return wmi_send(cmd, m, sizeof(m));
}

static int w_vdev_simple(uint32_t cmd, uint16_t tag) { return w_vdev_simple_vid(0, cmd, tag); }

static int
w_peer_vid(uint32_t vid, const uint8_t mac[6], uint32_t cmd, uint16_t tag, int create)
{
	uint8_t m[4 + 16] = { 0 }, *p = put_tlv(m, tag, create ? 16 : 12);
	p = put32(p, vid);
	p = put_mac(p, mac);
	if (create) {
		put32(p, 0);
	}
	return wmi_send(cmd, m, create ? 20 : 16);
}

static int w_peer(uint32_t cmd, uint16_t tag, int create) { return w_peer_vid(0, s_bssid, cmd, tag, create); }

static int
w_peer_param_vid(uint32_t vid, const uint8_t mac[6], uint32_t param, uint32_t value)
{
	uint8_t m[4 + 20], *p = put_tlv(m, TAG_PEER_SET_PARAM, 20);
	p = put32(p, vid);
	p = put_mac(p, mac);
	p = put32(p, param);
	put32(p, value);
	return wmi_send(CMD_PEER_SET_PARAM, m, sizeof(m));
}

static int w_peer_param(uint32_t param, uint32_t value) { return w_peer_param_vid(0, s_bssid, param, value); }

static int
w_vdev_set_param_vid(uint32_t vid, uint32_t param_id, uint32_t val)
{
	uint8_t m[16], *p = put_tlv(m, TAG_VDEV_SET_PARAM, 12);
	p = put32(p, vid);
	p = put32(p, param_id);
	put32(p, val);
	return wmi_send(CMD_VDEV_SET_PARAM, m, sizeof(m));
}

static int w_vdev_set_param(uint32_t param_id, uint32_t val) { return w_vdev_set_param_vid(0, param_id, val); }

static int
w_sta_ps_param(uint32_t param_id, uint32_t val)
{
	uint8_t m[16], *p = put_tlv(m, TAG_STA_PS_PARAM, 12);
	p = put32(p, 0);
	p = put32(p, param_id);
	put32(p, val);
	return wmi_send(CMD_STA_PS_PARAM, m, sizeof(m));
}

static int
w_ps_set(bool on)
{
	if (on) {
		/* NET-03: ath10k STA PS tuning: wake on RX/TX immediately, 100 ms inactivity, DTIM listen interval. */
		(void)w_sta_ps_param(STA_PS_PARAM_RX_WAKE_POLICY, 0U);
		(void)w_sta_ps_param(STA_PS_PARAM_TX_WAKE_THRESH, 1U);
		(void)w_sta_ps_param(STA_PS_PARAM_PSPOLL_COUNT, 0U);
		(void)w_sta_ps_param(STA_PS_PARAM_INACT_TIME_MS, 100U);
		(void)w_vdev_set_param(VDEV_PARAM_LISTEN_INTERVAL, (uint32_t)(sw_ps_listen > 0 ? sw_ps_listen : 1));
	}
	uint8_t m[12], *p = put_tlv(m, TAG_STA_PS_MODE, 8);
	p = put32(p, 0);
	put32(p, on ? 1U : 0U);
	int rc = wmi_send(CMD_STA_PS_MODE, m, sizeof(m));
	if (!on) {
		(void)w_vdev_set_param(VDEV_PARAM_LISTEN_INTERVAL, 1U);
	}
	return rc;
}

static int
w_ps_off(void)
{
	sw_ps_cur = 0;
	return w_ps_set(false);
}

static int
w_mgmt_tx_vid(uint32_t vid, const uint8_t *f, uint32_t len)
{
	uint8_t m[4 + 28 + 4 + 64] = { 0 }, *p;
	uint32_t buf = (MIN(len, 64U) + 3U) & ~3U;
	static uint8_t copy[512];
	if (!s_mgmt_pa) {
		s_mgmt_pa = pool_alloc(0x1000);
	}
	if (!s_mgmt_pa || len > sizeof(copy) - 8) {
		return -1;
	}
	uint64_t dma_pa = s_mgmt_pa + (vid ? 0x800ULL : 0ULL);
	memset(copy, 0, ((len + 3U) & ~3U) + 4);
	memcpy(copy, f, len);
	mem_wr(dma_pa, copy, len + 4);
	p = put_tlv(m, TAG_MGMT_TX, 28);
	p = put32(p, vid);
	p = put32(p, ++s_desc);
	p = put32(p, 0);
	p = put64(p, dma_pa);
	p = put32(p, len);
	p = put32(p, buf);
	p = put_tlv(p, TAG_ARRAY_BYTE, buf);
	memcpy(p, copy, buf);
	return wmi_send(CMD_MGMT_TX_SEND, m, 4 + 28 + 4 + buf);
}

static int w_mgmt_tx(const uint8_t *f, uint32_t len) { return w_mgmt_tx_vid(0, f, len); }

static uint32_t
w_ap_rates(uint8_t *out)
{
	static const uint8_t ids[2] = { 1, 50 };
	uint32_t n = 0;
	for (int k = 0; k < 2; k++) {
		const uint8_t *ie = find_ie(s_body, s_body_len, ids[k]);
		for (uint32_t i = 0; ie && i < ie[1] && n < 16; i++) {
			out[n++] = ie[2 + i];
		}
	}
	return n;
}

static uint16_t
w_own_htcap(void)
{
	uint16_t c = HTCAP_SM_PS_OFF;
	if (wmi_ht_cap_info & 0x02U) {
		c |= HTCAP_SGI20;
	}
	if (wmi_ht_cap_info & 0x30U) {
		c |= 0x0100U;
	}
	return c;
}

static uint32_t
w_mpdu_density(uint32_t d)
{
	static const uint8_t us[8] = { 0, 1, 1, 1, 2, 4, 8, 16 };
	return us[d & 7U];
}

static int
w_peer_assoc(uint32_t caps, const uint8_t *ht, int qos)
{
	uint8_t m[4 + 76 + 4 + 16 + 4 + 8 + 4 + 16] = { 0 }, *p, *r, rates[16], hr[8];
	uint32_t n = w_ap_rates(rates), rl = (MIN(n, 16U) + 3U) & ~3U, nht = 0, hl;
	uint32_t flags = PEER_FLAG_AUTH | (s_rsn ? PEER_FLAG_NEED_PTK_4WAY : 0) | (qos ? PEER_FLAG_QOS : 0);
	uint32_t htc = 0, mpdu = 0, dens = 0, rc = 0, phy = s_freq < 4000 ? 1U : 0U;
	if (ht) {
		uint16_t own = w_own_htcap();
		htc = (uint32_t)(ht[2] | (ht[3] << 8)) & (own | ~(uint32_t)HTCAP_PEER_MASK) & 0xffffU;
		htc &= ~(uint32_t)HTCAP_RX_STBC;
		if (!(own & HTCAP_RX_STBC)) {
			htc &= ~(uint32_t)HTCAP_TX_STBC;
		}
		mpdu = (1U << (13 + (ht[4] & 3U))) - 1U;
		dens = w_mpdu_density((uint32_t)ht[4] >> 2);
		flags |= PEER_FLAG_HT;
		rc |= RC_HT | ((htc & HTCAP_SGI20) ? RC_SGI : 0);
		if (htc & HTCAP_TX_STBC) {
			flags |= PEER_FLAG_STBC;
			rc |= RC_TX_STBC;
		}
		for (int i = 0; i < 8; i++) {
			if (ht[5] & (1U << i)) {
				hr[nht++] = (uint8_t)i;
			}
		}
		if (!nht) {
			for (; nht < 8; nht++) {
				hr[nht] = (uint8_t)nht;
			}
		}
		phy = s_freq < 4000 ? 5U : 4U;
	}
	hl = (nht + 3U) & ~3U;
	p = put_tlv(m, TAG_PEER_ASSOC, 76);
	p = put_mac(p, s_bssid);
	p = put32(p, 0);
	p = put32(p, 1);
	p = put32(p, s_aid);
	p = put32(p, flags);
	p = put32(p, caps);
	p = put32(p, 1);
	p = put32(p, htc);
	p = put32(p, mpdu);
	p = put32(p, dens);
	p = put32(p, rc);
	p = put32(p, 1);
	p = put32(p, 0);
	p = put32(p, phy);
	p += 8;
	p = put32(p, MIN(n, 16U));
	p = put32(p, nht);
	r = put_tlv(p, TAG_ARRAY_BYTE, rl);
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint8_t v = rates[i] & 0x7fU;
		r[i] = (v == 2 || v == 4 || v == 11 || v == 22) ? (uint8_t)(v | 0x80U) : v;
	}
	p = r + rl;
	r = put_tlv(p, TAG_ARRAY_BYTE, hl);
	memcpy(r, hr, nht);
	p = r + hl;
	put_tlv(p, TAG_VHT_RATE_SET, 16);
	int e = wmi_send(CMD_PEER_ASSOC, m, 4 + 76 + 4 + rl + 4 + hl + 4 + 16);
	if (ht) {
		static const uint32_t smps[4] = { 1, 2, 0, 0 };
		e |= w_peer_param(PEER_PARAM_SMPS_STATE, smps[(htc >> 2) & 3]);
	}
	return e;
}

static int
w_install_key_vid(uint32_t vid, const uint8_t peer_mac[6], int group, uint32_t idx,
    uint32_t cipher, const uint8_t *key, uint32_t klen)
{
	uint8_t m[4 + 92 + 4 + 64] = { 0 }, *p;
	if (klen > 64U) {
		return -1;
	}
	uint32_t kl = (klen + 3U) & ~3U;
	p = put_tlv(m, TAG_VDEV_INSTALL_KEY, 92);
	p = put32(p, vid);
	p = put_mac(p, peer_mac);
	p = put32(p, idx);
	p = put32(p, group ? 1U : 0U);
	p = put32(p, cipher);
	p += 3 * 8 + 16 + 16;
	p = put32(p, klen);
	p = put32(p, cipher == WMI_CIPHER_TKIP ? 8U : 0U);
	p = put32(p, cipher == WMI_CIPHER_TKIP ? 8U : 0U);
	p = put_tlv(p, TAG_ARRAY_BYTE, kl);
	if (klen && key) {
		memcpy(p, key, klen);
	}
	return wmi_send(CMD_VDEV_INSTALL_KEY, m, 4 + 92 + 4 + kl);
}

static int
w_install_key(int group, uint32_t idx, uint32_t cipher, const uint8_t *key, uint32_t klen)
{
	return w_install_key_vid(0, s_bssid, group, idx, cipher, key, klen);
}

static uint8_t *
w_mgmt_hdr(uint8_t *f, uint8_t fc)
{
	memset(f, 0, 24);
	f[0] = fc;
	memcpy(f + 4, s_bssid, 6);
	memcpy(f + 10, radio_mac, 6);
	memcpy(f + 16, s_bssid, 6);
	return f + 24;
}

static int
w_send_auth(void)
{
	uint8_t f[30], *b = w_mgmt_hdr(f, FC_AUTH);
	memset(b, 0, 6);
	b[2] = 1;
	return w_mgmt_tx(f, sizeof(f));
}

static void
w_build_assoc_req(void)
{
	uint8_t *f = s_assoc_req, *p = w_mgmt_hdr(f, FC_ASSOC_REQ), rates[16];
	uint32_t n = w_ap_rates(rates), cap = 0x0001 | 0x0020 | 0x0400;
	if (s_rsn) {
		cap |= 0x0010;
	}
	*p++ = (uint8_t)cap;
	*p++ = (uint8_t)(cap >> 8);
	*p++ = 10;
	*p++ = 0;
	*p++ = 0;
	*p++ = s_ssid_len;
	memcpy(p, s_ssid, s_ssid_len);
	p += s_ssid_len;
	*p++ = 1;
	*p++ = (uint8_t)MIN(n, 8U);
	for (uint32_t k = 0; k < n && k < 8; k++) {
		*p++ = rates[k];
	}
	if (n > 8) {
		*p++ = 50;
		*p++ = (uint8_t)(n - 8);
		for (uint32_t k = 8; k < n; k++) {
			*p++ = rates[k];
		}
	}
	if (s_rsn) {
		memcpy(p, s_rsn_ie, sizeof(s_rsn_ie));
		p += sizeof(s_rsn_ie);
	}
	if (s_ht) {
		static const uint8_t wmm[9] = { 221, 7, 0x00, 0x50, 0xf2, 2, 0, 1, 0 };
		uint16_t c = w_own_htcap();
		*p++ = 45;
		*p++ = 26;
		memset(p, 0, 26);
		p[0] = (uint8_t)c;
		p[1] = (uint8_t)(c >> 8);
		p[2] = 0x03 | (6 << 2);
		p[3] = 0xff;
		p[15] = 0x01;
		p += 26;
		memcpy(p, wmm, sizeof(wmm));
		p += sizeof(wmm);
	}
	s_assoc_req_len = (uint32_t)(p - f);
}

static int
w_tx_ether(const uint8_t *e, uint32_t len, int clear)
{
	static uint8_t f[TX_SLOT_SIZE];
	static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	if (len < 14 || len - 14 + 32 > sizeof(f)) {
		return -1;
	}
	memset(f, 0, 24);
	f[0] = 0x08;
	f[1] = (uint8_t)(0x01 | (s_ptk_set && !clear ? 0x40 : 0));
	memcpy(f + 4, s_bssid, 6);
	memcpy(f + 10, radio_mac, 6);
	memcpy(f + 16, e, 6);
	memcpy(f + 24, snap, 6);
	memcpy(f + 30, e + 12, 2);
	memcpy(f + 32, e + 14, len - 14);
	return htt_tx_frame(f, len - 14 + 32, clear, s_qos ? (clear ? 7U : 0U) : TID_NONQOS);
}

static void
w_queue_link(int up)
{
	ev_link_pend = true;
	bzero(&ev_link_info, sizeof(ev_link_info));
	ev_link_info.up = up ? 1 : 0;
	if (up) {
		ev_link_info.ssid_len = s_ssid_len;
		memcpy(ev_link_info.ssid, s_ssid, s_ssid_len);
		memcpy(ev_link_info.bssid, s_bssid, 6);
	}
}

static void
w_teardown(void)
{
	if (s_state >= S_START) {
		if (s_state >= S_4WAY) {
			w_vdev_simple(CMD_VDEV_DOWN, TAG_VDEV_DOWN);
		}
		if (s_state >= S_AUTH) {
			w_peer(CMD_PEER_DELETE, TAG_PEER_DELETE, 0);
		}
		w_vdev_simple(CMD_VDEV_STOP, TAG_VDEV_STOP);
		sta_stop_pend = true;
		sta_stop_deadline = now_ms() + 500ULL;
	}
	if (s_state == S_UP) {
		w_queue_link(0);
	}
	s_state = S_IDLE;
	s_ptk_set = 0;
	s_qos = 0;
	sw_ps_cur = 0;
}

static void
w_join_end(int result)
{
	if (result) {
		WLOG("join: failed (%d) in state %u", result, s_state);
		if (s_ht && s_state == S_ASSOC && !s_ht_refused) {
			s_ht_refused = 1;
		}
		w_teardown();
	} else {
		s_state = S_UP;
		WLOG("*** joined (HT %d QoS %d RSN %d) ***", s_ht, s_qos, s_rsn);
		w_queue_link(1);
	}
	s_result = result;
	ev_join_status = result;
	ev_join_done_pend = true;
}

static void
w_link_lost(const char *why)
{
	WLOG("link lost (%s)", why);
	w_teardown();
	s_result = ENOTCONN;
	next_scan_ms = now_ms() + 1000ULL;
}

static void
w_join_begin(void)
{
	int best = -1;
	for (uint32_t i = 0; i < nbss; i++) {
		if (bss[i].raw_ssid_len == s_ssid_len && memcmp(bss[i].raw_ssid, s_ssid, s_ssid_len) == 0 &&
		    (s_want_any_bssid || memcmp(bss[i].bssid, s_want_bssid, 6) == 0) &&
		    (best < 0 || bss[i].rssi > bss[best].rssi)) {
			best = (int)i;
		}
	}
	if (best < 0) {
		w_join_end(ENOENT);
		return;
	}
	memcpy(s_bssid, bss[best].bssid, 6);
	s_freq = bss[best].freq;
	s_body_len = bss[best].ie_len;
	memcpy(s_body, bss[best].ie, s_body_len);
	const uint8_t *rsn = find_ie(s_body, s_body_len, 48);
	s_rsn = (rsn != NULL);
	s_group_cipher = (rsn && rsn[1] >= 8) ? rsn[2 + 2 + 3] : 4;
	static const uint8_t hdr[4] = { 48, 20, 1, 0 };
	memcpy(s_rsn_ie, hdr, 4);
	uint8_t *q = s_rsn_ie + 4;
	*q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = s_group_cipher;
	*q++ = 1; *q++ = 0; *q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = 4;
	*q++ = 1; *q++ = 0; *q++ = 0x00; *q++ = 0x0f; *q++ = 0xac; *q++ = 2;
	*q++ = 0; *q++ = 0;
	uint32_t bcn = bss[best].bintval ? bss[best].bintval : 100, dtim = 1;
	const uint8_t *tim = find_ie(s_body, s_body_len, 5);
	if (tim && tim[1] >= 2 && tim[3]) {
		dtim = tim[3];
	}
	s_msg1s = 0;
	s_kicks = 0;
	s_start_resp = 0;
	const uint8_t *ht = find_ie(s_body, s_body_len, 45);
	s_ht = (sw_cfg_ht != 0) && !s_ht_refused && (wmi_ht_cap_info & 1U) && ht && ht[1] >= 26 &&
	    find_wmm(s_body, s_body_len) != NULL;
	s_qos = 0;
	if (sw_cfg_steps & 0x10U) w_ps_off();
	if (sw_cfg_steps & 0x20U) { w_pdev_param(3, 40); w_pdev_param(4, 40); }
	if (sw_cfg_steps & 0x40U) w_vdev_wmm();
	if (w_vdev_start(s_freq, bcn, dtim)) {
		w_join_end(EIO);
		return;
	}
	s_state = S_START;
	s_deadline = now_ms() + 1500ULL;
}

static void
w_eapol_send(uint16_t info, const uint8_t *nonce, const uint8_t *data, uint16_t dlen)
{
	uint8_t e[14 + 4 + 95 + 64] = { 0 }, *k = e + 14 + 4, mic[20];
	memcpy(e, s_bssid, 6);
	memcpy(e + 6, radio_mac, 6);
	e[12] = 0x88;
	e[13] = 0x8e;
	uint16_t body = (uint16_t)(95 + dlen);
	e[14] = 1;
	e[15] = 3;
	e[16] = (uint8_t)(body >> 8);
	e[17] = (uint8_t)body;
	k[0] = 2;
	k[1] = (uint8_t)(info >> 8);
	k[2] = (uint8_t)info;
	for (int i = 0; i < 8; i++) {
		k[5 + i] = (uint8_t)(s_replay >> (56 - 8 * i));
	}
	if (nonce) {
		memcpy(k + 13, nonce, 32);
	}
	k[93] = (uint8_t)(dlen >> 8);
	k[94] = (uint8_t)dlen;
	if (dlen) {
		memcpy(k + 95, data, dlen);
	}
	hmac_sha1(s_ptk, 16, e + 14, 4 + body, mic);
	memcpy(k + 77, mic, 16);
	w_tx_ether(e, 14 + 4 + body, 1);
}

static int
w_eapol_mic_ok(uint8_t *eapol, size_t len)
{
	uint8_t want[16], got[20];
	if (len < 4 + 95) {
		return 0;
	}
	memcpy(want, eapol + 4 + 77, 16);
	memset(eapol + 4 + 77, 0, 16);
	hmac_sha1(s_ptk, 16, eapol, len, got);
	memcpy(eapol + 4 + 77, want, 16);
	return memcmp(want, got, 16) == 0;
}

static void
w_eapol_rx(const uint8_t *e, size_t elen)
{
	uint8_t frame[512];
	if (s_state != S_4WAY || elen < 14 + 4 + 95 || elen - 14 > sizeof(frame) || memcmp(e + 6, s_bssid, 6) != 0) {
		return;
	}
	size_t len = elen - 14;
	memcpy(frame, e + 14, len);
	uint8_t *k = frame + 4;
	if (frame[1] != 3 || k[0] != 2) {
		return;
	}
	uint16_t info = (uint16_t)((k[1] << 8) | k[2]), dlen = (uint16_t)((k[93] << 8) | k[94]);
	uint64_t replay = 0;
	for (int i = 0; i < 8; i++) {
		replay = (replay << 8) | k[5 + i];
	}
	if (95 + (size_t)dlen > len - 4) {
		return;
	}
	int pairwise = info & 0x0008, ack = info & 0x0080, has_mic = info & 0x0100, install = info & 0x0040;
	if (pairwise && ack && !has_mic) {
		if (++s_msg1s > 3) {
			w_join_end(EAUTH);
			return;
		}
		s_replay = replay;
		memcpy(s_anonce, k + 13, 32);
		read_random(s_snonce, 32);
		uint8_t data[76];
		const uint8_t *aa = s_bssid, *spa = radio_mac;
		int amin = memcmp(aa, spa, 6) < 0, nmin = memcmp(s_anonce, s_snonce, 32) < 0;
		memcpy(data, amin ? aa : spa, 6);
		memcpy(data + 6, amin ? spa : aa, 6);
		memcpy(data + 12, nmin ? s_anonce : s_snonce, 32);
		memcpy(data + 44, nmin ? s_snonce : s_anonce, 32);
		prf_sha1(s_pmk, 32, "Pairwise key expansion", data, sizeof(data), s_ptk, 48);
		w_eapol_send(0x010a, s_snonce, s_rsn_ie, sizeof(s_rsn_ie));
		return;
	}
	if (pairwise && ack && has_mic && install) {
		if (!w_eapol_mic_ok(frame, len)) {
			WLOG("wpa: msg3 MIC wrong");
			w_join_end(EAUTH);
			return;
		}
		s_replay = replay;
		uint8_t plain[256], gtk[32], gtk_len = 0, gtk_idx = 1;
		if ((info & 0x1000) && dlen >= 24 && dlen <= sizeof(plain) + 8 && aes_unwrap(s_ptk + 16, k + 95, dlen, plain)) {
			for (uint32_t o = 0; o + 2 <= (uint32_t)dlen - 8 && o + 2 + plain[o + 1] <= (uint32_t)dlen - 8;
			     o += 2 + plain[o + 1]) {
				if (plain[o] == 0xdd && plain[o + 1] >= 6 && plain[o + 2] == 0x00 && plain[o + 3] == 0x0f &&
				    plain[o + 4] == 0xac && plain[o + 5] == 0x01) {
					gtk_idx = plain[o + 6] & 3U;
					gtk_len = (uint8_t)MIN((uint32_t)plain[o + 1] - 6U, 32U);
					memcpy(gtk, plain + o + 8, gtk_len);
				}
			}
		}
		w_eapol_send(0x030a, NULL, NULL, 0);
		sleep_us(5000);
		w_install_key(0, 0, WMI_CIPHER_CCMP, s_ptk + 32, 16);
		if (gtk_len) {
			w_install_key(1, gtk_idx, s_group_cipher == 2 ? WMI_CIPHER_TKIP : WMI_CIPHER_CCMP, gtk, gtk_len);
		}
		w_peer_param(PEER_PARAM_AUTHORIZE, 1);
		s_ptk_set = 1;
		bzero(gtk, sizeof(gtk));
		WLOG("wpa: 4-way ok (gtk=%d idx=%u)", gtk_len ? 1 : 0, gtk_idx);
		w_join_end(0);
	}
}


/* ---- TEL-08: WCN3990 SoftAP (vdev 1) engine ---- */

static struct ap_sta_entry *
ap_sta_find(const uint8_t mac[6])
{
	for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
		if (ap_stas[i].used && memcmp(ap_stas[i].mac, mac, 6) == 0) {
			return &ap_stas[i];
		}
	}
	return NULL;
}

static uint32_t
ap_assoc_count(void)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
		if (ap_stas[i].used && ap_stas[i].associated) {
			n++;
		}
	}
	return n;
}

static void
ap_sta_remove(struct ap_sta_entry *st, const char *why)
{
	if (!st || !st->used) {
		return;
	}
	uint8_t mac[6];
	bool was_assoc = st->associated;
	bool was_arrive_pending = st->arrive_pending;
	bool had_peer = st->peer_created;
	uint16_t aid = st->aid;
	memcpy(mac, st->mac, 6);
	if (was_assoc) {
		WLOG("ap: STA leave %02x:%02x:%02x:%02x:%02x:%02x aid=%u (%s)",
		    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], aid, why);
	}
	if (had_peer && wmi_ready && ap_vdev_created) {
		(void)w_peer_vid(AP_VDEV_ID, mac, CMD_PEER_DELETE, TAG_PEER_DELETE, 0);
	}
	bzero(st, sizeof(*st));
	if (was_assoc && !was_arrive_pending) {
		uint8_t ev[16] = { 0 };
		memcpy(ev, mac, 6);
		ev[8] = (uint8_t)ap_assoc_count(); /* wifid reads staNum at +0x08 */
		ap_queue_event(13 /* APPLE80211_M_STA_LEAVE */, ev, sizeof(ev));
	}
}

static int
ap_tx_ether_locked(const uint8_t *e, uint32_t len)
{
	static uint8_t f[TX_SLOT_SIZE];
	static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	if (ap_state != AP_UP || len < 14 || len - 14 + 32 > sizeof(f)) {
		return -1;
	}
	uint16_t etype = (uint16_t)((e[12] << 8) | e[13]);
	bool mcast = (e[0] & 1) != 0;
	bool is_eapol = (etype == 0x888e);
	struct ap_sta_entry *st = mcast ? NULL : ap_sta_find(e);
	if (!mcast && (!st || !st->associated)) {
		return -1;
	}
	bool clear = is_eapol || !ap_rsn;
	if (!clear) {
		if (mcast && !ap_gtk_set) {
			return -1;
		}
		if (!mcast && (!st->has_ptk || !st->authorized)) {
			return -1;
		}
	}
	memset(f, 0, 24);
	f[0] = 0x08;
	f[1] = (uint8_t)(0x02 /* FromDS */ | (!clear ? 0x40 : 0));
	memcpy(f + 4, e, 6);         /* A1 = DA */
	memcpy(f + 10, ap_mac, 6);   /* A2 = BSSID */
	memcpy(f + 16, e + 6, 6);    /* A3 = SA */
	memcpy(f + 24, snap, 6);
	memcpy(f + 30, e + 12, 2);
	memcpy(f + 32, e + 14, len - 14);
	uint32_t tid = (!mcast && st && st->qos) ? (is_eapol ? 7U : 0U) : TID_NONQOS;
	int r = htt_tx_frame_vid(AP_VDEV_ID, f, len - 14 + 32, clear ? 1 : 0, tid);
	if (r == 0) {
		ap_tx_pkts++;
	}
	if (is_eapol) {
		WLOG("ap: tx EAPOL to %02x:%02x:%02x:%02x:%02x:%02x len=%u tid=%u rc=%d",
		    e[0], e[1], e[2], e[3], e[4], e[5], len, tid, r);
	}
	return r;
}

static uint32_t
ap_build_bcn_or_prb(uint8_t *f, uint32_t cap_bytes, bool is_beacon, const uint8_t da[6], uint32_t *tim_off_out)
{
	uint8_t *p = f;
	bool is_2g = (ap_freq < 4000);
	uint16_t cap = 0x0001U | (ap_rsn ? 0x0010U : 0U) | (is_2g ? 0x0420U : 0U);
	memset(p, 0, 36);
	p[0] = is_beacon ? FC_BEACON : FC_PROBE_RESP;
	memcpy(p + 4, da, 6);
	memcpy(p + 10, ap_mac, 6);
	memcpy(p + 16, ap_mac, 6);
	if (!is_beacon) {
		uint16_t seq = (uint16_t)((++ap_mgmt_seq) << 4);
		p[22] = (uint8_t)seq;
		p[23] = (uint8_t)(seq >> 8);
	}
	/* Fixed fields: TSF(8)=0, BI(2)=100, Cap(2) */
	p[32] = 100;
	p[33] = 0;
	p[34] = (uint8_t)cap;
	p[35] = (uint8_t)(cap >> 8);
	p += 36;

	/* Tag 0: SSID */
	*p++ = 0;
	if (is_beacon && ap_hidden) {
		*p++ = 0;
	} else {
		*p++ = ap_ssid_len;
		memcpy(p, ap_ssid, ap_ssid_len);
		p += ap_ssid_len;
	}

	/* Tag 1: Supported Rates */
	static const uint8_t rates_2g[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
	static const uint8_t rates_5g[8] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
	*p++ = 1;
	*p++ = 8;
	memcpy(p, is_2g ? rates_2g : rates_5g, 8);
	p += 8;

	/* Tag 3: DS Parameter Set */
	*p++ = 3;
	*p++ = 1;
	*p++ = (uint8_t)ap_channel;

	/* Tag 5: TIM (Beacon only) */
	if (is_beacon) {
		if (tim_off_out) {
			*tim_off_out = (uint32_t)(p - f);
		}
		static const uint8_t tim[6] = { 5, 4, 0, 1, 0, 0 };
		memcpy(p, tim, sizeof(tim));
		p += sizeof(tim);
	}

	/* Tag 42: ERP Info (2.4 GHz only) */
	if (is_2g) {
		*p++ = 42;
		*p++ = 1;
		*p++ = 0x00;
	}

	/* Tag 45: HT Capabilities (26 bytes) */
	{
		uint16_t htc = w_own_htcap();
		*p++ = 45;
		*p++ = 26;
		memset(p, 0, 26);
		p[0] = (uint8_t)htc;
		p[1] = (uint8_t)(htc >> 8);
		p[2] = 0x1b; /* 64KB max A-MPDU, 8us spacing */
		p[3] = 0xff; /* MCS 0..7 */
		p += 26;
	}

	/* Tag 48: RSN IE (WPA2-PSK CCMP) */
	if (ap_rsn) {
		static const uint8_t rsn[22] = {
			48, 20, 1, 0,
			0x00, 0x0f, 0xac, 4,        /* group: CCMP */
			1, 0, 0x00, 0x0f, 0xac, 4,  /* pairwise: CCMP */
			1, 0, 0x00, 0x0f, 0xac, 2,  /* akm: PSK */
			0x0c, 0x00                  /* RSN caps: 16 PTKSA replay counters */
		};
		memcpy(p, rsn, sizeof(rsn));
		p += sizeof(rsn);
	}

	/* Tag 50: Extended Supported Rates (2.4 GHz only) */
	if (is_2g) {
		static const uint8_t erates[6] = { 50, 4, 0x30, 0x48, 0x60, 0x6c };
		memcpy(p, erates, sizeof(erates));
		p += sizeof(erates);
	}

	/* Tag 61: HT Operation (22 bytes) */
	{
		*p++ = 61;
		*p++ = 22;
		memset(p, 0, 22);
		p[0] = (uint8_t)ap_channel;
		p += 22;
	}

	/* Tag 221: WMM Parameter IE (24 bytes body) */
	{
		static const uint8_t wmm_ap[26] = {
			221, 24, 0x00, 0x50, 0xf2, 2, 1, 1, 0x80, 0x00,
			0x03, 0xa4, 0x00, 0x00, /* AC_BE */
			0x27, 0xa4, 0x00, 0x00, /* AC_BK */
			0x42, 0x43, 0x5e, 0x00, /* AC_VI */
			0x62, 0x32, 0x2f, 0x00  /* AC_VO */
		};
		memcpy(p, wmm_ap, sizeof(wmm_ap));
		p += sizeof(wmm_ap);
	}

	/* Append extra vendor IEs from Apple80211 (e.g., Apple Personal Hotspot IE) */
	if (ap_extra_ie_len > 0) {
		for (uint32_t o = 0; o + 2 <= ap_extra_ie_len && o + 2 + ap_extra_ie[o + 1] <= ap_extra_ie_len;
		     o += 2 + ap_extra_ie[o + 1]) {
			uint8_t id = ap_extra_ie[o];
			uint32_t elen = 2U + ap_extra_ie[o + 1];
			if (id == 0 || id == 5 || id == 48) {
				continue; /* avoid duplicate SSID / TIM / RSN */
			}
			if ((uint32_t)(p - f) + elen <= cap_bytes) {
				memcpy(p, ap_extra_ie + o, elen);
				p += elen;
			}
		}
	}
	return (uint32_t)(p - f);
}

static int
ap_push_templates(void)
{
	static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	uint8_t frame[512];
	uint32_t tim_off = 0;

	/* Beacon template (CMD_BCN_TMPL = 0x7003) */
	uint32_t blen = ap_build_bcn_or_prb(frame, sizeof(frame), true, bcast, &tim_off);
	uint32_t blen4 = (blen + 3U) & ~3U;
	uint8_t m[4 + 12 + 4 + 8 + 4 + 512] = { 0 }, *p;
	p = put_tlv(m, TAG_BCN_TMPL, 12);
	p = put32(p, AP_VDEV_ID);
	p = put32(p, tim_off);
	p = put32(p, blen);
	p = put_tlv(p, TAG_BCN_PRB_INFO, 8);
	p = put32(p, 0);
	p = put32(p, 0);
	p = put_tlv(p, TAG_ARRAY_BYTE, blen4);
	memcpy(p, frame, blen);
	int e1 = wmi_send(CMD_BCN_TMPL, m, 4 + 12 + 4 + 8 + 4 + blen4);

	/* Probe Response template (CMD_PRB_TMPL = 0x7007) */
	uint32_t plen = ap_build_bcn_or_prb(frame, sizeof(frame), false, bcast, NULL);
	uint32_t plen4 = (plen + 3U) & ~3U;
	memset(m, 0, 4 + 8 + 4 + 8 + 4 + plen4);
	p = put_tlv(m, TAG_PRB_TMPL, 8);
	p = put32(p, AP_VDEV_ID);
	p = put32(p, plen);
	p = put_tlv(p, TAG_BCN_PRB_INFO, 8);
	p = put32(p, 0);
	p = put32(p, 0);
	p = put_tlv(p, TAG_ARRAY_BYTE, plen4);
	memcpy(p, frame, plen);
	int e2 = wmi_send(CMD_PRB_TMPL, m, 4 + 8 + 4 + 8 + 4 + plen4);
	WLOG("ap: pushed bcn_tmpl (%u B, tim=%u, rc=%d) + prb_tmpl (%u B, rc=%d)", blen, tim_off, e1, plen, e2);
	return e1 | e2;
}

static bool
ap_is_valid_rate(uint8_t rate, bool is_2g)
{
	uint8_t v = rate & 0x7fU;
	if (is_2g && (v == 2 || v == 4 || v == 11 || v == 22)) {
		return true;
	}
	return (v == 12 || v == 18 || v == 24 || v == 36 || v == 48 || v == 72 || v == 96 || v == 108);
}

static int
ap_wmi_peer_assoc(const struct ap_sta_entry *st)
{
	uint8_t m[4 + 76 + 4 + 16 + 4 + 8 + 4 + 16] = { 0 }, *p, *r, hr[8];
	bool is_2g = (ap_freq < 4000);
	uint32_t n = st->nrates, rl = (MIN(n, 16U) + 3U) & ~3U, nht = 0, hl;
	/* Match ath10k AP mode: AUTH + QOS + HT (no NEED_PTK_4WAY on AP vdev) */
	uint32_t flags = PEER_FLAG_AUTH | (st->qos ? PEER_FLAG_QOS : 0);
	uint32_t ap_caps = 0x0001U | (ap_rsn ? 0x0010U : 0U) | (is_2g ? 0x0420U : 0U);
	uint32_t htc = 0, mpdu = 0, dens = 0, rc = 0, phy = is_2g ? 1U : 0U;
	if (st->ht && st->ht_cap_ie[1] >= 26) {
		uint16_t own = w_own_htcap();
		const uint8_t *ht = st->ht_cap_ie;
		/* Clamp to our own 20MHz 1-stream HT caps (SGI20 + SMPS) */
		htc = (uint32_t)(ht[2] | (ht[3] << 8)) & (uint32_t)(own & ~(uint16_t)HTCAP_RX_STBC);
		mpdu = (1U << (13 + (ht[4] & 3U))) - 1U;
		dens = w_mpdu_density((uint32_t)ht[4] >> 2);
		flags |= PEER_FLAG_HT;
		rc |= RC_HT | ((htc & HTCAP_SGI20) ? RC_SGI : 0);
		for (int i = 0; i < 8; i++) {
			if (ht[5] & (1U << i)) {
				hr[nht++] = (uint8_t)i;
			}
		}
		if (!nht) {
			for (; nht < 8; nht++) {
				hr[nht] = (uint8_t)nht;
			}
		}
		phy = is_2g ? 5U : 4U;
	}
	hl = (nht + 3U) & ~3U;
	WLOG("ap: PEER_ASSOC %02x:%02x:%02x:%02x:%02x:%02x aid=%u pid=%u map=%d fl=%#x cap=%#x htc=%#x mpdu=%u dens=%u rc=%#x phy=%u nr=%u nht=%u",
	    st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5],
	    st->aid, st->peer_id, st->peer_mapped ? 1 : 0, flags, ap_caps, htc, mpdu, dens, rc, phy, n, nht);
	p = put_tlv(m, TAG_PEER_ASSOC, 76);
	p = put_mac(p, st->mac);
	p = put32(p, AP_VDEV_ID);
	p = put32(p, 1); /* peer_new_assoc */
	p = put32(p, st->aid);
	p = put32(p, flags);
	p = put32(p, ap_caps);
	p = put32(p, 10U); /* listen_intval (ath10k AP default) */
	p = put32(p, htc);
	p = put32(p, mpdu);
	p = put32(p, dens);
	p = put32(p, rc);
	p = put32(p, 1); /* nss = 1 */
	p = put32(p, 0);
	p = put32(p, phy);
	p += 8;
	p = put32(p, MIN(n, 16U));
	p = put32(p, nht);
	r = put_tlv(p, TAG_ARRAY_BYTE, rl);
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint8_t v = st->rates[i] & 0x7fU;
		r[i] = (is_2g && (v == 2 || v == 4 || v == 11 || v == 22)) ? (uint8_t)(v | 0x80U) : v;
	}
	p = r + rl;
	r = put_tlv(p, TAG_ARRAY_BYTE, hl);
	memcpy(r, hr, nht);
	p = r + hl;
	put_tlv(p, TAG_VHT_RATE_SET, 16);
	return wmi_send(CMD_PEER_ASSOC, m, 4 + 76 + 4 + rl + 4 + hl + 4 + 16);
}

static void
ap_send_deauth_frame(const uint8_t da[6], uint16_t reason, bool deauth)
{
	uint8_t f[26] = { 0 };
	uint16_t seq = (uint16_t)((++ap_mgmt_seq) << 4);
	f[0] = deauth ? FC_DEAUTH : FC_DISASSOC;
	memcpy(f + 4, da, 6);
	memcpy(f + 10, ap_mac, 6);
	memcpy(f + 16, ap_mac, 6);
	f[22] = (uint8_t)seq;
	f[23] = (uint8_t)(seq >> 8);
	f[24] = (uint8_t)reason;
	f[25] = (uint8_t)(reason >> 8);
	(void)w_mgmt_tx_vid(AP_VDEV_ID, f, sizeof(f));
}

static void
ap_send_assoc_resp(const struct ap_sta_entry *st, bool reassoc, uint16_t status)
{
	uint8_t f[256] = { 0 }, *p = f;
	bool is_2g = (ap_freq < 4000);
	uint16_t cap = 0x0001U | (ap_rsn ? 0x0010U : 0U) | (is_2g ? 0x0420U : 0U);
	uint16_t seq = (uint16_t)((++ap_mgmt_seq) << 4);
	uint16_t aid = (uint16_t)(0xc000U | st->aid);
	p[0] = reassoc ? FC_REASSOC_RESP : FC_ASSOC_RESP;
	memcpy(p + 4, st->mac, 6);
	memcpy(p + 10, ap_mac, 6);
	memcpy(p + 16, ap_mac, 6);
	p[22] = (uint8_t)seq;
	p[23] = (uint8_t)(seq >> 8);
	p[24] = (uint8_t)cap;
	p[25] = (uint8_t)(cap >> 8);
	p[26] = (uint8_t)status;
	p[27] = (uint8_t)(status >> 8);
	p[28] = (uint8_t)aid;
	p[29] = (uint8_t)(aid >> 8);
	p += 30;
	static const uint8_t rates_2g[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
	static const uint8_t rates_5g[8] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
	*p++ = 1;
	*p++ = 8;
	memcpy(p, is_2g ? rates_2g : rates_5g, 8);
	p += 8;
	if (is_2g) {
		static const uint8_t erates[6] = { 50, 4, 0x30, 0x48, 0x60, 0x6c };
		memcpy(p, erates, sizeof(erates));
		p += sizeof(erates);
	}
	if (st->ht) {
		uint16_t htc = w_own_htcap();
		*p++ = 45;
		*p++ = 26;
		memset(p, 0, 26);
		p[0] = (uint8_t)htc;
		p[1] = (uint8_t)(htc >> 8);
		p[2] = 0x1b;
		p[3] = 0xff;
		p += 26;
		*p++ = 61;
		*p++ = 22;
		memset(p, 0, 22);
		p[0] = (uint8_t)ap_channel;
		p += 22;
	}
	if (st->qos) {
		static const uint8_t wmm_ap[26] = {
			221, 24, 0x00, 0x50, 0xf2, 2, 1, 1, 0x80, 0x00,
			0x03, 0xa4, 0x00, 0x00, 0x27, 0xa4, 0x00, 0x00,
			0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00
		};
		memcpy(p, wmm_ap, sizeof(wmm_ap));
		p += sizeof(wmm_ap);
	}
	(void)w_mgmt_tx_vid(AP_VDEV_ID, f, (uint32_t)(p - f));
}

static void ap_post_sta_arrive(const struct ap_sta_entry *st);

static bool
ap_mgmt_rx(const uint8_t *f, uint32_t len)
{
	if (ap_state != AP_UP || len < 24) {
		return false;
	}
	uint8_t sub = f[0] & 0xf0U;
	bool to_us = (memcmp(f + 4, ap_mac, 6) == 0);
	bool is_bcast = (f[4] & f[5] & f[6] & f[7] & f[8] & f[9]) == 0xff;
	if (!to_us && !(sub == FC_PROBE_REQ && is_bcast)) {
		return false;
	}
	const uint8_t *sa = f + 10;
	if (sub == FC_PROBE_REQ) {
		/* Check SSID IE matches ours (or wildcard when not hidden) */
		const uint8_t *ssid_ie = find_ie(f + 24, len - 24, 0);
		if (ssid_ie && ssid_ie[1] > 0) {
			if (ssid_ie[1] != ap_ssid_len || memcmp(ssid_ie + 2, ap_ssid, ap_ssid_len) != 0) {
				return true;
			}
		} else if (ap_hidden) {
			return true;
		}
		uint8_t resp[512];
		uint32_t rlen = ap_build_bcn_or_prb(resp, sizeof(resp), false, sa, NULL);
		(void)w_mgmt_tx_vid(AP_VDEV_ID, resp, rlen);
		return true;
	}
	if (sub == FC_AUTH && len >= 30) {
		uint16_t alg = (uint16_t)(f[24] | (f[25] << 8));
		uint16_t seq = (uint16_t)(f[26] | (f[27] << 8));
		uint16_t status = (alg == 0 && seq == 1) ? 0U : 13U;
		if (status == 0) {
			struct ap_sta_entry *st = ap_sta_find(sa);
			if (st && st->associated) {
				ap_sta_remove(st, "reauth");
				st = NULL;
			}
			if (!st) {
				for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
					if (!ap_stas[i].used) {
						st = &ap_stas[i];
						bzero(st, sizeof(*st));
						st->used = true;
						st->aid = (uint16_t)(i + 1U);
						memcpy(st->mac, sa, 6);
						st->last_seen_ms = now_ms();
						break;
					}
				}
			}
			if (st && !st->peer_created) {
				st->peer_created = true;
				st->peer_mapped = false;
				(void)w_peer_vid(AP_VDEV_ID, st->mac, CMD_PEER_CREATE, TAG_PEER_CREATE, 1);
			} else if (st) {
				st->last_seen_ms = now_ms();
			}
		}
		uint8_t resp[30] = { 0 };
		uint16_t fseq = (uint16_t)((++ap_mgmt_seq) << 4);
		resp[0] = FC_AUTH;
		memcpy(resp + 4, sa, 6);
		memcpy(resp + 10, ap_mac, 6);
		memcpy(resp + 16, ap_mac, 6);
		resp[22] = (uint8_t)fseq;
		resp[23] = (uint8_t)(fseq >> 8);
		resp[24] = (uint8_t)alg;
		resp[25] = (uint8_t)(alg >> 8);
		resp[26] = 2; /* auth seq 2 */
		resp[28] = (uint8_t)status;
		resp[29] = (uint8_t)(status >> 8);
		(void)w_mgmt_tx_vid(AP_VDEV_ID, resp, sizeof(resp));
		WLOG("ap: Auth rx from %02x:%02x:%02x:%02x:%02x:%02x alg=%u seq=%u -> status=%u",
		    sa[0], sa[1], sa[2], sa[3], sa[4], sa[5], alg, seq, status);
		return true;
	}
	if ((sub == FC_ASSOC_REQ && len >= 28) || (sub == FC_REASSOC_REQ && len >= 34)) {
		bool reassoc = (sub == FC_REASSOC_REQ);
		uint32_t ie_off = reassoc ? 34U : 28U;
		const uint8_t *ies = f + ie_off;
		uint32_t ielen = len - ie_off;
		const uint8_t *ssid_ie = find_ie(ies, ielen, 0);
		if (!ssid_ie || ssid_ie[1] != ap_ssid_len || memcmp(ssid_ie + 2, ap_ssid, ap_ssid_len) != 0) {
			return true;
		}
		struct ap_sta_entry *st = ap_sta_find(sa);
		if (st && st->associated) {
			/* Re-associating already-associated client: recreate peer cleanly */
			ap_sta_remove(st, "reassoc");
			st = NULL;
		}
		if (!st) {
			for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
				if (!ap_stas[i].used) {
					st = &ap_stas[i];
					bzero(st, sizeof(*st));
					st->used = true;
					st->aid = (uint16_t)(i + 1U);
					memcpy(st->mac, sa, 6);
					break;
				}
			}
		}
		if (!st) {
			WLOG("ap: Assoc rejected (table full) for %02x:%02x:%02x:%02x:%02x:%02x",
			    sa[0], sa[1], sa[2], sa[3], sa[4], sa[5]);
			return true;
		}
		st->caps = (uint16_t)(f[24] | (f[25] << 8));
		st->listen_intval = (uint16_t)(f[26] | (f[27] << 8));
		st->ie_len = (uint16_t)MIN(ielen, (uint32_t)AP_STA_IE_MAX);
		memcpy(st->ie, ies, st->ie_len);
		st->ht = false;
		bzero(st->ht_cap_ie, sizeof(st->ht_cap_ie));
		const uint8_t *ht = find_ie(ies, ielen, 45);
		if (ht && ht[1] >= 26) {
			st->ht = true;
			memcpy(st->ht_cap_ie, ht, 28);
		}
		st->qos = (find_wmm(ies, ielen) != NULL);
		/* Extract strictly valid 802.11b/g/a rates (drop BSS membership selectors 0x7f/0x7e/etc.) */
		static const uint8_t rids[2] = { 1, 50 };
		bool is_2g = (ap_freq < 4000);
		st->nrates = 0;
		for (int k = 0; k < 2; k++) {
			const uint8_t *rie = find_ie(ies, ielen, rids[k]);
			for (uint32_t i = 0; rie && i < rie[1] && st->nrates < 16; i++) {
				if (ap_is_valid_rate(rie[2 + i], is_2g)) {
					st->rates[st->nrates++] = rie[2 + i];
				}
			}
		}
		if (st->nrates == 0) {
			static const uint8_t def_2g[4] = { 0x82, 0x84, 0x8b, 0x96 };
			static const uint8_t def_5g[4] = { 0x8c, 0x98, 0xb0, 0x60 };
			memcpy(st->rates, is_2g ? def_2g : def_5g, 4);
			st->nrates = 4;
		}
		st->last_seen_ms = now_ms();
		if (!st->peer_created) {
			st->peer_created = true;
			st->peer_mapped = false;
			(void)w_peer_vid(AP_VDEV_ID, st->mac, CMD_PEER_CREATE, TAG_PEER_CREATE, 1);
		}
		st->assoc_reassoc = reassoc;
		if (st->peer_mapped) {
			st->assoc_pending = false;
			st->associated = true;
			(void)ap_wmi_peer_assoc(st);
			if (!ap_rsn) {
				st->authorized = true;
				(void)w_peer_param_vid(AP_VDEV_ID, st->mac, PEER_PARAM_AUTHORIZE, 1);
			}
			ap_send_assoc_resp(st, reassoc, 0);
			WLOG("ap: %s ok %02x:%02x:%02x:%02x:%02x:%02x aid=%u ht=%d qos=%d ie=%u",
			    reassoc ? "Reassoc" : "Assoc", sa[0], sa[1], sa[2], sa[3], sa[4], sa[5],
			    st->aid, st->ht ? 1 : 0, st->qos ? 1 : 0, st->ie_len);
			/* Defer STA_ARRIVE 25 ms so WMI AssocResp goes over the air before hostapd sends HTT EAPOL M1 */
			st->arrive_pending = true;
			st->arrive_at_ms = now_ms() + 25ULL;
		} else {
			st->assoc_pending = true;
			st->assoc_deadline_ms = now_ms() + 150ULL;
			WLOG("ap: %s waiting PEER_MAP for %02x:%02x:%02x:%02x:%02x:%02x",
			    reassoc ? "Reassoc" : "Assoc", sa[0], sa[1], sa[2], sa[3], sa[4], sa[5]);
		}
		return true;
	}
	if ((sub == FC_DEAUTH || sub == FC_DISASSOC) && len >= 26) {
		struct ap_sta_entry *st = ap_sta_find(sa);
		if (st) {
			ap_sta_remove(st, sub == FC_DEAUTH ? "client deauth" : "client disassoc");
		}
		return true;
	}
	return false;
}

static void
ap_teardown_locked(void)
{
	for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
		if (ap_stas[i].used) {
			if (ap_state == AP_UP && wmi_ready) {
				ap_send_deauth_frame(ap_stas[i].mac, 3, true);
			}
			ap_sta_remove(&ap_stas[i], "ap stop");
		}
	}
	if (wmi_ready && ap_vdev_created) {
		if (ap_state == AP_UP) {
			(void)w_vdev_simple_vid(AP_VDEV_ID, CMD_VDEV_DOWN, TAG_VDEV_DOWN);
		}
		if (ap_state >= AP_START) {
			(void)w_vdev_simple_vid(AP_VDEV_ID, CMD_VDEV_STOP, TAG_VDEV_STOP);
			ap_stop_pend = true;
			ap_stop_deadline = now_ms() + 500ULL;
		}
	}
	/* Keep vdev 1 + self-peer alive (like vdev 0) to avoid VDEV_DELETE/CREATE races */
	ap_state = AP_IDLE;
	ap_gtk_set = false;
	ap_start_resp = 0;
}

static void
ap_start_begin_locked(void)
{
	ap_teardown_locked();
	if (!wmi_ready || htt_state != 2) {
		ap_req_result = ENXIO;
		wakeup(&ap_req_wait_chan);
		return;
	}
	/* Disable STA PS while SoftAP is running so the radio stays awake */
	if (sw_ps_cur) {
		(void)w_ps_off();
	}
	ap_ssid_len = ap_req_cfg.ssid_len;
	memcpy(ap_ssid, ap_req_cfg.ssid, ap_ssid_len);
	ap_hidden = ap_req_cfg.hidden;
	ap_channel = ap_req_cfg.channel ? ap_req_cfg.channel : 6;
	ap_freq = ap_req_cfg.freq ? ap_req_cfg.freq : 2437;
	ap_auth_lower = ap_req_cfg.auth_lower;
	ap_auth_upper = ap_req_cfg.auth_upper;
	ap_rsn = (ap_auth_upper & 0x140aU) != 0;
	ap_extra_ie_len = ap_req_cfg.ie_len;
	if (ap_extra_ie_len) {
		memcpy(ap_extra_ie, ap_req_cfg.ie, ap_extra_ie_len);
	}
	/* 1. Create vdev 1 + self-peer once per WMI session (reused across toggles) */
	if (!ap_vdev_created) {
		uint8_t v[4 + 20] = { 0 }, *c = put_tlv(v, TAG_VDEV_CREATE_CMD, 20);
		c = put32(c, AP_VDEV_ID);
		c = put32(c, WMI_VDEV_TYPE_AP);
		c = put32(c, 0);
		memcpy(c, ap_mac, 6);
		if (wmi_send(CMD_VDEV_CREATE, v, sizeof(v)) != 0) {
			ap_req_result = EIO;
			wakeup(&ap_req_wait_chan);
			return;
		}
		ap_vdev_created = true;
		uint32_t nss = (wmi_rf_chains >= 1 && wmi_rf_chains <= 3) ? wmi_rf_chains : 2;
		(void)w_vdev_set_param_vid(AP_VDEV_ID, 0x22, nss);
		(void)w_peer_vid(AP_VDEV_ID, ap_mac, CMD_PEER_CREATE, TAG_PEER_CREATE, 1);
	}
	(void)w_vdev_wmm_vid(AP_VDEV_ID);
	/* 3. VDEV_START */
	ap_start_resp = 0;
	ap_start_status = 0;
	uint32_t flags = ap_hidden ? WMI_VDEV_START_HIDDEN_SSID : 0U;
	if (w_vdev_start_vid(AP_VDEV_ID, ap_freq, 100U, 1U, ap_ssid, ap_ssid_len, flags) != 0) {
		ap_teardown_locked();
		ap_req_result = EIO;
		wakeup(&ap_req_wait_chan);
		return;
	}
	ap_state = AP_START;
	ap_start_deadline = now_ms() + 3000ULL;
	WLOG("ap: vdev 1 starting on ch %u (%u MHz) rsn=%d hidden=%d", ap_channel, ap_freq, ap_rsn ? 1 : 0, ap_hidden);
}

static void
ap_post_sta_arrive(const struct ap_sta_entry *st)
{
	/*
	 * hostapd reads MAC at +0x00 and RSNXE (257 B, 0x101) at +0x10.
	 * If +0x10 is non-zero, hostapd copies 257 B as the STA's AssocReq RSNXE
	 * and rejects EAPOL M2 if it does not match. Zero-fill unless IE 244 is present.
	 */
	/*
	 * Must stay <= MLEN (~216 B minus KEV_MSG_HEADER_SIZE + ifname = ~170 B max).
	 * 64 B gives MAC at +0x00 and 48 B at +0x10 (zero-filled unless IE 244 RSNXE is present).
	 */
	uint8_t ev[64] = { 0 };
	memcpy(ev, st->mac, 6);
	ev[8] = (uint8_t)ap_assoc_count(); /* wifid reads staNum at +0x08 -> NETRBClientSetHostCount */
	const uint8_t *rsnxe = find_ie(st->ie, st->ie_len, 244);
	if (rsnxe && (2U + rsnxe[1]) <= sizeof(ev) - 16U) {
		memcpy(ev + 16, rsnxe, 2U + rsnxe[1]);
	}
	ap_queue_event(12 /* APPLE80211_M_STA_ARRIVE */, ev, sizeof(ev));
}

static void
ap_complete_pending_assoc(struct ap_sta_entry *st)
{
	if (!st || !st->used || !st->assoc_pending || ap_state != AP_UP) {
		return;
	}
	st->assoc_pending = false;
	st->associated = true;
	(void)ap_wmi_peer_assoc(st);
	if (!ap_rsn) {
		st->authorized = true;
		(void)w_peer_param_vid(AP_VDEV_ID, st->mac, PEER_PARAM_AUTHORIZE, 1);
	}
	ap_send_assoc_resp(st, st->assoc_reassoc, 0);
	WLOG("ap: %s ok (deferred) %02x:%02x:%02x:%02x:%02x:%02x aid=%u ht=%d qos=%d ie=%u",
	    st->assoc_reassoc ? "Reassoc" : "Assoc", st->mac[0], st->mac[1], st->mac[2],
	    st->mac[3], st->mac[4], st->mac[5], st->aid, st->ht ? 1 : 0, st->qos ? 1 : 0, st->ie_len);
	st->arrive_pending = true;
	st->arrive_at_ms = now_ms() + 25ULL;
}

static void
ap_poll_locked(uint64_t now)
{
	if (ap_req_stop) {
		ap_req_stop = false;
		ap_teardown_locked();
		ap_req_result = 0;
		wakeup(&ap_req_wait_chan);
		WLOG("ap: stopped");
		return;
	}
	if (sta_stop_pend && now >= sta_stop_deadline) {
		sta_stop_pend = false;
	}
	if (ap_stop_pend && now >= ap_stop_deadline) {
		ap_stop_pend = false;
	}
	if (ap_req_start) {
		if (sta_stop_pend || ap_stop_pend) {
			return;
		}
		ap_req_start = false;
		ap_start_begin_locked();
		return;
	}
	if (ap_req_bcn_refresh && ap_state == AP_UP) {
		ap_req_bcn_refresh = false;
		(void)ap_push_templates();
	}
	if (ap_state == AP_UP) {
		for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
			struct ap_sta_entry *st = &ap_stas[i];
			if (!st->used) {
				continue;
			}
			if (st->assoc_pending && now >= st->assoc_deadline_ms) {
				WLOG("ap: PEER_MAP timeout for %02x:%02x:%02x:%02x:%02x:%02x, proceeding",
				    st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5]);
				ap_complete_pending_assoc(st);
			} else if (st->arrive_pending && now >= st->arrive_at_ms) {
				st->arrive_pending = false;
				ap_post_sta_arrive(st);
			} else if (!st->associated && !st->assoc_pending && now > st->last_seen_ms + 5000ULL) {
				ap_sta_remove(st, "auth timeout");
			}
		}
	}
	if (ap_state == AP_START) {
		if (ap_start_resp) {
			if (ap_start_status != 0) {
				WLOG("ap: VDEV_START_RESP failed status=%d", ap_start_status);
				ap_teardown_locked();
				ap_req_result = EIO;
				wakeup(&ap_req_wait_chan);
				return;
			}
			(void)ap_push_templates();
			uint8_t m[20] = { 0 }, *p = put_tlv(m, TAG_VDEV_UP, 16);
			p = put32(p, AP_VDEV_ID);
			p = put32(p, 0); /* aid = 0 */
			put_mac(p, ap_mac);
			(void)wmi_send(CMD_VDEV_UP, m, sizeof(m));
			ap_state = AP_UP;
			ap_req_result = 0;
			wakeup(&ap_req_wait_chan);
			WLOG("*** ap: vdev 1 UP on ch %u (%u MHz) mac %02x:%02x:%02x:%02x:%02x:%02x ***",
			    ap_channel, ap_freq, ap_mac[0], ap_mac[1], ap_mac[2], ap_mac[3], ap_mac[4], ap_mac[5]);
		} else if (now > ap_start_deadline) {
			WLOG("ap: VDEV_START_RESP timeout");
			ap_teardown_locked();
			ap_req_result = ETIMEDOUT;
			wakeup(&ap_req_wait_chan);
		}
	}
}

static void
sta_rx_native(const uint8_t *f, uint32_t len)
{
	static uint8_t e[14 + 2048];
	if (len < 24 + 8 || (f[0] & 0x0c) != 0x08) {
		return;
	}
	uint32_t hl = ((f[1] & 3) == 3) ? 30U : 24U;
	const uint8_t *llc = f + hl;
	if (len < hl + 8 || llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 0x03) {
		return;
	}
	uint32_t plen = len - hl - 8;
	if (plen > FW_FRAME_MAX - 14) {
		return;
	}
	/* TEL-08: SoftAP ToDS RX (f[1]&3 == 1, A1 == ap_mac, A2 == SA, A3 == DA) */
	if (ap_state == AP_UP && (f[1] & 3) == 1 && memcmp(f + 4, ap_mac, 6) == 0) {
		const uint8_t *ap_sa = f + 10;
		const uint8_t *ap_da = f + 16;
		struct ap_sta_entry *st = ap_sta_find(ap_sa);
		if (!st) {
			return;
		}
		st->last_seen_ms = now_ms();
		if (!st->associated) {
			return;
		}
		uint16_t etype = (uint16_t)((llc[6] << 8) | llc[7]);
		if (etype == 0x888e) {
			WLOG("ap: rx EAPOL from %02x:%02x:%02x:%02x:%02x:%02x len=%u",
			    ap_sa[0], ap_sa[1], ap_sa[2], ap_sa[3], ap_sa[4], ap_sa[5], 14 + plen);
		}
		if (etype != 0x888e && !st->authorized) {
			return;
		}
		memcpy(e, ap_da, 6);
		memcpy(e + 6, ap_sa, 6);
		memcpy(e + 12, llc + 6, 2);
		memcpy(e + 14, llc + 8, plen);
		sw_last_act_ms = now_ms();
		ap_rx_pkts++;
		/* Intra-BSS unicast to another associated STA */
		if (!(ap_da[0] & 1) && memcmp(ap_da, ap_mac, 6) != 0) {
			struct ap_sta_entry *dst = ap_sta_find(ap_da);
			if (dst && dst->authorized) {
				(void)ap_tx_ether_locked(e, 14 + plen);
				return;
			}
		}
		if (sw_ap_rx_cnt < SW_AP_RX_RING) {
			struct sw_ev_frame *slot = &sw_ap_rxq[sw_ap_rx_tail];
			slot->len = (uint16_t)(14 + plen);
			memcpy(slot->data, e, slot->len);
			sw_ap_rx_tail = (sw_ap_rx_tail + 1) % SW_AP_RX_RING;
			sw_ap_rx_cnt++;
		} else {
			ap_rx_drop++;
		}
		return;
	}
	const uint8_t *da = f + 4, *sa = (f[1] & 2) ? f + 16 : f + 10;
	memcpy(e, da, 6);
	memcpy(e + 6, sa, 6);
	memcpy(e + 12, llc + 6, 2);
	memcpy(e + 14, llc + 8, plen);
	if (sw_act_mode == 0 || s_state != S_UP || !(da[0] & 1) || (e[12] == 0x88 && e[13] == 0x8e)) {
		sw_last_act_ms = now_ms();
	}
	if (e[12] == 0x88 && e[13] == 0x8e) {
		w_eapol_rx(e, 14 + plen);
		return;
	}
	if (s_state == S_UP) {
		rx_up++;
		if (sw_rx_cnt < SW_RX_RING) {
			struct sw_ev_frame *slot = &sw_rxq[sw_rx_tail];
			slot->len = (uint16_t)(14 + plen);
			memcpy(slot->data, e, slot->len);
			sw_rx_tail = (sw_rx_tail + 1) % SW_RX_RING;
			sw_rx_cnt++;
		} else {
			sw_rx_drop++;
		}
	}
}

static void
htt_rx(const uint8_t *p, uint32_t len)
{
	static uint8_t frame[HTT_BUF_SIZE];
	uint8_t type = len ? p[0] : 0xff;
	htt_msgs++;
	if (type == T2H_TX_COMPL_IND && len >= 4) {
		htt_tx_compl(p, len);
		return;
	}
	if (type == T2H_VERSION_CONF && len >= 3) {
		if (htt_state == 1) {
			htt_configure("version conf");
		}
		return;
	}
	if (type == T2H_PEER_MAP && len >= 10) {
		uint8_t vid = p[1];
		uint16_t pid;
		memcpy(&pid, p + 2, 2);
		const uint8_t *pmac = p + 4;
		if (vid == AP_VDEV_ID) {
			WLOG("ap: T2H_PEER_MAP vdev=%u pid=%u mac=%02x:%02x:%02x:%02x:%02x:%02x",
			    vid, pid, pmac[0], pmac[1], pmac[2], pmac[3], pmac[4], pmac[5]);
			struct ap_sta_entry *st = ap_sta_find(pmac);
			if (st) {
				st->peer_mapped = true;
				st->peer_id = pid;
				if (st->assoc_pending) {
					ap_complete_pending_assoc(st);
				}
			}
		}
		return;
	}
	if (type == T2H_RX_IN_ORD_PADDR_IND && len >= 8) {
		uint16_t n;
		memcpy(&n, p + 6, 2);
		const uint8_t *d = p + 8;
		for (uint32_t i = 0; i < n && 8 + (i + 1) * 12 <= len; i++, d += 12) {
			uint64_t pa;
			memcpy(&pa, d, 8);
			if (pa < htt_buf_pa || pa >= htt_buf_pa + (uint64_t)HTT_RING_SIZE * HTT_BUF_SIZE ||
			    (pa - htt_buf_pa) % HTT_BUF_SIZE) {
				continue;
			}
			htt_msdus++;
			uint16_t mlen;
			memcpy(&mlen, d + 8, 2);
			if (mlen && mlen <= HTT_BUF_SIZE - 4 * OFF_MSDU_PAYLOAD) {
				mem_rd(pa + 4 * OFF_MSDU_PAYLOAD, frame, mlen);
				sta_rx_native(frame, mlen);
			}
			htt_post(pa);
		}
		htt_publish();
	}
}

static void
sta_mgmt_rx(const uint8_t *f, uint32_t len)
{
	if (len < 26 || s_state == S_IDLE || memcmp(f + 10, s_bssid, 6) != 0) {
		return;
	}
	uint8_t fc = f[0];
	uint16_t v = (uint16_t)(f[24] | (f[25] << 8));
	if (fc == FC_AUTH && s_state == S_AUTH && len >= 30 && f[26] == 2) {
		v = (uint16_t)(f[28] | (f[29] << 8));
		if (v) {
			w_join_end(ECONNREFUSED);
			return;
		}
		s_state = S_ASSOC;
		s_tries = 1;
		w_build_assoc_req();
		w_mgmt_tx(s_assoc_req, s_assoc_req_len);
		s_deadline = now_ms() + 400ULL;
	} else if (fc == FC_ASSOC_RESP && s_state == S_ASSOC && len >= 30) {
		v = (uint16_t)(f[26] | (f[27] << 8));
		s_aid = (uint32_t)(f[28] | (f[29] << 8)) & 0x3fffU;
		if (v) {
			w_join_end(ECONNREFUSED);
			return;
		}
		const uint8_t *ht = s_ht ? find_ie(f + 30, len - 30, 45) : NULL;
		s_qos = s_ht && find_wmm(f + 30, len - 30) != NULL;
		if (ht && (ht[1] < 26 || !s_qos)) {
			ht = NULL;
		}
		s_ht = (ht != NULL);
		w_peer_assoc((uint32_t)(f[24] | (f[25] << 8)), ht, s_qos);
		uint8_t m[20], *p = put_tlv(m, TAG_VDEV_UP, 16);
		p = put32(p, 0);
		p = put32(p, s_aid);
		put_mac(p, s_bssid);
		wmi_send(CMD_VDEV_UP, m, sizeof(m));
		s_state = S_4WAY;
		if (!s_rsn) {
			w_peer_param(PEER_PARAM_AUTHORIZE, 1);
			w_join_end(0);
		} else {
			s_deadline = now_ms() + 8000ULL;
		}
	} else if (fc == FC_DEAUTH || fc == FC_DISASSOC) {
		if (s_state == S_UP) {
			w_link_lost("deauth");
		} else if ((s_state == S_AUTH || s_state == S_ASSOC) && s_kicks < 3) {
			s_kicks++;
			s_state = S_AUTH;
			s_tries = 0;
			s_deadline = now_ms() + 150ULL;
		} else {
			w_join_end(s_state == S_4WAY ? EAUTH : ECONNREFUSED);
		}
	}
}

static void
scan_mgmt_rx(const uint8_t *t, uint32_t len)
{
	uint32_t hdr[6];
	const uint8_t *f = NULL;
	uint32_t flen = 0;
	int have_hdr = 0;
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, t + o, 2);
		memcpy(&tag, t + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		if (tag == TAG_MGMT_RX_HDR && l >= 24 && !have_hdr) {
			memcpy(hdr, t + o + 4, sizeof(hdr));
			have_hdr = 1;
		} else if (tag == TAG_ARRAY_BYTE && !f) {
			f = t + o + 4;
			flen = l;
		}
		o += 4 + l;
	}
	if (!have_hdr || !f) {
		return;
	}
	flen = MIN(hdr[4], flen);
	if (flen >= 24 && (f[0] & 0x0c) == 0 && (f[0] >> 4) != 8 && (f[0] >> 4) != 5) {
		if (ap_mgmt_rx(f, flen)) {
			return;
		}
		sta_mgmt_rx(f, flen);
		return;
	}
	if (flen < 36 || (f[0] & 0x0c) != 0 || ((f[0] >> 4) != 8 && (f[0] >> 4) != 5)) {
		return;
	}
	scan_frames++;
	int32_t rssi = (int32_t)hdr[1] - 95;
	uint32_t chan = hdr[0];
	for (uint32_t o = 36; o + 2 <= flen && o + 2 + f[o + 1] <= flen; o += 2 + f[o + 1]) {
		if (f[o] == 3 && f[o + 1] == 1) {
			chan = f[o + 2];
			break;
		}
	}
	struct sw_bss *b = NULL;
	for (uint32_t i = 0; i < nbss && !b; i++) {
		if (memcmp(bss[i].bssid, f + 16, 6) == 0) {
			b = &bss[i];
		}
	}
	if (!b) {
		if (nbss >= NBSS) {
			return;
		}
		b = &bss[nbss++];
		memset(b, 0, sizeof(*b));
		memcpy(b->bssid, f + 16, 6);
	}
	b->seen++;
	b->last_ms = now_ms();
	b->rssi = (int8_t)rssi;
	b->chan = (uint8_t)chan;
	b->freq = (uint16_t)(chan == 14 ? 2484 : chan < 14 ? 2407 + 5 * chan : 5000 + 5 * chan);
	memcpy(&b->bintval, f + 32, 2);
	memcpy(&b->capab, f + 34, 2);
	b->ie_len = (uint16_t)MIN(flen - 36, (uint32_t)sizeof(b->ie));
	memcpy(b->ie, f + 36, b->ie_len);
	b->raw_ssid_len = 0;
	for (uint32_t o = 36; o + 2 <= flen && o + 2 + f[o + 1] <= flen; o += 2 + f[o + 1]) {
		if (f[o] == 0) {
			b->raw_ssid_len = (uint8_t)MIN((uint32_t)f[o + 1], 32U);
			memcpy(b->raw_ssid, f + o + 2, b->raw_ssid_len);
			break;
		}
	}
}

static void
sta_wmi_event(uint32_t id, const uint8_t *t, uint32_t len)
{
	uint16_t l = 0;
	uint32_t v[4] = { 0 };
	if (len >= 4) {
		memcpy(&l, t, 2);
	}
	if (len < 4U + l) {
		return;
	}
	memcpy(v, t + 4, MIN((uint32_t)l, (uint32_t)sizeof(v)));
	if (id == EV_VDEV_START_RESP && l >= 16) {
		if (v[0] == AP_VDEV_ID) {
			ap_start_status = (int32_t)v[3];
			ap_start_resp = 1;
		} else {
			s_start_status = (int32_t)v[3];
			s_start_resp = 1;
		}
	} else if (id == EV_VDEV_STOPPED && l >= 4) {
		if (v[0] == AP_VDEV_ID) {
			ap_stop_pend = false;
			WLOG("ap: VDEV_STOPPED (vdev 1)");
		} else if (v[0] == 0) {
			sta_stop_pend = false;
		}
	} else if (id == EV_PEER_STA_KICKOUT && l >= 6) {
		const uint8_t *kmac = t + 4;
		struct ap_sta_entry *ast = (ap_state == AP_UP) ? ap_sta_find(kmac) : NULL;
		if (ast) {
			ap_sta_remove(ast, "fw kickout");
		} else if (s_state == S_UP && memcmp(kmac, s_bssid, 6) == 0) {
			sw_kickout_cnt++;
			w_link_lost("peer kickout");
		}
	} else if (id == EV_ROAM && l >= 12) {
		if (v[1] == 2 && s_state == S_UP) {
			sw_bmiss_cnt++;
			w_link_lost("beacon miss");
		}
	}
}

static void
wmi_rx(const uint8_t *d, uint32_t len)
{
	uint32_t id;
	if (len < 4) {
		return;
	}
	if (wmiq_head == wmiq_tail) {
		wmi_tx_wait_ms = 0;
	}
	memcpy(&id, d, 4);
	id &= 0xffffffU;
	switch (id) {
	case WMI_EV_SERVICE_AVAILABLE: {
		uint16_t tag;
		memcpy(&tag, d + 6, 2);
		if (len >= 12 + sizeof(wmi_svc_ext) && tag == TAG_SERVICE_AVAILABLE) {
			memcpy(wmi_svc_ext, d + 12, sizeof(wmi_svc_ext));
		}
		break;
	}
	case WMI_EV_SERVICE_READY:
		wmi_svc_ready(d + 4, len - 4);
		if (!wmi_init_sent) {
			wmi_send_init();
		}
		break;
	case WMI_EV_READY:
		for (uint32_t o = 4; o + 4 <= len;) {
			uint16_t l, tag;
			memcpy(&l, d + o, 2);
			memcpy(&tag, d + o + 2, 2);
			if (o + 4 + l > len) {
				break;
			}
			if (tag == TAG_READY_EVENT && l >= 24 + 8 + 4) {
				memcpy(wmi_mac, d + o + 4 + 24, 6);
				wmi_ready = 1;
			}
			o += 4 + l;
		}
		WLOG("wmi: READY (%02x:%02x:%02x:%02x:%02x:%02x)",
		    wmi_mac[0], wmi_mac[1], wmi_mac[2], wmi_mac[3], wmi_mac[4], wmi_mac[5]);
		if (wmi_ready) {
			htt_start();
		}
		break;
	case WMI_EV_SCAN:
		scan_event(d + 4, len - 4);
		break;
	case WMI_EV_MGMT_RX:
		scan_mgmt_rx(d + 4, len - 4);
		break;
	case EV_VDEV_START_RESP:
	case EV_VDEV_STOPPED:
	case EV_PEER_STA_KICKOUT:
	case EV_ROAM:
		sta_wmi_event(id, d + 4, len - 4);
		break;
	default:
		break;
	}
}

static void
ce_poll(void)
{
	uint32_t rri[CE_COUNT];
	static uint8_t buf[RX_BUF_SIZE];
	if (!ce_up) {
		return;
	}
	mem_rd(rri_pa, rri, sizeof(rri));
	for (uint32_t c = 0; c < CE_COUNT; c++) {
		struct ce_state *s = &ce[c];
		if (!ce_host_rx(c) || ((rri[c] >> 16) & (s->dst_n - 1)) == s->dst_sw) {
			continue;
		}
		int posted = 0;
		for (int k = 0; k < 64; k++) {
			uint32_t slot = s->dst_sw;
			uint32_t w = rd32(s->dst_pa + (uint64_t)slot * CE_DESC + 8);
			uint32_t n = w & 0xffffU;
			if (n == 0) {
				break;
			}
			if (n > RX_BUF_SIZE) {
				n = RX_BUF_SIZE;
			}
			mem_rd(s->rx_pa + (uint64_t)(slot % RX_POST) * RX_BUF_SIZE, buf, n);
			wr32(s->dst_pa + (uint64_t)slot * CE_DESC + 8, 0);
			s->dst_sw = (slot + 1) & (s->dst_n - 1);
			s->rx++;
			if (sw_act_mode == 0) {
				sw_last_act_ms = now_ms();
			}
			htc_rx(c, buf, n);
			ce_post(c);
			posted = 1;
		}
		if (posted) {
			ce_wr(c, DR_WR_IDX, s->dst_wr);
		}
	}
}

static void
sta_poll(void)
{
	uint64_t now = now_ms();
	if (s_join_asked && !scanning && scan_started) {
		s_join_asked = 0;
		w_teardown();
		w_join_begin();
		return;
	}
	if (s_state == S_START) {
		if (s_start_resp) {
			if (s_start_status) {
				w_join_end(EIO);
				return;
			}
			s_state = S_AUTH;
			s_tries = 1;
			w_peer(CMD_PEER_CREATE, TAG_PEER_CREATE, 1);
			w_send_auth();
			s_deadline = now + 400ULL;
		} else if (now > s_deadline) {
			w_join_end(ETIMEDOUT);
		}
	} else if ((s_state == S_AUTH || s_state == S_ASSOC) && now > s_deadline) {
		if (s_tries >= 4) {
			w_join_end(ETIMEDOUT);
		} else {
			s_tries++;
			if (s_state == S_AUTH) {
				w_send_auth();
			} else {
				w_mgmt_tx(s_assoc_req, s_assoc_req_len);
			}
			s_deadline = now + 400ULL;
		}
	} else if (s_state == S_4WAY && now > s_deadline) {
		w_join_end(s_msg1s ? EAUTH : ETIMEDOUT);
	}
}

static void
wlfw_reset_state(void)
{
	lck_mtx_lock(&sw_lock);
	if (s_state == S_UP) {
		w_queue_link(0);
	}
	wlfw_up = false;
	wlfw_started = false;
	wlfw_done = false;
	wlfw_fw_ready = false;
	wlfw_msa_ready = false;
	ce_up = false;
	htc_ready = 0;
	htc_setup = 0;
	wmi_eid = 0xff;
	htt_eid = 0xff;
	wmi_init_sent = 0;
	wmi_ready = 0;
	wmi_seen_bmap = 0;
	wmi_seen_reqs = 0;
	wmi_nreq = 0;
	htt_state = 0;
	htt_alloc = 0;
	scan_started = 0;
	scanning = 0;
	s_state = S_IDLE;
	s_ptk_set = 0;
	s_qos = 0;
	s_join_asked = 0;
	ap_state = AP_IDLE;
	ap_vdev_created = false;
	ap_gtk_set = false;
	ap_stop_pend = false;
	sta_stop_pend = false;
	bzero(ap_stas, sizeof(ap_stas));
	scan_start_ms = 0;
	wmi_tx_wait_ms = 0;
	ce_tx_stuck_ms = 0;
	wmiq_head = 0;
	wmiq_tail = 0;
	bzero(ep, sizeof(ep));
	htt_ring_pa = htt_idx_pa = htt_bank_pa = htt_buf_pa = 0;
	tx_busy = 0;
	tx_pool_pa = 0;
	s_mgmt_pa = 0;
	rri_pa = 0;
	bzero(ce, sizeof(ce));
	pool_next = POOL_PA;
	lck_mtx_unlock(&sw_lock);
}

/* Soft reset for Wi-Fi-only recovery: keeps wlfw_up/node/port and en0 hello intact */
static void
wlfw_reset_state_soft(void)
{
	lck_mtx_lock(&sw_lock);
	wlfw_started = false;
	wlfw_done = false;
	wlfw_fw_ready = false;
	ce_up = false;
	htc_ready = 0;
	htc_setup = 0;
	wmi_eid = 0xff;
	htt_eid = 0xff;
	wmi_init_sent = 0;
	wmi_ready = 0;
	wmi_seen_bmap = 0;
	wmi_seen_reqs = 0;
	wmi_nreq = 0;
	wmiq_head = 0;
	wmiq_tail = 0;
	bzero(ep, sizeof(ep));
	htt_state = 0;
	htt_alloc = 0;
	htt_ring_pa = htt_idx_pa = htt_bank_pa = htt_buf_pa = 0;
	tx_busy = 0;
	tx_pool_pa = 0;
	s_mgmt_pa = 0;
	rri_pa = 0;
	bzero(ce, sizeof(ce));
	pool_next = POOL_PA;
	scan_started = 0;
	scanning = 0;
	scan_start_ms = 0;
	next_scan_ms = 0;
	sw_scan_consec_tmo = 0;
	wmi_tx_wait_ms = 0;
	ce_tx_stuck_ms = 0;
	s_state = S_IDLE;
	s_ptk_set = 0;
	s_qos = 0;
	s_join_asked = 0;
	ap_state = AP_IDLE;
	ap_vdev_created = false;
	ap_gtk_set = false;
	ap_stop_pend = false;
	sta_stop_pend = false;
	bzero(ap_stas, sizeof(ap_stas));
	lck_mtx_unlock(&sw_lock);
}

/* ---- Scan / Join / Leave request coordination (replaces bridge.c state machine) ---- */

static bool br_scan_pend;
static uint32_t br_scans_at;
static uint64_t br_scan_dl, br_last_bg_scan;

static bool br_join_pend;
static uint64_t br_join_dl, br_join_retry_at;
static uint32_t br_join_retries, br_join_scans_at;
static uint8_t br_join_ssid[32], br_join_ssid_len, br_join_bssid[6], br_join_any;
static uint8_t br_join_kind, br_join_key[64], br_join_key_len;

static uint64_t br_rssi_next, br_rssi_sent_ms;
static int br_rssi_sent = 1000;

static int
sw_begin_join_locked(void)
{
	if (!sw_crypto_ok) {
		sw_crypto_ok = (crypto_selftest() != 0);
	}
	if (br_join_kind != FW_KEY_NONE && !sw_crypto_ok) {
		return EIO;
	}
	memset(s_pmk, 0, sizeof(s_pmk));
	if (br_join_kind == FW_KEY_PMK && br_join_key_len == 32) {
		memcpy(s_pmk, br_join_key, 32);
	} else if (br_join_kind == FW_KEY_PASSPHRASE && br_join_key_len >= 8 && br_join_key_len <= 63) {
		pbkdf2_pmk((const char *)br_join_key, br_join_key_len, br_join_ssid, br_join_ssid_len, s_pmk);
	} else if (br_join_kind != FW_KEY_NONE) {
		return EINVAL;
	}
	memcpy(s_ssid, br_join_ssid, br_join_ssid_len);
	s_ssid_len = br_join_ssid_len;
	memcpy(s_want_bssid, br_join_bssid, 6);
	s_want_any_bssid = br_join_any;
	s_result = -1;
	s_join_asked = 1;
	return 0;
}

static void
sw_process_reqs_and_timers_locked(uint64_t now)
{
	if (req_scan_pend) {
		req_scan_pend = false;
		if (!br_scan_pend) {
			if (s_state == S_UP && now - br_last_bg_scan < 15000ULL) {
				ev_scan_status = 0;
				ev_scan_done_pend = true;
			} else {
				br_scan_pend = true;
				br_scans_at = scans;
				br_scan_dl = now + (s_state == S_UP ? 25000ULL : 12000ULL);
				if (s_state == S_UP) {
					br_last_bg_scan = now;
					if (scan_started && !scanning && !s_join_asked) {
						scanning = !scan_send_start();
						scan_start_ms = scanning ? now : 0;
					}
				} else {
					next_scan_ms = now;
				}
			}
		}
	}

	if (req_join_pend) {
		req_join_pend = false;
		br_join_pend = false;
		br_join_retry_at = 0;
		br_join_retries = 0;
		br_join_scans_at = 0;
		if (s_state == S_UP && s_ssid_len == req_join_data.ssid_len &&
		    memcmp(s_ssid, req_join_data.ssid, s_ssid_len) == 0 &&
		    (req_join_data.any_bssid || memcmp(s_bssid, req_join_data.bssid, 6) == 0)) {
			ev_join_status = 0;
			ev_join_done_pend = true;
			w_queue_link(1);
		} else {
			if (s_state == S_UP) {
				w_teardown();
			}
			memcpy(br_join_ssid, req_join_data.ssid, req_join_data.ssid_len);
			br_join_ssid_len = req_join_data.ssid_len;
			memcpy(br_join_bssid, req_join_data.bssid, 6);
			br_join_any = req_join_data.any_bssid;
			br_join_kind = req_join_data.key_kind;
			br_join_key_len = req_join_data.key_len;
			memcpy(br_join_key, req_join_data.key, req_join_data.key_len);
			bzero(&req_join_data, sizeof(req_join_data));
			int r = sw_begin_join_locked();
			if (r) {
				bzero(br_join_key, sizeof(br_join_key));
				ev_join_status = r;
				ev_join_done_pend = true;
			} else {
				br_join_pend = true;
				br_join_dl = now + 35000ULL;
			}
		}
	}

	if (req_leave_pend) {
		req_leave_pend = false;
		br_join_pend = false;
		br_join_retry_at = 0;
		bzero(br_join_key, sizeof(br_join_key));
		if (s_state == S_UP) {
			w_link_lost("asked");
		} else {
			w_teardown();
		}
		ev_left_status = 0;
		ev_left_pend = true;
	}

	if (br_scan_pend && (scans > br_scans_at || now > br_scan_dl)) {
		br_scan_pend = false;
		ev_scan_status = 0;
		ev_scan_done_pend = true;
	}

	if (br_join_pend && br_join_retry_at) {
		if (now >= br_join_retry_at &&
		    (br_join_scans_at == 0 || scans > br_join_scans_at || now > br_join_retry_at + 8000ULL)) {
			br_join_retry_at = 0;
			int r = sw_begin_join_locked();
			if (r) {
				br_join_pend = false;
				bzero(br_join_key, sizeof(br_join_key));
				ev_join_status = r;
				ev_join_done_pend = true;
			}
		}
	} else if (br_join_pend && !s_join_asked && s_state != S_UP) {
		int r = s_result;
		int again = (r == ENOENT || r == ECONNREFUSED || r == ETIMEDOUT || r == EIO) &&
		    br_join_retries < 4 && now + 12000ULL < br_join_dl;
		if (r != -1 && again) {
			br_join_retries++;
			br_join_scans_at = 0;
			br_join_retry_at = now + 500ULL;
			if (r == ENOENT) {
				br_join_scans_at = scans;
				next_scan_ms = now;
			}
		} else if (r != -1 || now > br_join_dl) {
			br_join_pend = false;
			bzero(br_join_key, sizeof(br_join_key));
			ev_join_status = (r == -1) ? ETIMEDOUT : r;
			ev_join_done_pend = true;
		}
	} else if (br_join_pend && s_state == S_UP) {
		br_join_pend = false;
		bzero(br_join_key, sizeof(br_join_key));
	}

	if (s_state == S_UP && now >= br_rssi_next) {
		br_rssi_next = now + 2000ULL;
		for (uint32_t i = 0; i < nbss; i++) {
			if (memcmp(bss[i].bssid, s_bssid, 6) == 0) {
				int rssi = bss[i].rssi;
				int diff = rssi - br_rssi_sent;
				if (diff < 0) diff = -diff;
				if (diff >= 2 || now - br_rssi_sent_ms >= 10000ULL) {
					ev_rssi_pend = true;
					ev_rssi_val = (int16_t)rssi;
					ev_rssi_rate = (uint16_t)(s_ht ? 65 : 54);
					memcpy(ev_rssi_bssid, s_bssid, 6);
					br_rssi_sent = rssi;
					br_rssi_sent_ms = now;
				}
				break;
			}
		}
	} else if (s_state != S_UP) {
		br_rssi_sent = 1000;
	}
}

static void
sw_flush_events_unlocked(void)
{
	bool do_hello = false;
	bool do_scan = false;
	int32_t sc_st = 0;
	static struct fw_bss sc_list[NBSS];
	uint32_t sc_n = 0;
	bool do_join = false;
	int32_t j_st = 0;
	bool do_left = false;
	int32_t l_st = 0;
	bool do_link = false;
	struct fw_link lk;
	bool do_rssi = false;
	int16_t r_val = 0;
	uint16_t r_rate = 0;
	uint8_t r_bssid[6];

	lck_mtx_lock(&sw_lock);
	if (sw_hello_pend) {
		sw_hello_pend = false;
		sw_hello_sent = true;
		do_hello = true;
	}
	if (ev_scan_done_pend) {
		ev_scan_done_pend = false;
		do_scan = true;
		sc_st = ev_scan_status;
		uint64_t now = now_ms();
		sc_n = MIN(nbss, (uint32_t)NBSS);
		for (uint32_t i = 0; i < sc_n; i++) {
			bzero(&sc_list[i], sizeof(sc_list[i]));
			memcpy(sc_list[i].bssid, bss[i].bssid, 6);
			memcpy(sc_list[i].ssid, bss[i].raw_ssid, bss[i].raw_ssid_len);
			sc_list[i].ssid_len = bss[i].raw_ssid_len;
			sc_list[i].frequency = bss[i].freq;
			sc_list[i].rssi = bss[i].rssi;
			sc_list[i].beacon_interval = bss[i].bintval;
			sc_list[i].capability = bss[i].capab;
			uint64_t age = now - bss[i].last_ms;
			sc_list[i].age_ms = (uint32_t)MIN(age, 0xffffffffULL);
			sc_list[i].elements_len = bss[i].ie_len;
			memcpy(sc_list[i].elements, bss[i].ie, bss[i].ie_len);
		}
	}
	if (ev_join_done_pend) {
		ev_join_done_pend = false;
		do_join = true;
		j_st = ev_join_status;
	}
	if (ev_left_pend) {
		ev_left_pend = false;
		do_left = true;
		l_st = ev_left_status;
	}
	if (ev_link_pend) {
		ev_link_pend = false;
		do_link = true;
		lk = ev_link_info;
	}
	if (ev_rssi_pend) {
		ev_rssi_pend = false;
		do_rssi = true;
		r_val = ev_rssi_val;
		r_rate = ev_rssi_rate;
		memcpy(r_bssid, ev_rssi_bssid, 6);
	}
	lck_mtx_unlock(&sw_lock);

	if (do_hello) {
		flame_wlan_kern_hello(radio_mac);
	}
	if (do_scan) {
		flame_wlan_kern_bss_begin();
		for (uint32_t i = 0; i < sc_n; i++) {
			flame_wlan_kern_bss(&sc_list[i]);
		}
		flame_wlan_kern_scan_done(sc_st);
	}
	if (do_link) {
		flame_wlan_kern_link(lk.up != 0, &lk);
	}
	if (do_join) {
		flame_wlan_kern_join_done(j_st);
	}
	if (do_left) {
		flame_wlan_kern_left(l_st);
	}
	if (do_rssi) {
		flame_wlan_kern_rssi(r_val, r_rate, r_bssid);
	}

	for (;;) {
		struct sw_ev_frame f;
		lck_mtx_lock(&sw_lock);
		if (sw_rx_cnt == 0) {
			lck_mtx_unlock(&sw_lock);
			break;
		}
		f = sw_rxq[sw_rx_head];
		sw_rx_head = (sw_rx_head + 1) % SW_RX_RING;
		sw_rx_cnt--;
		lck_mtx_unlock(&sw_lock);
		flame_wlan_kern_rx(f.data, f.len);
	}
	/* TEL-08: flush SoftAP events & RX Ethernet frames without sw_lock held */
	for (;;) {
		struct sw_ap_ev ev;
		lck_mtx_lock(&sw_lock);
		if (sw_ap_ev_cnt == 0) {
			lck_mtx_unlock(&sw_lock);
			break;
		}
		ev = sw_ap_evq[sw_ap_ev_head];
		sw_ap_ev_head = (sw_ap_ev_head + 1) % SW_AP_EV_RING;
		sw_ap_ev_cnt--;
		lck_mtx_unlock(&sw_lock);
		redwood_apple80211_ap_event(ev.code, ev.data, ev.len);
	}
	for (;;) {
		struct sw_ev_frame f;
		lck_mtx_lock(&sw_lock);
		if (sw_ap_rx_cnt == 0) {
			lck_mtx_unlock(&sw_lock);
			break;
		}
		f = sw_ap_rxq[sw_ap_rx_head];
		sw_ap_rx_head = (sw_ap_rx_head + 1) % SW_AP_RX_RING;
		sw_ap_rx_cnt--;
		lck_mtx_unlock(&sw_lock);
		redwood_ap_net_input(f.data, f.len);
	}
}

/* ---- Kernel thread main loop ---- */

static uint64_t radio_start_ms;

static uint32_t
sw_pick_sleep_ms(uint64_t now)
{
	bool irq_live = (ce_up && sw_irq_cfg != 0 && sw_irq_armed_mask != 0);
	sw_last_bucket = SW_BK_SETUP;
	if (!wlfw_done || !ce_up || !htc_ready || !wmi_ready || htt_state != 2 || !scan_started) {
		return irq_live ? 100U : 10U;
	}
	if (ap_state == AP_UP) {
		for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
			if (ap_stas[i].used && (ap_stas[i].assoc_pending || ap_stas[i].arrive_pending)) {
				return 10U;
			}
		}
	}
	if (scanning || s_join_asked || (s_state >= S_START && s_state < S_UP) ||
	    ap_req_start || ap_req_stop || ap_state == AP_START || ap_stop_pend || sta_stop_pend) {
		return irq_live ? 100U : 2U;
	}
	if (now - sw_last_act_ms < (uint64_t)sw_hold_ms) {
		sw_last_bucket = SW_BK_BUSY;
		return irq_live ? 100U : (uint32_t)sw_busy_ms;
	}
	if (s_state == S_UP) {
		if (sweet_display_off) {
			sw_last_bucket = SW_BK_OFF;
			return irq_live ? 1000U : (uint32_t)sw_off_ms;
		}
		sw_last_bucket = SW_BK_UP;
		return irq_live ? 500U : (uint32_t)sw_up_ms;
	}
	return irq_live ? 500U : 100U;
}

static void
sweet_wlan_thread(void *arg __unused, wait_result_t wr __unused)
{
	WLOG("thread started");

	while (rootvnode == NULLVP) {
		(void)sw_wait_ms(100);
	}

	sw_read_configs();
	sw_crypto_ok = (crypto_selftest() != 0);

	while (!sw_rails_ok) {
		if (wlan_power_up() == 0) {
			sw_rails_ok = true;
			break;
		}
		(void)sw_wait_ms(100);
	}

	for (;;) {
		sweet_stall_beat(SWEET_STALL_WLAN, "wlan:qrtr_drain");   /* 1311 */
		uint64_t now = now_ms();
		sw_qrtr_drain();
		SWEET_WHERE(SWEET_STALL_WLAN, "wlan:wlfw");

		if (!wlfw_up) {
			uint32_t n = 0, p = 0;
			if (sbb_srv_lookup(WLFW_SERVICE, &n, &p)) {
				wlfw_node = n;
				wlfw_port = p;
				wlfw_up = true;
				WLOG("wlfw: found server %#x at %u:%x", WLFW_SERVICE, wlfw_node, wlfw_port);
			}
		}
		if (sw_recover_req && wlfw_up) {
			int force_req = sw_recover_req;
			uint64_t rnow = now_ms();
			if (force_req == 2 || sw_last_recover_ms == 0 || rnow - sw_last_recover_ms >= SW_RECOVER_MIN_MS) {
				sw_recover_req = 0;
				sw_last_recover_ms = rnow;
				sw_recover_cnt++;
				WLOG("recover #%u: Wi-Fi-only WLFW mode OFF/ON (reason=%s)", sw_recover_cnt, sw_recover_reason);
				sweet_stall_idle(SWEET_STALL_WLAN, "wlan:recover");
				lck_mtx_lock(&sw_lock);
				sw_ce_irq_disarm();
				ce_up = false;
				radio_start_ms = 0;
				if (s_state == S_UP) {
					w_queue_link(0);
				}
				if (br_scan_pend) {
					br_scan_pend = false;
					ev_scan_status = 0;
					ev_scan_done_pend = true;
				}
				if (br_join_pend) {
					br_join_pend = false;
					bzero(br_join_key, sizeof(br_join_key));
					ev_join_status = ETIMEDOUT;
					ev_join_done_pend = true;
				}
				lck_mtx_unlock(&sw_lock);
				sw_flush_events_unlocked();
				(void)wlfw_mode_off();
				sleep_us(100000);
				wlfw_reset_state_soft();
			}
		}
		if (wlfw_up && !wlfw_started) {
			sweet_stall_idle(SWEET_STALL_WLAN, "wlan:wlfw_start");  /* 1311: bring-up (QMI waits), not watched */
			if (wlfw_start() == 0) {
				wlfw_done = true;
				sleep_us(100000);
				if (ce_start() == 0) {
					radio_start_ms = now_ms();
				}
			}
		}

		SWEET_WHERE(SWEET_STALL_WLAN, "wlan:sw_lock");          /* 1311 */
		lck_mtx_lock(&sw_lock);
		now = now_ms();
		if (ce_up) {
			SWEET_WHERE(SWEET_STALL_WLAN, "wlan:ce_poll");
			ce_poll();
			SWEET_WHERE(SWEET_STALL_WLAN, "wlan:htt_scan");
			now = now_ms();
			if (htt_state == 1 && now > htt_req_ms + 2000ULL) {
				htt_configure("timeout");
			}
			if (!htc_ready && radio_start_ms && now - radio_start_ms > 5000ULL) {
				radio_start_ms = 0;
				sw_wd_wmi_tmo++;
				WLOG("watchdog: no HTC READY in 5 s -> recover");
				sw_recover_reason = "htc-tmo";
				sw_recover_req = 1;
			} else if (htc_ready && !wmi_ready && radio_start_ms && now - radio_start_ms > SW_WMI_TMO_MS) {
				radio_start_ms = 0;
				sw_wd_wmi_tmo++;
				WLOG("watchdog: no WMI READY in 10 s -> recover");
				sw_recover_reason = "wmi-ready-tmo";
				sw_recover_req = 1;
			}
			if (wmi_ready && wmiq_tail != wmiq_head && wmi_tx_wait_ms && now - wmi_tx_wait_ms > SW_WMI_TMO_MS) {
				wmi_tx_wait_ms = 0;
				sw_wd_wmi_tmo++;
				WLOG("watchdog: WMI credit stall >10 s (queued %u) -> recover", wmiq_tail - wmiq_head);
				sw_recover_reason = "wmi-stall";
				sw_recover_req = 1;
			}
			if (ce_tx_stuck_ms && now - ce_tx_stuck_ms > SW_CE_TMO_MS) {
				ce_tx_stuck_ms = 0;
				sw_wd_ce_tmo++;
				WLOG("watchdog: CE TX ring stall >15 s -> recover");
				sw_recover_reason = "ce-stall";
				sw_recover_req = 1;
			}
			if (scanning && scan_start_ms && now - scan_start_ms > SW_SCAN_TMO_MS) {
				scanning = 0;
				scan_start_ms = 0;
				sw_wd_scan_tmo++;
				sw_scan_consec_tmo++;
				WLOG("watchdog: scan stalled >20 s (total %u, consec %u)", sw_wd_scan_tmo, sw_scan_consec_tmo);
				if (br_scan_pend) {
					br_scan_pend = false;
					ev_scan_status = 0;
					ev_scan_done_pend = true;
				}
				if (sw_scan_consec_tmo >= 2) {
					sw_recover_reason = "scan-stall";
					sw_recover_req = 1;
				}
			}
			if (scan_started && !scanning && next_scan_ms && now >= next_scan_ms) {
				next_scan_ms = 0;
				if (s_state == S_IDLE && !s_join_asked && ap_state == AP_IDLE) {
					scanning = !scan_send_start();
					scan_start_ms = scanning ? now : 0;
				}
			}
			SWEET_WHERE(SWEET_STALL_WLAN, "wlan:sta_poll");  /* 1311 */
			sta_poll();
			ap_poll_locked(now);
			if (wmi_ready) {
				bool want_ps = (s_state == S_UP) && (ap_state == AP_IDLE) &&
				    ((sw_ps_cfg == 2) || (sw_ps_cfg == 1 && sweet_display_off != 0));
				if ((want_ps ? 1 : 0) != sw_ps_cur) {
					if (w_ps_set(want_ps) == 0) {
						sw_ps_cur = want_ps ? 1 : 0;
						sw_ps_toggles++;
						WLOG("ps: WMI STA_PS_MODE -> %d (cfg %d disp_off %d)",
						    sw_ps_cur, sw_ps_cfg, sweet_display_off);
					}
				}
			}
		}
		SWEET_WHERE(SWEET_STALL_WLAN, "wlan:reqs_timers");       /* 1311 */
		sw_process_reqs_and_timers_locked(now);
		if (ce_up) {
			if (sw_irq_cfg != 0 && sw_irq_attached_mask != 0) {
				sw_ce_irq_arm();
			} else if (sw_irq_armed_mask != 0) {
				sw_ce_irq_disarm();
			}
		}
		uint32_t sl_ms = sw_pick_sleep_ms(now_ms());
		uint32_t bk = sw_last_bucket;
		sw_last_sleep_ms = sl_ms;
		lck_mtx_unlock(&sw_lock);

		SWEET_WHERE(SWEET_STALL_WLAN, "wlan:flush_events");     /* 1311 */
		sw_flush_events_unlocked();

		SWEET_WHERE(SWEET_STALL_WLAN, "wlan:sleep");             /* 1311 */
		bool kicked = sw_wait_ms(sl_ms);
		if (kicked) {
			sw_wake_kick++;
		} else {
			sw_wake_tmo++;
		}
		sw_wake_bk[bk < SW_BK_N ? bk : SW_BK_SETUP]++;
		sw_wake_count++;
	}
}

/* ---- Entry points called by flame_wlan.c ---- */

bool sweet_wlan_on(void);
int sweet_wlan_scan_req(void);
int sweet_wlan_join_req(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, uint8_t kind, const uint8_t *key, unsigned key_len);
int sweet_wlan_leave_req(void);
bool sweet_wlan_tx_ether(const uint8_t *frame, size_t length);

bool
sweet_wlan_on(void)
{
	return sw_enabled == 1 && sw_started;
}

int
sweet_wlan_scan_req(void)
{
	if (!sweet_wlan_on()) {
		return ENXIO;
	}
	lck_mtx_lock(&sw_lock);
	req_scan_pend = true;
	lck_mtx_unlock(&sw_lock);
	sw_kick();
	return 0;
}

int
sweet_wlan_join_req(const uint8_t *ssid, unsigned ssid_len, const uint8_t *bssid, uint8_t kind, const uint8_t *key, unsigned key_len)
{
	if (!sweet_wlan_on()) {
		return ENXIO;
	}
	if (ssid_len == 0 || ssid_len > 32 || key_len > 64) {
		return EINVAL;
	}
	lck_mtx_lock(&sw_lock);
	bzero(&req_join_data, sizeof(req_join_data));
	memcpy(req_join_data.ssid, ssid, ssid_len);
	req_join_data.ssid_len = (uint8_t)ssid_len;
	if (bssid != NULL) {
		memcpy(req_join_data.bssid, bssid, 6);
	} else {
		req_join_data.any_bssid = 1;
	}
	req_join_data.key_kind = kind;
	req_join_data.key_len = (uint8_t)key_len;
	if (key_len) {
		memcpy(req_join_data.key, key, key_len);
	}
	req_join_pend = true;
	lck_mtx_unlock(&sw_lock);
	sw_kick();
	return 0;
}

int
sweet_wlan_leave_req(void)
{
	if (!sweet_wlan_on()) {
		return ENXIO;
	}
	lck_mtx_lock(&sw_lock);
	req_leave_pend = true;
	lck_mtx_unlock(&sw_lock);
	sw_kick();
	return 0;
}

bool
sweet_wlan_tx_ether(const uint8_t *frame, size_t length)
{
	if (!sweet_wlan_on() || length < 14 || length > FW_FRAME_MAX) {
		return false;
	}
	lck_mtx_lock(&sw_lock);
	int r = (s_state == S_UP) ? w_tx_ether(frame, (uint32_t)length, 0) : -1;
	lck_mtx_unlock(&sw_lock);
	if (r == 0) {
		sw_kick();
		return true;
	}
	return false;
}


/* ---- TEL-08: SoftAP entry points called by redwood_apple80211.c & redwood_net.c ---- */

bool
sweet_wlan_ap_enabled(void)
{
	return sweet_wlan_on() && sw_ap_cfg != 0;
}

int
sweet_wlan_ap_create(const char *ifname, uint8_t mac_inout[6])
{
	if (!sweet_wlan_ap_enabled()) {
		return EOPNOTSUPP;
	}
	uint8_t mac[6];
	lck_mtx_lock(&sw_lock);
	bool caller_zero = (mac_inout[0] | mac_inout[1] | mac_inout[2] | mac_inout[3] | mac_inout[4] | mac_inout[5]) == 0;
	if (caller_zero) {
		memcpy(mac, radio_mac, 6);
		mac[0] = (uint8_t)((mac[0] | 0x02U) & ~0x01U); /* locally administered unicast */
		mac[5] ^= 0x01U;
	} else {
		memcpy(mac, mac_inout, 6);
	}
	memcpy(ap_mac, mac, 6);
	memcpy(mac_inout, mac, 6);
	ap_if_created = true;
	lck_mtx_unlock(&sw_lock);
	return redwood_ap_net_create(ifname, mac);
}

int
sweet_wlan_ap_delete(void)
{
	(void)sweet_wlan_ap_stop();
	lck_mtx_lock(&sw_lock);
	ap_if_created = false;
	lck_mtx_unlock(&sw_lock);
	redwood_ap_net_delete();
	return 0;
}

int
sweet_wlan_ap_start(const struct sweet_ap_start_cfg *cfg)
{
	if (!sweet_wlan_ap_enabled() || cfg == NULL) {
		return ENXIO;
	}
	struct timespec ts = { .tv_sec = 5, .tv_nsec = 0 };
	lck_mtx_lock(&sw_lock);
	ap_req_cfg = *cfg;
	ap_req_result = ETIMEDOUT;
	ap_req_start = true;
	sw_kick();
	(void)msleep(&ap_req_wait_chan, &sw_lock, PZERO, "sw_ap_start", &ts);
	int rc = ap_req_result;
	lck_mtx_unlock(&sw_lock);
	return rc;
}

int
sweet_wlan_ap_stop(void)
{
	if (!sweet_wlan_on()) {
		return 0;
	}
	struct timespec ts = { .tv_sec = 2, .tv_nsec = 0 };
	lck_mtx_lock(&sw_lock);
	if (ap_state == AP_IDLE && !ap_vdev_created) {
		lck_mtx_unlock(&sw_lock);
		return 0;
	}
	ap_req_result = 0;
	ap_req_stop = true;
	sw_kick();
	(void)msleep(&ap_req_wait_chan, &sw_lock, PZERO, "sw_ap_stop", &ts);
	int rc = ap_req_result;
	lck_mtx_unlock(&sw_lock);
	return rc;
}

int
sweet_wlan_ap_set_ies(const uint8_t *ies, uint16_t len)
{
	if (!sweet_wlan_ap_enabled()) {
		return ENXIO;
	}
	lck_mtx_lock(&sw_lock);
	ap_extra_ie_len = len <= sizeof(ap_extra_ie) ? len : (uint16_t)sizeof(ap_extra_ie);
	if (ap_extra_ie_len && ies) {
		memcpy(ap_extra_ie, ies, ap_extra_ie_len);
	}
	if (ap_state == AP_UP) {
		ap_req_bcn_refresh = true;
		sw_kick();
	}
	lck_mtx_unlock(&sw_lock);
	return 0;
}

int
sweet_wlan_ap_install_key(const uint8_t peer_mac[6], bool group, uint16_t key_idx, uint32_t cipher,
    const uint8_t *key, uint32_t key_len)
{
	if (!sweet_wlan_ap_enabled()) {
		return ENXIO;
	}
	uint32_t wmi_cipher = 0; /* WMI_CIPHER_NONE */
	if (key_len > 0) {
		if (cipher == 4 || cipher == 5) {
			/* Apple80211 CIPHER_AES_CCM = 5 (hostapd WPA_ALG_CCMP), 4 = AES_OCB/legacy */
			wmi_cipher = WMI_CIPHER_CCMP;
		} else if (cipher == 3) {
			wmi_cipher = WMI_CIPHER_TKIP;
		} else if (cipher == 7 || cipher == 8) {
			/* AES-CMAC / BIP IGTK: software/ignored cleanly */
			return 0;
		} else {
			return EINVAL;
		}
	}
	lck_mtx_lock(&sw_lock);
	if (ap_state != AP_UP || !wmi_ready) {
		lck_mtx_unlock(&sw_lock);
		return ENXIO;
	}
	int rc = 0;
	if (group) {
		rc = w_install_key_vid(AP_VDEV_ID, ap_mac, 1, key_idx, wmi_cipher, key, key_len) == 0 ? 0 : EIO;
		if (rc == 0) {
			ap_gtk_set = (key_len > 0);
			WLOG("ap: installed GTK idx=%u cipher=%u len=%u", key_idx, wmi_cipher, key_len);
		}
	} else {
		struct ap_sta_entry *st = ap_sta_find(peer_mac);
		if (!st) {
			lck_mtx_unlock(&sw_lock);
			return key_len == 0 ? 0 : ENOENT;
		}
		rc = w_install_key_vid(AP_VDEV_ID, st->mac, 0, key_idx, wmi_cipher, key, key_len) == 0 ? 0 : EIO;
		if (rc == 0) {
			st->has_ptk = (key_len > 0);
			WLOG("ap: installed PTK %02x:%02x:%02x:%02x:%02x:%02x idx=%u cipher=%u len=%u",
			    st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5],
			    key_idx, wmi_cipher, key_len);
		}
	}
	lck_mtx_unlock(&sw_lock);
	sw_kick();
	return rc;
}

int
sweet_wlan_ap_sta_authorize(const uint8_t mac[6], bool authorize)
{
	if (!sweet_wlan_ap_enabled()) {
		return ENXIO;
	}
	lck_mtx_lock(&sw_lock);
	struct ap_sta_entry *st = (ap_state == AP_UP) ? ap_sta_find(mac) : NULL;
	if (!st) {
		lck_mtx_unlock(&sw_lock);
		return authorize ? ENOENT : 0;
	}
	st->authorized = authorize;
	int rc = w_peer_param_vid(AP_VDEV_ID, st->mac, PEER_PARAM_AUTHORIZE, authorize ? 1U : 0U) == 0 ? 0 : EIO;
	WLOG("ap: STA %02x:%02x:%02x:%02x:%02x:%02x authorize=%d rc=%d",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], authorize ? 1 : 0, rc);
	lck_mtx_unlock(&sw_lock);
	sw_kick();
	return rc;
}

int
sweet_wlan_ap_sta_kick(const uint8_t mac[6], uint16_t reason, bool deauth)
{
	if (!sweet_wlan_ap_enabled()) {
		return ENXIO;
	}
	lck_mtx_lock(&sw_lock);
	struct ap_sta_entry *st = (ap_state == AP_UP) ? ap_sta_find(mac) : NULL;
	if (st) {
		ap_send_deauth_frame(st->mac, reason ? reason : 3U, deauth);
		ap_sta_remove(st, deauth ? "hostapd deauth" : "hostapd disassoc");
	}
	lck_mtx_unlock(&sw_lock);
	sw_kick();
	return 0;
}

int
sweet_wlan_ap_get_sta_ie(const uint8_t mac[6], uint8_t *out, uint32_t *len_inout)
{
	if (!sweet_wlan_ap_enabled() || out == NULL || len_inout == NULL) {
		return EINVAL;
	}
	lck_mtx_lock(&sw_lock);
	struct ap_sta_entry *st = ap_sta_find(mac);
	if (!st || !st->associated) {
		lck_mtx_unlock(&sw_lock);
		return ENOENT;
	}
	/* hostapd expects STA_IE_LIST payload (+0x10) to start directly with the RSN (0x30) or WPA IE */
	const uint8_t *ie = find_ie(st->ie, st->ie_len, 48);
	if (!ie) {
		/* Fallback: WPA1 vendor IE (0xdd, OUI 00:50:f2:01) */
		for (uint32_t o = 0; o + 2 <= st->ie_len && o + 2 + st->ie[o + 1] <= st->ie_len;
		     o += 2 + st->ie[o + 1]) {
			if (st->ie[o] == 221 && st->ie[o + 1] >= 4 &&
			    st->ie[o + 2] == 0x00 && st->ie[o + 3] == 0x50 &&
			    st->ie[o + 4] == 0xf2 && st->ie[o + 5] == 0x01) {
				ie = st->ie + o;
				break;
			}
		}
	}
	uint32_t n = 0;
	if (ie) {
		uint32_t total = 2U + ie[1];
		n = MIN(total, *len_inout);
		memcpy(out, ie, n);
		WLOG("ap: STA_IE_LIST %02x:%02x:%02x:%02x:%02x:%02x -> tag=%#x len=%u",
		    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ie[0], n);
	}
	*len_inout = n;
	lck_mtx_unlock(&sw_lock);
	return 0;
}

uint32_t
sweet_wlan_ap_get_stations(uint8_t (*macs)[6], uint32_t max_count)
{
	uint32_t n = 0;
	lck_mtx_lock(&sw_lock);
	for (uint32_t i = 0; i < MAX_AP_STAS && n < max_count; i++) {
		if (ap_stas[i].used && ap_stas[i].associated) {
			memcpy(macs[n++], ap_stas[i].mac, 6);
		}
	}
	lck_mtx_unlock(&sw_lock);
	return n;
}

void
sweet_wlan_ap_get_state(struct sweet_ap_state *out)
{
	bzero(out, sizeof(*out));
	lck_mtx_lock(&sw_lock);
	out->created = ap_if_created;
	out->running = (ap_state == AP_UP);
	memcpy(out->mac, ap_mac, 6);
	out->ssid_len = ap_ssid_len;
	memcpy(out->ssid, ap_ssid, ap_ssid_len);
	out->hidden = ap_hidden;
	out->channel = ap_channel;
	out->freq = ap_freq;
	out->auth_lower = ap_auth_lower;
	out->auth_upper = ap_auth_upper;
	for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
		if (ap_stas[i].used && ap_stas[i].associated) {
			out->sta_count++;
		}
	}
	lck_mtx_unlock(&sw_lock);
}

bool
sweet_wlan_ap_tx_ether(const uint8_t *frame, size_t length)
{
	if (!sweet_wlan_ap_enabled() || length < 14 || length > FW_FRAME_MAX) {
		return false;
	}
	lck_mtx_lock(&sw_lock);
	int r = ap_tx_ether_locked(frame, (uint32_t)length);
	lck_mtx_unlock(&sw_lock);
	if (r == 0) {
		sw_kick();
		return true;
	}
	return false;
}

/* ---- Sysctls & Init ---- */

static int
sysctl_sweet_wlan_kernel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = sweet_wlan_on() ? 1 : 0;
	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_kernel, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_sweet_wlan_kernel, "I", "redfin 1308: 1 if in-kernel WCN3990 Wi-Fi driver owns radio");

static int
sysctl_sweet_wlan_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t ap_nsta = 0;
	for (uint32_t i = 0; i < MAX_AP_STAS; i++) {
		if (ap_stas[i].used && ap_stas[i].associated) {
			ap_nsta++;
		}
	}
	char buf[720];
	int n = snprintf(buf, sizeof(buf),
	    "on %d smmu %d rails %d crypto %d wlfw %d/%d ce %d htc %d/%d wmi %d htt %u hello %d | state %u ht %d qos %d bss %u scans %u | tx %u/%u fail %u rx %u msdus %u qdrop %u rxdrop %u | sleep %u ms wakes %llu"
	    " | kick %llu tmo %llu | bk busy %llu up %llu off %llu setup %llu | irq %d/%#x/%llu | ps %d/%d/%u/%d | wow %d/%d/%d/%d bmiss %u/%u | rec %u wd %u/%u/%u | ap %d/%u ch %u stas %u tx %u rx %u",
	    sweet_wlan_on() ? 1 : 0, sw_smmu_ok ? 1 : 0, sw_rails_ok ? 1 : 0, sw_crypto_ok ? 1 : 0,
	    wlfw_up ? 1 : 0, wlfw_done ? 1 : 0, ce_up ? 1 : 0, htc_ready, htc_setup, wmi_ready, htt_state,
	    sw_hello_sent ? 1 : 0, (unsigned)s_state, s_ht, s_qos, nbss, scans, tx_sent, tx_done, tx_fail,
	    rx_up, htt_msdus, sw_q_drop, sw_rx_drop, sw_last_sleep_ms, (unsigned long long)sw_wake_count,
	    (unsigned long long)sw_wake_kick, (unsigned long long)sw_wake_tmo,
	    (unsigned long long)sw_wake_bk[SW_BK_BUSY], (unsigned long long)sw_wake_bk[SW_BK_UP],
	    (unsigned long long)sw_wake_bk[SW_BK_OFF], (unsigned long long)sw_wake_bk[SW_BK_SETUP],
	    sw_irq_cfg, sw_irq_armed_mask, (unsigned long long)os_atomic_load(&sw_irq_count, relaxed),
	    sw_ps_cur, sw_ps_cfg, sw_ps_toggles, sw_ps_listen,
	    wmi_svc(6), wmi_svc(36), wmi_svc(43), wmi_svc(67), sw_bmiss_cnt, sw_kickout_cnt,
	    sw_recover_cnt, sw_wd_scan_tmo, sw_wd_wmi_tmo, sw_wd_ce_tmo,
	    sw_ap_cfg, (unsigned)ap_state, (unsigned)ap_channel, ap_nsta, ap_tx_pkts, ap_rx_pkts);
	if (n < 0) {
		return EINVAL;
	}
	if (n >= (int)sizeof(buf)) {
		n = (int)sizeof(buf) - 1;
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_sweet_wlan_stats, "A", "redfin 1308: kernel Wi-Fi driver status and counters");

/* 1309: poll tuning knobs; arg2 = index into sw_tune_lim (min, max). Out-of-range writes are clamped. */
static const int sw_tune_lim[9][2] = {
	{ 0, 5000 },    /* hold_ms */
	{ 1, 1000 },    /* busy_ms */
	{ 1, 1000 },    /* up_ms */
	{ 1, 1000 },    /* off_ms */
	{ 0, 1 },       /* act_mode */
	{ 0, 2 },       /* ps */
	{ 0, 1 },       /* irq */
	{ 1, 10 },      /* ps_listen */
	{ 0, 1 },       /* ap */
};

static int
sysctl_sweet_wlan_tune SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp)
	int *p = (int *)arg1;
	int v = *p;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (arg2 < 0 || arg2 >= 9) {
		return EINVAL;
	}
	if (v < sw_tune_lim[arg2][0]) {
		v = sw_tune_lim[arg2][0];
	}
	if (v > sw_tune_lim[arg2][1]) {
		v = sw_tune_lim[arg2][1];
	}
	*p = v;
	sw_kick();
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_hold_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_hold_ms, 0, sysctl_sweet_wlan_tune, "I", "redfin 1309: ms of fast polling after activity (0-5000, default 50)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_busy_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_busy_ms, 1, sysctl_sweet_wlan_tune, "I", "redfin 1309: poll interval while active (1-1000, default 2)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_up_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_up_ms, 2, sysctl_sweet_wlan_tune, "I", "redfin 1309: idle poll interval, associated, display on (1-1000, default 15)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_off_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_off_ms, 3, sysctl_sweet_wlan_tune, "I", "redfin 1309: idle poll interval, associated, display off (1-1000, default 50)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_act_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_act_mode, 4, sysctl_sweet_wlan_tune, "I", "redfin 1309: 0 any CE rx is activity (1308), 1 data path only");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_ps, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_ps_cfg, 5, sysctl_sweet_wlan_tune, "I", "redfin 1622/NET-03: WMI STA_PS_MODE (0=off, 1=on when display off, 2=always on)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_irq, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_irq_cfg, 6, sysctl_sweet_wlan_tune, "I", "NET-03: WCN3990 CE interrupt-driven RX path (1=IRQ, 0=polling fallback)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_ps_listen, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_ps_listen, 7, sysctl_sweet_wlan_tune, "I", "NET-03: WMI STA PS DTIM listen interval in beacons (1..10, default 3)");
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_ap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sw_ap_cfg, 8, sysctl_sweet_wlan_tune, "I", "TEL-08: WCN3990 SoftAP / Personal Hotspot support (1=on, 0=off)");

static int
sysctl_sweet_wlan_recover SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)sw_recover_cnt;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (v > 0) {
		sw_recover_reason = "sysctl";
		sw_recover_req = 2;
		sw_kick();
	}
	return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, sweet_wlan_recover, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_sweet_wlan_recover, "I", "redfin 1560 (NET-02): read recovery count; write 1 to force Wi-Fi-only WLFW recovery");

void sweet_wlan_init(void);

void
sweet_wlan_init(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweetwlank", &on, sizeof(on));
	sw_enabled = (on != 0) ? 1 : 0;
	if (!sw_enabled) {
		WLOG("disabled by sweetwlank=0 (userland wland mode)");
		return;
	}
	smmu_va = ml_io_map_unmappable((vm_offset_t)SMMU_PA, SMMU_SIZE, VM_WIMG_IO);
	wlan_va = ml_io_map_unmappable((vm_offset_t)WLAN_PA, WLAN_MAP_SIZE, VM_WIMG_IO);
	pool_va = ml_io_map_unmappable((vm_offset_t)POOL_PA, POOL_SIZE, VM_WIMG_IO);
	if (!smmu_va || !wlan_va || !pool_va) {
		WLOG("ml_io_map failed (%p %p %p)", (void *)smmu_va, (void *)wlan_va, (void *)pool_va);
		sw_enabled = 0;
		return;
	}
	/* Must run before sweet_abp_init() boots the modem. */
	sw_smmu_ok = (smmu_stream_identity(WLAN_SID, WLAN_SID_MASK, "WLAN") == 0);
	thread_t th = THREAD_NULL;
	if (kernel_thread_start(sweet_wlan_thread, NULL, &th) != KERN_SUCCESS) {
		WLOG("kernel_thread_start failed");
		sw_enabled = 0;
		return;
	}
	thread_deallocate(th);
	sw_started = true;
	WLOG("init ok (smmu=%d)", sw_smmu_ok ? 1 : 0);
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
