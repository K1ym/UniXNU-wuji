/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host ASan+UBSan Unit Tests for Lenovo Legion Y700 Wuji fix19 Audio Stack:
 *   - wuji_gcc_arbiter.{h,c}:      AUDI SE4 (BIT 26) domain isolation & Haptics/Wi-Fi coexistence
 *   - wuji_aw88480_proto.{h,c}:    Dual AW88480 (0x34/0x37, PID 0x2418) probe/init/start/stop/mute/vol/fault,
 *                                  conservative -6.0 dB hard gain cap, synthetic ACF v1.0.0.0 multi-bin parser,
 *                                  and full SM8850 QUP1 SE4 GENI I2C + TLMM (GPIO 36/37/69/114/122..125) layer
 *   - wuji_audio_gpr_proto.{h,c}:  GPR v2 codec, SPF readiness state machine, AudioReach APM/PRM builders
 *                                  (verified Primary MI2S RX SD1 lpaif=0/intf=0/sd_line=2/ws_src=1),
 *                                  Apps-SMMU dual-SID bypass planner (0x1001/0x80, 0x1041/0x20),
 *                                  0xD0000000 DMA ring wrap/packing, and fixed-point 750 Hz tone generator
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wuji_audio_gpr_proto.h"
#include "wuji_aw88480_proto.h"
#include "wuji_gcc_arbiter.h"
#include "wuji_geni_i2c.h"

static unsigned g_checks = 0U;
#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		exit(1); \
	} \
	g_checks++; \
} while (0)

static uint16_t
rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
wr_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* =========================================================================
 * 1. GCC+0x52008 Arbiter AUDI / HAPT / WIFI Coexistence Tests
 * ========================================================================= */

static uint32_t
mock_reg_rd32(void *ctx, uint32_t off)
{
	(void)off;
	return *(uint32_t *)ctx;
}

static void
mock_reg_wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)off;
	*(uint32_t *)ctx = val;
}

static void
test_gcc_arbiter_audi(void)
{
	CHECK(wuji_gcc_52008_allowed_mask(WUJI_GCC_OWNER_AUDI) == WUJI_GCC_52008_AUDIO_ALL);
	CHECK(WUJI_GCC_52008_AUDIO_ALL == 0x043C0000U);

	volatile uint32_t owner = WUJI_GCC_OWNER_NONE;
	uint32_t reg52008 = WUJI_GCC_52008_PCIE0_BITS | WUJI_GCC_52008_QUP1_SE6_BIT;

	/* AUDI must be rejected if attempting to touch PCIe0 or Haptics SE6 */
	CHECK(wuji_gcc_52008_rmw(&owner, WUJI_GCC_OWNER_AUDI, WUJI_GCC_VOTE_REG_52008,
	                         WUJI_GCC_52008_PCIE0_PIPE_BIT, 0U, 10U,
	                         mock_reg_rd32, mock_reg_wr32, &reg52008, NULL, NULL) == WUJI_GCC_ERR_INVAL);
	CHECK(wuji_gcc_52008_rmw(&owner, WUJI_GCC_OWNER_AUDI, WUJI_GCC_VOTE_REG_52008,
	                         0U, WUJI_GCC_52008_QUP1_SE6_BIT, 10U,
	                         mock_reg_rd32, mock_reg_wr32, &reg52008, NULL, NULL) == WUJI_GCC_ERR_INVAL);

	/* AUDI cleanly votes common + SE4 without disturbing Wi-Fi or Haptics */
	uint32_t before = 0U, after = 0U;
	CHECK(wuji_gcc_52008_rmw(&owner, WUJI_GCC_OWNER_AUDI, WUJI_GCC_VOTE_REG_52008,
	                         WUJI_GCC_52008_AUDIO_ALL, 0U, 10U,
	                         mock_reg_rd32, mock_reg_wr32, &reg52008, &before, &after) == 0);
	CHECK(after == (before | WUJI_GCC_52008_AUDIO_ALL));
	CHECK((after & WUJI_GCC_52008_PCIE0_BITS) == WUJI_GCC_52008_PCIE0_BITS);
	CHECK((after & WUJI_GCC_52008_QUP1_SE6_BIT) != 0U);

	/* Release mask while Haptics SE6 is active: MUST keep QUP1_COMMON! */
	uint32_t rel = wuji_gcc_52008_qup1_se4_release_mask(0U, after, 0U);
	CHECK(rel == WUJI_GCC_52008_QUP1_SE4_BIT);

	/* Release mask when SE7 in GCC+0x52010 is active: MUST keep QUP1_COMMON! */
	rel = wuji_gcc_52008_qup1_se4_release_mask(0U, WUJI_GCC_52008_AUDIO_ALL, WUJI_GCC_52010_QUP1_SE7_BIT);
	CHECK(rel == WUJI_GCC_52008_QUP1_SE4_BIT);

	/* Release mask when no sibling active and nothing saved: clears COMMON | SE4 */
	rel = wuji_gcc_52008_qup1_se4_release_mask(0U, WUJI_GCC_52008_AUDIO_ALL, 0U);
	CHECK(rel == WUJI_GCC_52008_AUDIO_ALL);

	/* Release mask preserves pre-existing bits in saved_52008 */
	rel = wuji_gcc_52008_qup1_se4_release_mask(WUJI_GCC_52008_QUP1_COMMON, WUJI_GCC_52008_AUDIO_ALL, 0U);
	CHECK(rel == WUJI_GCC_52008_QUP1_SE4_BIT);

	/* Reciprocal check: Haptics SE6 release keeps COMMON when Audio SE4 is active! */
	uint32_t hapt_rel = wuji_gcc_52008_qup1_se6_release_mask(
		0U, WUJI_GCC_52008_HAPTICS_ALL | WUJI_GCC_52008_QUP1_SE4_BIT, 0U);
	CHECK(hapt_rel == WUJI_GCC_52008_QUP1_SE6_BIT);
}

/* =========================================================================
 * 2. AW88480 (PID 0x2418) Protocol, Safety & ACF Parser Tests
 * ========================================================================= */

struct fake_aw_chip {
	uint8_t  addr;
	bool     present;
	bool     bclk_live;
	bool     fail_pll;
	bool     silence_sws_off;
	uint16_t inject_fault;
	uint16_t regs[256];
	uint32_t srst_count;
	uint32_t write_count;
	uint32_t total_delay_us;
	/* Order verification */
	bool     saw_pwdn_clear_with_amppd_and_mute;
	bool     saw_amppd_clear_with_mute;
	bool     saw_stop_ulshmute_before_ramp;
	bool     saw_stop_hmute_before_pwdn;
	bool     ever_below_cap_atten;
	uint16_t min_atten_written;
};

static void
fake_aw_init(struct fake_aw_chip *c, uint8_t addr)
{
	memset(c, 0, sizeof(*c));
	c->addr = addr;
	c->present = true;
	c->bclk_live = true;
	c->regs[WUJI_AW88480_REG_ID]      = WUJI_AW88480_CHIP_ID;
	c->regs[WUJI_AW88480_REG_SYSCTRL] = WUJI_AW88480_SYSCTRL_SAFE_OFF;
	c->regs[WUJI_AW88480_REG_SYSCTRL2] = WUJI_AW88480_SYSCTRL2_UPPER | WUJI_AW88480_VOL_MUTE;
	c->min_atten_written = 0xFFFFU;
}

static void
fake_aw_update_sysst(struct fake_aw_chip *c)
{
	uint16_t ctrl = c->regs[WUJI_AW88480_REG_SYSCTRL];
	uint16_t st = 0U;
	if ((ctrl & WUJI_AW88480_SYSCTRL_PWDN) == 0U && c->bclk_live && !c->fail_pll) {
		st |= WUJI_AW88480_SYSST_PLL_LOCK;
		if ((ctrl & WUJI_AW88480_SYSCTRL_AMPPD) == 0U) {
			if (c->silence_sws_off) {
				/* Exact live Wuji hardware reading during silence/HMUTE: 0x0215 (BSTS|CLKS|PLLS|bit2, SWS=0) */
				st |= WUJI_AW88480_SYSST_BSTS | 0x0004U;
			} else {
				st |= WUJI_AW88480_SYSST_PWR_READY;
			}
		}
	}
	st |= c->inject_fault;
	c->regs[WUJI_AW88480_REG_SYSST] = st;
}

static int
fake_aw_rd16(void *ctx, uint8_t addr, uint8_t reg, uint16_t *val_out)
{
	struct fake_aw_chip *c = (struct fake_aw_chip *)ctx;
	if (!c->present || c->addr != addr) {
		return WUJI_I2C_ERR_NXIO;
	}
	if (reg == WUJI_AW88480_REG_SYSST) {
		fake_aw_update_sysst(c);
	}
	*val_out = c->regs[reg];
	return 0;
}

static int
fake_aw_wr16(void *ctx, uint8_t addr, uint8_t reg, uint16_t val)
{
	struct fake_aw_chip *c = (struct fake_aw_chip *)ctx;
	if (!c->present || c->addr != addr) {
		return WUJI_I2C_ERR_NXIO;
	}
	c->write_count++;
	if (reg == WUJI_AW88480_REG_ID && val == WUJI_AW88480_SOFT_RESET_VAL) {
		c->srst_count++;
		uint16_t id = c->regs[WUJI_AW88480_REG_ID];
		memset(c->regs, 0, sizeof(c->regs));
		c->regs[WUJI_AW88480_REG_ID]       = id;
		c->regs[WUJI_AW88480_REG_SYSCTRL]  = WUJI_AW88480_SYSCTRL_SAFE_OFF;
		c->regs[WUJI_AW88480_REG_SYSCTRL2] = WUJI_AW88480_SYSCTRL2_UPPER | WUJI_AW88480_VOL_MUTE;
		return 0;
	}
	if (reg == WUJI_AW88480_REG_SYSCTRL) {
		bool pwdn  = (val & WUJI_AW88480_SYSCTRL_PWDN) != 0U;
		bool amppd = (val & WUJI_AW88480_SYSCTRL_AMPPD) != 0U;
		bool hmute = (val & WUJI_AW88480_SYSCTRL_HMUTE) != 0U;
		bool uls   = (val & WUJI_AW88480_SYSCTRL_ULS_HMUTE) != 0U;
		if (!pwdn && amppd && hmute && uls) {
			c->saw_pwdn_clear_with_amppd_and_mute = true;
		}
		if (!pwdn && !amppd && hmute && uls) {
			c->saw_amppd_clear_with_mute = true;
		}
		if (!pwdn && !amppd && !hmute && uls) {
			c->saw_stop_ulshmute_before_ramp = true;
		}
		if (!pwdn && !amppd && hmute && uls && (c->regs[WUJI_AW88480_REG_SYSCTRL2] & WUJI_AW88480_VOL_MASK) == WUJI_AW88480_VOL_MUTE) {
			c->saw_stop_hmute_before_pwdn = true;
		}
	}
	if (reg == WUJI_AW88480_REG_SYSCTRL2) {
		uint16_t atten = (uint16_t)(val & WUJI_AW88480_VOL_MASK);
		if (atten < WUJI_AW88480_MIN_ATTEN_CAP) {
			c->ever_below_cap_atten = true;
		}
		if (atten < c->min_atten_written) {
			c->min_atten_written = atten;
		}
	}
	c->regs[reg] = val;
	fake_aw_update_sysst(c);
	return 0;
}

static void
fake_aw_delay(void *ctx, uint32_t us)
{
	struct fake_aw_chip *c = (struct fake_aw_chip *)ctx;
	c->total_delay_us += us;
}

static size_t
build_synthetic_acf(uint8_t *buf, size_t cap, uint16_t chip_id)
{
	memset(buf, 0, cap);
	/* 80-byte ACF header: ddt_num=2 at +0x38, hdr_offset=0x50 at +0x3C */
	wr_le32(buf + 0x38U, 2U);
	wr_le32(buf + 0x3CU, 0x50U);

	/* 2 x 96-byte DDT entries at 0x50..0x10F */
	const uint32_t data_off[2] = { 0x110U, 0x220U };
	const uint16_t slot_val[2] = { WUJI_AW88480_I2SCTRL2_LEFT, WUJI_AW88480_I2SCTRL2_RIGHT };
	const uint16_t tx_val[2]   = { 0x2460U, 0x2468U }; /* Intentionally has TXEN BIT(5) set to test sanitization! */

	for (uint32_t d = 0U; d < 2U; ++d) {
		uint8_t *dde = buf + 0x50U + d * 96U;
		memcpy(dde + 0x08U, "Music", 6U);
		wr_le32(dde + 0x28U, d);
		wr_le32(dde + 0x34U, chip_id);
		wr_le32(dde + 0x38U, 0x100U);
		wr_le32(dde + 0x3CU, data_off[d]);

		/* Multi-bin header (60 bytes) at data_off[d]: dtype = 0x2000 */
		uint8_t *mb = buf + data_off[d];
		wr_le32(mb + 0x08U, 0x2000U);
		/* bin_num = 1 at +60, rel_off = 0x14 (20) at +64 -> sub[0] at +0x50 */
		wr_le32(mb + 60U, 1U);
		wr_le32(mb + 64U, 0x14U);

		/* sub[0] at +0x50: 60-byte header + 7 (reg, val) pairs = 28 bytes */
		uint8_t *sub = mb + 0x50U;
		wr_le32(sub + 0x08U, 0x0000U); /* dtype = REG */
		wr_le32(sub + 0x2CU, 28U);     /* valid_data_len = 7 * 4 */
		wr_le32(sub + 0x30U, 60U);     /* valid_data_addr = 60 */
		wr_le32(sub + 0x34U, 7U);      /* reg_num = 7 */

		const uint16_t pairs[7][2] = {
			{ WUJI_AW88480_REG_ID,       0x55AAU }, /* Must be stripped by ACF parser! */
			{ WUJI_AW88480_REG_SYSCTRL,  0xD240U }, /* Must be forced SAFE_OFF by init! */
			{ WUJI_AW88480_REG_SYSCTRL2, 0xC021U }, /* Must be forced VOL_MUTE by init! */
			{ WUJI_AW88480_REG_I2SCTRL1, 0x24E8U },
			{ WUJI_AW88480_REG_I2SCTRL2, slot_val[d] },
			{ WUJI_AW88480_REG_I2SCTRL3, tx_val[d] }, /* TXEN BIT(5) must be cleared! */
			{ WUJI_AW88480_REG_NGCTRL,   0x0051U },
		};
		for (uint32_t i = 0U; i < 7U; ++i) {
			wr_le16(sub + 60U + i * 4U, pairs[i][0]);
			wr_le16(sub + 60U + i * 4U + 2U, pairs[i][1]);
		}
	}
	return 0x340U;
}

static void
test_aw88480_protocol(void)
{
	/* Volume & conservative -6.0 dB hard cap checks */
	CHECK(wuji_aw88480_clamp_atten(0U) == WUJI_AW88480_MIN_ATTEN_CAP);
	CHECK(wuji_aw88480_clamp_atten(47U) == WUJI_AW88480_MIN_ATTEN_CAP);
	CHECK(wuji_aw88480_clamp_atten(48U) == 48U);
	CHECK(wuji_aw88480_clamp_atten(256U) == 256U);
	CHECK(wuji_aw88480_clamp_atten(2000U) == WUJI_AW88480_VOL_MUTE);

	CHECK(wuji_aw88480_vol_pct_to_atten(0U) == WUJI_AW88480_VOL_MUTE);
	CHECK(wuji_aw88480_vol_pct_to_atten(100U) == WUJI_AW88480_MIN_ATTEN_CAP);
	uint16_t prev = wuji_aw88480_vol_pct_to_atten(1U);
	CHECK(prev == WUJI_AW88480_QUIET_FLOOR_ATTEN);
	for (uint8_t p = 2U; p <= 100U; ++p) {
		uint16_t cur = wuji_aw88480_vol_pct_to_atten(p);
		CHECK(cur <= prev && cur >= WUJI_AW88480_MIN_ATTEN_CAP);
		prev = cur;
	}

	/* Verify SYSST check/fault bitmask math: 0x0311 | 0x482A == 0x4B3B, NG ready == 0x0211, disjoint! */
	CHECK(WUJI_AW88480_SYSST_CHECK_MASK == 0x4B3BU);
	CHECK(WUJI_AW88480_SYSST_FULL_READY == 0x0311U);
	CHECK(WUJI_AW88480_SYSST_NG_READY   == 0x0211U);
	CHECK(WUJI_AW88480_SYSST_FAULT_MASK == 0x482AU);
	CHECK((WUJI_AW88480_SYSST_FULL_READY & WUJI_AW88480_SYSST_FAULT_MASK) == 0U);
	CHECK((WUJI_AW88480_SYSST_NG_READY & WUJI_AW88480_SYSST_FAULT_MASK) == 0U);

	/* I2SCTRL1 builder matches verified Wuji 48kHz/32-bit/64fs (0x24E8) */
	CHECK(wuji_aw88480_build_i2sctrl1(48000U, 32U) == WUJI_AW88480_I2SCTRL1_48K_32B);
	CHECK(wuji_aw88480_build_i2sctrl1(48000U, 24U) == WUJI_AW88480_I2SCTRL1_48K_24B);
	CHECK(wuji_aw88480_build_i2sctrl1(48000U, 16U) == WUJI_AW88480_I2SCTRL1_48K_16B);

	/* TLMM config builders: I2C has I2C_PULL BIT(13); RST has OE BIT(9) and NEVER EGPIO BIT(12)! */
	uint32_t i2c_ctl = wuji_aud_tlmm_build_i2c_cfg(0U, 1U);
	CHECK((i2c_ctl & WUJI_AUD_TLMM_I2C_PULL_BIT) != 0U);
	CHECK(((i2c_ctl >> 2) & 0xFU) == 1U);
	CHECK((i2c_ctl & 0x3U) == WUJI_AUD_TLMM_PULL_UP);
	CHECK((i2c_ctl & WUJI_AUD_TLMM_OE_BIT) == 0U);

	uint32_t rst_ctl = wuji_aud_tlmm_build_rst_cfg(WUJI_AUD_TLMM_EGPIO_ENABLE | WUJI_AUD_TLMM_I2C_PULL_BIT);
	CHECK((rst_ctl & WUJI_AUD_TLMM_OE_BIT) != 0U);
	CHECK((rst_ctl & WUJI_AUD_TLMM_EGPIO_ENABLE) == 0U);
	CHECK((rst_ctl & WUJI_AUD_TLMM_I2C_PULL_BIT) == 0U);

	/* Fake Left chip (0x34) normal lifecycle */
	struct fake_aw_chip chip;
	fake_aw_init(&chip, WUJI_AW88480_ADDR_LEFT);

	struct wuji_aw88480_bus_ops bus = { &chip, fake_aw_rd16, fake_aw_wr16, fake_aw_delay };
	struct wuji_aw88480_dev dev;
	wuji_aw88480_dev_setup(&dev, WUJI_AW88480_ADDR_LEFT, 0U, &bus);

	/* Wrong chip ID must be rejected */
	chip.regs[WUJI_AW88480_REG_ID] = 0x2308U; /* AW88461, NOT AW88480! */
	CHECK(wuji_aw88480_probe(&dev) == WUJI_AWPA_ERR_NODEV);
	chip.regs[WUJI_AW88480_REG_ID] = WUJI_AW88480_CHIP_ID;
	CHECK(wuji_aw88480_probe(&dev) == 0);
	CHECK(dev.chip_id == WUJI_AW88480_CHIP_ID && dev.state == WUJI_AW88480_ST_PROBED);

	/* Init without ACF -> open deterministic verified registers held in safe standby */
	CHECK(wuji_aw88480_init(&dev, NULL, 32U) == 0);
	CHECK(chip.srst_count == 1U);
	CHECK(chip.regs[WUJI_AW88480_REG_SYSINTM] == WUJI_AW88480_SYSINTM_MASK_ALL);
	CHECK(chip.regs[WUJI_AW88480_REG_I2SCTRL1] == WUJI_AW88480_I2SCTRL1_48K_32B);
	CHECK(chip.regs[WUJI_AW88480_REG_I2SCTRL2] == WUJI_AW88480_I2SCTRL2_LEFT);
	CHECK((chip.regs[WUJI_AW88480_REG_I2SCTRL3] & WUJI_AW88480_I2SCTRL3_TXEN) == 0U);
	CHECK(chip.regs[WUJI_AW88480_REG_NGCTRL] == WUJI_AW88480_NGCTRL_DEFAULT);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL2] & WUJI_AW88480_VOL_MASK) == WUJI_AW88480_VOL_MUTE);
	CHECK(dev.state == WUJI_AW88480_ST_STANDBY);

	/* Set volume to 100% (must clamp to -6.0 dB = 48 steps) and start on live BCLK */
	CHECK(wuji_aw88480_set_volume_pct(&dev, 100U) == 0);
	CHECK(dev.target_atten == WUJI_AW88480_MIN_ATTEN_CAP);
	CHECK(wuji_aw88480_start(&dev) == 0);
	CHECK(dev.state == WUJI_AW88480_ST_RUNNING);
	CHECK(chip.saw_pwdn_clear_with_amppd_and_mute);
	CHECK(chip.saw_amppd_clear_with_mute);
	CHECK(!chip.ever_below_cap_atten);
	CHECK(chip.min_atten_written == WUJI_AW88480_MIN_ATTEN_CAP);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == 0U);

	/* Attempt raw set_atten(0): MUST stay >= 48 (-6.0 dB hard cap!) */
	CHECK(wuji_aw88480_set_atten(&dev, 0U) == 0);
	CHECK(!chip.ever_below_cap_atten);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL2] & WUJI_AW88480_VOL_MASK) == WUJI_AW88480_MIN_ATTEN_CAP);

	/* Mute & unmute */
	CHECK(wuji_aw88480_set_mute(&dev, true) == 0);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_HMUTE) != 0U);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL2] & WUJI_AW88480_VOL_MASK) == WUJI_AW88480_VOL_MUTE);
	CHECK(wuji_aw88480_set_mute(&dev, false) == 0);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_HMUTE) == 0U);

	/* Click-free stop verifies ULS_HMUTE -> ramp -> HMUTE -> 10ms -> AMPPD|PWDN */
	uint32_t delay_before_stop = chip.total_delay_us;
	CHECK(wuji_aw88480_stop(&dev) == 0);
	CHECK(dev.state == WUJI_AW88480_ST_STANDBY);
	CHECK(chip.saw_stop_ulshmute_before_ramp);
	CHECK(chip.saw_stop_hmute_before_pwdn);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);
	CHECK(chip.total_delay_us - delay_before_stop >= WUJI_AW88480_STOP_MUTE_US);

	/* Start without live BCLK -> PLL lock timeout MUST auto-power-down & set FAULT! */
	chip.bclk_live = false;
	CHECK(wuji_aw88480_start(&dev) == WUJI_AWPA_ERR_TIMEDOUT);
	CHECK(dev.state == WUJI_AW88480_ST_FAULT);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);

	/* Live Wuji hardware fix23 regression: NGCTRL=0x0051 (Noise Gate ON) + silence -> SYSST=0x0215 (SWS=0)!
	 * Must SUCCEED and unmute (matching stock aw882xx_dlkm.ko aw_dev_sysst_check 0x68b8..0x6998)! */
	chip.bclk_live = true;
	chip.silence_sws_off = true;
	chip.regs[WUJI_AW88480_REG_NGCTRL] = WUJI_AW88480_NGCTRL_DEFAULT; /* 0x0051 */
	CHECK(wuji_aw88480_start(&dev) == 0);
	CHECK(dev.state == WUJI_AW88480_ST_RUNNING);
	CHECK(dev.last_sysst == 0x0215U && dev.last_fault_mask == 0U);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == 0U);
	CHECK(wuji_aw88480_stop(&dev) == 0);

	/* When Noise Gate is OFF (NGCTRL BIT(0)==0), SWS=0 MUST timeout (-110) and safe-off! */
	chip.regs[WUJI_AW88480_REG_NGCTRL] = 0x0050U;
	CHECK(wuji_aw88480_start(&dev) == WUJI_AWPA_ERR_TIMEDOUT);
	CHECK(dev.state == WUJI_AW88480_ST_FAULT);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);

	/* When Noise Gate is ON but a fault bit (NOCLKS=0x0020) asserts during start -> MUST fail FAULT! */
	chip.regs[WUJI_AW88480_REG_NGCTRL] = WUJI_AW88480_NGCTRL_DEFAULT;
	chip.inject_fault = WUJI_AW88480_SYSST_NOCLKS;
	CHECK(wuji_aw88480_start(&dev) == WUJI_AWPA_ERR_FAULT);
	CHECK(dev.state == WUJI_AW88480_ST_FAULT && dev.last_fault_mask == WUJI_AW88480_SYSST_NOCLKS);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);
	chip.inject_fault = 0U;
	chip.silence_sws_off = false;

	/* Runtime fault injection (OTHS/OCDS) -> check_health MUST auto-shutdown speaker! */
	chip.bclk_live = true;
	CHECK(wuji_aw88480_start(&dev) == 0);
	CHECK(dev.state == WUJI_AW88480_ST_RUNNING);
	chip.inject_fault = 0x0020U; /* fault bit inside 0x4B3B */
	uint16_t st = 0U, flt = 0U;
	CHECK(wuji_aw88480_check_health(&dev, &st, &flt) == WUJI_AWPA_ERR_FAULT);
	CHECK(flt == 0x0020U && dev.state == WUJI_AW88480_ST_FAULT);
	CHECK((chip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);

	/* Synthetic ACF v1.0.0.0 multi-bin parser + sanitization test */
	uint8_t acf_buf[1024];
	size_t acf_len = build_synthetic_acf(acf_buf, sizeof(acf_buf), WUJI_AW88480_CHIP_ID);
	struct wuji_aw88480_acf_profile prof_l, prof_r;
	CHECK(wuji_aw88480_acf_extract_music(acf_buf, acf_len, 0U, &prof_l) == 0);
	CHECK(wuji_aw88480_acf_extract_music(acf_buf, acf_len, 1U, &prof_r) == 0);
	CHECK(prof_l.reg_count == 6U && prof_r.reg_count == 6U); /* reg 0x00 stripped! */
	/* Truncated / wrong chip_id ACF must be rejected */
	CHECK(wuji_aw88480_acf_extract_music(acf_buf, 64U, 0U, &prof_l) == WUJI_AWPA_ERR_INVAL);
	uint8_t bad_acf[1024];
	size_t bad_len = build_synthetic_acf(bad_acf, sizeof(bad_acf), 0x2308U);
	CHECK(wuji_aw88480_acf_extract_music(bad_acf, bad_len, 0U, &prof_l) == WUJI_AWPA_ERR_NODEV);

	/* Apply ACF profile to Right amp (0x37): verifies SAFE_OFF, VOL_MUTE, and TXEN=0 enforced! */
	struct fake_aw_chip rchip;
	fake_aw_init(&rchip, WUJI_AW88480_ADDR_RIGHT);
	struct wuji_aw88480_bus_ops rbus = { &rchip, fake_aw_rd16, fake_aw_wr16, fake_aw_delay };
	struct wuji_aw88480_dev rdev;
	wuji_aw88480_dev_setup(&rdev, WUJI_AW88480_ADDR_RIGHT, 1U, &rbus);
	CHECK(wuji_aw88480_init(&rdev, &prof_r, 32U) == 0);
	CHECK(rdev.acf_regs_applied == 6U);
	CHECK(rchip.regs[WUJI_AW88480_REG_I2SCTRL2] == WUJI_AW88480_I2SCTRL2_RIGHT);
	CHECK((rchip.regs[WUJI_AW88480_REG_I2SCTRL3] & WUJI_AW88480_I2SCTRL3_TXEN) == 0U);
	CHECK((rchip.regs[WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);
	CHECK((rchip.regs[WUJI_AW88480_REG_SYSCTRL2] & WUJI_AW88480_VOL_MASK) == WUJI_AW88480_VOL_MUTE);
}

/* =========================================================================
 * 3. Full SM8850 QUP1 SE4 + TLMM + GCC + GENI I2C Dual-Amp Hardware Layer
 * ========================================================================= */

struct mock_pin {
	uint32_t ctl;
	uint32_t io;
	bool     io_written_before_oe;
	bool     saw_oe;
	bool     saw_egpio_enable;
};

struct mock_se4_platform {
	uint32_t gcc_52008;
	uint32_t gcc_52010;
	uint32_t gcc_rcg_cfg;
	uint32_t gcc_rcg_cmd;

	struct mock_pin pin_sda;
	struct mock_pin pin_scl;
	struct mock_pin pin_rst_l;
	struct mock_pin pin_rst_r;
	struct mock_pin pin_mi2s[4];

	/* Mock GENI SE4 state */
	uint32_t se_regs[0x1000 / 4];
	uint8_t  tx_buf[16];
	uint32_t tx_need;
	uint32_t tx_have;
	uint8_t  rx_buf[16];
	uint32_t rx_len;
	uint32_t rx_pos;
	uint8_t  cur_slave;
	uint8_t  cur_reg;
	bool     cur_reg_valid;

	struct fake_aw_chip left;
	struct fake_aw_chip right;
	uint32_t total_delay_us;
};

static struct fake_aw_chip *
pick_chip(struct mock_se4_platform *p, uint8_t addr)
{
	if (addr == WUJI_AW88480_ADDR_LEFT && p->left.present)  return &p->left;
	if (addr == WUJI_AW88480_ADDR_RIGHT && p->right.present) return &p->right;
	return NULL;
}

static uint32_t
mock_gcc_rd(void *ctx, uint32_t off)
{
	struct mock_se4_platform *p = (struct mock_se4_platform *)ctx;
	if (off == WUJI_GCC_VOTE_REG_52008) return p->gcc_52008;
	if (off == WUJI_GCC_VOTE_REG_52010) return p->gcc_52010;
	if (off == WUJI_AUD_GCC_RCG_CFG)    return p->gcc_rcg_cfg;
	if (off == WUJI_AUD_GCC_RCG_CMD)    return p->gcc_rcg_cmd;
	/* CBCRs report CLK_OFF=0 once corresponding vote bit is set */
	if (off == WUJI_AUD_GCC_CBCR_M_AXI)   return (p->gcc_52008 & WUJI_GCC_52008_QUP1_M_AXI_BIT) ? 0U : WUJI_AUD_GCC_CBCR_CLK_OFF;
	if (off == WUJI_AUD_GCC_CBCR_S_AHB)   return (p->gcc_52008 & WUJI_GCC_52008_QUP1_S_AHB_BIT) ? 0U : WUJI_AUD_GCC_CBCR_CLK_OFF;
	if (off == WUJI_AUD_GCC_CBCR_CORE)    return (p->gcc_52008 & WUJI_GCC_52008_QUP1_CORE_BIT) ? 0U : WUJI_AUD_GCC_CBCR_CLK_OFF;
	if (off == WUJI_AUD_GCC_CBCR_CORE_2X) return (p->gcc_52008 & WUJI_GCC_52008_QUP1_CORE_2X_BIT) ? 0U : WUJI_AUD_GCC_CBCR_CLK_OFF;
	if (off == WUJI_AUD_GCC_CBCR_SE4)     return (p->gcc_52008 & WUJI_GCC_52008_QUP1_SE4_BIT) ? 0U : WUJI_AUD_GCC_CBCR_CLK_OFF;
	return 0U;
}

static void
mock_gcc_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_se4_platform *p = (struct mock_se4_platform *)ctx;
	if (off == WUJI_GCC_VOTE_REG_52008) p->gcc_52008 = val;
	else if (off == WUJI_AUD_GCC_RCG_CFG) p->gcc_rcg_cfg = val;
	else if (off == WUJI_AUD_GCC_RCG_CMD) p->gcc_rcg_cmd = val & ~WUJI_AUD_GCC_RCG_UPDATE;
}

static uint32_t
mock_pin_rd(void *ctx, uint32_t off)
{
	struct mock_pin *pin = (struct mock_pin *)ctx;
	return (off == WUJI_AUD_TLMM_IO_OFF) ? pin->io : pin->ctl;
}

static void
mock_pin_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_pin *pin = (struct mock_pin *)ctx;
	if (off == WUJI_AUD_TLMM_IO_OFF) {
		if (!pin->saw_oe) {
			pin->io_written_before_oe = true;
		}
		pin->io = val;
	} else {
		if ((val & WUJI_AUD_TLMM_OE_BIT) != 0U) {
			pin->saw_oe = true;
		}
		if ((val & WUJI_AUD_TLMM_EGPIO_ENABLE) != 0U) {
			pin->saw_egpio_enable = true;
		}
		pin->ctl = val;
	}
}

static uint32_t
mock_se4_rd(void *ctx, uint32_t off)
{
	struct mock_se4_platform *p = (struct mock_se4_platform *)ctx;
	if (off == WUJI_GENI_FW_REVISION_RO) {
		return (WUJI_GENI_PROTO_I2C << WUJI_GENI_FW_PROTO_SHIFT) | 0x02U;
	}
	if (off == WUJI_GENI_SE_HW_PARAM_0) {
		return (16U << 16) | (32U << 24); /* depth=16 words, width=32 bits */
	}
	if (off == WUJI_GENI_RX_FIFOn) {
		uint32_t word = 0U;
		for (uint32_t b = 0U; b < 4U && p->rx_pos < p->rx_len; ++b) {
			word |= ((uint32_t)p->rx_buf[p->rx_pos++] << (8U * b));
		}
		if (p->rx_pos >= p->rx_len) {
			p->se_regs[WUJI_GENI_RX_FIFO_STATUS / 4U] = 0U;
		}
		return word;
	}
	return p->se_regs[off / 4U];
}

static void
mock_se4_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_se4_platform *p = (struct mock_se4_platform *)ctx;
	if (off == WUJI_GENI_M_IRQ_CLEAR) {
		p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] &= ~val;
		return;
	}
	if (off == WUJI_GENI_TX_FIFOn) {
		for (uint32_t b = 0U; b < 4U && p->tx_have < p->tx_need; ++b) {
			p->tx_buf[p->tx_have++] = (uint8_t)((val >> (8U * b)) & 0xFFU);
		}
		if (p->tx_have >= p->tx_need) {
			struct fake_aw_chip *c = pick_chip(p, p->cur_slave);
			if (!c) {
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] |= WUJI_GENI_M_GP_IRQ_0_NACK | WUJI_GENI_M_CMD_DONE;
			} else {
				if (p->tx_need == 1U) {
					p->cur_reg = p->tx_buf[0];
					p->cur_reg_valid = true;
				} else if (p->tx_need == 3U) {
					uint16_t v = (uint16_t)(((uint16_t)p->tx_buf[1] << 8) | p->tx_buf[2]);
					(void)fake_aw_wr16(c, p->cur_slave, p->tx_buf[0], v);
				}
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] |= WUJI_GENI_M_CMD_DONE;
			}
			p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] &= ~WUJI_GENI_M_TX_FIFO_WM;
		}
		return;
	}
	if (off == WUJI_GENI_M_CMD0) {
		uint32_t opcode = (val >> WUJI_GENI_M_OPCODE_SHIFT) & 0x1FU;
		uint8_t  slave  = (uint8_t)((val >> WUJI_GENI_I2C_SLV_ADDR_SHIFT) & 0x7FU);
		p->cur_slave = slave;
		if (opcode == WUJI_GENI_I2C_OP_WRITE) {
			p->tx_need = p->se_regs[WUJI_GENI_I2C_TX_TRANS_LEN / 4U];
			p->tx_have = 0U;
			p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] = WUJI_GENI_M_TX_FIFO_WM;
		} else if (opcode == WUJI_GENI_I2C_OP_READ) {
			uint32_t rxlen = p->se_regs[WUJI_GENI_I2C_RX_TRANS_LEN / 4U];
			struct fake_aw_chip *c = pick_chip(p, slave);
			if (!c) {
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] = WUJI_GENI_M_GP_IRQ_0_NACK | WUJI_GENI_M_CMD_DONE;
			} else {
				uint16_t regv = 0U;
				(void)fake_aw_rd16(c, slave, p->cur_reg, &regv);
				p->rx_buf[0] = (uint8_t)((regv >> 8) & 0xFFU);
				p->rx_buf[1] = (uint8_t)(regv & 0xFFU);
				p->rx_len = rxlen;
				p->rx_pos = 0U;
				uint32_t wc = (rxlen + 3U) / 4U;
				uint32_t lv = (rxlen % 4U) ? (rxlen % 4U) : 4U;
				p->se_regs[WUJI_GENI_RX_FIFO_STATUS / 4U] =
					WUJI_GENI_RX_LAST | (lv << WUJI_GENI_RX_LAST_VALID_SHIFT) | wc;
				p->se_regs[WUJI_GENI_M_IRQ_STATUS / 4U] = WUJI_GENI_M_RX_FIFO_LAST | WUJI_GENI_M_CMD_DONE;
			}
		}
		return;
	}
	p->se_regs[off / 4U] = val;
}

static void
mock_plat_delay(void *ctx, uint32_t us)
{
	struct mock_se4_platform *p = (struct mock_se4_platform *)ctx;
	p->total_delay_us += us;
}

static void
test_aw88480_hw_layer(void)
{
	struct mock_se4_platform plat;
	memset(&plat, 0, sizeof(plat));
	plat.gcc_52008 = WUJI_GCC_52008_PCIE0_BITS | WUJI_GCC_52008_QUP1_SE6_BIT; /* Wi-Fi & Haptics live! */
	fake_aw_init(&plat.left, WUJI_AW88480_ADDR_LEFT);
	fake_aw_init(&plat.right, WUJI_AW88480_ADDR_RIGHT);

	volatile uint32_t owner_word = WUJI_GCC_OWNER_NONE;
	struct wuji_aw88480_hw_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.gcc        = (struct wuji_aud_reg_io){ &plat, mock_gcc_rd, mock_gcc_wr };
	ops.se4        = (struct wuji_aud_reg_io){ &plat, mock_se4_rd, mock_se4_wr };
	ops.tlmm_sda   = (struct wuji_aud_reg_io){ &plat.pin_sda, mock_pin_rd, mock_pin_wr };
	ops.tlmm_scl   = (struct wuji_aud_reg_io){ &plat.pin_scl, mock_pin_rd, mock_pin_wr };
	ops.tlmm_rst_l = (struct wuji_aud_reg_io){ &plat.pin_rst_l, mock_pin_rd, mock_pin_wr };
	ops.tlmm_rst_r = (struct wuji_aud_reg_io){ &plat.pin_rst_r, mock_pin_rd, mock_pin_wr };
	for (unsigned i = 0U; i < 4U; ++i) {
		ops.tlmm_mi2s[i] = (struct wuji_aud_reg_io){ &plat.pin_mi2s[i], mock_pin_rd, mock_pin_wr };
	}
	ops.delay_us       = mock_plat_delay;
	ops.delay_ctx      = &plat;
	ops.gcc_owner_word = &owner_word;

	struct wuji_aw88480_hw hw;
	wuji_aw88480_hw_init_struct(&hw, &ops);

	uint8_t acf_buf[1024];
	size_t acf_len = build_synthetic_acf(acf_buf, sizeof(acf_buf), WUJI_AW88480_CHIP_ID);
	CHECK(wuji_aw88480_hw_bringup(&hw, false, acf_buf, acf_len, 32U) == 0);
	CHECK(hw.ready_mask == WUJI_AUD_CH_BOTH);
	CHECK(hw.left.chip_id == WUJI_AW88480_CHIP_ID && hw.right.chip_id == WUJI_AW88480_CHIP_ID);
	CHECK(hw.left.acf_regs_applied == 6U && hw.right.acf_regs_applied == 6U);

	/* Verify active-low reset GPIO 114 & 69: IO written BEFORE OE, NO EGPIO BIT(12), ends HIGH! */
	CHECK(plat.pin_rst_l.io_written_before_oe && plat.pin_rst_r.io_written_before_oe);
	CHECK(!plat.pin_rst_l.saw_egpio_enable && !plat.pin_rst_r.saw_egpio_enable);
	CHECK((plat.pin_rst_l.io & WUJI_AUD_TLMM_IO_OUT_BIT) != 0U);
	CHECK((plat.pin_rst_r.io & WUJI_AUD_TLMM_IO_OUT_BIT) != 0U);

	/* Configure Primary MI2S pins (GPIO 122..125 -> 0xC4 active, 0x01 sleep) */
	CHECK(wuji_aw88480_hw_configure_mi2s_pins(&hw, true) == 0);
	for (unsigned i = 0U; i < 4U; ++i) {
		CHECK(plat.pin_mi2s[i].ctl == WUJI_AUD_TLMM_MI2S_ACTIVE_CTL);
	}

	/* Start both amps, set volume 75%, stop, teardown */
	CHECK(wuji_aw88480_hw_set_volume(&hw, 75U) == 0);
	CHECK(wuji_aw88480_hw_start_amps(&hw) == 0);
	CHECK(hw.left.state == WUJI_AW88480_ST_RUNNING && hw.right.state == WUJI_AW88480_ST_RUNNING);
	CHECK(wuji_aw88480_hw_stop_amps(&hw) == 0);
	CHECK(hw.left.state == WUJI_AW88480_ST_STANDBY && hw.right.state == WUJI_AW88480_ST_STANDBY);

	wuji_aw88480_hw_teardown(&hw);
	CHECK(!hw.clocks_enabled && !hw.i2c.initialized);
	/* Wi-Fi PCIe0, Haptics SE6, AND QUP1_COMMON (needed by Haptics!) MUST remain voted! */
	CHECK((plat.gcc_52008 & WUJI_GCC_52008_PCIE0_BITS) == WUJI_GCC_52008_PCIE0_BITS);
	CHECK((plat.gcc_52008 & WUJI_GCC_52008_QUP1_SE6_BIT) != 0U);
	CHECK((plat.gcc_52008 & WUJI_GCC_52008_QUP1_COMMON) == WUJI_GCC_52008_QUP1_COMMON);
	CHECK((plat.gcc_52008 & WUJI_GCC_52008_QUP1_SE4_BIT) == 0U);
}

/* =========================================================================
 * 4. AudioReach GPR v2 + Primary MI2S RX SD1 + Apps-SMMU + DMA Ring Tests
 * ========================================================================= */

static unsigned
scan_ar_params(const uint8_t *pkt, uint32_t len, uint32_t *iid, uint32_t *id, uint32_t *off, unsigned max_n)
{
	uint32_t payload_sz = rd_le32(pkt + 24U + 12U);
	CHECK(24U + 16U + payload_sz == len);
	uint32_t at = 24U + 16U;
	unsigned n = 0U;
	while (at < len) {
		CHECK(at + 16U <= len && n < max_n);
		iid[n] = rd_le32(pkt + at + 0U);
		id[n]  = rd_le32(pkt + at + 4U);
		uint32_t psz = rd_le32(pkt + at + 8U);
		off[n] = at + 16U;
		CHECK(off[n] + psz <= len);
		at = off[n] + psz;
		n++;
	}
	return n;
}

static uint32_t
make_adsp_reply(uint8_t *out, const uint8_t *query, uint32_t opcode, const uint32_t *words, unsigned nwords)
{
	struct wuji_gpr_packet q, r;
	CHECK(wuji_gpr_decode(query, WUJI_GPR_HEADER_BYTES, &q) == WUJI_GPR_OK);
	memset(&r, 0, sizeof(r));
	r.dst_domain = q.src_domain;
	r.src_domain = q.dst_domain;
	r.src_port   = q.dst_port;
	r.dst_port   = q.src_port;
	r.token      = q.token;
	r.opcode     = opcode;
	return wuji_gpr_encode(out, WUJI_GPR_MAX_PACKET, &r, words, nwords * 4U);
}

static void
test_gpr_and_audioreach(void)
{
	uint8_t buf[WUJI_GPR_MAX_PACKET], q[WUJI_GPR_HEADER_BYTES], ans[WUJI_GPR_MAX_PACKET];
	struct wuji_gpr_packet p, d;

	/* Exact 24-byte GPR header wire encoding */
	memset(&p, 0, sizeof(p));
	p.dst_domain = WUJI_GPR_DOMAIN_ADSP;
	p.src_domain = WUJI_GPR_DOMAIN_APPS;
	p.src_port   = WUJI_GPR_CLIENT_PORT;
	p.dst_port   = WUJI_GPR_PORT_APM;
	p.token      = 0x1234U;
	p.opcode     = WUJI_GPR_OP_APM_GET_SPF_STATE;
	const uint8_t expect[24] = {
		0x60, 0x18, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00,
		0x01, 0x20, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x34, 0x12, 0x00, 0x00, 0x21, 0x10, 0x00, 0x01
	};
	CHECK(wuji_gpr_encode(buf, sizeof(buf), &p, NULL, 0U) == 24U);
	CHECK(memcmp(buf, expect, 24U) == 0);
	CHECK(wuji_gpr_decode(buf, 24U, &d) == WUJI_GPR_OK && d.token == 0x1234U && d.payload_bytes == 0U);
	CHECK(wuji_gpr_decode(buf, 23U, &d) == WUJI_GPR_SHORT);
	buf[0] = 0x61U;
	CHECK(wuji_gpr_decode(buf, 24U, &d) == WUJI_GPR_BAD_VERSION);
	buf[0] = 0x50U;
	CHECK(wuji_gpr_decode(buf, 24U, &d) == WUJI_GPR_BAD_HEADER);

	/* SPF readiness state machine: not-ready -> timeout -> stale-ignored -> error -> ready */
	struct wuji_gpr_spf_probe spf;
	wuji_gpr_spf_init(&spf, WUJI_GPR_CLIENT_PORT, 5U);
	CHECK(wuji_gpr_spf_next(&spf, q) == 24U && spf.state == WUJI_SPF_WAITING);
	CHECK(wuji_gpr_spf_next(&spf, q) == 0U);
	uint32_t w0 = 0U, w1 = 1U;
	uint32_t n = make_adsp_reply(ans, q, WUJI_GPR_OP_APM_SPF_STATE, &w0, 1U);
	CHECK(wuji_gpr_spf_receive(&spf, ans, n) == WUJI_SPF_EV_NOT_READY && spf.state == WUJI_SPF_IDLE);
	CHECK(wuji_gpr_spf_next(&spf, q) == 24U);
	CHECK(wuji_gpr_spf_receive(&spf, ans, n) == WUJI_SPF_EV_IGNORED); /* stale token 1 */
	CHECK(wuji_gpr_spf_timeout(&spf) == WUJI_SPF_EV_IGNORED && spf.timeouts == 1U && spf.state == WUJI_SPF_IDLE);
	CHECK(wuji_gpr_spf_next(&spf, q) == 24U);
	uint32_t err_pair[2] = { WUJI_GPR_OP_APM_GET_SPF_STATE, 0x0BU };
	n = make_adsp_reply(ans, q, WUJI_GPR_OP_BASIC_RESULT, err_pair, 2U);
	CHECK(wuji_gpr_spf_receive(&spf, ans, n) == WUJI_SPF_EV_ERROR && spf.errors == 1U);
	CHECK(wuji_gpr_spf_next(&spf, q) == 24U);
	n = make_adsp_reply(ans, q, WUJI_GPR_OP_APM_SPF_STATE, &w1, 1U);
	CHECK(wuji_gpr_spf_receive(&spf, ans, n) == WUJI_SPF_EV_READY && spf.state == WUJI_SPF_READY);

	/* AudioReach Speaker Device Config: VERIFY Wuji Primary MI2S RX SD1! */
	uint32_t iid[8], id[8], off[8];
	const struct wuji_ar_format hw32 = { 48000U, 32U, 2U };
	const struct wuji_ar_format st16 = { 48000U, 16U, 2U };
	const struct wuji_ar_format st24 = { 48000U, 24U, 2U };

	n = wuji_ar_open_speaker_device(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 1U);
	CHECK(n > 0U && n <= WUJI_GPR_MAX_PACKET);
	CHECK(scan_ar_params(buf, n, iid, id, off, 8U) == 5U);

	n = wuji_ar_config_speaker_device(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 2U, &hw32);
	CHECK(n > 0U && n <= WUJI_GPR_MAX_PACKET);
	CHECK(scan_ar_params(buf, n, iid, id, off, 8U) == 3U);
	CHECK(iid[0] == WUJI_AR_IID_SPEAKER_I2S && id[0] == 0x08001019U); /* PARAM_I2S_INTF */
	CHECK(rd_le32(buf + off[0] + 0U) == WUJI_AR_LPAIF_TYPE_LPAIF);    /* 0 = LPAIF */
	CHECK(rd_le32(buf + off[0] + 4U) == WUJI_AR_I2S_INTF_PRIMARY);    /* 0 = I2S_PRIMARY! */
	CHECK(rd_le16(buf + off[0] + 8U) == WUJI_AR_I2S_SD_LINE_SD1);     /* 2 = SD1 (GPIO 124)! */
	CHECK(rd_le16(buf + off[0] + 10U) == WUJI_AR_WS_SRC_INTERNAL);    /* 1 = WS_INTERNAL! */
	CHECK(id[1] == 0x08001017U);                                      /* PARAM_HW_EP_MF */
	CHECK(rd_le32(buf + off[1] + 0U) == 48000U && rd_le16(buf + off[1] + 4U) == 32U && rd_le16(buf + off[1] + 6U) == 2U);

	/* Playback Stream Open & Config (16->32 and 24->32) */
	n = wuji_ar_open_playback_stream(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 3U);
	CHECK(n > 0U && n <= WUJI_GPR_MAX_PACKET && scan_ar_params(buf, n, iid, id, off, 8U) == 5U);
	n = wuji_ar_config_playback_stream(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 4U, &st16, &hw32);
	CHECK(n > 0U && scan_ar_params(buf, n, iid, id, off, 8U) == 2U);
	CHECK(iid[0] == WUJI_AR_IID_PLAY_DEC && rd_le16(buf + off[0] + 12U) == 16U);
	CHECK(iid[1] == WUJI_AR_IID_PLAY_CNV && rd_le16(buf + off[1] + 12U) == 32U);
	n = wuji_ar_config_playback_shmem(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 5U, &st24);
	CHECK(n > 0U && wuji_gpr_decode(buf, n, &d) == WUJI_GPR_OK && d.dst_port == WUJI_AR_IID_PLAY_SHMEM);
	CHECK(scan_ar_params(buf, n, iid, id, off, 8U) == 1U && id[0] == 0x0800100CU);
	CHECK(rd_le32(buf + off[0] + 12U) == 48000U && rd_le16(buf + off[0] + 16U) == 24U && rd_le16(buf + off[0] + 22U) == 23U);

	/* Graph commands, MEM_MAP (0x1_D000_0000), MEM_UNMAP, WRITE, PRM PRI_MI2S_IBIT */
	n = wuji_ar_graph_command(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 6U, WUJI_AR_OP_GRAPH_START, WUJI_AR_SG_PLAY);
	CHECK(n == 24U + 16U + 24U);
	uint64_t dsp_pa = wuji_ar_encode_dsp_addr(WUJI_AR_DMA_PA_DEFAULT);
	CHECK(dsp_pa == 0x1D0000000ULL);
	n = wuji_ar_mem_map(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 7U, dsp_pa, WUJI_AR_DMA_SIZE);
	CHECK(n == 24U + 20U + 16U && rd_le32(buf + 32U) == 0xD0000000U && rd_le32(buf + 36U) == 1U && rd_le32(buf + 40U) == 65536U);
	n = wuji_ar_mem_unmap(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 8U, 0x42U);
	CHECK(n == 24U + 4U + 16U && rd_le32(buf + 24U) == 0x42U);
	n = wuji_ar_write(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 9U, dsp_pa + 1920U, 0x42U, 1920U);
	CHECK(n == 24U + 44U && rd_le32(buf + 24U) == 0xD0000780U && rd_le32(buf + 28U) == 1U && rd_le32(buf + 36U) == 1920U);
	n = wuji_ar_prm_clock(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 10U,
	                      WUJI_AR_CLK_ID_PRI_MI2S_IBIT, WUJI_AR_PRI_MI2S_IBIT_HZ, 1U /* COUPLE_NO */);
	CHECK(n > 0U && wuji_gpr_decode(buf, n, &d) == WUJI_GPR_OK);
	CHECK(d.src_port == WUJI_GPR_CLIENT_PORT && d.dst_port == WUJI_AR_PRM_IID && d.opcode == WUJI_AR_OP_PRM_REQUEST);
	CHECK(rd_le32(buf + 60U) == 0x1000U && rd_le32(buf + 64U) == 3072000U && rd_le32(buf + 68U) == 1U);
	n = wuji_ar_prm_clock(buf, sizeof(buf), WUJI_GPR_CLIENT_PORT, 11U,
	                      WUJI_AR_CLK_ID_PRI_MI2S_IBIT, 0U, 0U);
	CHECK(n > 0U && wuji_gpr_decode(buf, n, &d) == WUJI_GPR_OK &&
	      d.src_port == WUJI_GPR_CLIENT_PORT && d.dst_port == WUJI_AR_PRM_IID &&
	      d.opcode == WUJI_AR_OP_PRM_RELEASE);

	/* Answer parsing */
	struct wuji_ar_answer a;
	struct wuji_gpr_packet rp;
	memset(&rp, 0, sizeof(rp));
	rp.dst_domain = WUJI_GPR_DOMAIN_APPS; rp.src_domain = WUJI_GPR_DOMAIN_ADSP;
	rp.src_port = WUJI_AR_APM_IID; rp.dst_port = WUJI_GPR_CLIENT_PORT; rp.token = 7U;
	rp.opcode = WUJI_AR_OP_MEM_MAP_DONE;
	uint32_t mwords[4] = { 0xCAFEU, 0U, 0U, 0U };
	n = wuji_gpr_encode(buf, sizeof(buf), &rp, mwords, 4U);
	CHECK(wuji_ar_parse(buf, n, &a) == WUJI_AR_ANS_MAPPED && a.handle == 0xCAFEU);
	rp.opcode = WUJI_AR_OP_PRM_REQUEST_DONE;
	mwords[0] = WUJI_AR_OP_PRM_REQUEST; mwords[1] = 0U;
	n = wuji_gpr_encode(buf, sizeof(buf), &rp, mwords, 8U);
	CHECK(wuji_ar_parse(buf, n, &a) == WUJI_AR_ANS_PRM_DONE && a.status == 0U);
	rp.opcode = WUJI_AR_OP_PRM_RELEASE_DONE;
	mwords[0] = 0U;
	n = wuji_gpr_encode(buf, sizeof(buf), &rp, mwords, 4U);
	CHECK(wuji_ar_parse(buf, n, &a) == WUJI_AR_ANS_PRM_DONE && a.status == 0U);
	rp.opcode = WUJI_AR_OP_WRITE_DONE;
	mwords[0] = 0xD0000000U; mwords[1] = 1U; mwords[2] = 0xCAFEU; mwords[3] = 0U;
	n = wuji_gpr_encode(buf, sizeof(buf), &rp, mwords, 16U);
	CHECK(wuji_ar_parse(buf, n, &a) == WUJI_AR_ANS_WRITE_DONE && a.address == 0x1D0000000ULL && a.handle == 0xCAFEU && a.status == 0U);
}

static void
test_smmu_and_dma_ring(void)
{
	/* Apps-SMMU dynamic dual-SID bypass planner: coexists cleanly with UFS (0), DPU (79), Wi-Fi (78)! */
	uint32_t smr[64], s2cr[64], sctlr[80];
	memset(smr, 0, sizeof(smr));
	memset(s2cr, 0, sizeof(s2cr));
	memset(sctlr, 0, sizeof(sctlr));

	/* UFS at SMR 0 -> CB 0 */
	smr[0] = (1U << 31) | 0x0060U; s2cr[0] = 0U;
	/* DPU at SMR 8 -> CB 79 (translating SCTLR=1) */
	smr[8] = (1U << 31) | 0x0800U; s2cr[8] = 79U; sctlr[79] = 1U;
	/* Wi-Fi at SMR 9 -> CB 78 (bypass SCTLR=0) */
	smr[9] = (1U << 31) | (0x0001U << 16) | 0x1400U; s2cr[9] = 78U;

	struct wuji_audio_smmu_plan plan = wuji_audio_smmu_plan_pair(64U, 80U, smr, s2cr, sctlr);
	CHECK(plan.ok && plan.err == 0U);
	CHECK(!plan.entry[0].reuse && !plan.entry[1].reuse);
	CHECK(plan.entry[0].slot == 10U && plan.entry[1].slot == 11U);
	CHECK(plan.entry[0].bank == 77U && plan.entry[1].bank == 77U); /* Fresh CB 77 shared, DPU 79 & Wi-Fi 78 untouched! */
	CHECK(plan.entry[0].smr_val == ((1U << 31) | (0x0080U << 16) | 0x1001U));
	CHECK(plan.entry[1].smr_val == ((1U << 31) | (0x0020U << 16) | 0x1041U));

	/* Install planned entries and verify idempotent reuse */
	smr[10] = plan.entry[0].smr_val; s2cr[10] = plan.entry[0].s2cr_val;
	smr[11] = plan.entry[1].smr_val; s2cr[11] = plan.entry[1].s2cr_val;
	struct wuji_audio_smmu_plan plan2 = wuji_audio_smmu_plan_pair(64U, 80U, smr, s2cr, sctlr);
	CHECK(plan2.ok && plan2.entry[0].reuse && plan2.entry[1].reuse);
	CHECK(plan2.entry[0].slot == 10U && plan2.entry[1].slot == 11U && plan2.entry[0].bank == 77U);

	/* Overlapping conflicting SID must fail with err=2 */
	smr[10] = (1U << 31) | 0x1081U; /* Overlaps 0x1001/mask 0x80! */
	struct wuji_audio_smmu_plan conflict = wuji_audio_smmu_plan_pair(64U, 80U, smr, s2cr, sctlr);
	CHECK(!conflict.ok && conflict.err == 2U);

	/* DMA ring math (16-bit & 24-bit) */
	struct wuji_audio_dma_ring r16, r24;
	CHECK(wuji_audio_dma_ring_init(&r16, WUJI_AR_DMA_PA_DEFAULT, WUJI_AR_DMA_SIZE, 480U, 16U, 2U));
	CHECK(r16.period_bytes == 1920U && r16.num_slots == 34U && r16.dsp_addr == 0x1D0000000ULL);
	CHECK(wuji_audio_dma_ring_slot_dsp_addr(&r16, 35U) == 0x1D0000000ULL + 1920ULL);

	CHECK(wuji_audio_dma_ring_init(&r24, WUJI_AR_DMA_PA_DEFAULT, WUJI_AR_DMA_SIZE, 480U, 24U, 2U));
	CHECK(r24.period_bytes == 2880U && r24.num_slots == 22U);
	CHECK(!wuji_audio_dma_ring_init(&r16, 0x100000000ULL, WUJI_AR_DMA_SIZE, 480U, 16U, 2U)); /* > 4 GiB refused */

	/* Ring wrap-around copy + consume clear + hole detection + 24-bit pack */
	int16_t ring[512 * 2];
	memset(ring, 0, sizeof(ring));
	for (uint32_t i = 0U; i < 512U; ++i) {
		ring[i * 2U + 0U] = (int16_t)(i + 1U);
		ring[i * 2U + 1U] = (int16_t)(-(int32_t)(i + 1U));
	}
	uint8_t slot16[480U * 4U];
	bool hole = true;
	uint16_t peak = wuji_audio_ring_copy_period(ring, 512U, 400ULL, 480U, slot16, 16U, true, &hole);
	CHECK(!hole && peak == 512U);
	const int16_t *s16 = (const int16_t *)(const void *)slot16;
	CHECK(s16[0] == 401 && s16[1] == -401);       /* frame 400 */
	CHECK(s16[112 * 2] == 1 && s16[112 * 2 + 1] == -1); /* wrapped to frame 0! */
	CHECK(ring[400 * 2] == 0 && ring[0] == 0);    /* consumed frames cleared! */

	/* Copy again from now-zeroed ring -> must detect silence hole (>=64 zero frames) */
	peak = wuji_audio_ring_copy_period(ring, 512U, 400ULL, 480U, slot16, 16U, false, &hole);
	CHECK(hole && peak == 0U);

	/* Fixed-point 750 Hz tone generator (64 samples/cycle exact!) & L/R separation */
	int16_t tone[128 * 2];
	uint32_t ph = wuji_audio_gen_tone_s16(tone, 64U, 0U, WUJI_AUDIO_TONE_LEFT, 4096U);
	CHECK(ph == 0U); /* 64 frames = exact 1 cycle! */
	CHECK(tone[16 * 2 + 0] > 4000 && tone[16 * 2 + 1] == 0);   /* Left peak, Right silent */
	CHECK(tone[48 * 2 + 0] < -4000 && tone[48 * 2 + 1] == 0);  /* Left trough */
	ph = wuji_audio_gen_tone_s16(tone, 64U, 0U, WUJI_AUDIO_TONE_RIGHT, 2048U);
	CHECK(ph == 0U && tone[16 * 2 + 0] == 0 && tone[16 * 2 + 1] > 2000);

	/* S16 -> S24_LE conversion check */
	int16_t pair[2] = { 0x1234, (int16_t)0xF0AB };
	uint8_t out24[6];
	wuji_audio_s16_to_s24le(pair, out24, 2U);
	CHECK(out24[0] == 0x00U && out24[1] == 0x34U && out24[2] == 0x12U);
	CHECK(out24[3] == 0x00U && out24[4] == 0xABU && out24[5] == 0xF0U);
}

int
main(void)
{
	test_gcc_arbiter_audi();
	test_aw88480_protocol();
	test_aw88480_hw_layer();
	test_gpr_and_audioreach();
	test_smmu_and_dma_ring();
	printf("wuji fix19 audio (AW88480 + QUP1 SE4 + ACF + AudioReach GPR + PRI MI2S SD1 + SMMU + DMA ring): ALL PASS (%u checks)\n",
	       g_checks);
	return 0;
}
