/*
 * redfin 1067/1068 (P4 phase 1): the kernel side of the modem (MPSS) link and the QMI router.
 * sweet_bb.c: boot-arg sweetbb, the GLINK/QRTR link to the modem, /dev/sweet-mqrtr, the "sweetbb" thread.
 * sweet_qmux.c: the QMUX <-> QRTR router behind the AppleBasebandPCI stand-in's qmux1/qmux2 (port of wland abpbridge.c).
 */
#ifndef _SWEET_BB_H_
#define _SWEET_BB_H_
#include <stdint.h>
#include <stdbool.h>
#include <sys/ioccom.h>

#define SBB_LINK                0x01u   /* kernel GLINK/QRTR to the modem + /dev/sweet-mqrtr (wland's link backend) */
#define SBB_DATA                0x10u   /* 1075 pdp_ip0..7 + 1076 kernel IPA data path (sweet_ipa.c; implies SBB_LINK) */
#define SBB_QMUX                0x02u   /* kernel QMI router behind qmux1/qmux2 (needs SBB_LINK and sweetabp & 1) */
#define SBB_SVC                 0x04u   /* Phase 3: kernel pd-mapper, rmtfs and tftp services (implies SBB_LINK) */
#define SBB_BOOT                0x08u   /* Phase 1: kernel MPSS PAS boot, SMP2P, GLINK auto-up, autonomous IPA bring-up */
#define SBB_REALBOOT            0x40u   /* 1071 (P4 phase 2b): ABM's real baseband boot against an emulated Mav17 BHI/Sahara
					 * target (pipes pbl/sahara, images discarded); the shouldBoot=0 page patch is off */
#define SBB_BITS                0x5fu   /* bits this kernel implements */

#define SBB_NODE_MODEM          0u
#define SBB_NODE_APPS           1u
#define SBB_NODE_BCAST          0xffffffffu
#define SBB_PORT_CTRL           0xfffffffeu

#define SBB_QMUX_PORT0          0x4000u /* router client ports (as wland's ABP_PORT0): one per (pipe, session, svc, cid) */
#define SBB_QMUX_NPORTS         0x400u
/*
 * 1122: the router's PDS relay port (kern.sweet_qmux_pds, sweet_qmux.c): wland writes QRTR DATA to node 1 port
 * SBB_PDSR_PORT on /dev/sweet-mqrtr and the kernel keeps it (sweet_qmux_c2w type SBB_PDSR_C2W, never to the modem);
 * the router's records to wland come from this port. Never one of the router's client ports.
 */
#define SBB_PDSR_PORT           (SBB_QMUX_PORT0 + SBB_QMUX_NPORTS - 3u)
#define SBB_PDSR_C2W            0x50u
/*
 * 1124: a second QRTR client device, /dev/sweet-mqrtr-aux, for our own daemons other than wland (sweetlocd). Its own
 * read queue and its own ports SBB_AUX_PORT0..+SBB_AUX_NPORTS: DATA from the modem to those ports goes only to it, the
 * modem's servers are given again at open and NEW_SERVER/DEL_SERVER/BYE/DEL_CLIENT are copied to it; it never sees
 * wland's or the router's traffic, and wland may not write from its ports. No link control (no MQRTR_IOC_UP): opening,
 * closing or a crash of its process never touches the GLINK link that carries calls/SMS. kern.sweet_mqrtr_aux (default
 * 0 = open fails ENXIO): bit 0 allowed, bit 1 = no QRTR DEL_CLIENT to the modem for its ports at close (default: sent,
 * as Linux does for a closed socket, so the modem's QMI services drop that client and its LOC session).
 * The PDS relay (1122) answers whichever client says HELLO first on either device (sbb_dev_*: SBB_DEV_WLAND/AUX).
 */
#define SBB_AUX_PORT0           0x4700u
#define SBB_AUX_NPORTS          0x10u
#define SBB_LOC_PORT            0x46fcu /* 1307: kernel QMI LOC client port */
#define SBB_WLFW_PORT           0x46fdu /* 1308: kernel QMI WLFW client port */
/*
 * Phase 2: /dev/qrtr cloning multi-client QRTR character device.
 * Each open() gets a dedicated slot (minor 0..SBB_QR_NPORTS-1) with default ephemeral
 * port SBB_QR_PORT0 + minor and an isolated read queue. Explicit free ports can be
 * bound via MQRTR_IOC_BIND; all ports are torn down with DEL_SERVER / DEL_CLIENT on close.
 */
#define SBB_QR_PORT0            0x4800u
#define SBB_QR_NPORTS           64u
#define SBB_QR_MAX_BINDS        16u
#define SBB_DEV_WLAND           0u
#define SBB_DEV_AUX             1u
#define SBB_DEV_QR_BASE         2u

/* Phase 3: kernel-owned modem AP service ports (gated by sweetbb & SBB_SVC) */
#define SBB_RMTFS_PORT          0x10u
#define SBB_PDMAP_PORT          0x11u
#define SBB_TFTP_PORT           0x12u
#define SBB_TFTP_XFER_PORT0     0x100u
#define SBB_TFTP_XFERS          8u
#define SBB_TFTP_MAX_BLKSIZE    1024u

struct sbb_qrtr_lookup {
	uint32_t svc, inst, node, port;
};

#define MQRTR_IOC_PORT          _IOR('q', 0x22, uint32_t)
#define MQRTR_IOC_BIND          _IOW('q', 0x23, uint32_t)
#define MQRTR_IOC_UNBIND        _IOW('q', 0x24, uint32_t)
#define MQRTR_IOC_LOOKUP        _IOWR('q', 0x25, struct sbb_qrtr_lookup)

enum {
	SBB_QRTR_DATA = 1, SBB_QRTR_HELLO, SBB_QRTR_BYE, SBB_QRTR_NEW_SERVER, SBB_QRTR_DEL_SERVER, SBB_QRTR_DEL_CLIENT,
	SBB_QRTR_RESUME_TX, SBB_QRTR_EXIT, SBB_QRTR_PING, SBB_QRTR_NEW_LOOKUP, SBB_QRTR_DEL_LOOKUP,
};

struct sbb_qrtr_hdr {
	uint32_t version, type, src_node, src_port, confirm_rx, size, dst_node, dst_port;
};

extern uint32_t sweet_bb;               /* boot-arg sweetbb (RO kern.sweet_bb) */

/* sweet_bb.c */
uint64_t sbb_ms(void);
void sbb_wake(void);
bool sbb_link_open(void);
int sbb_link_state(void);               /* 1071: kern.sweet_mdm_up (0 down, 1 version done, 2 IPCRTR open) */
bool sbb_server(uint32_t svc, uint32_t inst, uint32_t *node, uint32_t *port, uint32_t *version);
bool sbb_server_svc(uint32_t svc, uint32_t *node, uint32_t *port, uint32_t *verinst);       /* 1076 */
int sbb_qrtr_send(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *data, uint32_t len);
int sbb_wland_data(uint32_t src_port, uint32_t dst_port, const void *data, uint32_t len);      /* 1122: DATA to wland only */
bool sbb_wland_open(void);                                                                      /* 1122 */
int sbb_dev_data(unsigned dev, uint32_t src_port, uint32_t dst_port, const void *data, uint32_t len);  /* 1124: wland or aux */
bool sbb_dev_open(unsigned dev);                                                                /* 1124 */
uint32_t sbb_link_ups(void);
void sbb_srv_register_local(uint32_t svc, uint32_t inst, uint32_t port);
int sbb_efs_reply(uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *data, uint32_t len);
void sbb_efs_resume_tx(uint32_t dst_port, uint32_t peer_node, uint32_t peer_port);

/* sweet_bb.c helpers for sweet_mpss.c */
int sbb_smem_alloc(unsigned item, uint32_t size, vm_offset_t *va);
int sbb_smem_get_va(unsigned item, vm_offset_t *va, uint32_t *size);
void sbb_ipcc_send(uint32_t id);
int sbb_link_up_now(uint32_t timeout_ms, const char *why);

/* sweet_mpss.c */
void sweet_mpss_init(void);

/* sweet_efs.c */
void sweet_efs_init(void);
void sweet_efs_wake(void);
void sweet_efs_enqueue(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n);

/* sweet_loc.c (1307: kernel GNSS LOC + PDS bridge) */
void sweet_loc_init(void);
void sweet_loc_wake(void);
void sweet_loc_qrtr_enqueue(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n);
bool sweet_loc_on(void);
int sweet_loc_pds_request(uint32_t pipe, uint32_t sess_id, unsigned cid, const uint8_t *sdu, uint32_t sn,
    int *fail_out, int *code_out, uint8_t *tl_out, uint16_t *tn_out);
void sweet_loc_pds_gone(uint32_t pipe, uint32_t sess_id);
void sweet_loc_pds_cid(int alloc, uint32_t pipe, uint32_t sess_id, unsigned cid);

/* sweet_qmux.c (all on the sweetbb thread, except sweet_qmux_c2w and the sysctls) */
bool sweet_qmux_on(void);
void sweet_qmux_start(void);
void sweet_qmux_c2w(unsigned pipe, uint32_t sess, unsigned type, const void *data, uint32_t len);
void sweet_qmux_poll(void);
void sweet_qmux_server(uint32_t service, uint32_t instance, uint32_t node, uint32_t port);
void sweet_qmux_server_gone(uint32_t node, uint32_t port);
void sweet_qmux_qrtr(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n);
int sweet_qmux_stats(char *buf, size_t len);

/* sweet_wlan.c (1308: kernel WCN3990 Wi-Fi driver) */
void sweet_wlan_init(void);
void sweet_wlan_wake(void);
void sweet_wlan_qrtr_enqueue(const struct sbb_qrtr_hdr *h, const uint8_t *d, uint32_t n);
bool sbb_srv_lookup(uint32_t svc, uint32_t *node_out, uint32_t *port_out);

/* sweet_abp.c */
void sweet_abp_set_ready(bool ready, const char *why);
#endif
