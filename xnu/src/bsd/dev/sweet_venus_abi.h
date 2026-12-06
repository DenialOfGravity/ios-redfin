/*
 * KMV-01: Shared ABI between the kernel Venus driver (bsd/dev/sweet_venus.c,
 * iokit/Kernel/arm/SweetVenus.cpp) and VideoToolbox plug-ins / tools.
 *
 * Wire message format (struct sweet_venus_msg / struct sweet_venus_enc_open)
 * is bit-for-bit identical to phone/video/venus_proto.h (version 3) so
 * vtvenus.dylib, vtvenc.dylib and venusc reuse their existing state machines.
 */
#ifndef _SWEET_VENUS_ABI_H
#define _SWEET_VENUS_ABI_H

#include <stdint.h>

#define SWEET_VENUS_SERVICE      "SweetVenus"
#define SWEET_VENUS_ABI_VERSION  1u

#define SV_MAGIC                 0x444e4556u    /* "VEND" */
#define SV_PROTO_VERSION         3u
#define SV_MAX_AU                (8u << 20)
#define SV_MAX_CREDITS           16u

/* External method selectors on SweetVenusUserClient */
#define SVENUS_SEL_SEND          0u     /* in: struct sweet_venus_msg (96B) + scalar[3]={uaddr, len, timeout_ms} */
#define SVENUS_SEL_RECV          1u     /* in: scalar[3]={uaddr, cap, timeout_ms}; out: msg (96B) + scalar[1]={needed} */
#define SVENUS_SEL_SHUTDOWN      2u     /* wake blocked SEND/RECV callers (equivalent to shutdown(fd, SHUT_RDWR)) */
#define SVENUS_SEL_INFO          3u     /* out: struct sweet_venus_info (64B) */

/* Message types (identical to venus_proto.h) */
enum {
	SV_MSG_OPEN       = 1,
	SV_MSG_FRAME      = 2,
	SV_MSG_DECODED    = 3,
	SV_MSG_EOS        = 4,
	SV_MSG_EOS_DONE   = 5,
	SV_MSG_CLOSE      = 6,
	SV_MSG_ERROR      = 7,
	SV_MSG_CREDIT     = 8,
	SV_MSG_UNCREDIT   = 9,
	SV_MSG_ENC_OPEN   = 16,
	SV_MSG_ENC_FRAME  = 17,
	SV_MSG_ENC_INDONE = 18,
	SV_MSG_ENC_DATA   = 19,
	SV_MSG_ENC_QP     = 20,
	SV_MSG_ENC_RATE   = 21,
};

#define SV_CODEC_H264            1u
#define SV_CODEC_HEVC            2u

#define SV_ENC_RC_FW             1u
#define SV_ENC_RC_CBR            2u
#define SV_ENC_RC_RATE           4u

struct sweet_venus_enc_open {
	uint32_t fps_q16;
	uint32_t bitrate;
	uint32_t qp_i, qp_p;
	int32_t  gop;
	int32_t  profile, level;
	int32_t  seqhdr;
	int32_t  full_range, primaries, transfer, matrix;
	uint32_t flags;
	uint32_t rsvd[3];
};

struct sweet_venus_msg {
	uint32_t magic;
	uint16_t type, version;
	uint32_t len;
	int32_t  status;
	uint64_t pts;
	uint32_t flags;
	uint32_t codec, width, height;
	uint32_t stride, scanlines, crop_x, crop_y;
	uint32_t filled, pic_type, seq, frames;
	uint32_t fbd_w, fbd_h, fbd_x, fbd_y;
	uint32_t copy_us, surface;
};

struct sweet_venus_info {
	uint32_t abi_version;
	uint32_t kernel_active;
	uint32_t hw_up;
	uint32_t pc_down;
	uint32_t fault;
	uint32_t sess_state;
	uint32_t sess_enc;
	uint32_t sess_hevc;
	uint32_t clients;
	uint32_t sessions_total;
	uint32_t pc_count;
	uint32_t frames_total;
	int32_t  last_err;
	uint32_t width;
	uint32_t height;
	uint32_t rsvd;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct sweet_venus_enc_open) == 64, "sweet_venus_enc_open");
_Static_assert(sizeof(struct sweet_venus_msg) == 96, "sweet_venus_msg");
_Static_assert(sizeof(struct sweet_venus_info) == 64, "sweet_venus_info");
#endif

#ifdef KERNEL
#ifdef __cplusplus
extern "C" {
#endif
void sweet_venus_init(void);
void sweet_venus_publish(void);
int  sweet_venus_uc_open(int *cid_out);
void sweet_venus_uc_shutdown(int cid);
void sweet_venus_uc_close(int cid);
int  sweet_venus_uc_send(int cid, const struct sweet_venus_msg *msg,
    uint64_t payload_uaddr, uint32_t payload_len, uint32_t timeout_ms);
int  sweet_venus_uc_recv(int cid, struct sweet_venus_msg *msg_out,
    uint64_t payload_uaddr, uint32_t payload_cap, uint32_t timeout_ms,
    uint32_t *needed_len_out);
void sweet_venus_uc_info(struct sweet_venus_info *info_out);
#ifdef __cplusplus
}
#endif
#endif /* KERNEL */

#endif /* _SWEET_VENUS_ABI_H */
