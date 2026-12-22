/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) QMI SNS (SVC 400) Codec,
 * ST LSM6DSV Pure-Integer Axis Transform, and Orientation Hysteresis Filter
 * (-mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested).
 */
#include "wuji_sensors_ssc.h"
#include "wuji_qcom_qrtr.h"
#include "wuji_sensors_pb.h"

static void
put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static uint16_t
le16_u(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32_u(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
le64_u(const uint8_t *p)
{
	return (uint64_t)le32_u(p) | ((uint64_t)le32_u(p + 4U) << 32);
}

static uint32_t
wrap_qmi_client_req(uint16_t txn, struct wuji_ssc_suid suid,
                    uint32_t msg_id, uint32_t delivery_type,
                    const uint8_t *inner_pb, size_t inner_len,
                    uint8_t *out, uint32_t cap)
{
	if (!out || cap < QCOM_QMI_HEADER + 3U + 2U + 64U) return 0U;

	/* 1. Encode sns_std_suid: 1:fixed64 suid_low, 2:fixed64 suid_high */
	uint8_t suid_buf[24];
	struct wuji_pb_enc es;
	wuji_pb_enc_init(&es, suid_buf, sizeof(suid_buf));
	wuji_pb_enc_fixed64(&es, 1U, suid.lo);
	wuji_pb_enc_fixed64(&es, 2U, suid.hi);
	if (es.overflow) return 0U;

	/* 2. Encode suspend_config: 1:enum client_proc_type=APSS(1), 2:enum delivery_type */
	uint8_t susp_buf[16];
	struct wuji_pb_enc ep;
	wuji_pb_enc_init(&ep, susp_buf, sizeof(susp_buf));
	wuji_pb_enc_varint(&ep, 1U, WUJI_SSC_PROC_APSS);
	wuji_pb_enc_varint(&ep, 2U, delivery_type);
	if (ep.overflow) return 0U;

	/* 3. Encode sns_std_request: 2:bytes payload (only when inner_len > 0) */
	uint8_t stdreq_buf[160];
	struct wuji_pb_enc er;
	wuji_pb_enc_init(&er, stdreq_buf, sizeof(stdreq_buf));
	if (inner_pb && inner_len > 0U) {
		wuji_pb_enc_bytes(&er, 2U, inner_pb, inner_len);
	}
	if (er.overflow) return 0U;

	/* 4. Encode sns_client_request_msg into TLV 0x01 after QMI IDL 2-byte array length prefix
	 *    (sns_client_req_msg_v01: opaque payload<SNS_CLIENT_REQ_LEN_MAX_V01>, SZ_IS_16). */
	uint8_t *tlv_val = out + QCOM_QMI_HEADER + 3U + 2U;
	const uint32_t tlv_cap = cap - (QCOM_QMI_HEADER + 3U + 2U);
	struct wuji_pb_enc em;
	wuji_pb_enc_init(&em, tlv_val, tlv_cap);
	wuji_pb_enc_bytes(&em, 1U, suid_buf, es.pos);     /* field 1: sns_std_suid */
	wuji_pb_enc_fixed32(&em, 2U, msg_id);             /* field 2: fixed32 msg_id (VERIFIED!) */
	wuji_pb_enc_bytes(&em, 3U, susp_buf, ep.pos);     /* field 3: susp_config */
	wuji_pb_enc_bytes(&em, 4U, stdreq_buf, er.pos);   /* field 4: sns_std_request */
	if (em.overflow || em.pos > 0xFFECU) return 0U;

	/* 5. Write QMI header (7B) + TLV 0x01 header (3B) + QMI array count (2B LE) */
	const uint16_t pb_len  = (uint16_t)em.pos;
	const uint16_t tlv_len = (uint16_t)(2U + pb_len);
	const uint16_t qmi_len = (uint16_t)(3U + tlv_len);
	out[0] = QCOM_QMI_REQUEST;
	put16(out + 1U, txn);
	put16(out + 3U, WUJI_QMI_SNS_REQ_MSG_ID);
	put16(out + 5U, qmi_len);
	out[7] = WUJI_QMI_SNS_TLV_REQ_PAYLOAD;
	put16(out + 8U, tlv_len);
	put16(out + 10U, pb_len);
	return (uint32_t)(QCOM_QMI_HEADER + qmi_len);
}

uint32_t
wuji_ssc_build_suid_req(uint16_t txn, const char *data_type,
                        bool register_updates, bool default_only,
                        uint8_t *out, uint32_t cap)
{
	if (!data_type || !data_type[0]) return 0U;
	uint8_t inner[96];
	struct wuji_pb_enc e;
	wuji_pb_enc_init(&e, inner, sizeof(inner));
	wuji_pb_enc_string(&e, 1U, data_type);
	wuji_pb_enc_varint(&e, 2U, register_updates ? 1ULL : 0ULL);
	wuji_pb_enc_varint(&e, 3U, default_only ? 1ULL : 0ULL);
	if (e.overflow) return 0U;

	const struct wuji_ssc_suid lookup = { WUJI_SSC_SUID_LOOKUP_LO, WUJI_SSC_SUID_LOOKUP_HI };
	return wrap_qmi_client_req(txn, lookup, WUJI_SSC_MSG_SUID_REQ,
	                           WUJI_SSC_DELIVERY_WAKEUP, inner, e.pos, out, cap);
}

uint32_t
wuji_ssc_build_sensor_config(uint16_t txn, struct wuji_ssc_suid suid,
                             uint32_t sample_rate_hz, uint32_t delivery_type,
                             uint8_t *out, uint32_t cap)
{
	if (!wuji_ssc_suid_valid(suid) || sample_rate_hz == 0U) return 0U;
	uint8_t inner[16];
	struct wuji_pb_enc e;
	wuji_pb_enc_init(&e, inner, sizeof(inner));
	wuji_pb_enc_fixed32(&e, 1U, wuji_sns_u32_to_f32_bits(sample_rate_hz));
	if (e.overflow) return 0U;

	return wrap_qmi_client_req(txn, suid, WUJI_SSC_MSG_STD_CONFIG,
	                           delivery_type, inner, e.pos, out, cap);
}

uint32_t
wuji_ssc_build_disable_req(uint16_t txn, struct wuji_ssc_suid suid,
                           uint8_t *out, uint32_t cap)
{
	if (!wuji_ssc_suid_valid(suid)) return 0U;
	return wrap_qmi_client_req(txn, suid, WUJI_SSC_MSG_DISABLE_REQ,
	                           WUJI_SSC_DELIVERY_NO_WAKEUP, NULL, 0U, out, cap);
}

static bool
parse_suid_msg(const uint8_t *buf, size_t len, struct wuji_ssc_suid *out)
{
	out->lo = 0ULL;
	out->hi = 0ULL;
	struct wuji_pb_dec d;
	wuji_pb_dec_init(&d, buf, len);
	struct wuji_pb_field f;
	bool got_lo = false, got_hi = false;
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 1U && f.wire_type == WUJI_PB_WT_FIXED64) {
			out->lo = f.varint_val;
			got_lo = true;
		} else if (f.field_num == 2U && f.wire_type == WUJI_PB_WT_FIXED64) {
			out->hi = f.varint_val;
			got_hi = true;
		}
	}
	return !d.error && got_lo && got_hi;
}

static void
dispatch_suid_event(const uint8_t *buf, size_t len, const struct wuji_ssc_ind_cbs *cbs, void *ctx)
{
	if (!cbs || !cbs->on_suid) return;
	char dtype[48];
	dtype[0] = '\0';

	/* First pass: locate data_type string (field 1) */
	struct wuji_pb_dec d;
	wuji_pb_dec_init(&d, buf, len);
	struct wuji_pb_field f;
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 1U && f.wire_type == WUJI_PB_WT_BYTES) {
			size_t n = (f.bytes_len < sizeof(dtype) - 1U) ? f.bytes_len : (sizeof(dtype) - 1U);
			for (size_t i = 0U; i < n; ++i) dtype[i] = (char)f.bytes[i];
			dtype[n] = '\0';
			break;
		}
	}
	if (dtype[0] == '\0') return;

	/* Second pass: emit each SUID (field 2, repeated sns_std_suid) */
	wuji_pb_dec_init(&d, buf, len);
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 2U && f.wire_type == WUJI_PB_WT_BYTES) {
			struct wuji_ssc_suid s;
			if (parse_suid_msg(f.bytes, f.bytes_len, &s)) {
				cbs->on_suid(ctx, dtype, s);
			}
		}
	}
}

static void
dispatch_sensor_event(struct wuji_ssc_suid suid, uint64_t ts,
                      const uint8_t *buf, size_t len,
                      const struct wuji_ssc_ind_cbs *cbs, void *ctx)
{
	if (!cbs || !cbs->on_sample) return;
	uint32_t data[3] = { 0U, 0U, 0U };
	uint32_t count = 0U;
	uint32_t status = 0U;

	struct wuji_pb_dec d;
	wuji_pb_dec_init(&d, buf, len);
	struct wuji_pb_field f;
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 1U && f.wire_type == WUJI_PB_WT_FIXED32) {
			/* Unpacked repeated float (verified standard format in libsnsapi.so) */
			if (count < 3U) data[count++] = (uint32_t)f.varint_val;
		} else if (f.field_num == 1U && f.wire_type == WUJI_PB_WT_BYTES) {
			/* Packed repeated float fallback (accepts both encodings cleanly) */
			for (size_t off = 0U; off + 4U <= f.bytes_len && count < 3U; off += 4U) {
				data[count++] = le32_u(f.bytes + off);
			}
		} else if (f.field_num == 2U && f.wire_type == WUJI_PB_WT_VARINT) {
			status = (uint32_t)f.varint_val;
		}
	}
	if (!d.error && count > 0U) {
		cbs->on_sample(ctx, suid, ts, data, count, status);
	}
}

int
wuji_ssc_parse_qmi_resp(const uint8_t *qmi_pkt, uint32_t qmi_len,
                        struct wuji_ssc_qmi_resp *out)
{
	if (!qmi_pkt || !out || qmi_len < QCOM_QMI_HEADER) return -1;
	QcomQmiMessage m;
	if (qcom_qmi_parse(qmi_pkt, qmi_len, &m) != 0) return -2;
	if (m.type != QCOM_QMI_RESPONSE) return 0;

	out->txn           = m.transaction;
	out->msg_id        = m.message;
	out->qmi_result    = 0U;
	out->qmi_error     = 0U;
	out->has_client_id = false;
	out->client_id     = 0ULL;
	out->has_sns_err   = false;
	out->sns_err       = 0U;

	uint32_t res_len = 0U;
	const uint8_t *res = qcom_qmi_tlv(&m, WUJI_QMI_SNS_TLV_RESP_RESULT, &res_len);
	if (!res || res_len < 4U) return -3;
	out->qmi_result = le16_u(res);
	out->qmi_error  = le16_u(res + 2U);

	uint32_t cid_len = 0U;
	const uint8_t *cid = qcom_qmi_tlv(&m, WUJI_QMI_SNS_TLV_RESP_CLIENT_ID, &cid_len);
	if (cid && cid_len == 8U) {
		out->has_client_id = true;
		out->client_id     = le64_u(cid);
	}

	uint32_t serr_len = 0U;
	const uint8_t *serr = qcom_qmi_tlv(&m, WUJI_QMI_SNS_TLV_RESP_SNS_ERR, &serr_len);
	if (serr && serr_len == 4U) {
		out->has_sns_err = true;
		out->sns_err     = le32_u(serr);
	}
	return 1;
}

int
wuji_ssc_parse_qmi_ind(const uint8_t *qmi_pkt, uint32_t qmi_len,
                       const struct wuji_ssc_ind_cbs *cbs, void *ctx)
{
	if (!qmi_pkt || qmi_len < QCOM_QMI_HEADER) return -1;
	QcomQmiMessage m;
	if (qcom_qmi_parse(qmi_pkt, qmi_len, &m) != 0) return -2;
	if (m.type != QCOM_QMI_INDICATION ||
	    (m.message != WUJI_QMI_SNS_IND_MSG_ID && m.message != WUJI_QMI_SNS_JUMBO_IND_MSG_ID)) {
		return 0; /* Valid non-indication (e.g. QMI 0x20 response) */
	}

	/* sns_client_report_ind_msg_v01 (0x0021) & jumbo (0x0022):
	 *   TLV 0x01: u64 client_id
	 *   TLV 0x02: u16 payload_len (SZ_IS_16) + sns_client_event_msg protobuf bytes */
	uint32_t raw_len = 0U;
	const uint8_t *raw = qcom_qmi_tlv(&m, WUJI_QMI_SNS_TLV_IND_PAYLOAD, &raw_len);
	if (!raw || raw_len < 2U) return -3;
	const uint32_t pb_len = (uint32_t)le16_u(raw);
	if (pb_len == 0U || pb_len > raw_len - 2U) return -3;
	const uint8_t *pb = raw + 2U;

	struct wuji_ssc_suid src_suid = { 0ULL, 0ULL };
	struct wuji_pb_dec d;
	wuji_pb_dec_init(&d, pb, pb_len);
	struct wuji_pb_field f;
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 1U && f.wire_type == WUJI_PB_WT_BYTES) {
			(void)parse_suid_msg(f.bytes, f.bytes_len, &src_suid);
			break;
		}
	}

	int handled = 0;
	wuji_pb_dec_init(&d, pb, pb_len);
	while (wuji_pb_dec_next(&d, &f)) {
		if (f.field_num == 2U && f.wire_type == WUJI_PB_WT_BYTES) {
			uint32_t msg_id = 0U;
			uint64_t ts = 0ULL;
			const uint8_t *payload = NULL;
			size_t payload_len = 0U;

			struct wuji_pb_dec ed;
			wuji_pb_dec_init(&ed, f.bytes, f.bytes_len);
			struct wuji_pb_field ef;
			while (wuji_pb_dec_next(&ed, &ef)) {
				if (ef.field_num == 1U &&
				    (ef.wire_type == WUJI_PB_WT_FIXED32 || ef.wire_type == WUJI_PB_WT_VARINT)) {
					msg_id = (uint32_t)ef.varint_val;
				} else if (ef.field_num == 2U &&
				           (ef.wire_type == WUJI_PB_WT_FIXED64 || ef.wire_type == WUJI_PB_WT_VARINT)) {
					ts = ef.varint_val;
				} else if (ef.field_num == 3U && ef.wire_type == WUJI_PB_WT_BYTES) {
					payload     = ef.bytes;
					payload_len = ef.bytes_len;
				}
			}
			if (ed.error || !payload) continue;

			if (msg_id == WUJI_SSC_MSG_SUID_EVENT) {
				dispatch_suid_event(payload, payload_len, cbs, ctx);
				handled++;
			} else if (msg_id == WUJI_SSC_MSG_SENSOR_EVENT) {
				dispatch_sensor_event(src_suid, ts, payload, payload_len, cbs, ctx);
				handled++;
			}
		}
	}
	return d.error ? -4 : handled;
}

static void
apply_axis_mask(int32_t *x, int32_t *y, int32_t *z, uint32_t mask)
{
	if (mask & WUJI_SNS_AXIS_SWAP_XY) {
		int32_t tmp = *x;
		*x = *y;
		*y = tmp;
	}
	if (mask & WUJI_SNS_AXIS_FLIP_X) *x = -(*x);
	if (mask & WUJI_SNS_AXIS_FLIP_Y) *y = -(*y);
	if (mask & WUJI_SNS_AXIS_FLIP_Z) *z = -(*z);
}

void
wuji_sns_transform_accel_fixed16(const uint32_t raw_f32[3], uint32_t axis_mask,
                                 int32_t *fx, int32_t *fy, int32_t *fz)
{
	/* ADSP SSC applies LSM6DSV .orient + factory bias internally -> arrives in Android body frame:
	 *   Upright Portrait = (0, +9.80665, 0) m/s^2 -> Apple iPadOS = (0, -65536, 0) Q16.16 G. */
	int32_t x = -wuji_sns_f32_to_iofixed(raw_f32[0], WUJI_SNS_ACCEL_SCALE, WUJI_SNS_ACCEL_SHIFT);
	int32_t y = -wuji_sns_f32_to_iofixed(raw_f32[1], WUJI_SNS_ACCEL_SCALE, WUJI_SNS_ACCEL_SHIFT);
	int32_t z = -wuji_sns_f32_to_iofixed(raw_f32[2], WUJI_SNS_ACCEL_SCALE, WUJI_SNS_ACCEL_SHIFT);
	apply_axis_mask(&x, &y, &z, axis_mask);
	if (fx) *fx = x;
	if (fy) *fy = y;
	if (fz) *fz = z;
}

void
wuji_sns_transform_gyro_fixed16(const uint32_t raw_f32[3], uint32_t axis_mask,
                                int32_t *gx, int32_t *gy, int32_t *gz)
{
	/* Android right-hand rad/s matches Apple right-hand deg/s (no default sign flip). */
	int32_t x = wuji_sns_f32_to_iofixed(raw_f32[0], WUJI_SNS_GYRO_SCALE, WUJI_SNS_GYRO_SHIFT);
	int32_t y = wuji_sns_f32_to_iofixed(raw_f32[1], WUJI_SNS_GYRO_SCALE, WUJI_SNS_GYRO_SHIFT);
	int32_t z = wuji_sns_f32_to_iofixed(raw_f32[2], WUJI_SNS_GYRO_SCALE, WUJI_SNS_GYRO_SHIFT);
	apply_axis_mask(&x, &y, &z, axis_mask);
	if (axis_mask & WUJI_SNS_AXIS_GYRO_NEG) {
		x = -x; y = -y; z = -z;
	}
	if (gx) *gx = x;
	if (gy) *gy = y;
	if (gz) *gz = z;
}

static int32_t
abs32(int32_t v)
{
	return (v < 0) ? (v == INT32_MIN ? INT32_MAX : -v) : v;
}

void
wuji_sns_orient_init(struct wuji_sns_orient_filter *f, int32_t init_orient, uint32_t confirm_needed)
{
	if (!f) return;
	if (init_orient < 0 || init_orient > 3) init_orient = 0;
	f->stable_orient  = init_orient;
	f->pending_orient = init_orient;
	f->pending_count  = 0U;
	f->confirm_needed = (confirm_needed > 0U) ? confirm_needed : 6U;
}

int32_t
wuji_sns_orient_update(struct wuji_sns_orient_filter *f,
                       int32_t fx, int32_t fy, int32_t fz,
                       bool *changed_out)
{
	if (changed_out) *changed_out = false;
	if (!f) return 0;

	/* Thresholds in Q16.16 G (1.0 G = 65536):
	 *   - Flat rejection:  |fz| > 0.78 G (51118)
	 *   - Min planar tilt: max(|fx|, |fy|) >= 0.58 G (38011)
	 *   - Hysteresis gap:  dominant >= secondary + 0.22 G (14418) */
	const int32_t kFlatZ       = 51118;
	const int32_t kMinPlanar   = 38011;
	const int32_t kHystMargin  = 14418;

	const int32_t ax = abs32(fx);
	const int32_t ay = abs32(fy);
	const int32_t az = abs32(fz);

	if (az > kFlatZ) {
		f->pending_count = 0U;
		return f->stable_orient;
	}

	int32_t candidate = -1;
	if (ay >= ax + kHystMargin && ay >= kMinPlanar) {
		/* Apple iPadOS: (0, -1G, 0) = Portrait (0); (0, +1G, 0) = Upside-Down (2) */
		candidate = (fy < 0) ? 0 : 2;
	} else if (ax >= ay + kHystMargin && ax >= kMinPlanar) {
		/* Apple iPadOS: (-1G, 0, 0) = Landscape Left (1); (+1G, 0, 0) = Landscape Right (3) */
		candidate = (fx < 0) ? 1 : 3;
	}

	if (candidate < 0 || candidate == f->stable_orient) {
		f->pending_orient = f->stable_orient;
		f->pending_count  = 0U;
		return f->stable_orient;
	}

	if (candidate == f->pending_orient) {
		f->pending_count++;
	} else {
		f->pending_orient = candidate;
		f->pending_count  = 1U;
	}

	if (f->pending_count >= f->confirm_needed) {
		f->stable_orient = candidate;
		f->pending_count = 0U;
		if (changed_out) *changed_out = true;
	}
	return f->stable_orient;
}
