/*
 * sweet_msbc.h - Integer-only, zero-allocation Bluetooth HFP 1.7 mSBC codec
 * (16 kHz, mono, 8 subbands, 15 blocks, Loudness, bitpool 26 -> 57B frame / 120 PCM samples)
 * Implements Bluetooth SIG A2DP 1.3.2 Appendix B & HFP 1.7 Section 5.7.2.
 */
#ifndef _SWEET_MSBC_H_
#define _SWEET_MSBC_H_

#ifndef KERNEL
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#endif

#define MSBC_SYNCWORD   0xADu
#define MSBC_BLOCKS     15u
#define MSBC_SUBBANDS   8u
#define MSBC_BITPOOL    26u
#define MSBC_FRAME_LEN  57u
#define MSBC_H2_LEN     60u   /* 2B H2 hdr + 57B mSBC + 1B pad */
#define MSBC_SAMPLES    120u  /* 15 * 8 = 120 samples = 240B PCM = 7.5 ms @ 16 kHz */

struct sweet_msbc_enc {
	int16_t x[80];
	uint8_t seq;
};

struct sweet_msbc_dec {
	int32_t v[160];
};

/* A2DP 1.3.2 Table B.2 8-subband prototype filter with (-1)^(k/16) sign, Q24 */
static const int32_t msbc_proto8[80] = {
	        0,      2627,      5759,      9305,     13823,     19125,     24770,     29926,
	    33753,     35295,     33463,     27121,     15136,     -3000,    -27678,    -58673,
	    94951,    134711,    175464,    213863,    245829,    266834,    272141,    257000,
	   217050,    148605,     49058,    -82473,   -245625,   -438051,   -655572,   -892335,
	  1140833,   1392253,   1637043,   1865571,   2068036,   2235806,   2361452,   2439237,
	  2465497,   2439237,   2361452,   2235806,   2068036,   1865571,   1637043,   1392253,
	 -1140833,   -892335,   -655572,   -438051,   -245625,    -82473,     49058,    148605,
	   217050,    257000,    272141,    266834,    245829,    213863,    175464,    134711,
	   -94951,    -58673,    -27678,     -3000,     15136,     27121,     33463,     35295,
	    33753,     29926,     24770,     19125,     13823,      9305,      5759,      2627,
};

/* Analysis cosine matrix: cos((i + 0.5) * (k - 4) * pi / 8), Q14 */
static const int16_t msbc_ana_cos[8][16] = {
	{  11585,  13623,  15137,  16069,  16384,  16069,  15137,  13623,  11585,   9102,   6270,   3196,      0,  -3196,  -6270,  -9102 },
	{ -11585,  -3196,   6270,  13623,  16384,  13623,   6270,  -3196, -11585, -16069, -15137,  -9102,      0,   9102,  15137,  16069 },
	{ -11585, -16069,  -6270,   9102,  16384,   9102,  -6270, -16069, -11585,   3196,  15137,  13623,      0, -13623, -15137,  -3196 },
	{  11585,  -9102, -15137,   3196,  16384,   3196, -15137,  -9102,  11585,  13623,  -6270, -16069,      0,  16069,   6270, -13623 },
	{  11585,   9102, -15137,  -3196,  16384,  -3196, -15137,   9102,  11585, -13623,  -6270,  16069,      0, -16069,   6270,  13623 },
	{ -11585,  16069,  -6270,  -9102,  16384,  -9102,  -6270,  16069, -11585,  -3196,  15137, -13623,      0,  13623, -15137,   3196 },
	{ -11585,   3196,   6270, -13623,  16384, -13623,   6270,   3196, -11585,  16069, -15137,   9102,      0,  -9102,  15137, -16069 },
	{  11585, -13623,  15137, -16069,  16384, -16069,  15137, -13623,  11585,  -9102,   6270,  -3196,      0,   3196,  -6270,   9102 },
};

/* Synthesis cosine matrix: cos((i + 0.5) * (k + 4) * pi / 8), Q14 */
static const int16_t msbc_syn_cos[16][8] = {
	{  11585, -11585, -11585,  11585,  11585, -11585, -11585,  11585 },
	{   9102, -16069,   3196,  13623, -13623,  -3196,  16069,  -9102 },
	{   6270, -15137,  15137,  -6270,  -6270,  15137, -15137,   6270 },
	{   3196,  -9102,  13623, -16069,  16069, -13623,   9102,  -3196 },
	{      0,      0,      0,      0,      0,      0,      0,      0 },
	{  -3196,   9102, -13623,  16069, -16069,  13623,  -9102,   3196 },
	{  -6270,  15137, -15137,   6270,   6270, -15137,  15137,  -6270 },
	{  -9102,  16069,  -3196, -13623,  13623,   3196, -16069,   9102 },
	{ -11585,  11585,  11585, -11585, -11585,  11585,  11585, -11585 },
	{ -13623,   3196,  16069,   9102,  -9102, -16069,  -3196,  13623 },
	{ -15137,  -6270,   6270,  15137,  15137,   6270,  -6270, -15137 },
	{ -16069, -13623,  -9102,  -3196,   3196,   9102,  13623,  16069 },
	{ -16384, -16384, -16384, -16384, -16384, -16384, -16384, -16384 },
	{ -16069, -13623,  -9102,  -3196,   3196,   9102,  13623,  16069 },
	{ -15137,  -6270,   6270,  15137,  15137,   6270,  -6270, -15137 },
	{ -13623,   3196,  16069,   9102,  -9102, -16069,  -3196,  13623 },
};

static const uint8_t msbc_h2_seq[4] = { 0x08u, 0x38u, 0xc8u, 0xf8u };
static const int8_t  msbc_offset8[8] = { -2, 0, 0, 0, 0, 0, 0, 1 };

static inline uint8_t
msbc_crc8(const uint8_t *hdr12_sf, unsigned nbytes)
{
	uint8_t crc = 0x0fu;
	for (unsigned i = 0; i < nbytes; i++) {
		crc ^= hdr12_sf[i];
		for (unsigned b = 0; b < 8; b++) {
			crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x1du) : (uint8_t)(crc << 1);
		}
	}
	return crc;
}

static void
msbc_calc_bits(const uint8_t sf[8], uint8_t bits[8])
{
	int bitneed[8];
	int max_bn = -32;
	for (unsigned sb = 0; sb < 8; sb++) {
		if (sf[sb] == 0) {
			bitneed[sb] = -5;
		} else {
			int l = (int)sf[sb] - (int)msbc_offset8[sb];
			bitneed[sb] = (l > 0) ? (l >> 1) : l;
		}
		if (bitneed[sb] > max_bn) max_bn = bitneed[sb];
	}
	int bitcount = 0, slicecount = 0, bitslice = max_bn + 1;
	do {
		bitslice--;
		bitcount += slicecount;
		slicecount = 0;
		for (unsigned sb = 0; sb < 8; sb++) {
			if (bitneed[sb] > bitslice + 1 && bitneed[sb] < bitslice + 16) {
				slicecount++;
			} else if (bitneed[sb] == bitslice + 1) {
				slicecount += 2;
			}
		}
	} while (bitcount + slicecount < (int)MSBC_BITPOOL);
	if (bitcount + slicecount == (int)MSBC_BITPOOL) {
		bitcount += slicecount;
		bitslice--;
	}
	for (unsigned sb = 0; sb < 8; sb++) {
		if (bitneed[sb] < bitslice + 2) {
			bits[sb] = 0;
		} else {
			int b = bitneed[sb] - bitslice;
			bits[sb] = (uint8_t)(b > 16 ? 16 : b);
		}
	}
	for (unsigned sb = 0; sb < 8 && bitcount < (int)MSBC_BITPOOL; sb++) {
		if (bits[sb] >= 2 && bits[sb] < 16) {
			bits[sb]++;
			bitcount++;
		} else if (bitneed[sb] == bitslice + 1 && (int)MSBC_BITPOOL > bitcount + 1) {
			bits[sb] = 2;
			bitcount += 2;
		}
	}
	for (unsigned sb = 0; sb < 8 && bitcount < (int)MSBC_BITPOOL; sb++) {
		if (bits[sb] < 16) {
			bits[sb]++;
			bitcount++;
		}
	}
}

static inline void
sweet_msbc_enc_init(struct sweet_msbc_enc *e)
{
	memset(e, 0, sizeof(*e));
}

static inline void
sweet_msbc_dec_init(struct sweet_msbc_dec *d)
{
	memset(d, 0, sizeof(*d));
}

/* Encode 120 signed 16-bit PCM samples into 57-byte mSBC frame */
static void
sweet_msbc_encode_frame(struct sweet_msbc_enc *e, const int16_t pcm[120], uint8_t out[57])
{
	int32_t sb_s[15][8];
	uint32_t max_abs[8] = {0};

	/* 1. 8-subband polyphase analysis filterbank (15 blocks of 8 samples) */
	for (unsigned blk = 0; blk < 15; blk++) {
		memmove(e->x + 8, e->x, 72 * sizeof(int16_t));
		for (unsigned i = 0; i < 8; i++) {
			e->x[7u - i] = pcm[blk * 8u + i];
		}
		int64_t y[16];
		for (unsigned i = 0; i < 16; i++) {
			int64_t acc = 0;
			for (unsigned j = 0; j < 5; j++) {
				acc += (int64_t)msbc_proto8[i + 16u * j] * (int64_t)e->x[i + 16u * j];
			}
			y[i] = acc; /* Q24 */
		}
		for (unsigned sb = 0; sb < 8; sb++) {
			int64_t acc = 0;
			for (unsigned k = 0; k < 16; k++) {
				acc += (y[k] >> 12) * (int64_t)msbc_ana_cos[sb][k];
			}
			/* y>>12 is Q12; * Q14 = Q26; >> 10 -> Q16 (subband sample in Q16) */
			int32_t s = (int32_t)(acc >> 10);
			sb_s[blk][sb] = s;
			uint32_t a = (s < 0) ? (uint32_t)(-(int64_t)s) : (uint32_t)s;
			if (a > max_abs[sb]) max_abs[sb] = a;
		}
	}

	/* 2. Scale factors (sb_s is Q16; sf = smallest 0..15 with 2^(sf+1) > max_abs_real) */
	uint8_t sf[8];
	for (unsigned sb = 0; sb < 8; sb++) {
		uint32_t v = max_abs[sb] >> 16;
		uint8_t s = 0;
		while (s < 15 && ((1u << (s + 1u)) <= v)) {
			s++;
		}
		sf[sb] = s;
	}

	/* 3. Bit allocation */
	uint8_t bits[8];
	msbc_calc_bits(sf, bits);

	/* 4. Header + scale factors + CRC-8 */
	out[0] = MSBC_SYNCWORD;
	out[1] = 0x00u;
	out[2] = 0x00u;
	for (unsigned sb = 0; sb < 4; sb++) {
		out[4u + sb] = (uint8_t)((sf[sb * 2u] << 4) | (sf[sb * 2u + 1u] & 0x0fu));
	}
	uint8_t crc_buf[6];
	crc_buf[0] = out[1];
	crc_buf[1] = out[2];
	memcpy(crc_buf + 2, out + 4, 4);
	out[3] = msbc_crc8(crc_buf, 6);

	/* 5. Quantize & pack MSB-first into out[8..56] */
	memset(out + 8, 0, 49);
	unsigned bitpos = 0;
	for (unsigned blk = 0; blk < 15; blk++) {
		for (unsigned sb = 0; sb < 8; sb++) {
			unsigned b = bits[sb];
			if (b == 0) continue;
			int64_t levels = (1LL << b) - 1LL;
			int64_t scale = 1LL << (sf[sb] + 17u); /* 2^(sf+1) in Q16 */
			int64_t num = ((int64_t)sb_s[blk][sb] + scale) * levels;
			int64_t q = num / (scale << 1);
			if (q < 0) q = 0;
			if (q >= levels) q = levels - 1;
			for (int k = (int)b - 1; k >= 0; k--) {
				if ((q >> k) & 1LL) {
					out[8u + (bitpos >> 3)] |= (uint8_t)(0x80u >> (bitpos & 7u));
				}
				bitpos++;
			}
		}
	}
}

/* Encode 120 PCM samples into a 60-byte H2+mSBC+pad eSCO packet */
static inline void
sweet_msbc_encode_h2(struct sweet_msbc_enc *e, const int16_t pcm[120], uint8_t out[60])
{
	out[0] = 0x01u;
	out[1] = msbc_h2_seq[e->seq & 3u];
	e->seq = (uint8_t)((e->seq + 1u) & 3u);
	sweet_msbc_encode_frame(e, pcm, out + 2);
	out[59] = 0x00u;
}

/* Validate & decode a 57-byte mSBC frame into 120 signed 16-bit PCM samples. Returns true if valid. */
static bool
sweet_msbc_decode_frame(struct sweet_msbc_dec *d, const uint8_t in[57], int16_t pcm[120])
{
	if (in[0] != MSBC_SYNCWORD) {
		return false;
	}
	uint8_t crc_buf[6];
	crc_buf[0] = in[1];
	crc_buf[1] = in[2];
	memcpy(crc_buf + 2, in + 4, 4);
	if (msbc_crc8(crc_buf, 6) != in[3]) {
		return false;
	}

	uint8_t sf[8], bits[8];
	for (unsigned sb = 0; sb < 4; sb++) {
		sf[sb * 2u]      = (uint8_t)(in[4u + sb] >> 4);
		sf[sb * 2u + 1u] = (uint8_t)(in[4u + sb] & 0x0fu);
	}
	msbc_calc_bits(sf, bits);

	/* Dequantize & run 8-subband polyphase synthesis filterbank */
	unsigned bitpos = 0;
	for (unsigned blk = 0; blk < 15; blk++) {
		int32_t sb_s[8];
		for (unsigned sb = 0; sb < 8; sb++) {
			unsigned b = bits[sb];
			if (b == 0) {
				sb_s[sb] = 0;
				continue;
			}
			uint32_t q = 0;
			for (unsigned k = 0; k < b; k++) {
				q = (q << 1) | ((in[8u + (bitpos >> 3)] >> (7u - (bitpos & 7u))) & 1u);
				bitpos++;
			}
			int64_t levels = (1LL << b) - 1LL;
			int64_t scale = 1LL << (sf[sb] + 17u); /* 2^(sf+1) in Q16 */
			sb_s[sb] = (int32_t)((((int64_t)q * 2LL + 1LL) * scale) / levels - scale);
		}

		memmove(d->v + 16, d->v, 144 * sizeof(int32_t));
		for (unsigned k = 0; k < 16; k++) {
			int64_t acc = 0;
			for (unsigned sb = 0; sb < 8; sb++) {
				acc += (int64_t)msbc_syn_cos[k][sb] * (int64_t)sb_s[sb];
			}
			d->v[k] = (int32_t)(acc >> 14); /* Q16 */
		}
		int32_t u[80];
		for (unsigned i = 0; i < 5; i++) {
			for (unsigned j = 0; j < 8; j++) {
				u[16u * i + j]      = d->v[32u * i + j];
				u[16u * i + 8u + j] = d->v[32u * i + 24u + j];
			}
		}
		for (unsigned j = 0; j < 8; j++) {
			int64_t acc = 0;
			for (unsigned i = 0; i < 10; i++) {
				/* D[k] = -8 * C[k] -> factor 8 handled by shift (24+16-3 = 37) and minus sign */
				acc -= (int64_t)msbc_proto8[j + 8u * i] * (int64_t)u[j + 8u * i];
			}
			int64_t s = (acc + (1LL << 36)) >> 37;
			if (s > 32767LL) s = 32767LL;
			if (s < -32768LL) s = -32768LL;
			pcm[blk * 8u + j] = (int16_t)s;
		}
	}
	return true;
}

#endif /* _SWEET_MSBC_H_ */
