/*
 * wland: WLAN bring-up for the Pixel 4 from userland (/dev/pmem), the way
 * the GPU was brought up: the modem DSP hosts the WLAN firmware (icnss /
 * WCN3990 family), so: power votes, PAS-boot the modem, SMP2P, then GLINK +
 * QRTR + QMI to the WLFW service, then the WLAN copy engines for WMI.
 *
 *   wland smem              SMEM partitions and the items we care about
 *   wland smp2p             modem SMP2P state (in: 435, out: 428)
 *   wland vote RES LVL      RPMh ARC level vote (index) for RES (e.g. mss.lvl)
 *   wland levels RES        cmd-db levels of an ARC resource
 *   wland bcm RES X [Y]     RPMh BCM (bus bandwidth) vote, e.g. MC0 (DDR) / SH0 (memory NoC); 0x3fff = top
 *   wland smp2p-init        our outbound SMP2P item + doorbell; shows the modem's entries
 *   wland qmp MSG           message to the AOP over QMP (opens the link if needed)
 *   wland shutdown          PAS shutdown of the modem
 *   wland boot              power votes + PAS boot of the modem + wait for ready
 *   wland smp2p-ipa VALUE   our outbound SMP2P entry "ipa" (IPA clock answer to the modem: 3 = valid + on)
 *   wland ipahw regs|smmu|hwinit|meminit   IPA v4.7 AP-side setup (ipa.c; cellular data)
 *   wland pas-load ID DIR NAME PA SIZE  TrustZone PAS load of DIR/NAME.mdt into a carve-out (other peripherals)
 *   wland smmu              the WLAN DMA stream through a translation-off SMMU bank (radio.c)
 *   wland up [SECS]         all of it from a fresh boot, then the radio: copy engines, WMI, passive scans
 *   wland auto              the boot job (launchd org.iosonpixel.wland): `up 0` once per phone boot in a child that
 *                           is started again (5 tries, back-off) if it ends before the modem boot; log in
 *                           /var/local/wland.log (last boot's: .prev), progress in /var/local/wland.boot;
 *                           off with /var/local/wland.off or sweetwifi=0
 * While joined, SIGUSR1 drops the link (tests the rejoin).
 * ipa=1 in /var/local/cell.on: the running wland brings the IPA up once per boot before the SIM is unlocked (IPA auto).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>
#include "pmem.h"
#include "ipcc.h"
#include "smem.h"
#include "link.h"
#include "rmtfs.h"
#include "pdmapper.h"
#include "tftp.h"
#include "wlfw.h"
#include "radio.h"
#include "ipnet.h"
#include "bridge.h"
#include "abpbridge.h"
#include "cell.h"
#include "ssctl.h"
#include "ipa.h"
#include "ipaqmi.h"
#include "ipagsi.h"

static void set_stage(const char *stage);	/* wland auto: progress in /var/local/wland.boot (no-op otherwise) */
static void ipa_auto_poll(void);		/* ipa=1 in cell.on: the IPA bring-up (IPA auto, below) */
static void ipa_auto_allow(void);

/* cmd-db aux levels (as in the GPU's arc votes) */
/* Every cmd-db entry: name, RPMh slave (3 ARC, 4 VRM, 5 BCM), address. */
static void cmddb_list(void)
{
	uint64_t db = rd32(0x0c3f000cull);
	if (rd32(db + 4) != 0x0c0330db)
		return;
	uint64_t data = db + 4 + 4 + 8 * 16 + 4 + 4;
	for (uint32_t r = 0; r < 8; r++) {
		uint64_t rh = db + 8 + 16 * r;
		uint32_t w0 = rd32(rh), w1 = rd32(rh + 4);
		uint32_t hoff = w0 >> 16, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt; e++) {
			uint64_t ent = data + hoff + 24 * e;
			char name[9];
			for (uint32_t i = 0; i < 8; i++)
				name[i] = (char)(rd32(ent + (i & ~3u)) >> (8 * (i & 3)));
			name[8] = 0;
			printf("%-8s slave %u addr %05x\n", name, w0 & 0xffff, rd32(ent + 16));
		}
	}
}

static int cmddb_aux(const char *id, uint64_t *aux, uint32_t *len)
{
	uint64_t db = rd32(0x0c3f000cull);
	if (rd32(db + 4) != 0x0c0330db)
		return -1;
	uint64_t data = db + 4 + 4 + 8 * 16 + 4 + 4;
	for (uint32_t r = 0; r < 8; r++) {
		uint64_t rh = db + 8 + 16 * r;
		uint32_t w0 = rd32(rh), w1 = rd32(rh + 4);
		uint32_t hoff = w0 >> 16, doff = w1 & 0xffff, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt; e++) {
			uint64_t ent = data + hoff + 24 * e;
			char name[9];
			for (uint32_t i = 0; i < 8; i++)
				name[i] = (char)(rd32(ent + (i & ~3u)) >> (8 * (i & 3)));
			name[8] = 0;
			if (strncmp(name, id, 8))
				continue;
			uint32_t w5 = rd32(ent + 20);
			*len = w5 & 0xffff;
			*aux = data + doff + (w5 >> 16);
			return 0;
		}
	}
	return -1;
}

static uint32_t aux16(uint64_t aux, uint32_t i)
{
	return (rd32(aux + 2 * (i & ~1u)) >> (16 * (i & 1))) & 0xffff;
}

static int levels(const char *res, int print)
{
	uint64_t aux;
	uint32_t len;
	if (cmddb_aux(res, &aux, &len)) {
		fprintf(stderr, "%s: not in cmd-db\n", res);
		return -1;
	}
	if (print) {
		printf("%s:", res);
		for (uint32_t i = 0; i < len / 2; i++)
			printf(" [%u]=%u", i, aux16(aux, i));
		printf("\n");
	}
	return (int)(len / 2);
}

static int vote(const char *res, uint32_t level_index)
{
	uint32_t off[1] = { 0 }, val[1] = { level_index };
	int rc = pm_rpmh(res, 1, off, val);
	printf("vote %s level index %u -> %d\n", res, level_index, rc);
	return rc;
}

/*
 * The WLAN supplies (icnss in the stock DT: vdd-cx-mx, vdd-1.8-xo, vdd-1.3-rfa, vdd-3.3-ch0), RPMh VRM
 * votes as Linux qcom-rpmh-regulator: voltage (mV) at 0, enable at 4, mode at 8 (PMIC5 LDO HPM = 7).
 * Without them the WLAN firmware takes an exception once calibration starts (after the cal report).
 */
static int qmp_send(const char *msg);

/* a BCM (bus) vote: x = average, y = peak, in the BCM's own units (0x3fff = its top level); commit + valid */
static int bcm_vote(const char *res, uint32_t x, uint32_t y)
{
	x &= 0x3fff;
	y &= 0x3fff;
	uint32_t off[1] = { 0 }, val[1] = { 1u << 30 | 1u << 29 | x << 14 | y };
	int rc = pm_rpmh(res, 1, off, val);
	printf("bcm %s x %#x y %#x (%#x) -> %d\n", res, x, y, val[0], rc);
	return rc;
}

static int wlan_power(void)
{
	/*
	 * redfin (lito.dtsi icnss) rails in the driver's order (icnss_vreg_info): cx-mx L1A (DT
	 * cx-mx-config <0 0>: enable only, no voltage), 1.8-xo L14A, 1.3-rfa L2C, 3.3-ch1 L11C,
	 * 3.3-ch0 L10C, both 3312 mV. (sunfish: L9A 640, L1C, L2C, L11C, L10C.)
	 * mv 0 = enable + mode only.
	 * /var/local/wlan-rails.conf ("ldoXN MV" per line) replaces the table for experiments.
	 */
	static struct { char res[16]; uint32_t mv; } ldo[8] = {
		{ "ldoa1", 0 }, { "ldoa14", 1800 }, { "ldoc2", 1304 }, { "ldoc11", 3312 }, { "ldoc10", 3312 },
	};
	unsigned nldo = 5;
	FILE *rf = fopen("/var/local/wlan-rails.conf", "r");
	if (rf) {
		char res[16];
		unsigned mv;
		nldo = 0;
		while (nldo < 8 && fscanf(rf, "%15s %u", res, &mv) == 2) {
			snprintf(ldo[nldo].res, sizeof(ldo[nldo].res), "%s", res);
			ldo[nldo++].mv = mv;
		}
		fclose(rf);
		printf("wlan power: %u rails from /var/local/wlan-rails.conf\n", nldo);
	}
	for (unsigned i = 0; i < nldo; i++) {
		uint32_t off[3] = { 0, 8, 4 }, val[3] = { ldo[i].mv, 7, 1 };
		int rc = ldo[i].mv ? pm_rpmh(ldo[i].res, 3, off, val) : pm_rpmh(ldo[i].res, 2, off + 1, val + 1);
		printf("wlan power: %s %u mV on -> %d\n", ldo[i].res, ldo[i].mv, rc);
		if (rc)
			return -1;
	}
	/*
	 * The WCN399x reference clock. sunfish/sm8150 (mainline: clocks = <&rpmhcc RPMH_RF_CLK2>,
	 * "cxo_ref_clk_pin") need the rfclka2 VRM vote; redfin's icnss node has no clocks and lito's
	 * cmd-db has no rfclka2 (log 2026-10-24: "lookup matches=0"), so the vote is only made when
	 * cmd-db has the resource. /var/local/wlan-rfclk names another resource to vote instead.
	 */
	char clk[16] = "rfclka2";
	FILE *cf = fopen("/var/local/wlan-rfclk", "r");
	if (cf) {
		if (fscanf(cf, "%15s", clk) != 1)
			snprintf(clk, sizeof(clk), "rfclka2");
		fclose(cf);
	}
	uint64_t aux;
	uint32_t alen;
	if (cmddb_aux(clk, &aux, &alen)) {
		printf("wlan power: %s not in cmd-db: no RF clock vote (redfin icnss has no clocks); cmd-db:\n", clk);
		cmddb_list();
	} else {
		uint32_t off[1] = { 4 }, val[1] = { 1 };
		int rc = pm_rpmh(clk, 1, off, val);
		printf("wlan power: %s on -> %d\n", clk, rc);
		if (rc)
			return -1;
	}
	/* mainline sm8150 wifi: clocks "cxo_ref_clk_pin", "qdss" = <&aoss_qmp>: the QDSS clock is an AOSS
	 * message. Trace clock only: a failure is logged, not fatal. */
	if (qmp_send("{class: clock, res: qdss, val: 1}"))
		printf("wlan power: qdss clock message failed (continuing)\n");
	return 0;
}

/* SMP2P item: magic "$SMP", version/features, local/remote pid, total/valid entries, flags, entries[16+4] */
static void smp2p_show(const char *what, unsigned item)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_MODEM, item, &pa, &sz)) {
		printf("smp2p %s (item %u): absent\n", what, item);
		return;
	}
	uint32_t w1 = rd32(pa + 4), pids = rd32(pa + 8), counts = rd32(pa + 12);
	printf("smp2p %s (item %u) at %llx: magic %08x ver %u feat %x pids %u->%u entries %u/%u flags %x\n", what, item,
	       (unsigned long long)pa, rd32(pa), w1 & 0xff, w1 >> 8, pids & 0xffff, pids >> 16, counts >> 16,
	       counts & 0xffff, rd32(pa + 16));
	for (uint32_t i = 0; i < (counts >> 16) && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char name[17];
		for (int k = 0; k < 16; k++)
			name[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		name[16] = 0;
		printf("  entry %u: %-16s value %08x\n", i, name, rd32(e + 16));
	}
}

/* ---- SMP2P outbound (Linux qcom_smp2p_alloc_outbound_item) and the IPCC doorbell (ipcc.h) ---- */

#define IPC_MODEM_SMP2P	DB_MODEM_SMP2P
#define IPC_MODEM_GLINK	DB_MODEM_GLINK
#define SMP2P_OUT	428	/* lito-smp2p.dtsi qcom,smp2p-mpss qcom,smem = <435>, <428> */
#define SMP2P_IN	435

static void kick(uint32_t id)
{
	wr32(IPCC_SEND_ID, id);
}

static void wr_name(uint64_t pa, const char *name)
{
	char n[16] = { 0 };
	strncpy(n, name, sizeof(n));
	for (int i = 0; i < 16; i += 4) {
		uint32_t w;
		memcpy(&w, n + i, 4);
		wr32(pa + i, w);
	}
}

static uint64_t smp2p_out_pa;

/* Our outbound item (Linux allocates it at probe, before the modem boots: the modem needs it). */
static int smp2p_create(void)
{
	uint64_t pa;
	if (smem_alloc(SMEM_HOST_MODEM, SMP2P_OUT, 20 + 16 * 20, &pa)) {
		fprintf(stderr, "smp2p: cannot allocate item %u\n", SMP2P_OUT);
		return -1;
	}
	if (rd32(pa) != 0x504d5324) {
		wr32(pa + 8, 0 | (1u << 16));		/* local pid 0, remote pid 1 */
		wr32(pa + 12, 16 | (1u << 16));		/* total 16 entries, 1 valid */
		wr32(pa + 16, 0);			/* flags */
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr32(pa + 0, 0x504d5324);		/* "$SMP" */
		__asm__ volatile("dsb sy" ::: "memory");
		wr32(pa + 4, 1 | (1u << 8));		/* version 1 last, features: SSR ack */
	}
	smp2p_out_pa = pa;
	kick(IPC_MODEM_SMP2P);
	return 0;
}

/*
 * wland smp2p-ipa VALUE: our outbound entry "ipa" (Linux ipa_smp2p.c: the AP's answer to the modem's IPA clock
 * query; bit 0 = answer valid, bit 1 = IPA clock enabled), added after "master-kernel" if missing, set to VALUE,
 * doorbell rung. Only after the IPA is clocked, loaded and set up (cellular data design, step 4 D1).
 */
static int smp2p_ipa(uint32_t val)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_MODEM, SMP2P_OUT, &pa, &sz) || rd32(pa) != 0x504d5324) {
		fprintf(stderr, "smp2p-ipa: no outbound item %u\n", SMP2P_OUT);
		return -1;
	}
	uint32_t w = rd32(pa + 12), total = w & 0xffff, valid = w >> 16;
	int idx = -1;
	for (uint32_t i = 0; i < valid && i < 16; i++) {
		char nm[17];
		for (int k = 0; k < 16; k++)
			nm[k] = (char)(rd32(pa + 20 + 20ull * i + (k & ~3)) >> (8 * (k & 3)));
		nm[16] = 0;
		if (!strcmp(nm, "ipa"))
			idx = (int)i;
	}
	if (idx < 0) {
		if (valid >= total || valid >= 16) {
			fprintf(stderr, "smp2p-ipa: no free entry (%u/%u)\n", valid, total);
			return -1;
		}
		idx = (int)valid;
		wr_name(pa + 20 + 20ull * idx, "ipa");
		wr32(pa + 20 + 20ull * idx + 16, 0);
		__asm__ volatile("dsb sy" ::: "memory");
		wr32(pa + 12, total | ((valid + 1) << 16));	/* the new entry becomes valid */
		kick(IPC_MODEM_SMP2P);
		printf("smp2p-ipa: entry %d \"ipa\" added (%u/%u valid)\n", idx, valid + 1, total);
	}
	uint64_t va = pa + 20 + 20ull * idx + 16;
	printf("smp2p-ipa: value %#x -> %#x\n", rd32(va), val);
	wr32(va, val);
	__asm__ volatile("dsb sy" ::: "memory");
	kick(IPC_MODEM_SMP2P);
	return 0;
}

/* Address of the value of the modem's inbound entry NAME (0 = found). */
static int smp2p_in_entry(const char *name, uint64_t *va)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_MODEM, SMP2P_IN, &pa, &sz))
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char nm[17];
		for (int k = 0; k < 16; k++)
			nm[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		nm[16] = 0;
		if (!strcmp(nm, name)) {
			*va = e + 16;
			return 0;
		}
	}
	return -1;
}

static int smp2p_in_value(const char *name, uint32_t *v)
{
	uint64_t va;
	if (smp2p_in_entry(name, &va))
		return -1;
	*v = rd32(va);
	return 0;
}

/*
 * Keep the SMP2P side going: SSR ack (Linux qcom_smp2p_do_ssr_ack: after a
 * restart the modem flips RESTART_DONE, flags bit 0, and waits for the same
 * in our RESTART_ACK, bit 1), and report changes of the modem's state bits
 * (slave-kernel: 0 err-fatal, 1 ready, 2 handover, 3 stop-ack).
 */
static uint32_t modem_state = 0xffffffff;
static void smp2p_service(void)
{
	uint64_t ip;
	uint32_t sz, v;
	if (!smp2p_out_pa && smem_get(SMEM_HOST_MODEM, SMP2P_OUT, &smp2p_out_pa, &sz))
		return;
	if (smem_get(SMEM_HOST_MODEM, SMP2P_IN, &ip, &sz) == 0) {
		uint32_t want = (rd32(ip + 16) & 1) ? 2 : 0;
		if ((rd32(smp2p_out_pa + 16) & 2) != want) {
			wr32(smp2p_out_pa + 16, (rd32(smp2p_out_pa + 16) & ~2u) | want);
			kick(IPC_MODEM_SMP2P);
			printf("smp2p: restart %s\n", want ? "acked" : "ack cleared");
		}
	}
	if (smp2p_in_value("slave-kernel", &v) == 0 && v != modem_state) {
		printf("[%6llu] smp2p: modem state %x%s%s%s%s\n", (unsigned long long)link_ms(), v, v & 1 ? " ERR-FATAL" : "", v & 2 ? " ready" : "",
		       v & 4 ? " handover" : "", v & 8 ? " stop-ack" : "");
		/* modem crash reason (Linux qcom_q6v5 SMEM_SSR_REASON_MSS0, global item 421), once */
		static int reason_shown;
		uint64_t rp;
		uint32_t rsz;
		if ((v & 1) && !reason_shown && smem_get(SMEM_HOST_GLOBAL, 421, &rp, &rsz) == 0 && rsz) {
			char r[256];
			uint32_t n = rsz < sizeof(r) - 1 ? rsz : sizeof(r) - 1;
			for (uint32_t i = 0; i < n; i++) {
				char c = (char)(rd32(rp + (i & ~3u)) >> (8 * (i & 3)));
				r[i] = (c >= 32 && c < 127) ? c : (c ? '.' : 0);
				if (!c) { n = i; break; }
			}
			r[n] = 0;
			printf("modem crash reason: \"%s\"\n", r);
			reason_shown = 1;
		}
		modem_state = v;
	}
}

static int smp2p_init(void)
{
	if (smp2p_create())
		return -1;
	printf("smp2p: outbound item %u at %llx ready, modem kicked\n", SMP2P_OUT, (unsigned long long)smp2p_out_pa);
	for (int t = 0; t < 50; t++) {
		smp2p_service();
		usleep(100000);
	}
	smp2p_show("in", SMP2P_IN);
	return 0;
}

/* ---- AOSS QMP (Linux qcom_aoss.c): messages to the always-on processor ---- */

#define QMP_RAM		0x0c300000ull
#define IPC_AOSS	DB_AOSS	/* lito qmp-aop@c300000: mboxes <&ipcc_mproc IPCC_CLIENT_AOP 0> */
#define QMP_UP		0x0000ffffu

static int wait_eq(uint64_t pa, uint32_t want, int ms)
{
	for (int i = 0; i < ms; i++) {
		if (rd32(pa) == want)
			return 0;
		usleep(1000);
	}
	return -1;
}

static int qmp_open(void)
{
	if (rd32(QMP_RAM) != 0x4d41494c || rd32(QMP_RAM + 4) != 1) {
		fprintf(stderr, "qmp: magic %08x version %u\n", rd32(QMP_RAM), rd32(QMP_RAM + 4));
		return -1;
	}
	if (rd32(QMP_RAM + 0x24) == QMP_UP && rd32(QMP_RAM + 0x2c) == QMP_UP && rd32(QMP_RAM + 0x30) == QMP_UP)
		return 0;	/* already open */
	wr32(QMP_RAM + 0x10, rd32(QMP_RAM + 0x0c));	/* ack ucore link state */
	wr32(QMP_RAM + 0x24, QMP_UP);			/* mcore link up */
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x28, QMP_UP, 1000)) {
		fprintf(stderr, "qmp: link not acked\n");
		return -1;
	}
	wr32(QMP_RAM + 0x2c, QMP_UP);			/* mcore channel up */
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x14, QMP_UP, 1000)) {
		fprintf(stderr, "qmp: ucore channel not up\n");
		return -1;
	}
	wr32(QMP_RAM + 0x18, QMP_UP);			/* ack ucore channel */
	kick(IPC_AOSS);
	if (wait_eq(QMP_RAM + 0x30, QMP_UP, 1000)) {
		fprintf(stderr, "qmp: mcore channel not acked\n");
		return -1;
	}
	return 0;
}

static int qmp_send(const char *msg)
{
	if (qmp_open())
		return -1;
	uint32_t off = rd32(QMP_RAM + 0x38), buf[16] = { 0 };
	strncpy((char *)buf, msg, sizeof(buf) - 1);
	for (int i = 0; i < 16; i++)
		wr32(QMP_RAM + off + 4 + 4 * i, buf[i]);
	wr32(QMP_RAM + off, sizeof(buf));
	(void)rd32(QMP_RAM + off);
	kick(IPC_AOSS);
	int rc = wait_eq(QMP_RAM + off, 0, 1000);
	printf("qmp: \"%s\" -> %s\n", msg, rc ? "TIMEOUT" : "acked");
	return rc;
}

/* ---- modem boot: TrustZone PAS (Linux qcom_q6v5_pas + qcom_mdt_loader) ---- */
static int pas_load(uint32_t pas, const char *dir, const char *name, uint64_t rpa, uint64_t rsize);

#define PAS_MODEM	4
#define MPSS_PA		0x8c000000ull	/* redfin modem_wlan_mem (lito-redbull-memory.dtsi; sunfish 0x8b000000) */
#define MPSS_SIZE	0x11800000ull
#define FW_DIR		"/var/local/fw/modem"
#define SCM_PIL(cmd)	(0x42000000ull | (2u << 8) | (cmd))

static int64_t scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *r1)
{
	uint64_t x[8] = { SCM_PIL(cmd), arginfo, a, b, c, 0, 0, 0 };
	pm_smc(x);
	if (r1)
		*r1 = x[1];
	return (int64_t)x[0];
}

static uint8_t *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*len + 1);
	if (b && fread(b, 1, *len, f) != *len) {
		free(b);
		b = NULL;
	}
	fclose(f);
	return b;
}

struct phdr { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; };

/*
 * wland pas-load ID DIR NAME PA SIZE: a generic TrustZone PAS load of DIR/NAME.mdt + NAME.bNN into the carve-out
 * PA..PA+SIZE (Linux qcom_mdt_load + qcom_scm_pas_auth_and_reset), for peripherals other than the modem. Nothing
 * else is touched: no votes, no SMP2P, no QMP (the caller makes the votes the peripheral needs first). Relocatable
 * images (phdr flag bit 27) get PAS mem setup and are placed at PA + (paddr - lowest relocatable paddr); fixed
 * ones must lie inside PA..PA+SIZE. Used for the IPA firmware (ipa_fws, PAS id 15, pil_ipa_fw_mem 0x8bc00000/0x10000,
 * redbull lito.dtsi) in the cellular data bring-up (X2).
 */
static int pas_load(uint32_t pas, const char *dir, const char *name, uint64_t rpa, uint64_t rsize)
{
	char path[256];
	size_t mlen;
	snprintf(path, sizeof(path), "%s/%s.mdt", dir, name);
	uint8_t *mdt = slurp(path, &mlen);
	if (!mdt || mlen < 0x34) {
		fprintf(stderr, "pas-load: no %s\n", path);
		return -1;
	}
	uint32_t phoff, phnum = 0;
	memcpy(&phoff, mdt + 0x1c, 4);
	memcpy(&phnum, mdt + 0x2c, 2);
	if (mdt[4] != 1 || phnum == 0 || phnum > 64 || phoff + 32ull * phnum > mlen) {
		fprintf(stderr, "pas-load: %s is not a 32-bit ELF with program headers\n", path);
		return -1;
	}
	struct phdr *ph = (struct phdr *)(mdt + phoff);
	int hash = -1, reloc = 0;
	uint64_t lo = ~0ull;
	for (uint32_t i = 0; i < phnum; i++) {
		if (((ph[i].flags >> 24) & 7) == 2)
			hash = (int)i;
		if (ph[i].type == 1 && ph[i].memsz && (ph[i].flags & (1u << 27))) {
			reloc = 1;
			if (ph[i].paddr < lo)
				lo = ph[i].paddr;
		}
	}
	if (hash < 0) {
		fprintf(stderr, "pas-load: no hash segment\n");
		return -1;
	}
	size_t ehsz = phoff + 32ull * phnum, meta_len = ehsz + ph[hash].filesz;
	uint8_t *meta = malloc(meta_len);
	if (!meta)
		return -1;
	memcpy(meta, mdt, ehsz);
	if (ph[hash].offset + ph[hash].filesz <= mlen) {
		memcpy(meta + ehsz, mdt + ph[hash].offset, ph[hash].filesz);
	} else {
		size_t hl;
		snprintf(path, sizeof(path), "%s/%s.b%02d", dir, name, hash);
		uint8_t *h = slurp(path, &hl);
		if (!h || hl < ph[hash].filesz) {
			fprintf(stderr, "pas-load: hash segment %s missing\n", path);
			return -1;
		}
		memcpy(meta + ehsz, h, ph[hash].filesz);
		free(h);
	}
	/* check every segment fits before TrustZone is told anything */
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		uint64_t pa = (ph[i].flags & (1u << 27)) ? rpa + (ph[i].paddr - lo) : ph[i].paddr;
		if (pa < rpa || pa + ph[i].memsz > rpa + rsize) {
			fprintf(stderr, "pas-load: segment %u at %llx+%x outside %llx+%llx\n", i, (unsigned long long)pa,
				ph[i].memsz, (unsigned long long)rpa, (unsigned long long)rsize);
			return -1;
		}
	}
	uint64_t meta_pa = pm_alloc(meta_len, 0x1000);
	if (!meta_pa)
		return -1;
	pm_wr(meta_pa, meta, meta_len);
	uint64_t r1 = 0;
	int64_t rc = scm(1, 2 | (2u << 6), pas, meta_pa, 0, &r1);
	printf("pas-load %u: init image (%zu bytes metadata) -> %lld/%llx\n", pas, meta_len, (long long)rc,
	       (unsigned long long)r1);
	if (rc || r1)
		return -1;
	if (reloc) {
		rc = scm(2, 3, pas, rpa, rsize, &r1);
		printf("pas-load %u: mem setup %llx+%llx -> %lld/%llx\n", pas, (unsigned long long)rpa,
		       (unsigned long long)rsize, (long long)rc, (unsigned long long)r1);
		if (rc || r1)
			return -1;
	}
	uint64_t total = 0;
	static uint8_t zeros[0x1000];
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		uint64_t pa = (ph[i].flags & (1u << 27)) ? rpa + (ph[i].paddr - lo) : ph[i].paddr;
		if (ph[i].filesz) {
			size_t sl;
			snprintf(path, sizeof(path), "%s/%s.b%02u", dir, name, i);
			uint8_t *seg = slurp(path, &sl);
			if (!seg || sl < ph[i].filesz) {
				fprintf(stderr, "pas-load: %s missing or short\n", path);
				return -1;
			}
			uint8_t *pad = calloc(1, (ph[i].filesz + 3) & ~3u);
			memcpy(pad, seg, ph[i].filesz);
			pm_wr(pa, pad, (ph[i].filesz + 3) & ~3u);
			free(pad);
			free(seg);
			total += ph[i].filesz;
		}
		for (uint64_t o = (ph[i].filesz + 3) & ~3ull; o < ph[i].memsz; o += sizeof(zeros)) {
			uint64_t n = ph[i].memsz - o < sizeof(zeros) ? ph[i].memsz - o : sizeof(zeros);
			pm_wr(pa + o, zeros, (n + 3) & ~3ull);
		}
		printf("pas-load %u: segment %u -> %llx (%x/%x bytes)\n", pas, i, (unsigned long long)pa, ph[i].filesz,
		       ph[i].memsz);
	}
	rc = scm(5, 1, pas, 0, 0, &r1);
	printf("pas-load %u: %llu bytes loaded; auth and reset -> %lld/%llx\n", pas, (unsigned long long)total,
	       (long long)rc, (unsigned long long)r1);
	free(meta);
	free(mdt);
	return rc || r1 ? -1 : 0;
}

static int boot_modem(void)
{
	/* 1. proxy votes as downstream (vdd_cx/vdd_mss >= 385): the top levels */
	int ncx = levels("cx.lvl", 0), nmss = levels("mss.lvl", 0);
	uint64_t aux;
	uint32_t len, top_cx = 0, top_mss = 0;
	if (!cmddb_aux("cx.lvl", &aux, &len))
		for (uint32_t i = 0; i < len / 2; i++)
			if (aux16(aux, i))
				top_cx = i;
	if (!cmddb_aux("mss.lvl", &aux, &len))
		for (uint32_t i = 0; i < len / 2; i++)
			if (aux16(aux, i))
				top_mss = i;
	printf("boot: cx %d levels, mss %d levels: voting cx[%u] mss[%u]\n", ncx, nmss, top_cx, top_mss);
	if (vote("cx.lvl", top_cx) || vote("mss.lvl", top_mss))
		return -1;

	/* 2. metadata: ELF header + program headers + hash segment */
	size_t mlen;
	uint8_t *mdt = slurp(FW_DIR "/modem.mdt", &mlen);
	if (!mdt) {
		fprintf(stderr, "boot: no %s/modem.mdt\n", FW_DIR);
		return -1;
	}
	uint32_t phoff, phnum = 0;
	memcpy(&phoff, mdt + 0x1c, 4);
	memcpy(&phnum, mdt + 0x2c, 2);
	struct phdr *ph = (struct phdr *)(mdt + phoff);
	int hash = -1;
	for (uint32_t i = 0; i < phnum; i++)
		if (((ph[i].flags >> 24) & 7) == 2)
			hash = (int)i;
	if (hash < 0) {
		fprintf(stderr, "boot: no hash segment\n");
		return -1;
	}
	size_t ehsz = phoff + 32ull * phnum, meta_len = ehsz + ph[hash].filesz;
	uint8_t *meta = malloc(meta_len);
	memcpy(meta, mdt, ehsz);
	if (ph[hash].offset + ph[hash].filesz <= mlen) {
		memcpy(meta + ehsz, mdt + ph[hash].offset, ph[hash].filesz);
	} else {
		char path[128];
		size_t hl;
		snprintf(path, sizeof(path), FW_DIR "/modem.b%02d", hash);
		uint8_t *h = slurp(path, &hl);
		if (!h || hl < ph[hash].filesz) {
			fprintf(stderr, "boot: hash segment %s missing\n", path);
			return -1;
		}
		memcpy(meta + ehsz, h, ph[hash].filesz);
		free(h);
	}
	uint64_t meta_pa = pm_alloc(meta_len, 0x1000);
	if (!meta_pa)
		return -1;
	pm_wr(meta_pa, meta, meta_len);
	uint64_t r1 = 0;
	set_stage("modem");	/* from here on TrustZone holds modem state: a second try in this boot is untested */
	int64_t rc = scm(1, 2 | (2u << 6), PAS_MODEM, meta_pa, 0, &r1);
	printf("boot: init image (%zu bytes metadata at %llx) -> %lld/%llx\n", meta_len, (unsigned long long)meta_pa,
	       (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;

	/* 3. memory setup for the relocatable image, then the segments at their addresses */
	rc = scm(2, 3, PAS_MODEM, MPSS_PA, MPSS_SIZE, &r1);
	printf("boot: mem setup %llx+%llx -> %lld/%llx\n", MPSS_PA, MPSS_SIZE, (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;
	uint64_t total = 0;
	static uint8_t zeros[0x10000];
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		uint64_t pa = ph[i].paddr;
		if (pa < MPSS_PA || pa + ph[i].memsz > MPSS_PA + MPSS_SIZE) {
			fprintf(stderr, "boot: segment %u at %llx outside the region\n", i, (unsigned long long)pa);
			return -1;
		}
		if (ph[i].filesz) {
			char path[128];
			size_t sl;
			snprintf(path, sizeof(path), FW_DIR "/modem.b%02u", i);
			uint8_t *seg = slurp(path, &sl);
			if (!seg || sl < ph[i].filesz) {
				fprintf(stderr, "boot: %s missing or short\n", path);
				return -1;
			}
			pm_wr(pa, seg, (ph[i].filesz + 3) & ~3u);
			free(seg);
			total += ph[i].filesz;
		}
		for (uint64_t o = (ph[i].filesz + 3) & ~3ull; o < ph[i].memsz; o += sizeof(zeros)) {
			uint64_t n = ph[i].memsz - o < sizeof(zeros) ? ph[i].memsz - o : sizeof(zeros);
			pm_wr(pa + o, zeros, (n + 3) & ~3ull);
		}
	}
	printf("boot: %llu bytes of segments loaded\n", (unsigned long long)total);

	/* 4. tell the AOP (Linux q6v5_prepare: before the Q6 runs), then authenticate and release reset */
	qmp_send("{class: image, res: load_state, name: modem, val: on}");
	/* a restart keeps the last run's state bits until the modem rewrites them: forget them */
	uint64_t ve;
	if (smp2p_in_entry("slave-kernel", &ve) == 0)
		wr32(ve, 0);
	modem_state = 0xffffffff;
	rc = scm(5, 1, PAS_MODEM, 0, 0, &r1);
	printf("boot: auth and reset -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;

	/* 5. wait for SMP2P in: "ready" (bit 1) from the modem */
	for (int t = 0; t < 300; t++) {
		uint32_t v;
		smp2p_service();
		/* after a crash the old entry still says ready + fatal until the modem rewrites it */
		if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 1)) {
			printf("boot: modem ready after %d00 ms\n", t);
			return 0;
		}
		usleep(100000);
	}
	printf("boot: no ready from the modem in 30 s\n");
	smp2p_show("in", 435);
	return -1;
}

static void net_cb(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	uint32_t w[5] = { 0 };
	memcpy(w, d, n < sizeof(w) ? n : sizeof(w));
	if (h->type == QRTR_TYPE_DATA) {
		if (h->confirm_rx)
			qrtr_resume_tx(h);
		if (h->dst_port == RMTFS_PORT) {
			rmtfs_handle(h, d, n);
			return;
		}
		if (h->dst_port == WLFW_PORT) {
			wlfw_handle(h, d, n);
			return;
		}
		if (h->dst_port == CELL_PORT) {
			cell_handle(h, d, n);
			return;
		}
		if (h->dst_port == SSCTL_PORT) {
			ssctl_handle(h, d, n);	/* ssctladsp=1 in cell.on (ssctl.c) */
			return;
		}
		if (h->dst_port == PDMAPPER_PORT) {
			pdmapper_handle(h, d, n);
			return;
		}
		if (h->dst_port == IPAQMI_PORT || h->dst_port == IPAQMI_CLIENT_PORT) {
			ipaqmi_handle(h, d, n);	/* only with ipaqmi=1/2 in cell.on (ipaqmi.c) */
			return;
		}
		if (h->dst_port >= ABP_PORT0 && h->dst_port < ABP_PORT0 + ABP_NPORTS) {
			abpbridge_qrtr(h, d, n);	/* abpbridge=2: the modem's answers to Apple CommCenter (abpbridge.c) */
			return;
		}
		if (h->dst_port == TFTP_PORT || (h->dst_port >= TFTP_XFER_PORT0 && h->dst_port < TFTP_XFER_PORT0 + TFTP_XFERS)) {
			tftp_handle(h, d, n);
			return;
		}
		printf("qrtr: < DATA %u:%x -> %u:%x, %u bytes\n", h->src_node, h->src_port, h->dst_node, h->dst_port, n);
		return;
	}
	printf("[%6llu] qrtr: < ctrl type %u (cmd %u) from %u:%x: %x %x %x %x\n", (unsigned long long)link_ms(), h->type, w[0], h->src_node, h->src_port,
	       w[1], w[2], w[3], w[4]);
	if (w[0] == QRTR_TYPE_HELLO) {
		uint32_t hello[5] = { QRTR_TYPE_HELLO };	/* struct qrtr_ctrl_pkt: always 20 bytes */
		qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, h->src_node, QRTR_PORT_CTRL, hello, sizeof(hello));
	} else if (w[0] == QRTR_TYPE_NEW_SERVER) {
		printf("qrtr:   server service %#x instance %#x at %u:%x\n", w[1], w[2], w[3], w[4]);
		if (w[1] == WLFW_SERVICE)
			wlfw_new_server(w[3], w[4]);
		cell_server(w[1], w[2], w[3], w[4]);
		ssctl_server(w[1], w[2], w[3], w[4]);
		ipaqmi_server(w[1], w[2], w[3], w[4]);
		abpbridge_server(w[1], w[2], w[3], w[4]);
	} else if (w[0] == QRTR_TYPE_DEL_SERVER) {
		cell_server_gone(w[3], w[4]);
		ssctl_server_gone(w[3], w[4]);
		ipaqmi_server_gone(w[3], w[4]);
		abpbridge_server_gone(w[3], w[4]);
	} else if (w[0] == QRTR_TYPE_BYE) {
		cell_server_gone(h->src_node, 0xffffffffu);
		ssctl_server_gone(h->src_node, 0xffffffffu);
		ipaqmi_server_gone(h->src_node, 0xffffffffu);
		abpbridge_server_gone(h->src_node, 0xffffffffu);
	}
}

/*
 * wland's settings (redfin 2026-11-04): env WLAND_<KEY> (upper case), else a "key=N" line in /var/local/wland.conf
 * (no credentials there: those are wlan.conf's), else DEF. Read when asked (a restarted wland reads them again).
 */
#define WLAND_CONF	"/var/local/wland.conf"
int wland_setting(const char *key, int def)
{
	char name[64], line[128];
	size_t kl = strlen(key);
	int v = def;
	snprintf(name, sizeof(name), "WLAND_");
	for (size_t i = 0; i < kl && 6 + i < sizeof(name) - 1; i++) {
		name[6 + i] = (char)(key[i] >= 'a' && key[i] <= 'z' ? key[i] - 32 : key[i]);
		name[7 + i] = 0;
	}
	const char *e = getenv(name);
	if (e)
		return atoi(e);
	FILE *f = fopen(WLAND_CONF, "r");
	if (!f)
		return def;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, key, kl) && line[kl] == '=')
			v = atoi(line + kl + 1);
	fclose(f);
	return v;
}

/*
 * Yofuness/ios-flame 9730bab (B57: 0.5 MB/s Wi-Fi): launchd's default process class let timer coalescing stretch
 * wland's 1 ms naps ~10x; the job as ProcessType Interactive fixed it (tools/redfin-install-wifi-wsl.sh,
 * WLAND_JOB_INTERACTIVE=1). Without a new job: "role=1" in wland.conf asks for the foreground role and latency
 * QoS tier 1 here (setpriority PRIO_DARWIN_ROLE); 0 (default) leaves the job's class as it is.
 */
#ifndef PRIO_DARWIN_ROLE
#define PRIO_DARWIN_ROLE		6
#endif
#ifndef PRIO_DARWIN_ROLE_UI_FOCAL
#define PRIO_DARWIN_ROLE_UI_FOCAL	0x1
#endif
static void role_setting(void)
{
	if (wland_setting("role", 0) != 1)
		return;
	int r = setpriority(PRIO_DARWIN_ROLE, 0, PRIO_DARWIN_ROLE_UI_FOCAL);
	printf("net: role=1: foreground role -> %s\n", r ? strerror(errno) : "ok");
}

/* the network to join: "ssid=NAME" and "psk=PASSPHRASE" lines (on the phone only, never in a repo) */
#define WLAN_CONF	"/var/local/wlan.conf"
static char conf_ssid[33], conf_psk[65];

static void read_conf(void)
{
	char line[128];
	FILE *f = fopen(WLAN_CONF, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "ssid=", 5))
			snprintf(conf_ssid, sizeof(conf_ssid), "%s", line + 5);
		else if (!strncmp(line, "psk=", 4))
			snprintf(conf_psk, sizeof(conf_psk), "%s", line + 4);
	}
	fclose(f);
	printf("net: will join '%s' (%s)\n", conf_ssid, conf_psk[0] ? "WPA2-PSK" : "open");
}

/*
 * Join after the first scan and stay joined: a failed try again after 5 s (4 times), then every 30 s with a
 * fresh scan first; a lost link (deauth, kickout, beacon miss) joins again after 3 s.
 */
static void join_poll(void)
{
	static int asked, joined, fails;
	static uint64_t next;
	if (!conf_ssid[0] || !radio_scans() || bridge_joins)
		return;				/* (wifid has taken over: bridge.c) */
	uint64_t now = link_ms();
	int r = radio_join_result();
	if (asked) {
		if (r == -1)
			return;				/* running */
		asked = 0;
		if (r == 0) {
			joined = 1;
			fails = 0;
			return;
		}
		fails++;
		next = now + (fails < 4 ? 5000 : 30000);
		if (fails >= 4)
			radio_rescan(25000);
		printf("[%6llu] net: join failed (%s), try %d, next in %llu s\n", (unsigned long long)now, strerror(r), fails,
		       (unsigned long long)(next - now) / 1000);
		return;
	}
	if (joined) {
		if (r != ENOTCONN)
			return;
		joined = 0;
		fails = 0;
		next = now + 3000;
		printf("[%6llu] net: link lost, joining again in 3 s\n", (unsigned long long)now);
		return;
	}
	if (next && now < next)
		return;
	r = radio_join(conf_ssid, conf_psk);
	printf("[%6llu] net: join '%s' (try %d) -> %d\n", (unsigned long long)now, conf_ssid, fails + 1, r);
	if (r == EINVAL || r == EIO) {
		printf("net: cannot join with this wlan.conf; not trying again\n");
		conf_ssid[0] = 0;
		return;
	}
	asked = 1;
}

static volatile sig_atomic_t drop_asked;

static void on_usr1(int sig)
{
	drop_asked = 1;
}

static void net_idle(void)
{
	if (drop_asked) {
		drop_asked = 0;
		radio_disconnect();
	}
	if (!link_kernel_boot())
		smp2p_service();
	radio_poll();
	ipnet_poll();
	bridge_poll();
	join_poll();
	ipa_auto_poll();	/* before cell_poll: its holds are in place before cell's first PIN verify could go */
	cell_poll();	/* read-only modem status, only with /var/local/cell.on (cell.c) */
	ssctl_poll();	/* SSCTL adsp after-powerup to the modem, only with ssctladsp=1 in cell.on (ssctl.c) */
	ipaqmi_poll();	/* the AP IPA QMI service, only with ipaqmi=1/2 in cell.on (ipaqmi.c) */
	ipagsi_poll();	/* the IPA/GSI data path and its utun, only after cell.c started it (ipagsi.c) */
	abpbridge_poll();	/* kernel 1061/1063 /dev/abpbridge <-> Apple CommCenter, only with abpbridge=1|2 in cell.on (abpbridge.c) */
}

static int net(unsigned secs)
{
	if (getenv("WLAND_VERBOSE"))
		verbose_link = atoi(getenv("WLAND_VERBOSE"));
	link_idle = net_idle;
	abpbridge_early();	/* abpbridge=N: open /dev/abpbridge before the modem link (the kernel queues CommCenter's frames) */
	signal(SIGUSR1, on_usr1);
	signal(SIGCHLD, SIG_IGN);	/* netsvc children (ipnet.c) reap themselves */
	if (link_up(net_cb, 5000))
		return -1;
	if (!link_kernel_svc()) {
		if (rmtfs_init())
			printf("net: no rmtfs\n");
		if (pdmapper_init() || tftp_init())
			printf("net: no pd-mapper/tftp\n");
	}
	ipaqmi_init();	/* announces 0x31/1 only with ipaqmi=1/2 in cell.on; default: nothing */
	read_conf();
	role_setting();
	uint64_t end = link_ms() + (uint64_t)secs * 1000, stats = link_ms() + 30000;
	while (!secs || link_ms() < end) {
		link_poll(100);
		if (link_ms() > stats) {
			radio_stats();
			stats = link_ms() + 30000;
		}
		if (!wlfw_pending())
			continue;
		if (wlfw_start()) {
			printf("net: WLFW bring-up failed\n");
		} else if (!getenv("WLAND_NO_RADIO")) {
			delay_ms(100);	/* topaz: only after mission mode; before it a CE access hangs the bus */
			if (radio_start()) {
				printf("net: radio start failed\n");
			} else {
				set_stage("radio");
				if (bridge_open() != 0 && conf_ssid[0] && ipnet_init())
					printf("net: no utun: joining without IP\n");
			}
		}
		cell_allow();	/* the cell client (cell.on only) waits for this, + 15 s: never during WLFW/radio start */
		ipaqmi_allow();	/* ipaqmi=2's one INIT_DRIVER too */
		ipa_auto_allow();	/* and ipa=1's IPA bring-up */
	}
	radio_summary();
	radio_stats();
	return 0;
}

static int wait_kernel_modem(unsigned max_secs)
{
	uint64_t t0 = link_ms(), end = t0 + (uint64_t)max_secs * 1000;
	int last_b = -999, last_u = -999;
	for (;;) {
		int b = 0, u = 0;
		size_t nb = sizeof(b), nu = sizeof(u);
		if (sysctlbyname("kern.sweet_mdm_boot", &b, &nb, NULL, 0))
			b = 0;
		if (sysctlbyname("kern.sweet_mdm_up", &u, &nu, NULL, 0))
			u = 0;
		if (b != last_b || u != last_u) {
			printf("[%6llu] wland: waiting for kernel modem boot (boot=%d up=%d)\n",
			       (unsigned long long)link_ms(), b, u);
			last_b = b;
			last_u = u;
		}
		if (b < 0) {
			printf("wland: kernel modem boot failed (%d)\n", b);
			return -1;
		}
		if (b >= 2 && u == 2)
			return 0;
		if (link_ms() >= end) {
			printf("wland: timed out waiting for kernel modem boot (boot=%d up=%d)\n", b, u);
			return -1;
		}
		usleep(200000);
	}
}

/* everything `up` does, from a fresh boot */
static int up(unsigned secs)
{
	if (smmu_wlan_identity())
		printf("up: no WLAN SMMU stream: the radio will not start\n");
	if (wlan_power())
		return 1;
	if (link_kernel_boot()) {
		if (wait_kernel_modem(90))
			return 1;
	} else if (smp2p_create() || boot_modem()) {
		return 1;
	}
	return net(secs) ? 1 : 0;
}

/*
 * The boot job: `up 0` once per phone boot, supervised (auto_up below), unless switched off. stdout/stderr go to
 * /var/local/wland.log.
 */
#define WLAND_LOG	"/var/local/wland.log"
#define WLAND_STAMP	"/var/local/wland.boot"
/* libsystem_kernel: jetsam control (root may change its own limits); MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES */
int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);
struct memlimit_properties { int32_t active; uint32_t active_attr; int32_t inactive; uint32_t inactive_attr; };

/*
 * redfin 2026-10-28: every line of wland.log starts with the uptime ("[  73.342] ", seconds, as the kernel log), so the
 * bring-up's steps can be timed against launchd/wifid in the live log. stdout/stderr go through a pipe to a thread
 * that stamps each line; the pipe's write end is non-blocking, so a stuck logger can only lose lines, never stall
 * wland. WLAND_NOSTAMP=1 (or /var/local/wland.nostamp) writes the log as before.
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>
#ifndef CLOCK_UPTIME_RAW
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC	/* (Darwin: mach_absolute_time, the kernel log's clock) */
#endif

static int stamp_out = -1;
static volatile int stamp_done = 1;
static pthread_t stamp_tid;

static void *stamp_thread(void *arg)
{
	FILE *in = fdopen((int)(intptr_t)arg, "r");
	char line[1024];
	int at_start = 1;
	if (!in)
		return NULL;
	while (fgets(line, sizeof(line), in)) {
		char out[1100];
		int n = 0;
		if (at_start) {
			struct timespec ts;
			clock_gettime(CLOCK_UPTIME_RAW, &ts);
			n = snprintf(out, sizeof(out), "[%4ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
		}
		size_t l = strlen(line);
		at_start = l && line[l - 1] == '\n';
		memcpy(out + n, line, l);
		if (write(stamp_out, out, (size_t)n + l) < 0)
			break;
	}
	stamp_done = 1;
	return NULL;
}

static void stamp_log(void)
{
	int fds[2];
	pthread_t t;
	(void)stamp_tid;
	if (getenv("WLAND_NOSTAMP") || !access("/var/local/wland.nostamp", F_OK))
		return;
	if ((stamp_out = dup(1)) < 0 || pipe(fds))
		return;
	fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
	stamp_done = 0;
	if (pthread_create(&t, NULL, stamp_thread, (void *)(intptr_t)fds[0])) {
		stamp_done = 1;
		close(fds[0]);
		close(fds[1]);
		return;
	}
	stamp_tid = t;
	dup2(fds[1], 1);
	dup2(fds[1], 2);
	close(fds[1]);
}

/*
 * Before exit: give the stamping thread the lines still in the pipe. exit() ends every thread at once, so whatever a
 * dying wland wrote last was lost: r59a's boot run left a 0-byte wland.log, r60a's ended at the SMMU line, r56c's at
 * "wland auto: boot" (each one had died at the ldoa1 vote, see pmem.c pm_rpmh). Closing our write ends gives the
 * thread EOF unless a netsvc child still holds one, hence the bound.
 */
static void stamp_flush(void)
{
	if (stamp_out < 0 || stamp_done)
		return;
	fflush(stdout);
	fflush(stderr);
	int nul = open("/dev/null", O_WRONLY);
	if (nul >= 0) {
		dup2(nul, 1);
		dup2(nul, 2);
		close(nul);
	}
	for (int i = 0; i < 200 && !stamp_done; i++)
		usleep(10000);
}

/*
 * /var/local/wland.boot: "BOOTTIME STAGE PID TRY" (an older wland wrote only "BOOTTIME"). STAGE, written as the run
 * gets there:
 *   start  power votes, SMMU, SMP2P item: all of it can be done again (votes are absolute, the SMMU step and the
 *          SMP2P item see they are done; nothing has been hyp_assign'd or handed to TrustZone yet)
 *   modem  the PAS init SMC for the modem has been made (wland.c boot_modem): a second modem boot in this phone boot
 *          is untested and MSA/rmtfs assigns that hang in TrustZone wedge a CPU: never retried automatically
 *   radio  the radio is up
 *   gaveup every try ended before "modem"
 */
static long auto_boot = -1;	/* kern.boottime of this boot once `wland auto` runs; -1 = not the boot job */
static int auto_boot_us;	/* its microseconds: the RTC-based seconds can repeat across RAM reboots */
static char auto_uuid[40] = "-";	/* kern.bootsessionuuid: new every boot, unaffected by the clock being set */

static void boot_id(struct timeval *bt)
{
	size_t n = sizeof(*bt);
	memset(bt, 0, sizeof(*bt));
	sysctlbyname("kern.boottime", bt, &n, NULL, 0);
	char u[40] = "";
	n = sizeof(u) - 1;
	if (!sysctlbyname("kern.bootsessionuuid", u, &n, NULL, 0) && u[0] && !strchr(u, ' '))
		snprintf(auto_uuid, sizeof(auto_uuid), "%s", u);
}
static int auto_try;

/* the stamp is from this boot: by bootsessionuuid when both have one, else by kern.boottime */
static int stamp_this_boot(long b, int us, const char *uuid)
{
	if (strcmp(uuid, "-") && strcmp(auto_uuid, "-"))
		return !strcmp(uuid, auto_uuid);
	return b == auto_boot && (us < 0 || us == auto_boot_us);
}

static void stamp_write(long boot, const char *stage, int pid, int try)
{
	FILE *f = fopen(WLAND_STAMP ".new", "w");
	if (!f)
		return;
	fprintf(f, "%ld.%06d %s %d %d %s\n", boot, auto_boot_us, stage, pid, try, auto_uuid);
	fclose(f);
	rename(WLAND_STAMP ".new", WLAND_STAMP);
}

/* 0 = no stamp; 1 = stamp read (stage "" and *us -1 for the old one-field format) */
static int stamp_read(long *boot, int *us, char *stage, size_t ssz, int *pid, int *try, char *uuid, size_t usz)
{
	char line[160] = "", st[16] = "", uu[40] = "-";
	*us = -1;
	FILE *f = fopen(WLAND_STAMP, "r");
	if (!f)
		return 0;
	if (!fgets(line, sizeof(line), f))
		line[0] = 0;
	fclose(f);
	*pid = 0;
	*try = 0;
	char *dot = strchr(line, '.');
	if (sscanf(line, "%ld", boot) != 1)
		return 0;
	if (dot && sscanf(dot + 1, "%d %15s %d %d %39s", us, st, pid, try, uu) < 1)
		*us = -1;
	snprintf(stage, ssz, "%s", st);
	snprintf(uuid, usz, "%s", uu);
	return 1;
}

static void set_stage(const char *stage)
{
	if (auto_boot < 0)
		return;
	stamp_write(auto_boot, stage, getpid(), auto_try);
	printf("wland: stage %s (%s)\n", stage, WLAND_STAMP);
}

static void lift_memlimit(int *mrc)
{
	/* launchd's per-process limit for a job killed us while the modem firmware loaded (jetsam reason 7) */
	struct memlimit_properties ml = { 2048, 0, 2048, 0 };
	*mrc = memorystatus_control(7, getpid(), 0, &ml, sizeof(ml));
}

#define AUTO_TRIES	5

/* `wland up` / `wland boot` by hand record their stages too, so a later `wland auto` in this boot leaves the modem alone */
static void stage_init(void)
{
	struct timeval bt;
	boot_id(&bt);
	auto_boot = (long)bt.tv_sec;
	auto_boot_us = (int)bt.tv_usec;
}

/*
 * IPA auto (ipa=1 in /var/local/cell.on; cellular data steps B-D2 in one go, as proven by hand on 2026-11-06): once
 * per phone boot, inside the running wland, 15 s after the Wi-Fi bring-up (the moment cell/ipaqmi start; or 3 min
 * after the link came up) and before the SIM is unlocked:
 *   1 IP0 vote (= `wland bcm IP0 0 0x3fff`)      2 pas_load(15, /var/local/fw/ipa, ipa_fws, 0x8bc00000, 0x10000)
 *   3 ipa_smmu: streams 0x520/0x522              4 ipa_meminit
 *   5 SMP2P "ipa" = 3 (without it the modem stalls in INIT_DRIVER: "Task starvation: ipa_ctl", then crashes)
 *   6 ipaqmi on (as ipaqmi=1), wait for the modem's 0x31/2 (60 s)    7 INIT_DRIVER (as ipaqmi=2, once)
 *   8 its answer (ipaqmi gives up after 30 s).
 * (`ipahw hwinit` is not a step: the reset values already match.) From the moment ipa=1 is seen until the sequence
 * ended, cell.c holds the DMS online write, the SIM PIN verify and X1 (cell_ipa_hold; without the IPA the modem dies
 * in ps_rm once the unlocked SIM registers LTE). Every step logs "ipa: auto step N ..."; the first failure ends it,
 * releases the holds, and nothing is ever retried: IPA_MARK holds this boot's id from step 1 on, so neither a
 * cell.on change nor a restarted wland runs it (or pas_load) again in this boot. Steps 1-5 block the link loop for
 * their duration (pas_load: the firmware copy and two SMCs); one step per idle call, 200 ms apart.
 */
#define IPA_MARK	"/var/local/wland.ipa"
#define IPA_FW_DIR	"/var/local/fw/ipa"
#define IPA_PAS		15
#define IPA_FW_PA	0x8bc00000ull	/* pil_ipa_fw_mem (redbull lito.dtsi) */
#define IPA_FW_SIZE	0x10000ull
#define IA_GAP_MS	200
#define IA_SERVER_MS	60000
#define IA_ANSWER_MS	40000		/* ipaqmi's own 30 s, plus margin */
enum { IA_OFF, IA_WAIT, IA_RUN, IA_END };
static int ia_state, ia_step, ia_allowed, ia_waitlog;
static uint64_t ia_first, ia_check, ia_allow_ms, ia_next, ia_since, ia_t0;
static char ia_uuid[40] = "-", ia_bt[32] = "-";

static void ipa_auto_allow(void)
{
	if (!ia_allowed) {
		ia_allowed = 1;
		ia_allow_ms = link_ms() + 15000;
	}
}

/* ipa=1 as a word of cell.on (start, or after a blank) */
static int ipa_word(void)
{
	char b[512] = "";
	FILE *f = fopen(CELL_ON, "r");
	if (!f)
		return 0;
	size_t k = fread(b, 1, sizeof(b) - 1, f);
	fclose(f);
	b[k] = 0;
	for (const char *s = b; (s = strstr(s, "ipa=")); s += 4)
		if (s == b || s[-1] == ' ' || s[-1] == '\t' || s[-1] == '\n' || s[-1] == '\r')
			return s[4] == '1' && (!s[5] || s[5] == ' ' || s[5] == '\t' || s[5] == '\n' || s[5] == '\r');
	return 0;
}

/* this boot's id: kern.bootsessionuuid ("-" if none) and kern.boottime */
static void ipa_boot_id(void)
{
	struct timeval bt;
	boot_id(&bt);
	snprintf(ia_uuid, sizeof(ia_uuid), "%s", auto_uuid);
	snprintf(ia_bt, sizeof(ia_bt), "%ld.%06d", (long)bt.tv_sec, (int)bt.tv_usec);
}

/* 1 = IPA_MARK ("UUID BOOTTIME what...") is from this boot: by uuid when both have one, else by boottime */
static int ipa_mark_this_boot(char *what, size_t wsz)
{
	char line[192] = "", uu[40] = "", bt[32] = "";
	int at = 0;
	FILE *f = fopen(IPA_MARK, "r");
	if (!f)
		return 0;
	if (!fgets(line, sizeof(line), f))
		line[0] = 0;
	fclose(f);
	line[strcspn(line, "\r\n")] = 0;
	if (sscanf(line, "%39s %31s %n", uu, bt, &at) < 2)
		return 0;
	snprintf(what, wsz, "%s", at > 0 ? line + at : "");
	if (strcmp(uu, "-") && strcmp(ia_uuid, "-"))
		return !strcmp(uu, ia_uuid);
	return !strcmp(bt, ia_bt);
}

static int ipa_mark(const char *what)
{
	FILE *f = fopen(IPA_MARK ".new", "w");
	if (!f)
		return -1;
	int bad = fprintf(f, "%s %s %s\n", ia_uuid, ia_bt, what) < 0;
	bad |= fclose(f) != 0;
	return bad || rename(IPA_MARK ".new", IPA_MARK) ? -1 : 0;
}

static void ipa_end(int ok, const char *why)
{
	uint64_t now = link_ms();
	char m[96];
	snprintf(m, sizeof(m), "%s step %d", ok ? "ok" : "failed", ia_step);
	if (ipa_mark(m))
		printf("ipa: auto: could not update %s (it still says started: no second run in this boot either way)\n", IPA_MARK);
	printf("ipa: auto %s at step %d after %llu ms: %s; nothing is retried in this boot\n", ok ? "DONE" : "FAILED", ia_step,
	       (unsigned long long)(now - ia_t0), why);
	ia_state = IA_END;
	cell_ipa_hold(0, ok ? "IPA bring-up done" : "IPA bring-up failed");
}

/* xnu 1076 handoff (kern.sweet_bb & 0x10): kern.sweet_ipa_up = 1 (kernel meminit; blocks until done) / 2 (kernel QMI) */
static int kipa_up(int v)
{
	if (sysctlbyname("kern.sweet_ipa_up", NULL, NULL, &v, sizeof(v))) {
		printf("ipa: kern.sweet_ipa_up=%d: %s\n", v, strerror(errno));
		return -1;
	}
	return 0;
}

static int kipa_get(const char *name)
{
	int v = -100;
	size_t n = sizeof(v);
	return sysctlbyname(name, &v, &n, NULL, 0) ? -100 : v;
}

/* one step; on success the next one IA_GAP_MS later */
static void ipa_step(uint64_t now)
{
	uint64_t t = now;
	int rc = 0;
	uint32_t ctrl = 0, def = 0;
	switch (ia_step) {
	case 1:
		printf("ipa: auto step 1 IP0 vote (bcm IP0 x 0 y 0x3fff)\n");
		rc = bcm_vote("IP0", 0, 0x3fff);
		break;
	case 2:
		printf("ipa: auto step 2 pas-load %d %s/ipa_fws %#llx+%#llx\n", IPA_PAS, IPA_FW_DIR, (unsigned long long)IPA_FW_PA,
		       (unsigned long long)IPA_FW_SIZE);
		rc = pas_load(IPA_PAS, IPA_FW_DIR, "ipa_fws", IPA_FW_PA, IPA_FW_SIZE);
		break;
	case 3:
		printf("ipa: auto step 3 smmu streams 0x520/0x522\n");
		rc = ipa_smmu();
		break;
	case 4:
		if (link_kernel_data()) {
			printf("ipa: auto step 4 kernel meminit (kern.sweet_ipa_up=1, xnu 1076)\n");
			rc = kipa_up(1);
			break;
		}
		printf("ipa: auto step 4 meminit\n");
		rc = ipa_meminit();
		break;
	case 5:
		printf("ipa: auto step 5 smp2p ipa = 3\n");
		rc = smp2p_ipa(3);
		break;
	case 6:
		if (link_kernel_data()) {
			/* xnu 1076: the kernel announces 0x31/1, waits for 0x31/2, runs p2early, sends INIT_DRIVER (as steps 6-8) */
			if (!ia_since) {
				ia_since = now;
				printf("ipa: auto step 6 kernel QMI (kern.sweet_ipa_up=2): waiting for its INIT_DRIVER answer (max %d s)\n",
				       (IA_SERVER_MS + IA_ANSWER_MS) / 1000);
				if (kipa_up(2)) {
					ipa_end(0, "step 6: kern.sweet_ipa_up=2 refused");
					return;
				}
			}
			int drv = kipa_get("kern.sweet_ipa_drv"), st = kipa_get("kern.sweet_ipa_state");
			if (drv > 0 || drv < 0 || st < 0) {
				printf("ipa: auto step 6 kernel: INIT_DRIVER %s, kern.sweet_ipa_state %d (%llu ms)\n",
				       drv > 0 ? "ACCEPTED" : "not accepted", st, (unsigned long long)(now - ia_since));
				ipa_end(drv > 0, drv > 0 ? "kernel INIT_DRIVER accepted (no wland data port: CommCenter/the kernel own data)" :
					"kernel IPA bring-up failed (see SWEET IPA: in the klog)");
				return;
			}
			if (now - ia_since > IA_SERVER_MS + IA_ANSWER_MS) {
				ipa_end(0, "step 6: no kernel INIT_DRIVER answer in time");
				return;
			}
			ia_next = now + 500;
			return;
		}
		if (!ia_since) {
			ia_since = now;
			printf("ipa: auto step 6 ipaqmi on (as ipaqmi=1), the modem's 0x31/2 (max %d s)\n", IA_SERVER_MS / 1000);
		}
		if (!ipaqmi_ipa_on()) {
			if (now - ia_since > IA_SERVER_MS) {
				ipa_end(0, "step 6: the modem's ipa server 0x31/2 never showed");
				return;
			}
			if (!ia_waitlog)
				printf("ipa: auto step 6 waiting for the modem's 0x31/2\n");
			ia_waitlog = 1;
			ia_next = now + 500;
			return;
		}
		printf("ipa: auto step 6 ok: modem ipa server known (%llu ms)\n", (unsigned long long)(now - ia_since));
		ia_step++;
		ia_since = 0;
		ia_next = now + 2000;	/* the modem registers with our 0x31/1 first (it did at once on 2026-11-06) */
		return;
	case 7:
		if (ipagsi_early())
			printf("ipa: auto step 7: p2early setup FAILED (INIT_DRIVER sent anyway)\n");
		printf("ipa: auto step 7 INIT_DRIVER (as ipaqmi=2, once)\n");
		rc = ipaqmi_ipa_send();
		if (!rc)
			ia_since = now;
		break;
	case 8: {
		int r = ipaqmi_ipa_result(&ctrl, &def);
		if (!r && now - ia_since <= IA_ANSWER_MS) {
			ia_next = now + 200;
			return;
		}
		printf("ipa: auto step 8 INIT_DRIVER answer: %s ctrl_ep %d default_ep %d (%llu ms)\n",
		       r > 0 ? "ACCEPTED" : r < 0 ? "REFUSED/unanswered/server gone" : "none", (int)ctrl, (int)def,
		       (unsigned long long)(now - ia_since));
		if (r > 0)
			cell_ipa_ready(ctrl, def);	/* datatest=1's X1 opens the data port (DPM/WDA/bind) first */
		ipa_end(r > 0, r > 0 ? "INIT_DRIVER accepted" : "INIT_DRIVER not accepted (see the ipaqmi lines)");
		return;
	}
	}
	uint64_t done = link_ms();
	if (rc) {
		char why[64];
		snprintf(why, sizeof(why), "step %d returned %d", ia_step, rc);
		printf("ipa: auto step %d FAILED (%llu ms)\n", ia_step, (unsigned long long)(done - t));
		ipa_end(0, why);
		return;
	}
	printf("ipa: auto step %d ok (%llu ms)\n", ia_step, (unsigned long long)(done - t));
	ia_step++;
	ia_next = done + IA_GAP_MS;
}

static void ipa_auto_poll(void)
{
	if (ia_state == IA_END)
		return;
	if (link_kernel_boot() && link_kernel_data()) {
		printf("ipa: auto: kernel owns modem+IPA boot (kern.sweet_bb & 0x18); skipping wland IPA bring-up\n");
		ia_state = IA_END;
		return;
	}
	uint64_t now = link_ms();
	if (!ia_first)
		ia_first = now ? now : 1;
	if (!ia_allowed && now - ia_first > 180000) {
		ia_allowed = 1;
		ia_allow_ms = now;
	}
	if (ia_state != IA_RUN && now >= ia_check) {
		ia_check = now + 10000;
		int on = ipa_word();
		if (on && ia_state == IA_OFF) {
			char what[96];
			ipa_boot_id();
			if (ipa_mark_this_boot(what, sizeof(what))) {
				printf("ipa: auto: ipa=1, but %s says it already ran in this boot (%s): not again\n", IPA_MARK, what);
				ia_state = IA_END;
				return;
			}
			ia_state = IA_WAIT;
			cell_ipa_hold(1, "ipa=1");
			printf("ipa: auto: ipa=1: IPA bring-up %s\n", ia_allowed ? "in 15 s or less" : "15 s after the Wi-Fi bring-up");
		} else if (!on && ia_state == IA_WAIT) {
			ia_state = IA_OFF;
			cell_ipa_hold(0, "ipa=1 gone before the IPA bring-up began");
		}
	}
	if (ia_state == IA_WAIT && ia_allowed && now >= ia_allow_ms) {
		ia_t0 = now;
		ia_step = 0;
		if (ipa_mark("started")) {
			ipa_end(0, "could not write " IPA_MARK " (the once-per-boot guard): nothing done");
			return;
		}
		printf("ipa: auto: starting (boot %s %s, %s)\n", ia_uuid, ia_bt, IPA_MARK);
		ia_state = IA_RUN;
		ia_step = 1;
		ia_next = now;
	}
	if (ia_state == IA_RUN && now >= ia_next)
		ipa_step(now);
}

/* the supervisor passes SIGUSR1 (drop the link, the rejoin test) on to the bring-up child */
static volatile pid_t auto_child;
static void forward_usr1(int sig)
{
	if (auto_child > 0)
		kill(auto_child, sig);
}

static int auto_up(void)
{
	int mrc;
	lift_memlimit(&mrc);
	char args[1024] = "";
	size_t n = sizeof(args) - 1;
	sysctlbyname("kern.bootargs", args, &n, NULL, 0);
	int kw = 0;
	size_t kws = sizeof(kw);
	if (sysctlbyname("kern.sweet_wlan_kernel", &kw, &kws, NULL, 0) == 0 && kw == 1) {
		fprintf(stderr, "wland: kernel Wi-Fi active (kern.sweet_wlan_kernel=1), exit 0\n");
		return 0;
	}
	if (!access("/var/local/wland.off", F_OK) || strstr(args, "sweetwifi=0")) {
		fprintf(stderr, "wland: off (/var/local/wland.off or sweetwifi=0)\n");
		return 0;
	}
	struct timeval bt;
	boot_id(&bt);
	auto_boot = (long)bt.tv_sec;
	auto_boot_us = (int)bt.tv_usec;
	long sboot = -1;
	char sstage[16] = "", suuid[40];
	int sus = -1, spid = 0, stry = 0;
	if (stamp_read(&sboot, &sus, sstage, sizeof(sstage), &spid, &stry, suuid, sizeof(suuid)) &&
	    stamp_this_boot(sboot, sus, suuid)) {
		/* the same boot: only an early stop ("start" with its process gone, or "gaveup") may run again */
		int alive = spid > 0 && (kill(spid, 0) == 0 || errno == EPERM);
		if (!((!strcmp(sstage, "start") && !alive) || !strcmp(sstage, "gaveup"))) {
			fprintf(stderr, "wland: already started in this boot (stage %s, pid %d%s)\n", sstage[0] ? sstage : "?",
				spid, alive ? ", running" : "");
			return 1;
		}
	}
	signal(SIGPIPE, SIG_IGN);	/* the log pipe's reader is in the supervisor: never let a write kill a bring-up */
	stamp_write(auto_boot, "start", getpid(), 0);
	rename(WLAND_LOG, WLAND_LOG ".prev");
	if (freopen(WLAND_LOG, "a", stdout))
		dup2(fileno(stdout), 2);
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	stamp_log();
	printf("wland auto: boot %ld, memory limit 2048 MB -> %d%s%s\n", auto_boot, mrc, sstage[0] ? ", last stamp stage " : "",
	       sstage);

	/*
	 * Supervisor: the bring-up runs in a child; this process (launchd's job: it must stay, launchd kills the job's
	 * process group when it exits) waits. A child that ends before the "modem" stage is started again after 3, 6,
	 * 12, 24 s. One that ends later is not (see above); one stuck in TrustZone is never killed or restarted.
	 */
	int rc = 1;
	for (auto_try = 1; auto_try <= AUTO_TRIES; auto_try++) {
		pid_t pid = fork();
		if (pid < 0) {
			printf("wland auto: try %d: fork: %s; running in this process\n", auto_try, strerror(errno));
			set_stage("start");
			rc = up(0);
			printf("wland auto: up returned %d\n", rc);
			break;
		}
		if (pid == 0) {
			signal(SIGUSR1, SIG_DFL);	/* net() sets its own handler */
			lift_memlimit(&mrc);
			stamp_write(auto_boot, "start", getpid(), auto_try);
			printf("wland auto: try %d/%d, pid %d, memory limit -> %d\n", auto_try, AUTO_TRIES, getpid(), mrc);
			int r = up(0);
			printf("wland auto: try %d: up returned %d\n", auto_try, r);
			fflush(stdout);
			_exit(r ? 1 : 0);
		}
		auto_child = pid;
		signal(SIGUSR1, forward_usr1);
		int status = 0;
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		auto_child = 0;
		long b;
		char stage[16] = "?";
		int u, p, t;
		char uu[40];
		if (!stamp_read(&b, &u, stage, sizeof(stage), &p, &t, uu, sizeof(uu)) || !stamp_this_boot(b, u, uu))
			snprintf(stage, sizeof(stage), "?");
		if (WIFSIGNALED(status))
			printf("wland auto: try %d (pid %d) killed by signal %d at stage %s\n", auto_try, pid, WTERMSIG(status), stage);
		else
			printf("wland auto: try %d (pid %d) exited with status %d at stage %s\n", auto_try, pid,
			       WIFEXITED(status) ? WEXITSTATUS(status) : -1, stage);
		rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
		if (strcmp(stage, "start")) {
			printf("wland auto: not retrying: %s\n", !strcmp(stage, "radio") ? "the radio was up (modem already booted)" :
			       !strcmp(stage, "modem") ? "the modem was already handed to TrustZone in this boot (reboot the phone)" :
							     "unknown stage");
			break;
		}
		if (auto_try == AUTO_TRIES) {
			stamp_write(auto_boot, "gaveup", getpid(), auto_try);
			printf("wland auto: giving up after %d tries (`wland auto` by hand tries again)\n", AUTO_TRIES);
			break;
		}
		stamp_write(auto_boot, "start", getpid(), auto_try);	/* (this process is alive: no second `wland auto`) */
		unsigned wait = 3u << (auto_try - 1);
		printf("wland auto: stopped before the modem boot: safe to retry; try %d in %u s\n", auto_try + 1, wait);
		sleep(wait);
	}
	stamp_flush();
	return rc;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: wland smem | smp2p | cell | ipa show|init-driver | vote RES LVL | levels RES | boot | sysctl NAME [VALUE]\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IONBF, 0);	/* a stalled bus access must not swallow the output */
	if (!strcmp(argv[1], "sysctl") && argc > 2) {
		/* wland sysctl NAME [VALUE]: an int sysctl (kern.sweet_wifi_lqm, kern.sweet_wifi_rssi); iOS has no sysctl(8) */
		int v = 0, nv;
		size_t n = sizeof(v);
		if (argc > 3) {
			nv = (int)strtol(argv[3], NULL, 0);
			if (sysctlbyname(argv[2], NULL, NULL, &nv, sizeof(nv))) {
				perror(argv[2]);
				return 1;
			}
		}
		if (sysctlbyname(argv[2], &v, &n, NULL, 0)) {
			perror(argv[2]);
			return 1;
		}
		printf("%s = %d (%#x)\n", argv[2], v, v);
		return 0;
	}
	if (!strcmp(argv[1], "cell"))
		return cell_print();	/* the last read-only modem status line (cell.c; needs /var/local/cell.on) */
	if (!strcmp(argv[1], "ipa") && argc > 2 && (!strcmp(argv[2], "show") || !strcmp(argv[2], "init-driver")))
		return ipaqmi_cmd(argc, argv);	/* INIT_DRIVER bytes / one INIT_DRIVER via the running wland (ipaqmi.c) */
	pm_init();
	if (smem_init())
		return 1;
	const char *c = argv[1];
	if (!strcmp(c, "smem")) {
		smem_dump();
	} else if (!strcmp(c, "smp2p")) {
		smp2p_show("in", 435);	/* qcom,smem = <435>, <428>: inbound, outbound */
		smp2p_show("out", 428);
	} else if (!strcmp(c, "levels") && argc > 2) {
		levels(argv[2], 1);
	} else if (!strcmp(c, "qmp") && argc > 2) {
		return qmp_send(argv[2]) ? 1 : 0;
	} else if (!strcmp(c, "smp2p-init")) {
		return smp2p_init() ? 1 : 0;
	} else if (!strcmp(c, "shutdown")) {
		uint64_t r1 = 0;
		int64_t rc = scm(6, 1, PAS_MODEM, 0, 0, &r1);	/* PAS_SHUTDOWN */
		printf("shutdown -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
		return rc ? 1 : 0;
	} else if (!strcmp(c, "items")) {
		smem_list();
	} else if (!strcmp(c, "item") && argc > 2) {
		uint64_t pa;
		uint32_t sz;
		unsigned host = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : SMEM_HOST_MODEM;
		if (smem_get(host, (unsigned)atoi(argv[2]), &pa, &sz)) {
			printf("item %s: not found\n", argv[2]);
			return 1;
		}
		printf("item %s: pa %llx size %u\n", argv[2], (unsigned long long)pa, sz);
		for (uint32_t o = 0; o < sz && o < 4096; o += 16) {
			uint8_t b[16];
			for (int k = 0; k < 16; k += 4) {
				uint32_t w = rd32(pa + o + k);
				memcpy(b + k, &w, 4);
			}
			printf("%04x:", o);
			for (int k = 0; k < 16; k++)
				printf(" %02x", b[k]);
			printf("  ");
			for (int k = 0; k < 16; k++)
				putchar(b[k] >= 32 && b[k] < 127 ? b[k] : '.');
			printf("\n");
		}
	} else if (!strcmp(c, "net")) {
		return net(argc > 2 ? (unsigned)atoi(argv[2]) : 10) ? 1 : 0;
	} else if (!strcmp(c, "auto")) {
		return auto_up();
	} else if (!strcmp(c, "up")) {
		/* everything from a fresh phone boot: SMP2P, the modem, GLINK + QRTR; the WLAN SMMU stream first */
		stage_init();
		return up(argc > 2 ? (unsigned)atoi(argv[2]) : 20);
	} else if (!strcmp(c, "smmu")) {
		return smmu_wlan_identity() ? 1 : 0;
	} else if (!strcmp(c, "cmddb")) {
		cmddb_list();
	} else if (!strcmp(c, "wlan-power")) {
		return wlan_power() ? 1 : 0;
	} else if (!strcmp(c, "boot")) {
		stage_init();
		return boot_modem() ? 1 : 0;
	} else if (!strcmp(c, "bcm") && argc > 3) {
		uint32_t x = (uint32_t)strtoul(argv[3], NULL, 0), y = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 0) : x;
		return bcm_vote(argv[2], x, y) ? 1 : 0;
	} else if (!strcmp(c, "smp2p-ipa") && argc > 2) {
		return smp2p_ipa((uint32_t)strtoul(argv[2], NULL, 0)) ? 1 : 0;
	} else if (!strcmp(c, "ipahw")) {
		return ipa_main(argc - 1, argv + 1);
	} else if (!strcmp(c, "pas-load") && argc > 6) {
		return pas_load((uint32_t)strtoul(argv[2], NULL, 0), argv[3], argv[4], strtoull(argv[5], NULL, 0),
				strtoull(argv[6], NULL, 0)) ? 1 : 0;
	} else if (!strcmp(c, "vote") && argc > 3) {
		return vote(argv[2], (uint32_t)strtoul(argv[3], NULL, 0)) ? 1 : 0;
	} else {
		fprintf(stderr, "wland: unknown command\n");
		return 2;
	}
	return 0;
}
