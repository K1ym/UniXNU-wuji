/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) Dual Awinic AW88480
 * SmartPA (PID = 0x2418) Protocol State Machine, ACF v1.0.0.0 Parser, and
 * QUP1 SE4 (0x00A90000) + TLMM + GCC Hardware Layer.
 *
 * Verified Hardware Ground Truth (stock canoe_v2.dts, dtbo_35_wuji.dts,
 * gcc-canoe.ko, pinctrl-canoe.ko, aw882xx_dlkm.ko):
 *   - Left SmartPA:  I2C addr 0x34, Reset TLMM GPIO 114 (0x0F172000, active-low)
 *   - Right SmartPA: I2C addr 0x37, Reset TLMM GPIO  69 (0x0F145000, active-low)
 *   - I2C4 Bus:      QUPv3 Wrap1 SE4 @ 0x00A90000, TLMM GPIO 36 (SDA) / 37 (SCL) mux=1 + I2C_PULL
 *   - GCC Clocks:    GCC+0x52008 BIT(26) (SE4 halt 0x183CC, RCG 0x183DC/0x183E0) via wuji_gcc_arbiter
 *   - Primary MI2S:  Main TLMM GPIO 122 (SCK), 123 (D0 TX), 124 (D1 RX), 125 (WS), mux=1, 8 mA (0xC4)
 *   - Wire Format:   8-bit reg address, 16-bit Big-Endian data ([reg, val>>8, val&0xFF])
 *   - Gain Safety:   Hard attenuation floor >= 48 steps (-6.0 dB), default bring-up 256 (-32.0 dB)
 *
 * Pure freestanding C11 (-mgeneral-regs-only, zero FP/SIMD, zero static mutable state).
 * Zero proprietary vendor firmware blobs are committed or embedded.
 */
#ifndef WUJI_AW88480_PROTO_H
#define WUJI_AW88480_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wuji_gcc_arbiter.h"
#include "wuji_geni_i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- Verified SM8850 Physical MMIO Bases --- */
#define WUJI_AUD_GCC_PA                0x00100000ULL
#define WUJI_AUD_GCC_SIZE              0x00060000U
#define WUJI_AUD_SE4_PA                0x00A90000ULL /* QUPv3 Wrap1 SE4 (i2c@a90000) */
#define WUJI_AUD_SE4_SIZE              0x00004000U
#define WUJI_AUD_TLMM_PA               0x0F100000ULL /* Verified SM8850 tile; NEVER 0x0F000000 */
#define WUJI_AUD_TLMM_PIN_STRIDE       0x00001000U

/* --- Verified SM8850 Main TLMM GPIO Numbers (all < 210: NO EGPIO_ENABLE BIT 12) --- */
#define WUJI_AUD_GPIO_I2C4_SDA         36U           /* qup1_se4_l0, mux=1, 2 mA, PU, I2C_PULL */
#define WUJI_AUD_GPIO_I2C4_SCL         37U           /* qup1_se4_l1, mux=1, 2 mA, PU, I2C_PULL */
#define WUJI_AUD_GPIO_RST_L            114U          /* 0x72: Left AW88480 (0x34) active-low reset */
#define WUJI_AUD_GPIO_RST_R            69U           /* 0x45: Right AW88480 (0x37) active-low reset */
#define WUJI_AUD_GPIO_MI2S_SCK         122U          /* i2s0_sck,   mux=1, 8 mA, NP */
#define WUJI_AUD_GPIO_MI2S_D0          123U          /* i2s0_data0, mux=1, 8 mA, NP (TX IV-sense) */
#define WUJI_AUD_GPIO_MI2S_D1          124U          /* i2s0_data1, mux=1, 8 mA, NP (RX speaker data) */
#define WUJI_AUD_GPIO_MI2S_WS          125U          /* i2s0_ws,    mux=1, 8 mA, NP */

/* TLMM per-pin register offsets & bits */
#define WUJI_AUD_TLMM_CTL_OFF          0x00U
#define WUJI_AUD_TLMM_IO_OFF           0x04U
#define WUJI_AUD_TLMM_PULL_NONE        0U
#define WUJI_AUD_TLMM_PULL_DOWN        1U
#define WUJI_AUD_TLMM_PULL_UP          3U
#define WUJI_AUD_TLMM_DRV_2MA          0U
#define WUJI_AUD_TLMM_DRV_8MA          3U
#define WUJI_AUD_TLMM_OE_BIT           (1U << 9)
#define WUJI_AUD_TLMM_EGPIO_ENABLE     (1U << 12)
#define WUJI_AUD_TLMM_I2C_PULL_BIT     (1U << 13)
#define WUJI_AUD_TLMM_IO_OUT_BIT       (1U << 1)

/* Verified Primary MI2S pin CTL values (pinctrl-canoe.ko + canoe_v2.dts) */
#define WUJI_AUD_TLMM_MI2S_ACTIVE_CTL  ((1U << 2) | (WUJI_AUD_TLMM_DRV_8MA << 6)) /* 0x000000C4 */
#define WUJI_AUD_TLMM_MI2S_SLEEP_CTL   (WUJI_AUD_TLMM_PULL_DOWN)                  /* 0x00000001 */

/* Verified SM8850 GCC QUP1 SE4 clock registers (gcc-canoe.ko) */
#define WUJI_AUD_GCC_CBCR_M_AXI        0x23140U      /* vote BIT(20), HWCG BIT(1) */
#define WUJI_AUD_GCC_CBCR_S_AHB        0x23144U      /* vote BIT(21), HWCG BIT(1) */
#define WUJI_AUD_GCC_CBCR_CORE         0x23148U      /* vote BIT(19) */
#define WUJI_AUD_GCC_CBCR_CORE_2X      0x2315CU      /* vote BIT(18) */
#define WUJI_AUD_GCC_CBCR_SE4          0x183CCU      /* vote BIT(26) */
#define WUJI_AUD_GCC_RCG_CMD           0x183DCU      /* CMD_RCGR (BIT 0 = UPDATE) */
#define WUJI_AUD_GCC_RCG_CFG           0x183E0U      /* CFG_RCGR (0 = 19.2 MHz bi_tcxo bypass) */

#define WUJI_AUD_GCC_CBCR_CLK_OFF      (1U << 31)
#define WUJI_AUD_GCC_CBCR_HW_CTL       (1U << 1)
#define WUJI_AUD_GCC_RCG_UPDATE        (1U << 0)

/* --- Verified Awinic AW88480 (PID = 0x2418) Constants & Register Map --- */
#define WUJI_AW88480_ADDR_LEFT         0x34U
#define WUJI_AW88480_ADDR_RIGHT        0x37U
#define WUJI_AW88480_CHIP_ID           0x2418U
#define WUJI_AW88480_SOFT_RESET_VAL    0x55AAU

/* AW88480 Register Addresses */
#define WUJI_AW88480_REG_ID            0x00U
#define WUJI_AW88480_REG_SYSST         0x01U
#define WUJI_AW88480_REG_SYSINT        0x02U
#define WUJI_AW88480_REG_SYSINTM       0x03U
#define WUJI_AW88480_REG_SYSCTRL       0x04U
#define WUJI_AW88480_REG_SYSCTRL2      0x05U
#define WUJI_AW88480_REG_I2SCTRL1      0x06U
#define WUJI_AW88480_REG_I2SCTRL2      0x07U
#define WUJI_AW88480_REG_I2SCTRL3      0x08U
#define WUJI_AW88480_REG_NGCTRL        0x52U /* Moved from 0x5E on AW88461 to 0x52 on AW88480 */

/* REG 0x01 SYSST bitmasks (verified from aw882xx_dlkm.ko aw_pid_2418_dev_init):
 *   Check mask 0x4B3B = FULL_READY (0x0311) | FAULT_MASK (0x482A); healthy running => (SYSST & 0x4B3B) == 0x0311 */
#define WUJI_AW88480_SYSST_PLLS        (1U << 0)  /* 0x0001: PLL locked (expected 1) */
#define WUJI_AW88480_SYSST_OTHS        (1U << 1)  /* 0x0002: Over-temperature fault */
#define WUJI_AW88480_SYSST_OCDS        (1U << 3)  /* 0x0008: Over-current fault */
#define WUJI_AW88480_SYSST_CLKS        (1U << 4)  /* 0x0010: Clock stable (expected 1) */
#define WUJI_AW88480_SYSST_NOCLKS      (1U << 5)  /* 0x0020: No-clock fault */
#define WUJI_AW88480_SYSST_SWS         (1U << 8)  /* 0x0100: Switching active (expected 1) */
#define WUJI_AW88480_SYSST_BSTS        (1U << 9)  /* 0x0200: Boost ready (expected 1) */
#define WUJI_AW88480_SYSST_BSTOCS      (1U << 11) /* 0x0800: Boost over-current fault */
#define WUJI_AW88480_SYSST_UVLS        (1U << 14) /* 0x4000: Under-voltage lockout fault */
#define WUJI_AW88480_SYSST_PLL_LOCK    (WUJI_AW88480_SYSST_PLLS | WUJI_AW88480_SYSST_CLKS)         /* 0x0011 */
#define WUJI_AW88480_SYSST_PWR_READY   (WUJI_AW88480_SYSST_SWS | WUJI_AW88480_SYSST_BSTS)          /* 0x0300 */
/* When NGCTRL BIT(0) (Noise Gate) is enabled and MI2S carries silence or HMUTE is active,
 * AW88480 gates Class-D switching off (SWS=0) while PLL/CLK/Boost stay healthy (0x0211).
 * Verified from stock Wuji aw882xx_dlkm.ko aw_dev_sysst_check (0x68b8..0x6998). */
#define WUJI_AW88480_SYSST_NG_READY    (WUJI_AW88480_SYSST_PLL_LOCK | WUJI_AW88480_SYSST_BSTS)     /* 0x0211 */
#define WUJI_AW88480_SYSST_FULL_READY  (WUJI_AW88480_SYSST_PLL_LOCK | WUJI_AW88480_SYSST_PWR_READY)/* 0x0311 */
#define WUJI_AW88480_SYSST_FAULT_MASK  (WUJI_AW88480_SYSST_OTHS | WUJI_AW88480_SYSST_OCDS | \
                                        WUJI_AW88480_SYSST_NOCLKS | WUJI_AW88480_SYSST_BSTOCS | \
                                        WUJI_AW88480_SYSST_UVLS)                                   /* 0x482A */
#define WUJI_AW88480_SYSST_CHECK_MASK  (WUJI_AW88480_SYSST_FULL_READY | WUJI_AW88480_SYSST_FAULT_MASK) /* 0x4B3B */

/* REG 0x03 SYSINTM */
#define WUJI_AW88480_SYSINTM_MASK_ALL  0xFFFFU

/* REG 0x04 SYSCTRL bitmasks (NOTE: TXEN is NOT BIT(13) on PID 0x2418!) */
#define WUJI_AW88480_SYSCTRL_PWDN      (1U << 0)
#define WUJI_AW88480_SYSCTRL_AMPPD     (1U << 1)
#define WUJI_AW88480_SYSCTRL_HMUTE     (1U << 8)
#define WUJI_AW88480_SYSCTRL_ULS_HMUTE (1U << 15)
#define WUJI_AW88480_SYSCTRL_SAFE_OFF  (WUJI_AW88480_SYSCTRL_PWDN | WUJI_AW88480_SYSCTRL_AMPPD | \
                                        WUJI_AW88480_SYSCTRL_HMUTE | WUJI_AW88480_SYSCTRL_ULS_HMUTE) /* 0x8103 */
#define WUJI_AW88480_SYSCTRL_MUSIC     0xD240U

/* REG 0x05 SYSCTRL2 volume fields: [9:0] direct linear 0.125 dB/step (0 = 0 dB, 0x3FF = mute) */
#define WUJI_AW88480_VOL_MASK          0x03FFU
#define WUJI_AW88480_VOL_UPPER_MASK    0xFC00U
#define WUJI_AW88480_VOL_MUTE          0x03FFU
#define WUJI_AW88480_SYSCTRL2_UPPER    0xC000U
/* Hard gain safety cap: minimum attenuation = 48 steps (-6.0 dB) to prevent speaker overdrive! */
#define WUJI_AW88480_MIN_ATTEN_CAP     48U     /* -6.0 dB hard cap */
#define WUJI_AW88480_DEFAULT_ATTEN     256U    /* -32.0 dB safe bring-up default */
#define WUJI_AW88480_QUIET_FLOOR_ATTEN 480U    /* -60.0 dB at vol=1% */

/* REG 0x06 I2SCTRL1: 48 kHz (8), 64fs (2<<4), 32-bit (3<<6), Philips I2S (0<<8), CHSEL=1 (1<<10), I2SRXEN (1<<13) */
#define WUJI_AW88480_I2SCTRL1_48K_32B  0x24E8U
#define WUJI_AW88480_I2SCTRL1_48K_24B  0x24A8U /* 48 kHz, 64fs, 24-bit, Philips I2S, CHSEL=1, I2SRXEN */
#define WUJI_AW88480_I2SCTRL1_48K_16B  0x2408U /* 48 kHz, 32fs, 16-bit, Philips I2S, CHSEL=1, I2SRXEN */

/* REG 0x07 I2SCTRL2: hardware-verified L/R stereo slot separation */
#define WUJI_AW88480_I2SCTRL2_LEFT     0x8000U /* slot 0 */
#define WUJI_AW88480_I2SCTRL2_RIGHT    0x8111U /* slot 1 */

/* REG 0x08 I2SCTRL3: TXEN is BIT(5) on AW88480 (0x2418) */
#define WUJI_AW88480_I2SCTRL3_TXEN     (1U << 5)
#define WUJI_AW88480_I2SCTRL3_LEFT_RX  0x2440U /* TXEN=0 */
#define WUJI_AW88480_I2SCTRL3_RIGHT_RX 0x2448U /* TXEN=0 */

/* REG 0x52 NGCTRL */
#define WUJI_AW88480_NGCTRL_EN         (1U << 0) /* Noise gate enable (verified aw_pid_2418_dev_init) */
#define WUJI_AW88480_NGCTRL_DEFAULT    0x0051U   /* NOISE_GATE=BIT(0), DSMZTH=0x50 */

/* Reset & PLL timing (verified from aw882xx_dlkm.ko) */
#define WUJI_AW88480_RST_LOW_US        1500U   /* >= 1 ms active-low pulse */
#define WUJI_AW88480_RST_HIGH_US       3500U   /* >= 3 ms recovery after release */
#define WUJI_AW88480_SRST_WAIT_US      2000U   /* 2 ms after 0x55AA soft reset */
#define WUJI_AW88480_AMPPD_WAIT_US     1000U   /* 1 ms settle after clearing AMPPD (aw882xx_device_start) */
#define WUJI_AW88480_PLL_POLL_TRIES    10U     /* 10 x 2 ms = 20 ms max */
#define WUJI_AW88480_PLL_POLL_STEP_US  2000U
#define WUJI_AW88480_STOP_MUTE_US      10000U  /* 10 ms de-pop delay after HMUTE */
#define WUJI_AW88480_VOL_RAMP_STEP     32U     /* 4.0 dB per step */
#define WUJI_AW88480_VOL_RAMP_DELAY_US 1000U

/* Channel bitmask */
#define WUJI_AUD_CH_LEFT               (1U << 0)
#define WUJI_AUD_CH_RIGHT              (1U << 1)
#define WUJI_AUD_CH_BOTH               (WUJI_AUD_CH_LEFT | WUJI_AUD_CH_RIGHT)

/* Error codes (freestanding POSIX-compatible negatives) */
#define WUJI_AWPA_ERR_PERM             (-1)
#define WUJI_AWPA_ERR_IO               (-5)
#define WUJI_AWPA_ERR_NODEV            (-19)
#define WUJI_AWPA_ERR_INVAL            (-22)
#define WUJI_AWPA_ERR_BADFMT           (-74)
#define WUJI_AWPA_ERR_TIMEDOUT         (-110)
#define WUJI_AWPA_ERR_FAULT            (-121)

enum wuji_aw88480_state {
	WUJI_AW88480_ST_UNINIT  = 0,
	WUJI_AW88480_ST_PROBED  = 1,
	WUJI_AW88480_ST_STANDBY = 2,
	WUJI_AW88480_ST_RUNNING = 3,
	WUJI_AW88480_ST_FAULT   = 4,
};

/* --- Abstract 16-bit Big-Endian Register Transport --- */
struct wuji_aw88480_bus_ops {
	void *ctx;
	int  (*reg_read16)(void *ctx, uint8_t addr, uint8_t reg, uint16_t *val_out);
	int  (*reg_write16)(void *ctx, uint8_t addr, uint8_t reg, uint16_t val);
	void (*delay_us)(void *ctx, uint32_t us);
};

/* One register pair extracted from a runtime ACF v1.0.0.0 blob */
struct wuji_aw88480_reg_pair {
	uint16_t reg;
	uint16_t val;
};

#define WUJI_AW88480_ACF_MAX_REGS      160U

struct wuji_aw88480_acf_profile {
	uint16_t chip_id;
	uint32_t dev_index;
	uint32_t reg_count;
	struct wuji_aw88480_reg_pair regs[WUJI_AW88480_ACF_MAX_REGS];
};

/* Per-amplifier state */
struct wuji_aw88480_dev {
	struct wuji_aw88480_bus_ops bus;
	uint8_t  addr;             /* 0x34 Left or 0x37 Right */
	uint8_t  channel;          /* 0 = Left (slot 0), 1 = Right (slot 1) */
	enum wuji_aw88480_state state;

	uint16_t chip_id;
	uint16_t sysctrl_base;     /* Active SYSCTRL shadow (without SAFE_OFF bits) */
	uint16_t sysctrl2_upper;   /* Preserved upper bits [15:10] of SYSCTRL2 */
	uint16_t target_atten;     /* Clamped attenuation steps [MIN_ATTEN_CAP..VOL_MUTE] */
	uint16_t cur_atten;        /* Last written attenuation steps */
	uint16_t last_sysst;
	uint16_t last_fault_mask;
	uint16_t last_sysctrl;
	uint16_t last_ngctrl;
	uint16_t i2sctrl1;
	uint16_t i2sctrl2;
	uint32_t acf_regs_applied;
	bool     muted;
	bool     initialized;
	int      last_err;
};

/* --- SM8850 Hardware MMIO Layer (GCC SE4 + QUP1 SE4 + TLMM) --- */
struct wuji_aud_reg_io {
	void     *ctx;
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t off, uint32_t val);
};

struct wuji_aud_saved_pin {
	uint32_t ctl;
	uint32_t io;
	bool     valid;
};

struct wuji_aw88480_hw_ops {
	struct wuji_aud_reg_io gcc;
	struct wuji_aud_reg_io se4;
	struct wuji_aud_reg_io tlmm_sda;    /* GPIO 36 (0x0F124000) */
	struct wuji_aud_reg_io tlmm_scl;    /* GPIO 37 (0x0F125000) */
	struct wuji_aud_reg_io tlmm_rst_l;  /* GPIO 114 (0x0F172000) */
	struct wuji_aud_reg_io tlmm_rst_r;  /* GPIO 69 (0x0F145000) */
	struct wuji_aud_reg_io tlmm_mi2s[4];/* GPIO 122, 123, 124, 125 */
	void (*delay_us)(void *ctx, uint32_t us);
	void *delay_ctx;
	volatile uint32_t *gcc_owner_word;  /* NULL -> global wuji_gcc_52008_owner */
};

struct wuji_aw88480_hw {
	struct wuji_aw88480_hw_ops ops;
	struct wuji_geni_i2c       i2c;
	struct wuji_aw88480_dev    left;    /* 0x34 */
	struct wuji_aw88480_dev    right;   /* 0x37 */

	uint32_t saved_gcc_52008;
	uint32_t saved_rcg_cfg;
	bool     clocks_enabled;
	bool     i2c_pins_configured;
	bool     mi2s_pins_active;
	bool     read_only;

	struct wuji_aud_saved_pin saved_sda;
	struct wuji_aud_saved_pin saved_scl;
	struct wuji_aud_saved_pin saved_rst_l;
	struct wuji_aud_saved_pin saved_rst_r;
	struct wuji_aud_saved_pin saved_mi2s[4];

	uint8_t  ready_mask;       /* WUJI_AUD_CH_LEFT | WUJI_AUD_CH_RIGHT */
	uint8_t  volume_pct;       /* Master volume 0..100 */
	bool     muted;
	int      last_err;
};

/* --- Pure Helper & Safety Functions (100% Host-Testable) --- */

/* Clamp attenuation steps to [WUJI_AW88480_MIN_ATTEN_CAP .. WUJI_AW88480_VOL_MUTE]. */
uint16_t wuji_aw88480_clamp_atten(uint16_t steps);

/* Map user volume percentage 0..100 to safe AW88480 linear attenuation steps (0.125 dB/step).
 *   0   -> WUJI_AW88480_VOL_MUTE (0x3FF)
 *   1   -> 480 (-60.0 dB)
 *   100 -> WUJI_AW88480_MIN_ATTEN_CAP (48 = -6.0 dB conservative hard cap) */
uint16_t wuji_aw88480_vol_pct_to_atten(uint8_t pct);

/* Pure TLMM configuration builders */
uint32_t wuji_aud_tlmm_build_i2c_cfg(uint32_t before_ctl, uint32_t func);
uint32_t wuji_aud_tlmm_build_rst_cfg(uint32_t before_ctl);

/* Pure I2SCTRL1 builder (supports 48 kHz 16-bit or 32-bit slot width) */
uint16_t wuji_aw88480_build_i2sctrl1(uint32_t rate_hz, uint16_t slot_bits);

/* Pure ACF v1.0.0.0 parser: extracts sanitized "Music" register sequence for dev_index (0=L, 1=R).
 * Rejects bad headers, out-of-bounds offsets, or chip_id != 0x2418.
 * Returns 0 on success, negative WUJI_AWPA_ERR_* on error. */
int wuji_aw88480_acf_extract_music(const uint8_t *blob, size_t blob_len,
                                   uint32_t dev_index,
                                   struct wuji_aw88480_acf_profile *out);

/* --- Per-Device AW88480 Protocol Operations --- */
void wuji_aw88480_dev_setup(struct wuji_aw88480_dev *dev,
                            uint8_t addr, uint8_t channel,
                            const struct wuji_aw88480_bus_ops *bus);

int wuji_aw88480_probe(struct wuji_aw88480_dev *dev);
int wuji_aw88480_init(struct wuji_aw88480_dev *dev,
                      const struct wuji_aw88480_acf_profile *acf_opt,
                      uint16_t slot_bits);
/* Start amplifier AFTER Primary MI2S BCLK/WS are actively running! */
int wuji_aw88480_start(struct wuji_aw88480_dev *dev);
/* Click-free shutdown: ULS_HMUTE -> ramp mute -> HMUTE -> 10 ms -> AMPPD | PWDN. */
int wuji_aw88480_stop(struct wuji_aw88480_dev *dev);
int wuji_aw88480_set_mute(struct wuji_aw88480_dev *dev, bool mute);
int wuji_aw88480_set_atten(struct wuji_aw88480_dev *dev, uint16_t atten_steps);
int wuji_aw88480_set_volume_pct(struct wuji_aw88480_dev *dev, uint8_t pct);
int wuji_aw88480_check_health(struct wuji_aw88480_dev *dev, uint16_t *sysst_out,
                              uint16_t *faults_out);

/* --- GENI I2C 16-bit Big-Endian Wire Adapter --- */
int wuji_aw88480_geni_read16(struct wuji_geni_i2c *i2c, uint8_t addr,
                             uint8_t reg, uint16_t *val_out);
int wuji_aw88480_geni_write16(struct wuji_geni_i2c *i2c, uint8_t addr,
                              uint8_t reg, uint16_t val);

/* --- Full SM8850 Dual-Amp Hardware Orchestrator --- */
void wuji_aw88480_hw_init_struct(struct wuji_aw88480_hw *hw,
                                 const struct wuji_aw88480_hw_ops *ops);
int  wuji_aw88480_hw_enable_clocks(struct wuji_aw88480_hw *hw);
void wuji_aw88480_hw_release_clocks(struct wuji_aw88480_hw *hw);
int  wuji_aw88480_hw_configure_i2c_pins(struct wuji_aw88480_hw *hw, bool pulse_reset);
void wuji_aw88480_hw_restore_i2c_pins(struct wuji_aw88480_hw *hw);
int  wuji_aw88480_hw_configure_mi2s_pins(struct wuji_aw88480_hw *hw, bool active);
int  wuji_aw88480_hw_bringup(struct wuji_aw88480_hw *hw, bool read_only,
                             const uint8_t *acf_blob, size_t acf_len,
                             uint16_t slot_bits);
int  wuji_aw88480_hw_start_amps(struct wuji_aw88480_hw *hw);
int  wuji_aw88480_hw_stop_amps(struct wuji_aw88480_hw *hw);
int  wuji_aw88480_hw_set_volume(struct wuji_aw88480_hw *hw, uint8_t pct);
int  wuji_aw88480_hw_set_mute(struct wuji_aw88480_hw *hw, bool mute);
void wuji_aw88480_hw_teardown(struct wuji_aw88480_hw *hw);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_AW88480_PROTO_H */
