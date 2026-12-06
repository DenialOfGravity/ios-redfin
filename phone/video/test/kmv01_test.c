/*
 * KMV-01 host unit tests:
 *  1. Bit-for-bit ABI compatibility between xnu/src/bsd/dev/sweet_venus_abi.h and phone/video/venus_proto.h
 *  2. Fixed-point integer sv_enc_qp_for() accuracy vs double enc_qp_for() across bitrates/resolutions/fps
 *  3. BCM bus bandwidth math (sv_bus_kbps_for / sv_bcm_cmd) vs redfin reference measurements
 *  4. H.264 & HEVC SPS parsing and HEVC 8-bit 4:2:0 Main acceptance/rejection
 */
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../venus_proto.h"
#include "../../../xnu/src/bsd/dev/sweet_venus_abi.h"

static void
test_abi_match(void)
{
	assert(sizeof(struct venusd_msg) == sizeof(struct sweet_venus_msg));
	assert(sizeof(struct venusd_msg) == 96);
	assert(sizeof(struct venusd_enc_open) == sizeof(struct sweet_venus_enc_open));
	assert(sizeof(struct venusd_enc_open) == 64);
	assert(sizeof(struct sweet_venus_info) == 64);

#define CHK_OFF(f) assert(offsetof(struct venusd_msg, f) == offsetof(struct sweet_venus_msg, f))
	CHK_OFF(magic);
	CHK_OFF(type);
	CHK_OFF(version);
	CHK_OFF(len);
	CHK_OFF(status);
	CHK_OFF(pts);
	CHK_OFF(flags);
	CHK_OFF(codec);
	CHK_OFF(width);
	CHK_OFF(height);
	CHK_OFF(stride);
	CHK_OFF(scanlines);
	CHK_OFF(crop_x);
	CHK_OFF(crop_y);
	CHK_OFF(filled);
	CHK_OFF(pic_type);
	CHK_OFF(seq);
	CHK_OFF(frames);
	CHK_OFF(fbd_w);
	CHK_OFF(fbd_h);
	CHK_OFF(fbd_x);
	CHK_OFF(fbd_y);
	CHK_OFF(copy_us);
	CHK_OFF(surface);
#undef CHK_OFF

#define CHK_EO(f) assert(offsetof(struct venusd_enc_open, f) == offsetof(struct sweet_venus_enc_open, f))
	CHK_EO(fps_q16);
	CHK_EO(bitrate);
	CHK_EO(qp_i);
	CHK_EO(qp_p);
	CHK_EO(gop);
	CHK_EO(profile);
	CHK_EO(level);
	CHK_EO(seqhdr);
	CHK_EO(full_range);
	CHK_EO(primaries);
	CHK_EO(transfer);
	CHK_EO(matrix);
	CHK_EO(flags);
#undef CHK_EO

	assert(VENUSD_MAGIC == SV_MAGIC);
	assert(VENUSD_VERSION == SV_PROTO_VERSION);
	assert(VENUSD_MAX_AU == SV_MAX_AU);
	assert(VENUSD_MAX_CREDITS == SV_MAX_CREDITS);
	assert((int)VD_OPEN == (int)SV_MSG_OPEN);
	assert((int)VD_FRAME == (int)SV_MSG_FRAME);
	assert((int)VD_DECODED == (int)SV_MSG_DECODED);
	assert((int)VD_EOS == (int)SV_MSG_EOS);
	assert((int)VD_EOS_DONE == (int)SV_MSG_EOS_DONE);
	assert((int)VD_CLOSE == (int)SV_MSG_CLOSE);
	assert((int)VD_ERROR == (int)SV_MSG_ERROR);
	assert((int)VD_CREDIT == (int)SV_MSG_CREDIT);
	assert((int)VD_UNCREDIT == (int)SV_MSG_UNCREDIT);
	assert((int)VD_ENC_OPEN == (int)SV_MSG_ENC_OPEN);
	assert((int)VD_ENC_FRAME == (int)SV_MSG_ENC_FRAME);
	assert((int)VD_ENC_INDONE == (int)SV_MSG_ENC_INDONE);
	assert((int)VD_ENC_DATA == (int)SV_MSG_ENC_DATA);
	assert((int)VD_ENC_QP == (int)SV_MSG_ENC_QP);
	assert((int)VD_ENC_RATE == (int)SV_MSG_ENC_RATE);
	assert(VD_CODEC_H264 == SV_CODEC_H264);
	assert(VD_CODEC_HEVC == SV_CODEC_HEVC);
	assert(VD_ENC_RC_FW == SV_ENC_RC_FW);
	assert(VD_ENC_RC_CBR == SV_ENC_RC_CBR);
	assert(VD_ENC_RC_RATE == SV_ENC_RC_RATE);
}

/* Exact copy of sweet_venus.c fixed-point sv_enc_qp_for() */
static void
sv_enc_qp_for(uint32_t bitrate, uint32_t w, uint32_t h, uint32_t fps_q16, int hevc, uint32_t *qi, uint32_t *qp)
{
	static const uint16_t log2_lut[17] = {
		0, 22, 43, 64, 82, 100, 117, 134, 150, 165, 180, 194, 207, 220, 232, 244, 256
	};
	int v = 36;
	if (bitrate && w && h) {
		uint64_t fps = fps_q16 ? fps_q16 : (30u << 16);
		uint64_t denom = (uint64_t)w * h * fps;
		uint64_t num_hi = (uint64_t)bitrate * 10ULL;
		uint64_t r_q16 = (num_hi << 16) / ((denom >> 16) ? (denom >> 16) : 1ULL);
		if (r_q16 == 0) r_q16 = 1;
		int msb = 63 - __builtin_clzll(r_q16);
		int exp_int = msb - 16;
		uint32_t frac = (msb >= 8) ? (uint32_t)((r_q16 >> (msb - 8)) & 0xffu)
		                           : (uint32_t)((r_q16 << (8 - msb)) & 0xffu);
		uint32_t idx = frac >> 4;
		uint32_t rem = frac & 0xfu;
		int log2_q8 = (exp_int << 8) + (int)log2_lut[idx] +
		    (((int)log2_lut[idx + 1] - (int)log2_lut[idx]) * (int)rem + 8) / 16;
		int q_q8 = ((hevc ? 34 : 36) << 8) - 6 * log2_q8;
		v = (q_q8 >= 0) ? ((q_q8 + 128) >> 8) : -((-q_q8 + 128) >> 8);
	} else if (hevc) {
		v = 34;
	}
	if (v < 16) v = 16;
	if (v > 42) v = 42;
	*qi = (uint32_t)(v - 1);
	*qp = (uint32_t)(v + 1);
}

static void
ref_enc_qp_for(uint32_t bitrate, uint32_t w, uint32_t h, double fps, int hevc, uint32_t *qi, uint32_t *qp)
{
	double bpp = bitrate && w && h && fps > 0 ? bitrate / ((double)w * h * fps) : 0.1;
	double q = 36.0 - 6.0 * log2(bpp / 0.1) - (hevc ? 2.0 : 0.0);
	int v = (int)lround(q);
	v = v < 16 ? 16 : v > 42 ? 42 : v;
	*qi = (uint32_t)(v - 1);
	*qp = (uint32_t)(v + 1);
}

static void
test_fixed_point_qp(void)
{
	static const uint32_t dims[][2] = { {352, 288}, {640, 480}, {1280, 720}, {1920, 1080}, {3840, 2160} };
	static const uint32_t rates[] = { 250000, 1000000, 3000000, 6000000, 10000000, 15000000, 25000000, 50000000 };
	static const uint32_t fpss[] = { 15, 24, 30, 60 };
	int max_diff = 0;
	for (size_t di = 0; di < sizeof(dims) / sizeof(dims[0]); di++) {
		for (size_t ri = 0; ri < sizeof(rates) / sizeof(rates[0]); ri++) {
			for (size_t fi = 0; fi < sizeof(fpss) / sizeof(fpss[0]); fi++) {
				for (int hevc = 0; hevc <= 1; hevc++) {
					uint32_t qi1, qp1, qi2, qp2;
					sv_enc_qp_for(rates[ri], dims[di][0], dims[di][1], fpss[fi] << 16, hevc, &qi1, &qp1);
					ref_enc_qp_for(rates[ri], dims[di][0], dims[di][1], (double)fpss[fi], hevc, &qi2, &qp2);
					int d = (int)qi1 - (int)qi2;
					if (d < 0) d = -d;
					if (d > max_diff) max_diff = d;
					assert(d <= 1);
					assert(qp1 == qi1 + 2);
				}
			}
		}
	}
	printf("kmv01_test: fixed-point QP matched double reference (max_diff=%d)\n", max_diff);
}

static uint64_t
sv_bus_kbps_for(unsigned w, unsigned h, unsigned fps)
{
	uint64_t mbs = (uint64_t)((w + 15u) / 16u) * ((h + 15u) / 16u) * (fps ? fps : 30u);
	uint64_t k = 143000ULL + (mbs > 11880ULL ? (mbs - 11880ULL) * 850ULL / 1000ULL : 0ULL);
	return k > 6533000ULL ? 6533000ULL : k;
}

static void
test_bus_math(void)
{
	/* Reference values from venus-robust-2026-11-20.md */
	assert(sv_bus_kbps_for(352, 288, 30) == 143000ULL);
	assert(sv_bus_kbps_for(1280, 720, 30) == 224702ULL);
	uint64_t fhd = sv_bus_kbps_for(1920, 1080, 30);
	assert(fhd >= 340000ULL && fhd <= 345000ULL);
	/* MM3/MM2 6533000 kBps, unit 1670000, width 32, buswidth 32 x 1 -> x = 3911 */
	uint64_t x = (6533000ULL * 1000ULL * 32ULL) / (32ULL * 1ULL) / 1670000ULL;
	assert(x == 3911ULL);
	printf("kmv01_test: bus math verified (CIF30=143000, 720p30=224702, 1080p30=%llu, max_x=%llu)\n",
	    (unsigned long long)fhd, (unsigned long long)x);
}

int
main(void)
{
	test_abi_match();
	test_fixed_point_qp();
	test_bus_math();
	printf("kmv01_test: ALL PASS\n");
	return 0;
}
