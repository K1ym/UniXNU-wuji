/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe) Shared Hexagon ADSP ABI.
 *
 * Clean C interface exported by wuji_adsp_pas.cpp so both the fix19 sensor hub
 * (FastRPC + QRTR/QMI SNS) and parallel fix19-audio (AudioReach SPF GPR over
 * "adsp_apps") can share a single SM8850 ADSP cold-boot + SMEM GLINK instance
 * with zero circular dependencies.
 *
 * Verified Wuji TB324ZC hardware constants (from canoe_v2.dts + stock modem_a.img):
 *   - PAS_ID_ADSP_DTB = 36 @ 0xA1380000, size 0x00080000 (512 KiB)
 *   - PAS_ID_ADSP     =  1 @ 0xA1400000, size 0x04600000 (exact 70.00 MiB)
 *   - SMEM            @ 0x81D00000, size 0x00200000 (2 MiB), TCSR mutex #3 @ 0x01F43000
 *   - cmd-db          @ 0x81C60000, size 0x00020000 (128 KiB)
 *   - IPCC            @ 0x01106000 (4 KiB), GIC SPI 246 (INTID 278)
 *   - AOSS QMP        @ 0x0C300000 (1 KiB)
 *   - Apps RSC DRV2   @ 0x18920000 (64 KiB, TCS offset 0xD00, polled TCS 1 @ +0xFA0)
 */
#ifndef WUJI_ADSP_IFACE_H
#define WUJI_ADSP_IFACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified SM8850 Wuji ADSP hardware constants */
#define WUJI_PAS_ID_ADSP            1U
#define WUJI_PAS_ID_ADSP_DTB        36U

#define WUJI_PA_ADSP_DTB            0xA1380000ULL
#define WUJI_SZ_ADSP_DTB            0x00080000ULL /* 512 KiB */
#define WUJI_PA_ADSP                0xA1400000ULL
#define WUJI_SZ_ADSP                0x04600000ULL /* EXACT 70.00 MiB (NOT 80 MiB) */

#define WUJI_PA_CMD_DB              0x81C60000ULL
#define WUJI_SZ_CMD_DB              0x00020000ULL /* 128 KiB */
#define WUJI_PA_SMEM                0x81D00000ULL
#define WUJI_SZ_SMEM                0x00200000ULL /* 2 MiB */
#define WUJI_PA_TCSR_MUTEX3         0x01F43000ULL
#define WUJI_PA_IPCC                0x01106000ULL
#define WUJI_IRQ_IPCC_SPI           246U
#define WUJI_IRQ_IPCC_INTID         (32U + WUJI_IRQ_IPCC_SPI) /* 278 */
#define WUJI_PA_AOSS_QMP            0x0C300000ULL
#define WUJI_PA_RSC_DRV2            0x18920000ULL
#define WUJI_RSC_TCS_OFFSET         0x0D00U
#define WUJI_RSC_ADSP_TCS           1U /* TCS 0 reserved for Wi-Fi/Touch; GPU locks DRV2 */

/* GLINK transport sizing (heap-allocated per registered channel; zero static bloat) */
#define WUJI_ADSP_MAX_MESSAGE       2048U
#define WUJI_ADSP_MAX_CHANNELS      6U
#define WUJI_ADSP_GPR_CHANNEL       "adsp_apps"
#define WUJI_ADSP_QRTR_CHANNEL      "IPCRTR"
#define WUJI_ADSP_FASTRPC_CHANNEL   "fastrpcglink-apps-dsp"

/* ADSP lifecycle state (negative = -stage where failure occurred) */
typedef enum wuji_adsp_state_t {
	WUJI_ADSP_STATE_OFF       = 0,
	WUJI_ADSP_STATE_MAPPED    = 1,
	WUJI_ADSP_STATE_SURVEYED  = 2,
	WUJI_ADSP_STATE_FIRMWARE  = 3,
	WUJI_ADSP_STATE_SMP2P     = 4,
	WUJI_ADSP_STATE_DOORBELLS = 5,
	WUJI_ADSP_STATE_LOADSTATE = 6,
	WUJI_ADSP_STATE_RAILS     = 7,
	WUJI_ADSP_STATE_DTB       = 8,
	WUJI_ADSP_STATE_LOADED    = 9,
	WUJI_ADSP_STATE_STARTED   = 10,
	WUJI_ADSP_STATE_READY     = 11, /* SMP2P slave-kernel READY seen */
	WUJI_ADSP_STATE_GLINK     = 12, /* SMEM GLINK version agreed & RX FIFO attached */
	WUJI_ADSP_STATE_ACTIVE    = 13, /* >= 1 GLINK channel UP */
} wuji_adsp_state_t;

typedef struct WujiAdspChannel WujiAdspChannel;

/*
 * GLINK channel callbacks: invoked on the ADSP service thread.
 * Callbacks MUST NOT block; copy payload into caller's queue and wake worker.
 */
typedef struct WujiAdspClient {
	void (*state)(void *ctx, int up);
	void (*receive)(void *ctx, const uint8_t *data, uint32_t length);
} WujiAdspClient;

/* Start ADSP boot thread if boot-arg wuji-adsp >= 1 (100% inert when 0/unset). */
void wuji_adsp_start(void);

/* Current ADSP lifecycle state (wuji_adsp_state_t, or negative -stage on failure). */
int32_t wuji_adsp_state(void);

/* True once ADSP SMP2P READY and SMEM GLINK transport handshake are up (>= STATE_GLINK). */
bool wuji_adsp_is_ready(void);

/*
 * Block calling kernel thread until ADSP reaches >= WUJI_ADSP_STATE_GLINK, fails,
 * or timeout_ms expires. Returns 0 on ready, -60 (-ETIMEDOUT) on timeout, or
 * negative error (<0) if ADSP is disabled or failed.
 */
int wuji_adsp_wait_ready(uint32_t timeout_ms);

/*
 * Register a named SMEM GLINK channel (callable before or after ADSP boots).
 * intent_size / intent_count define receive buffers offered to ADSP (max 24 intents).
 * initiator: 1 = AP initiates OPEN, 0 = answer ADSP's OPEN (standard for IPCRTR,
 *            fastrpcglink-apps-dsp, and adsp_apps).
 * Returns channel handle or NULL if full / out of memory / bad args.
 */
WujiAdspChannel *wuji_adsp_channel(const char *name, uint32_t intent_size,
                                   uint32_t intent_count, int initiator,
                                   const WujiAdspClient *client, void *ctx);

/* Queue one outbound GLINK message (<= WUJI_ADSP_MAX_MESSAGE bytes).
 * Returns 0 on queued, -1 if queue full / too big, -2 on bad arguments. */
int wuji_adsp_send(WujiAdspChannel *channel, const void *data, uint32_t length);

/* Returns true if the given GLINK channel is currently OPEN/UP. */
bool wuji_adsp_channel_is_up(const WujiAdspChannel *channel);

/* Convenience helper for fix19-audio AudioReach SPF/GPR over "adsp_apps" (initiator=0). */
static inline WujiAdspChannel *
wuji_adsp_open_gpr(uint32_t intent_size, uint32_t intent_count,
                   const WujiAdspClient *client, void *ctx)
{
	return wuji_adsp_channel(WUJI_ADSP_GPR_CHANNEL, intent_size, intent_count, 0, client, ctx);
}

/* Format concise single-line ADSP diagnostic status for USB CDC console ('adsp'). */
size_t wuji_adsp_format_status(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_ADSP_IFACE_H */
