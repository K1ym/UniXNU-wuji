/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure-integer Protocol Buffers v2 wire encoder/decoder and zero-FP IEEE-754
 * float32 <-> Q16.16 fixed-point helpers for Wuji SM8850 QMI SNS (SVC 400).
 *
 * Pure freestanding C11, -mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested.
 */
#ifndef WUJI_SENSORS_PB_H
#define WUJI_SENSORS_PB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum wuji_pb_wire_type {
	WUJI_PB_WT_VARINT  = 0U,
	WUJI_PB_WT_FIXED64 = 1U,
	WUJI_PB_WT_BYTES   = 2U,
	WUJI_PB_WT_FIXED32 = 5U,
};

struct wuji_pb_enc {
	uint8_t *buf;
	size_t   cap;
	size_t   pos;
	bool     overflow;
};

struct wuji_pb_dec {
	const uint8_t *buf;
	size_t         len;
	size_t         pos;
	bool           error;
};

struct wuji_pb_field {
	uint32_t       field_num;
	uint32_t       wire_type;
	uint64_t       varint_val; /* WT_VARINT or WT_FIXED64 or WT_FIXED32 */
	const uint8_t *bytes;      /* WT_BYTES */
	size_t         bytes_len;  /* WT_BYTES */
};

void wuji_pb_enc_init(struct wuji_pb_enc *e, uint8_t *buf, size_t cap);
void wuji_pb_enc_varint(struct wuji_pb_enc *e, uint32_t field, uint64_t val);
void wuji_pb_enc_fixed32(struct wuji_pb_enc *e, uint32_t field, uint32_t val);
void wuji_pb_enc_fixed64(struct wuji_pb_enc *e, uint32_t field, uint64_t val);
void wuji_pb_enc_bytes(struct wuji_pb_enc *e, uint32_t field, const void *data, size_t len);
void wuji_pb_enc_string(struct wuji_pb_enc *e, uint32_t field, const char *str);

void wuji_pb_dec_init(struct wuji_pb_dec *d, const uint8_t *buf, size_t len);
bool wuji_pb_dec_next(struct wuji_pb_dec *d, struct wuji_pb_field *out);

/* Pure-integer IEEE-754 float32 -> Q16.16 IOFixed converter (zero FP/SIMD!).
 * Computes round(float32(f32_bits) * (scale / 2^shift) * 65536), clamping to INT32.
 * NaN / Inf / subnormal return 0 safely. */
int32_t  wuji_sns_f32_to_iofixed(uint32_t f32_bits, int64_t scale, unsigned shift);

/* Pure-integer positive uint32 -> IEEE-754 float32 bit pattern (e.g. 25 -> 0x41C80000). */
uint32_t wuji_sns_u32_to_f32_bits(uint32_t val);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_SENSORS_PB_H */
