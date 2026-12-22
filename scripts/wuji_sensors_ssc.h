/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) QMI SNS (SVC 400) Codec,
 * ST LSM6DSV Pure-Integer Axis Transform, and Orientation Hysteresis Filter.
 *
 * Every protobuf field number and wire type was binary-verified against stock
 * Wuji vendor_a/lib64/libsnsapi.so (_InternalSerialize):
 *   - sns_std_suid:          1:fixed64 suid_low, 2:fixed64 suid_high
 *   - sns_client_request_msg:1:msg suid, 2:fixed32 msg_id, 3:msg susp_config, 4:msg request
 *   - suspend_config:        1:enum client_proc_type (APSS=1), 2:enum delivery_type (WAKEUP=0, NO_WAKEUP=1)
 *   - sns_std_request:       2:bytes payload
 *   - sns_suid_req (512):    1:string data_type, 2:bool register_updates, 3:bool default_only
 *   - sns_suid_event (768):  1:string data_type, 2:repeated msg sns_std_suid
 *   - sns_client_event_msg:  1:msg suid, 2:repeated msg events
 *   - sns_client_event:      1:fixed32 msg_id, 2:fixed64 timestamp, 3:bytes payload
 *   - sns_std_sensor_config (513): 1:float(fixed32) sample_rate
 *   - sns_std_sensor_event (1025): 1:repeated float(fixed32) data, 2:enum status
 *
 * Pure freestanding C11, -mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested.
 */
#ifndef WUJI_SENSORS_SSC_H
#define WUJI_SENSORS_SSC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* QMI SNS Client Service (QRTR SVC 400 = 0x190, sns_client_api_v01 / libqmi SSC) */
#define WUJI_SNS_CLIENT_SVC_ID          400U /* 0x190 */
#define WUJI_QMI_SNS_REQ_MSG_ID         0x0020U
#define WUJI_QMI_SNS_IND_MSG_ID         0x0021U /* Report Small */
#define WUJI_QMI_SNS_JUMBO_IND_MSG_ID   0x0022U /* Report Large / Jumbo */
#define WUJI_QMI_SNS_TLV_PAYLOAD        0x01U   /* Request TLV 0x01: u16 len + payload */
#define WUJI_QMI_SNS_TLV_REQ_PAYLOAD    0x01U
#define WUJI_QMI_SNS_TLV_RESP_RESULT    0x02U   /* Response TLV 0x02: u16 result, u16 error */
#define WUJI_QMI_SNS_TLV_RESP_CLIENT_ID 0x10U   /* Optional response TLV 0x10: u64 client_id */
#define WUJI_QMI_SNS_TLV_RESP_SNS_ERR   0x11U   /* Optional response TLV 0x11: u32 sns_std_error */
#define WUJI_QMI_SNS_TLV_IND_CLIENT_ID  0x01U   /* Indication TLV 0x01: u64 client_id */
#define WUJI_QMI_SNS_TLV_IND_PAYLOAD    0x02U   /* Indication TLV 0x02: u16 len + payload */

/* Well-known SUID lookup sensor address */
#define WUJI_SSC_SUID_LOOKUP_LO      0xABABABABABABABABULL
#define WUJI_SSC_SUID_LOOKUP_HI      0xABABABABABABABABULL

/* SSC protobuf message IDs */
#define WUJI_SSC_MSG_DISABLE_REQ     10U
#define WUJI_SSC_MSG_SUID_REQ        512U
#define WUJI_SSC_MSG_STD_CONFIG      513U
#define WUJI_SSC_MSG_SUID_EVENT      768U
#define WUJI_SSC_MSG_SENSOR_EVENT    1025U

/* Verified enum values from stock libsnsapi.so */
#define WUJI_SSC_PROC_APSS           1U
#define WUJI_SSC_DELIVERY_WAKEUP     0U
#define WUJI_SSC_DELIVERY_NO_WAKEUP  1U

/* Pure-integer fixed-point scaling constants (zero FP/SIMD):
 *   Accel: (1 / 9.80665) * 2^30 = 109491193 -> Q16.16 G (1.0 G = 65536)
 *   Gyro:  (180 / pi)    * 2^24 = 961263687 -> Q16.16 deg/s */
#define WUJI_SNS_ACCEL_SCALE         109491193LL
#define WUJI_SNS_ACCEL_SHIFT         30U
#define WUJI_SNS_GYRO_SCALE          961263687LL
#define WUJI_SNS_GYRO_SHIFT          24U

/* Field-calibration axis escape hatch (boot-arg wuji-sns-axis / console 'sns axis <hex>') */
#define WUJI_SNS_AXIS_FLIP_X         (1U << 0)
#define WUJI_SNS_AXIS_FLIP_Y         (1U << 1)
#define WUJI_SNS_AXIS_FLIP_Z         (1U << 2)
#define WUJI_SNS_AXIS_SWAP_XY        (1U << 3)
#define WUJI_SNS_AXIS_GYRO_NEG       (1U << 4)
#define WUJI_SNS_AXIS_MASK_ALL       0x1FU

struct wuji_ssc_suid {
	uint64_t lo;
	uint64_t hi;
};

static inline bool
wuji_ssc_suid_valid(struct wuji_ssc_suid s)
{
	return s.lo != 0ULL || s.hi != 0ULL;
}

static inline bool
wuji_ssc_suid_eq(struct wuji_ssc_suid a, struct wuji_ssc_suid b)
{
	return a.lo == b.lo && a.hi == b.hi;
}

/* Build complete QMI 0x20 request packets (7-byte QMI header + TLV 0x01 + u16 array len + protobuf).
 * Returns byte length written, or 0 on overflow / invalid args. */
uint32_t wuji_ssc_build_suid_req(uint16_t txn, const char *data_type,
                                 bool register_updates, bool default_only,
                                 uint8_t *out, uint32_t cap);

uint32_t wuji_ssc_build_sensor_config(uint16_t txn, struct wuji_ssc_suid suid,
                                      uint32_t sample_rate_hz, uint32_t delivery_type,
                                      uint8_t *out, uint32_t cap);

uint32_t wuji_ssc_build_disable_req(uint16_t txn, struct wuji_ssc_suid suid,
                                    uint8_t *out, uint32_t cap);

/* Indication parser callbacks */
struct wuji_ssc_ind_cbs {
	void (*on_suid)(void *ctx, const char *data_type, struct wuji_ssc_suid suid);
	void (*on_sample)(void *ctx, struct wuji_ssc_suid suid, uint64_t timestamp,
	                  const uint32_t data_f32[3], uint32_t count, uint32_t status);
};

/* Parsed QMI SNS response (msg 0x0020). */
struct wuji_ssc_qmi_resp {
	uint16_t txn;
	uint16_t msg_id;
	uint16_t qmi_result;    /* 0 = QMI_RESULT_SUCCESS, 1 = QMI_RESULT_FAILURE */
	uint16_t qmi_error;     /* QMI_ERR_* */
	bool     has_client_id;
	uint64_t client_id;
	bool     has_sns_err;
	uint32_t sns_err;       /* sns_std_error (optional TLV 0x11) */
};

/* Parse a QMI response packet.
 * Returns 1 if parsed QCOM_QMI_RESPONSE, 0 if valid non-response, or negative on malformed packet. */
int wuji_ssc_parse_qmi_resp(const uint8_t *qmi_pkt, uint32_t qmi_len,
                            struct wuji_ssc_qmi_resp *out);

/* Parse a QMI 0x21 (Report Small) or 0x0022 (Report Large/Jumbo) indication
 * (TLV 0x01 client_id, TLV 0x02 u16 len + protobuf) and dispatch SUID / sensor events.
 * Returns number of inner events processed (>= 0), or negative on malformed packet. */
int wuji_ssc_parse_qmi_ind(const uint8_t *qmi_pkt, uint32_t qmi_len,
                           const struct wuji_ssc_ind_cbs *cbs, void *ctx);

/* Pure-integer Wuji ST LSM6DSV axis transforms (Android SSC m/s^2 & rad/s -> Apple iPadOS Q16.16) */
void wuji_sns_transform_accel_fixed16(const uint32_t raw_f32[3], uint32_t axis_mask,
                                      int32_t *fx, int32_t *fy, int32_t *fz);

void wuji_sns_transform_gyro_fixed16(const uint32_t raw_f32[3], uint32_t axis_mask,
                                     int32_t *gx, int32_t *gy, int32_t *gz);

/* Convert Q16.16 G (65536 = 1.0 G) to milli-G (1000 = 1.0 G) for wuji_accel_feed_live_mg(). */
static inline int32_t
wuji_sns_fixed16_to_mg(int32_t fixed16)
{
	return (int32_t)(((int64_t)fixed16 * 1000LL) / 65536LL);
}

/* Smooth 4-way orientation hysteresis filter (zero FP/SIMD, jitter-free auto-rotation). */
struct wuji_sns_orient_filter {
	int32_t  stable_orient;   /* Current committed WUJI_ORIENT_* (0..3) */
	int32_t  pending_orient;  /* Candidate orientation being debounced */
	uint32_t pending_count;   /* Consecutive confirming samples */
	uint32_t confirm_needed;  /* Default 6 samples (~240 ms @ 25 Hz) */
};

void    wuji_sns_orient_init(struct wuji_sns_orient_filter *f, int32_t init_orient, uint32_t confirm_needed);
/* Feed Apple-frame Q16.16 gravity vector; returns committed orientation (0..3).
 * Sets *changed_out = true only on a newly confirmed orientation transition. */
int32_t wuji_sns_orient_update(struct wuji_sns_orient_filter *f,
                               int32_t fx, int32_t fy, int32_t fz,
                               bool *changed_out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_SENSORS_SSC_H */
