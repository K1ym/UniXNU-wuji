/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure-integer Protocol Buffers v2 wire encoder/decoder and zero-FP IEEE-754
 * float32 <-> Q16.16 fixed-point helpers (-mgeneral-regs-only, ASan+UBSan tested).
 */
#include "wuji_sensors_pb.h"

static void
enc_byte(struct wuji_pb_enc *e, uint8_t b)
{
	if (e->pos < e->cap) {
		e->buf[e->pos++] = b;
	} else {
		e->overflow = true;
	}
}

static void
enc_raw_varint(struct wuji_pb_enc *e, uint64_t v)
{
	do {
		uint8_t b = (uint8_t)(v & 0x7FULL);
		v >>= 7;
		if (v != 0ULL) b |= 0x80U;
		enc_byte(e, b);
	} while (v != 0ULL);
}

static void
enc_tag(struct wuji_pb_enc *e, uint32_t field, uint32_t wt)
{
	enc_raw_varint(e, ((uint64_t)field << 3) | (uint64_t)(wt & 7U));
}

void
wuji_pb_enc_init(struct wuji_pb_enc *e, uint8_t *buf, size_t cap)
{
	e->buf      = buf;
	e->cap      = cap;
	e->pos      = 0U;
	e->overflow = false;
}

void
wuji_pb_enc_varint(struct wuji_pb_enc *e, uint32_t field, uint64_t val)
{
	enc_tag(e, field, WUJI_PB_WT_VARINT);
	enc_raw_varint(e, val);
}

void
wuji_pb_enc_fixed32(struct wuji_pb_enc *e, uint32_t field, uint32_t val)
{
	enc_tag(e, field, WUJI_PB_WT_FIXED32);
	enc_byte(e, (uint8_t)(val & 0xFFU));
	enc_byte(e, (uint8_t)((val >> 8) & 0xFFU));
	enc_byte(e, (uint8_t)((val >> 16) & 0xFFU));
	enc_byte(e, (uint8_t)((val >> 24) & 0xFFU));
}

void
wuji_pb_enc_fixed64(struct wuji_pb_enc *e, uint32_t field, uint64_t val)
{
	enc_tag(e, field, WUJI_PB_WT_FIXED64);
	for (unsigned i = 0U; i < 8U; ++i) {
		enc_byte(e, (uint8_t)((val >> (8U * i)) & 0xFFULL));
	}
}

void
wuji_pb_enc_bytes(struct wuji_pb_enc *e, uint32_t field, const void *data, size_t len)
{
	enc_tag(e, field, WUJI_PB_WT_BYTES);
	enc_raw_varint(e, (uint64_t)len);
	const uint8_t *p = (const uint8_t *)data;
	for (size_t i = 0U; i < len; ++i) {
		enc_byte(e, p[i]);
	}
}

void
wuji_pb_enc_string(struct wuji_pb_enc *e, uint32_t field, const char *str)
{
	size_t n = 0U;
	while (str && str[n] != '\0') ++n;
	wuji_pb_enc_bytes(e, field, str, n);
}

void
wuji_pb_dec_init(struct wuji_pb_dec *d, const uint8_t *buf, size_t len)
{
	d->buf   = buf;
	d->len   = len;
	d->pos   = 0U;
	d->error = false;
}

static bool
dec_raw_varint(struct wuji_pb_dec *d, uint64_t *out)
{
	uint64_t val = 0ULL;
	unsigned shift = 0U;
	for (unsigned i = 0U; i < 10U; ++i) {
		if (d->pos >= d->len) {
			d->error = true;
			return false;
		}
		const uint8_t b = d->buf[d->pos++];
		if (shift < 64U) {
			val |= (uint64_t)(b & 0x7FU) << shift;
		}
		if ((b & 0x80U) == 0U) {
			*out = val;
			return true;
		}
		shift += 7U;
	}
	d->error = true;
	return false;
}

bool
wuji_pb_dec_next(struct wuji_pb_dec *d, struct wuji_pb_field *out)
{
	if (!d || !out || d->error || d->pos >= d->len) {
		return false;
	}
	uint64_t tag = 0ULL;
	if (!dec_raw_varint(d, &tag)) return false;

	const uint32_t field = (uint32_t)(tag >> 3);
	const uint32_t wt    = (uint32_t)(tag & 7ULL);
	if (field == 0U) {
		d->error = true;
		return false;
	}

	out->field_num  = field;
	out->wire_type  = wt;
	out->varint_val = 0ULL;
	out->bytes      = NULL;
	out->bytes_len  = 0U;

	switch (wt) {
	case WUJI_PB_WT_VARINT:
		return dec_raw_varint(d, &out->varint_val);
	case WUJI_PB_WT_FIXED64: {
		if (d->len - d->pos < 8U) {
			d->error = true;
			return false;
		}
		uint64_t v = 0ULL;
		for (unsigned i = 0U; i < 8U; ++i) {
			v |= (uint64_t)d->buf[d->pos++] << (8U * i);
		}
		out->varint_val = v;
		return true;
	}
	case WUJI_PB_WT_BYTES: {
		uint64_t blen = 0ULL;
		if (!dec_raw_varint(d, &blen)) return false;
		if (blen > (uint64_t)(d->len - d->pos)) {
			d->error = true;
			return false;
		}
		out->bytes     = d->buf + d->pos;
		out->bytes_len = (size_t)blen;
		d->pos += (size_t)blen;
		return true;
	}
	case WUJI_PB_WT_FIXED32: {
		if (d->len - d->pos < 4U) {
			d->error = true;
			return false;
		}
		uint32_t v = 0U;
		for (unsigned i = 0U; i < 4U; ++i) {
			v |= (uint32_t)d->buf[d->pos++] << (8U * i);
		}
		out->varint_val = (uint64_t)v;
		return true;
	}
	default:
		d->error = true;
		return false;
	}
}

int32_t
wuji_sns_f32_to_iofixed(uint32_t f32_bits, int64_t scale, unsigned shift)
{
	const uint32_t sign = (f32_bits >> 31) & 1U;
	const uint32_t exp  = (f32_bits >> 23) & 0xFFU;
	const uint32_t frac = f32_bits & 0x7FFFFFU;

	if (exp == 0U || exp == 0xFFU || scale == 0) {
		return 0; /* Zero, tiny subnormal, NaN, or Inf -> safe 0 */
	}

	bool neg = (sign != 0U);
	uint64_t abs_scale;
	if (scale < 0) {
		neg = !neg;
		abs_scale = (uint64_t)(-(scale + 1)) + 1ULL;
	} else {
		abs_scale = (uint64_t)scale;
	}

	/* Value = mant * 2^(exp - 150); Q16.16 result = mant * abs_scale * 2^(exp - 134 - shift).
	 * mant < 2^24 and typical abs_scale < 2^31 -> product fits cleanly in uint64_t (< 2^56). */
	const uint64_t mant = (1ULL << 23) | (uint64_t)frac;
	uint64_t prod = mant * abs_scale;
	const int net_exp = (int)exp - 134 - (int)shift;

	uint64_t mag = 0ULL;
	if (net_exp >= 0) {
		if (net_exp >= 32 || prod >= (0x80000000ULL >> net_exp)) {
			mag = 0x7FFFFFFFULL;
		} else {
			mag = prod << (unsigned)net_exp;
		}
	} else {
		const unsigned rshift = (unsigned)(-net_exp);
		if (rshift >= 64U) {
			mag = 0ULL;
		} else {
			const uint64_t half = 1ULL << (rshift - 1U);
			mag = (prod + half) >> rshift;
		}
	}

	if (mag > 0x7FFFFFFFULL) mag = 0x7FFFFFFFULL;
	return neg ? -(int32_t)mag : (int32_t)mag;
}

uint32_t
wuji_sns_u32_to_f32_bits(uint32_t val)
{
	if (val == 0U) return 0U;
	unsigned msb = 31U;
	while (msb > 0U && ((val >> msb) & 1U) == 0U) {
		--msb;
	}
	const uint32_t exp = 127U + msb;
	uint32_t mant = 0U;
	if (msb <= 23U) {
		mant = (val << (23U - msb)) & 0x7FFFFFU;
	} else {
		const unsigned drop = msb - 23U;
		mant = ((val + (1U << (drop - 1U))) >> drop) & 0x7FFFFFU;
	}
	return (exp << 23) | mant;
}
