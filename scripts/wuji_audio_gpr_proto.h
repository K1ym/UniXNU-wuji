/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) AudioReach GPR v2,
 * Primary MI2S RX SD1 APM/PRM Packet Builders, Apps-SMMU Dual-SID Bypass Planner,
 * 0xD0000000 DMA Ring Math, and Fixed-Point 750 Hz Stereo Tone Generator.
 *
 * Verified Hardware Ground Truth (canoe_v2.dts, QRD_acdb_cal.acdb, resourcemanager_canoe_qrd.xml):
 *   - Backend:   MI2S-LPAIF-RX-PRIMARY (lpaif=0, intf=0 I2S_PRIMARY, sd_line=2 I2S_SD1 [GPIO 124], ws_src=1)
 *   - Format:    48 kHz stereo; stream PCM 16-bit or 24-bit -> PCM_CNV -> 32-bit HW EP (64fs = 3.072 MHz)
 *   - PRM Clock: CLK_ID_PRI_MI2S_IBIT = 0x1000 @ 3,072,000 Hz
 *   - DMA Ring:  0xD0000000 (64 KiB Normal-NC), dspAddr = pa | (1ULL << 32) = 0x1_D000_0000
 *   - SMMU SIDs: Apps-SMMU 0x15000000: (0x1001, mask 0x0080) & (0x1041, mask 0x0020) bypass
 *
 * Pure freestanding C11 (-mgeneral-regs-only, zero FP/SIMD, zero static mutable state).
 */
#ifndef WUJI_AUDIO_GPR_PROTO_H
#define WUJI_AUDIO_GPR_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- GPR v2 Packet Framing --- */
#define WUJI_GPR_HEADER_BYTES          24U
#define WUJI_GPR_VERSION               0U
#define WUJI_GPR_MAX_PACKET            512U

#define WUJI_GPR_DOMAIN_MODEM          1U
#define WUJI_GPR_DOMAIN_ADSP           2U
#define WUJI_GPR_DOMAIN_APPS           3U

#define WUJI_GPR_PORT_APM              1U
#define WUJI_GPR_PORT_PRM              2U
#define WUJI_GPR_CLIENT_PORT           0x2001U

#define WUJI_GPR_OP_BASIC_RESULT       0x02001005U /* payload {opcode, status} */
#define WUJI_GPR_OP_APM_GET_SPF_STATE  0x01001021U
#define WUJI_GPR_OP_APM_SPF_STATE      0x02001007U /* payload {status}: 1 = ready */

enum wuji_gpr_err {
	WUJI_GPR_OK          = 0,
	WUJI_GPR_SHORT       = -1,
	WUJI_GPR_BAD_VERSION = -2,
	WUJI_GPR_BAD_HEADER  = -3,
	WUJI_GPR_BAD_SIZE    = -4,
};

struct wuji_gpr_packet {
	uint32_t       version;
	uint32_t       header_bytes;
	uint32_t       size;
	uint32_t       dst_domain;
	uint32_t       src_domain;
	uint32_t       src_port;
	uint32_t       dst_port;
	uint32_t       token;
	uint32_t       opcode;
	const uint8_t *payload;
	uint32_t       payload_bytes;
};

uint32_t wuji_gpr_encode(uint8_t *out, uint32_t capacity,
                         const struct wuji_gpr_packet *p,
                         const void *payload, uint32_t payload_bytes);
int      wuji_gpr_decode(const uint8_t *in, uint32_t length, struct wuji_gpr_packet *p);
int      wuji_gpr_basic_result(const struct wuji_gpr_packet *p,
                               uint32_t *opcode_out, uint32_t *status_out);

/* --- APM SPF Readiness Probe State Machine --- */
enum wuji_spf_state {
	WUJI_SPF_IDLE    = 0,
	WUJI_SPF_WAITING = 1,
	WUJI_SPF_READY   = 2,
	WUJI_SPF_GAVE_UP = 3,
};

enum wuji_spf_event {
	WUJI_SPF_EV_IGNORED   = 0,
	WUJI_SPF_EV_NOT_READY = 1,
	WUJI_SPF_EV_READY     = 2,
	WUJI_SPF_EV_ERROR     = 3,
	WUJI_SPF_EV_DONE      = 4,
};

struct wuji_gpr_spf_probe {
	uint32_t port;
	uint32_t token;
	uint32_t state;
	uint32_t queries;
	uint32_t max_queries;
	uint32_t answers;
	uint32_t errors;
	uint32_t timeouts;
	uint32_t ignored;
	uint32_t last_status;
	uint32_t last_opcode;
};

void     wuji_gpr_spf_init(struct wuji_gpr_spf_probe *s, uint32_t port, uint32_t max_queries);
uint32_t wuji_gpr_spf_next(struct wuji_gpr_spf_probe *s, uint8_t out[WUJI_GPR_HEADER_BYTES]);
int      wuji_gpr_spf_receive(struct wuji_gpr_spf_probe *s, const uint8_t *data, uint32_t length);
int      wuji_gpr_spf_timeout(struct wuji_gpr_spf_probe *s);

/* --- AudioReach APM & PRM Constants (Verified Wuji Primary MI2S RX SD1) --- */
#define WUJI_AR_APM_IID                1U
#define WUJI_AR_PRM_IID                2U

#define WUJI_AR_OP_GRAPH_OPEN          0x01001000U
#define WUJI_AR_OP_GRAPH_PREPARE       0x01001001U
#define WUJI_AR_OP_GRAPH_START         0x01001002U
#define WUJI_AR_OP_GRAPH_STOP          0x01001003U
#define WUJI_AR_OP_GRAPH_CLOSE         0x01001004U
#define WUJI_AR_OP_SET_CFG             0x01001006U
#define WUJI_AR_OP_MEM_MAP             0x0100100CU
#define WUJI_AR_OP_MEM_UNMAP           0x0100100DU
#define WUJI_AR_OP_MEM_MAP_DONE        0x02001001U
#define WUJI_AR_OP_WRITE               0x0400100AU /* DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2 */
#define WUJI_AR_OP_WRITE_DONE          0x05001004U
#define WUJI_AR_OP_READ                0x0400100BU
#define WUJI_AR_OP_READ_DONE           0x05001005U
#define WUJI_AR_OP_EOS_RENDERED        0x05001001U
#define WUJI_AR_OP_PRM_REQUEST         0x0100100FU
#define WUJI_AR_OP_PRM_RELEASE         0x01001010U
#define WUJI_AR_OP_PRM_REQUEST_DONE    0x02001002U
#define WUJI_AR_OP_PRM_RELEASE_DONE    0x02001003U

/* Static ROM Module IDs */
#define WUJI_AR_MOD_WR_SHMEM           0x07001000U
#define WUJI_AR_MOD_RD_SHMEM           0x07001001U
#define WUJI_AR_MOD_PCM_CNV            0x07001003U
#define WUJI_AR_MOD_PCM_ENC            0x07001004U
#define WUJI_AR_MOD_PCM_DEC            0x07001005U
#define WUJI_AR_MOD_I2S_SINK           0x0700100AU

/* Subgraph & Instance IDs */
#define WUJI_AR_SG_PLAY                0x4001U
#define WUJI_AR_SG_SPEAKER             0x4005U
#define WUJI_AR_IID_PLAY_SHMEM         0x6001U
#define WUJI_AR_IID_PLAY_DEC           0x6002U
#define WUJI_AR_IID_PLAY_CNV           0x6003U
#define WUJI_AR_IID_SPEAKER_I2S        0x6051U

/* Verified Wuji Primary MI2S RX SD1 Parameters (QRD_acdb_cal.acdb POOL[0x19E510]) */
#define WUJI_AR_LPAIF_TYPE_LPAIF       0U
#define WUJI_AR_I2S_INTF_PRIMARY       0U /* I2S_PRIMARY (NOT Secondary!) */
#define WUJI_AR_I2S_SD_LINE_SD1        2U /* I2S_SD1 = Main TLMM GPIO 124 */
#define WUJI_AR_WS_SRC_INTERNAL        1U /* ADSP drives BCLK + WS */

/* PRM Clock ID for Primary MI2S Internal Bit Clock */
#define WUJI_AR_CLK_ID_PRI_MI2S_IBIT   0x1000U
#define WUJI_AR_PRI_MI2S_IBIT_HZ       3072000U /* 48 kHz * 2 ch * 32-bit = 64fs */
#define WUJI_AR_CLK_ATTR_NO_COUPLE     0U

/* Audio DMA Ring Region (conflict-free low 32-bit DDR on Wuji SM8850) */
#define WUJI_AR_DMA_PA_DEFAULT         0xD0000000ULL
#define WUJI_AR_DMA_SIZE               65536U /* 64 KiB */
#define WUJI_AR_ADSP_SID_STREAM_IDX    1ULL   /* qcom,smmu-sid-mask 0x0F -> 0x1001 & 0xF = 1 */

static inline uint64_t
wuji_ar_encode_dsp_addr(uint64_t pa)
{
	return pa | (WUJI_AR_ADSP_SID_STREAM_IDX << 32);
}

struct wuji_ar_format {
	uint32_t rate;     /* 48000 Hz */
	uint16_t bits;     /* 16, 24, or 32 */
	uint16_t channels; /* 2 (stereo) */
};

/* APM & PRM Packet Builders (returns bytes written or 0 on overflow/invalid) */
uint32_t wuji_ar_open_speaker_device(uint8_t *out, uint32_t capacity,
                                     uint32_t port, uint32_t token);
uint32_t wuji_ar_config_speaker_device(uint8_t *out, uint32_t capacity,
                                       uint32_t port, uint32_t token,
                                       const struct wuji_ar_format *hw_fmt);
uint32_t wuji_ar_open_playback_stream(uint8_t *out, uint32_t capacity,
                                      uint32_t port, uint32_t token);
uint32_t wuji_ar_config_playback_stream(uint8_t *out, uint32_t capacity,
                                        uint32_t port, uint32_t token,
                                        const struct wuji_ar_format *dec_fmt,
                                        const struct wuji_ar_format *cnv_fmt);
uint32_t wuji_ar_config_playback_shmem(uint8_t *out, uint32_t capacity,
                                       uint32_t port, uint32_t token,
                                       const struct wuji_ar_format *stream_fmt);
uint32_t wuji_ar_graph_command(uint8_t *out, uint32_t capacity,
                               uint32_t port, uint32_t token,
                               uint32_t opcode, uint32_t sg);
uint32_t wuji_ar_mem_map(uint8_t *out, uint32_t capacity,
                         uint32_t port, uint32_t token,
                         uint64_t dsp_addr, uint32_t bytes);
uint32_t wuji_ar_mem_unmap(uint8_t *out, uint32_t capacity,
                           uint32_t port, uint32_t token, uint32_t handle);
uint32_t wuji_ar_write(uint8_t *out, uint32_t capacity,
                       uint32_t port, uint32_t token,
                       uint64_t dsp_addr, uint32_t handle, uint32_t bytes);
uint32_t wuji_ar_prm_clock(uint8_t *out, uint32_t capacity,
                           uint32_t port, uint32_t token,
                           uint32_t clock_id, uint32_t hz, uint32_t attribute);

enum wuji_ar_answer_kind {
	WUJI_AR_ANS_BAD             = -1,
	WUJI_AR_ANS_UNKNOWN         = 0,
	WUJI_AR_ANS_BASIC_RESULT    = 1,
	WUJI_AR_ANS_MAPPED          = 2,
	WUJI_AR_ANS_WRITE_DONE      = 3,
	WUJI_AR_ANS_READ_DONE       = 4,
	WUJI_AR_ANS_FRAMEWORK_STATE = 5,
	WUJI_AR_ANS_PRM_DONE        = 6,
};

struct wuji_ar_answer {
	uint32_t opcode;
	uint32_t token;
	uint32_t src_port;
	uint32_t result_opcode;
	uint32_t status;
	uint32_t handle;
	uint64_t address;
	uint32_t data_bytes;
	uint32_t offset;
};

int wuji_ar_parse(const uint8_t *in, uint32_t length, struct wuji_ar_answer *a);

/* --- Apps-SMMU (0x15000000) Dynamic Dual-SID Masked Bypass Planner --- */
#define WUJI_AUDIO_SMMU_PA             0x15000000ULL
#define WUJI_AUDIO_SMMU_SIZE           0x00100000U
#define WUJI_AUDIO_SMMU_SID0           0x1001U
#define WUJI_AUDIO_SMMU_MASK0          0x0080U /* covers 0x1001 & 0x1081 */
#define WUJI_AUDIO_SMMU_SID1           0x1041U
#define WUJI_AUDIO_SMMU_MASK1          0x0020U /* covers 0x1041 & 0x1061 */

struct wuji_audio_smmu_entry {
	bool     reuse;
	uint16_t slot;
	uint16_t bank;
	uint32_t smr_val;
	uint32_t s2cr_val;
};

struct wuji_audio_smmu_plan {
	bool                         ok;
	uint8_t                      err; /* 0=ok, 1=bad_args, 2=conflict, 3=no_smr, 4=no_bank */
	struct wuji_audio_smmu_entry entry[2];
};

/* Plans 2 conflict-free masked SMR slots + bypass CB(s) for Audio SIDs (0x1001/0x80, 0x1041/0x20).
 * Never touches UEFI/UFS SMR 0..7, never touches CB 0..7, never hardcodes ncb - 1,
 * never modifies global sCR0. Safe alongside DPU 13.0 and WCN7860 Wi-Fi! */
struct wuji_audio_smmu_plan wuji_audio_smmu_plan_pair(
    uint32_t num_smrg, uint32_t ncb,
    const uint32_t *smr_tbl, const uint32_t *s2cr_tbl, const uint32_t *sctlr_tbl);

/* --- DMA Ring Math, PCM Packing & Fixed-Point 750 Hz Tone Generator --- */
#define WUJI_AUDIO_RATE                48000U
#define WUJI_AUDIO_CHANNELS            2U
#define WUJI_AUDIO_PERIOD_FRAMES       480U   /* 10 ms @ 48 kHz */
#define WUJI_AUDIO_INFLIGHT_TARGET     4U     /* 40 ms queued at ADSP */
#define WUJI_AUDIO_HOLE_SILENCE_RUN    64U    /* 64 consecutive zero frames = hole */

struct wuji_audio_dma_ring {
	uint64_t pa;
	uint64_t dsp_addr;
	uint32_t region_bytes;
	uint32_t period_frames;
	uint32_t period_bytes;
	uint32_t num_slots;
	uint16_t stream_bits;  /* 16 or 24 */
	uint16_t channels;     /* 2 */
};

bool     wuji_audio_dma_ring_init(struct wuji_audio_dma_ring *r,
                                  uint64_t pa, uint32_t region_bytes,
                                  uint32_t period_frames, uint16_t stream_bits,
                                  uint16_t channels);
uint32_t wuji_audio_dma_ring_slot(const struct wuji_audio_dma_ring *r, uint64_t period_idx);
uint32_t wuji_audio_dma_ring_slot_offset(const struct wuji_audio_dma_ring *r, uint64_t period_idx);
uint64_t wuji_audio_dma_ring_slot_dsp_addr(const struct wuji_audio_dma_ring *r, uint64_t period_idx);

/* Copy one period from CoreAudio 16-bit stereo ring (wrapping at ring_frames) into a DMA slot
 * (either S16_LE or packed S24_LE), optionally clearing consumed ring frames.
 * Returns peak sample magnitude (0..32767) and sets *had_hole_out if >=64 consecutive frames were 0. */
uint16_t wuji_audio_ring_copy_period(int16_t *ring_s16, uint32_t ring_frames,
                                     uint64_t start_frame, uint32_t period_frames,
                                     uint8_t *dma_slot, uint16_t dma_bits,
                                     bool clear_consumed, bool *had_hole_out);

/* Tone channel selection mask */
#define WUJI_AUDIO_TONE_LEFT           (1U << 0)
#define WUJI_AUDIO_TONE_RIGHT          (1U << 1)
#define WUJI_AUDIO_TONE_STEREO         (WUJI_AUDIO_TONE_LEFT | WUJI_AUDIO_TONE_RIGHT)

/* Generate exact integer fixed-point 750 Hz stereo sine wave (48000 / 750 = 64 samples/cycle).
 * gain_q15: 0..32767 linear peak amplitude (e.g. 1024 = -30 dBFS safe test tone).
 * Returns next phase index (0..63). */
uint32_t wuji_audio_gen_tone_s16(int16_t *dst_stereo, uint32_t frames,
                                 uint32_t phase_idx, uint8_t ch_mask, uint16_t gain_q15);

/* Pack S16_LE interleaved samples to packed 24-bit S24_LE (3 bytes/sample, shifted << 8). */
void wuji_audio_s16_to_s24le(const int16_t *src, uint8_t *dst, uint32_t sample_count);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_AUDIO_GPR_PROTO_H */
