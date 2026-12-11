/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Awinic AW8693x (AW86937 / AW86938) High-Voltage LRA Haptic Driver Core.
 */
#include "wuji_aw86937.h"

#define WUJI_AW_STOP_POLL_ITERS   40U
#define WUJI_AW_STOP_POLL_US      2500U
#define WUJI_AW_RAM_CHUNK_BYTES   32U

/* 146-byte inline 170.2 Hz resonant waveform (0x0800..0x0891):
 *   5-byte header: { 0x01, 0x08, 0x05, 0x08, 0x91 }
 * 141 signed 8-bit 24 kHz sine samples: round(120 * sin(2 * pi * i / 141)), peak +/-120. */
static const uint8_t kAw86937RamWaveform[WUJI_AW_RAM_WAVEFORM_LEN] = {
	0x01U, 0x08U, 0x05U, 0x08U, 0x91U, 0x00U, 0x05U, 0x0BU, 0x10U, 0x15U, 0x1BU, 0x20U, 0x25U, 0x2AU, 0x2FU, 0x34U,
	0x38U, 0x3DU, 0x42U, 0x46U, 0x4AU, 0x4EU, 0x52U, 0x56U, 0x5AU, 0x5DU, 0x61U, 0x64U, 0x67U, 0x69U, 0x6CU, 0x6EU,
	0x70U, 0x72U, 0x73U, 0x75U, 0x76U, 0x77U, 0x77U, 0x78U, 0x78U, 0x78U, 0x78U, 0x77U, 0x76U, 0x75U, 0x74U, 0x73U,
	0x71U, 0x6FU, 0x6DU, 0x6AU, 0x68U, 0x65U, 0x62U, 0x5FU, 0x5CU, 0x58U, 0x54U, 0x50U, 0x4CU, 0x48U, 0x44U, 0x3FU,
	0x3BU, 0x36U, 0x31U, 0x2CU, 0x27U, 0x22U, 0x1DU, 0x18U, 0x13U, 0x0DU, 0x08U, 0x03U, 0xFDU, 0xF8U, 0xF3U, 0xEDU,
	0xE8U, 0xE3U, 0xDEU, 0xD9U, 0xD4U, 0xCFU, 0xCAU, 0xC5U, 0xC1U, 0xBCU, 0xB8U, 0xB4U, 0xB0U, 0xACU, 0xA8U, 0xA4U,
	0xA1U, 0x9EU, 0x9BU, 0x98U, 0x96U, 0x93U, 0x91U, 0x8FU, 0x8DU, 0x8CU, 0x8BU, 0x8AU, 0x89U, 0x88U, 0x88U, 0x88U,
	0x88U, 0x89U, 0x89U, 0x8AU, 0x8BU, 0x8DU, 0x8EU, 0x90U, 0x92U, 0x94U, 0x97U, 0x99U, 0x9CU, 0x9FU, 0xA3U, 0xA6U,
	0xAAU, 0xAEU, 0xB2U, 0xB6U, 0xBAU, 0xBEU, 0xC3U, 0xC8U, 0xCCU, 0xD1U, 0xD6U, 0xDBU, 0xE0U, 0xE5U, 0xEBU, 0xF0U,
	0xF5U, 0xFBU,
};

static inline void
aw_delay(const struct wuji_aw86937 *dev, uint32_t us)
{
	if (dev->delay_us && us > 0U) {
		dev->delay_us(dev->delay_ctx, us);
	}
}

static inline int
aw_rd8(const struct wuji_aw86937 *dev, uint8_t reg, uint8_t *val)
{
	return wuji_geni_i2c_reg_read8(dev->bus, dev->addr, reg, val);
}

static inline int
aw_wr8(const struct wuji_aw86937 *dev, uint8_t reg, uint8_t val)
{
	return wuji_geni_i2c_reg_write8(dev->bus, dev->addr, reg, val);
}

static int
aw_rmw8(const struct wuji_aw86937 *dev, uint8_t reg, uint8_t clear_mask, uint8_t set_mask)
{
	uint8_t cur = 0U;
	int rc = aw_rd8(dev, reg, &cur);
	if (rc != 0) {
		return rc;
	}
	uint8_t next = (uint8_t)((cur & (uint8_t)(~clear_mask)) | set_mask);
	return aw_wr8(dev, reg, next);
}

bool
wuji_aw86937_chip_id_valid(uint16_t chip_id)
{
	return (chip_id == WUJI_AW86937_CHIP_ID) ||
	       (chip_id == WUJI_AW86938_CHIP_ID) ||
	       (chip_id == WUJI_AW86936_CHIP_ID);
}

uint8_t
wuji_aw86937_mv_to_vref(uint32_t mv)
{
	if (mv < WUJI_AW_BST_VOL_MIN_MV) {
		mv = WUJI_AW_BST_VOL_MIN_MV;
	}
	if (mv > WUJI_AW_BST_VOL_MAX_MV) {
		mv = WUJI_AW_BST_VOL_MAX_MV;
	}
	uint32_t code = ((mv - WUJI_AW_BST_VOL_MIN_MV) / 250U) + WUJI_AW_BST_VREF_MIN;
	if (code > WUJI_AW_BST_VREF_MAX) {
		code = WUJI_AW_BST_VREF_MAX;
	}
	return (uint8_t)code;
}

const uint8_t *
wuji_aw86937_get_ram_waveform(size_t *len_out)
{
	if (len_out) {
		*len_out = sizeof(kAw86937RamWaveform);
	}
	return kAw86937RamWaveform;
}

void
wuji_aw86937_setup(struct wuji_aw86937 *dev, struct wuji_geni_i2c *bus, uint8_t addr,
                   void (*delay_us)(void *ctx, uint32_t us), void *delay_ctx)
{
	if (!dev) {
		return;
	}
	dev->bus         = bus;
	dev->delay_us    = delay_us;
	dev->delay_ctx   = delay_ctx;
	dev->addr        = addr;
	dev->chip_id     = 0U;
	dev->rev_id      = 0U;
	dev->last_glbrd5 = 0U;
	dev->last_sysint = 0U;
	dev->last_fault  = 0U;
	dev->boost_vref  = 0U;
	dev->present     = false;
	dev->initialized = false;
	dev->ram_loaded  = false;
	dev->fault_count = 0U;
	dev->play_count  = 0U;
}

int
wuji_aw86937_probe(struct wuji_aw86937 *dev)
{
	if (!dev || !dev->bus) {
		return WUJI_AW_ERR_INVAL;
	}
	dev->present = false;
	dev->chip_id = 0U;

	uint8_t id_bytes[2] = { 0U, 0U };
	int rc = wuji_geni_i2c_read_reg_burst(dev->bus, dev->addr, WUJI_AW_REG_CHIPIDH,
	                                      id_bytes, sizeof(id_bytes));
	if (rc != 0) {
		return rc;
	}
	uint16_t cid = (uint16_t)(((uint16_t)id_bytes[0] << 8) | (uint16_t)id_bytes[1]);
	dev->chip_id = cid;
	if (!wuji_aw86937_chip_id_valid(cid)) {
		return WUJI_AW_ERR_NODEV;
	}

	uint8_t rev = 0U, glb = 0U, p1 = 0U;
	if (aw_rd8(dev, WUJI_AW_REG_REVID, &rev) == 0) {
		dev->rev_id = rev;
	}
	if (aw_rd8(dev, WUJI_AW_REG_GLBRD5, &glb) == 0) {
		dev->last_glbrd5 = glb;
	}
	if (aw_rd8(dev, WUJI_AW_REG_PLAYCFG1, &p1) == 0) {
		dev->boost_vref = (uint8_t)(p1 & WUJI_AW_PLAYCFG1_VREF_MASK);
	}
	dev->present = true;
	return 0;
}

int
wuji_aw86937_set_boost_mv(struct wuji_aw86937 *dev, uint32_t mv)
{
	if (!dev || !dev->bus) {
		return WUJI_AW_ERR_INVAL;
	}
	uint8_t code = wuji_aw86937_mv_to_vref(mv);
	if (code > WUJI_AW_BST_VREF_MAX) {
		code = WUJI_AW_BST_VREF_MAX;
	}

	/* Program VREF[4:0] and keep BST_MODE=0 (bypass) when idle */
	int rc = aw_rmw8(dev, WUJI_AW_REG_PLAYCFG1,
	                 (uint8_t)(WUJI_AW_PLAYCFG1_BST_MODE_BIT | WUJI_AW_PLAYCFG1_VREF_MASK),
	                 code);
	if (rc != 0) {
		return rc;
	}

	uint8_t rb = 0U;
	rc = aw_rd8(dev, WUJI_AW_REG_PLAYCFG1, &rb);
	if (rc != 0) {
		return rc;
	}
	uint8_t vref = (uint8_t)(rb & WUJI_AW_PLAYCFG1_VREF_MASK);
	dev->boost_vref = vref;
	if (vref > WUJI_AW_BST_VREF_MAX || vref != code) {
		return WUJI_AW_ERR_ILSEQ;
	}
	return 0;
}

int
wuji_aw86937_verify_boost_cap(struct wuji_aw86937 *dev)
{
	if (!dev || !dev->bus) {
		return WUJI_AW_ERR_INVAL;
	}
	uint8_t rb = 0U;
	int rc = aw_rd8(dev, WUJI_AW_REG_PLAYCFG1, &rb);
	if (rc != 0) {
		return rc;
	}
	uint8_t vref = (uint8_t)(rb & WUJI_AW_PLAYCFG1_VREF_MASK);
	dev->boost_vref = vref;
	if (vref > WUJI_AW_BST_VREF_MAX) {
		/* Clamp immediately before failing if silicon drifted above 8.5 V */
		(void)aw_rmw8(dev, WUJI_AW_REG_PLAYCFG1,
		              (uint8_t)(WUJI_AW_PLAYCFG1_BST_MODE_BIT | WUJI_AW_PLAYCFG1_VREF_MASK),
		              WUJI_AW_BST_VREF_MAX);
		return WUJI_AW_ERR_ILSEQ;
	}
	return 0;
}

int
wuji_aw86937_stop(struct wuji_aw86937 *dev)
{
	if (!dev || !dev->bus) {
		return WUJI_AW_ERR_INVAL;
	}

	/* Mandatory 2-step STOP:
	 *   Step 1: PLAYCFG3[1:0] = 3 (STOP mode)
	 *   Step 2: PLAYCFG4 = 1 (GO) */
	int rc = aw_rmw8(dev, WUJI_AW_REG_PLAYCFG3, WUJI_AW_PLAYCFG3_MODE_MASK,
	                 WUJI_AW_PLAYCFG3_MODE_STOP);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_PLAYCFG4, WUJI_AW_PLAYCFG4_GO);
	if (rc != 0) {
		return rc;
	}

	/* Poll GLBRD5[3:0] == 0 (STANDBY) up to 40 x 2.5 ms = 100 ms */
	bool standby = false;
	uint8_t glb = 0xFFU;
	for (uint32_t i = 0U; i < WUJI_AW_STOP_POLL_ITERS; ++i) {
		rc = aw_rd8(dev, WUJI_AW_REG_GLBRD5, &glb);
		if (rc != 0) {
			break;
		}
		dev->last_glbrd5 = glb;
		if ((glb & WUJI_AW_GLBRD5_STATE_MASK) == WUJI_AW_GLBRD5_STANDBY) {
			standby = true;
			break;
		}
		aw_delay(dev, WUJI_AW_STOP_POLL_US);
	}

	/* Stock haptic.ko force-standby fallback if GLBRD5 did not settle */
	if (!standby) {
		(void)aw_rmw8(dev, WUJI_AW_REG_SYSCTRL3, WUJI_AW_SYSCTRL3_STANDBY, WUJI_AW_SYSCTRL3_STANDBY);
		(void)aw_rmw8(dev, WUJI_AW_REG_SYSCTRL3, WUJI_AW_SYSCTRL3_STANDBY, 0U);
		if (aw_rd8(dev, WUJI_AW_REG_GLBRD5, &glb) == 0) {
			dev->last_glbrd5 = glb;
			if ((glb & WUJI_AW_GLBRD5_STATE_MASK) == WUJI_AW_GLBRD5_STANDBY) {
				standby = true;
			}
		}
	}

	/* Always disarm AUTO_BST + BRK_EN and switch boost stage back to bypass when idle */
	(void)aw_rmw8(dev, WUJI_AW_REG_PLAYCFG3,
	              (uint8_t)(WUJI_AW_PLAYCFG3_AUTO_BST | WUJI_AW_PLAYCFG3_BRK_EN), 0U);
	(void)aw_rmw8(dev, WUJI_AW_REG_PLAYCFG1, WUJI_AW_PLAYCFG1_BST_MODE_BIT, 0U);

	/* Read SYSINT to latch any faults that occurred during playback */
	uint8_t sysint = 0U;
	if (aw_rd8(dev, WUJI_AW_REG_SYSINT, &sysint) == 0) {
		dev->last_sysint = sysint;
		if ((sysint & WUJI_AW_SYSINT_FAULT_MASK) != 0U) {
			dev->last_fault = sysint;
			dev->fault_count++;
		}
	}

	return standby ? 0 : WUJI_AW_ERR_TIMEDOUT;
}

int
wuji_aw86937_check_faults(struct wuji_aw86937 *dev, uint8_t *sysint_out)
{
	if (!dev || !dev->bus) {
		return WUJI_AW_ERR_INVAL;
	}
	uint8_t sysint = 0U;
	int rc = aw_rd8(dev, WUJI_AW_REG_SYSINT, &sysint);
	if (rc != 0) {
		return rc;
	}
	dev->last_sysint = sysint;
	if (sysint_out) {
		*sysint_out = sysint;
	}
	if ((sysint & WUJI_AW_SYSINT_FAULT_MASK) != 0U) {
		dev->last_fault = sysint;
		dev->fault_count++;
		(void)wuji_aw86937_stop(dev);
		return WUJI_AW_ERR_IO;
	}
	return 0;
}

int
wuji_aw86937_init(struct wuji_aw86937 *dev)
{
	if (!dev || !dev->bus) {
		return WUJI_AW_ERR_INVAL;
	}
	dev->initialized = false;
	dev->ram_loaded  = false;

	int rc = wuji_aw86937_probe(dev);
	if (rc != 0) {
		return rc;
	}

	/* Soft reset and wait for internal OTP reload */
	rc = aw_wr8(dev, WUJI_AW_REG_SRST, WUJI_AW_SRST_VALUE);
	if (rc != 0) {
		return rc;
	}
	aw_delay(dev, 2000U);

	rc = wuji_aw86937_probe(dev);
	if (rc != 0) {
		return rc;
	}

	/* Guarantee standby before touching trim/config registers */
	rc = wuji_aw86937_stop(dev);
	if (rc != 0) {
		return rc;
	}

	/* Analog trim sequence verified bit-for-bit in TB324ZC haptic.ko aw8693x_misc_para_init.
	 * Always re-lock TMCFG (0x5E = 0x00) even if an intermediate write fails! */
	rc = aw_wr8(dev, WUJI_AW_REG_TMCFG, WUJI_AW_TMCFG_UNLOCK);
	if (rc != 0) {
		return rc;
	}
	int trim_rc = aw_rmw8(dev, WUJI_AW_REG_UVLOCFG, 0x03U, 0x00U);
	if (trim_rc == 0) {
		trim_rc = aw_wr8(dev, WUJI_AW_REG_ANACFG10, WUJI_AW_ANACFG10_VAL);
	}
	if (trim_rc == 0) {
		trim_rc = aw_wr8(dev, WUJI_AW_REG_ANACFG11, WUJI_AW_ANACFG11_VAL);
	}
	if (trim_rc == 0) {
		trim_rc = aw_wr8(dev, WUJI_AW_REG_ANACFG13, WUJI_AW_ANACFG13_VAL);
	}
	if (trim_rc == 0) {
		trim_rc = aw_wr8(dev, WUJI_AW_REG_ANACFG18, WUJI_AW_ANACFG18_VAL);
	}
	if (trim_rc == 0) {
		trim_rc = aw_wr8(dev, WUJI_AW_REG_ANACFG24, WUJI_AW_ANACFG24_VAL);
	}
	int lock_rc = aw_wr8(dev, WUJI_AW_REG_TMCFG, WUJI_AW_TMCFG_LOCK);
	if (trim_rc != 0) {
		return trim_rc;
	}
	if (lock_rc != 0) {
		return lock_rc;
	}

	/* Mask all hardware IRQ outputs (pure polled mode), configure VBAT / DET / PWM / CONT */
	rc = aw_wr8(dev, WUJI_AW_REG_SYSINTM, 0xFFU);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_DETCFG1, 0x70U, WUJI_AW_DETCFG1_VBAT_4P2V);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_DETCFG2, 0x07U, WUJI_AW_DETCFG2_D2S_GAIN);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_VBATCTRL, WUJI_AW_VBATCTRL_HW_MODE, WUJI_AW_VBATCTRL_HW_MODE);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_SYSCTRL4,
	             (uint8_t)(0x60U | WUJI_AW_SYSCTRL4_GAIN_BYPASS),
	             (uint8_t)(WUJI_AW_SYSCTRL4_WAVDAT_24K | WUJI_AW_SYSCTRL4_GAIN_BYPASS));
	if (rc != 0) {
		return rc;
	}

	/* Resonance & CONT defaults from dtbo_35_wuji.dts (f0_pre = 170.0 Hz) */
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG2, WUJI_AW_CONTCFG2_F0_170HZ);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_CONTCFG5, 0x0FU, WUJI_AW_CONTCFG5_BRK_GAIN);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG8, WUJI_AW_CONTCFG8_DRV1_TIME);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG10, WUJI_AW_CONTCFG10_BRK_TIME);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_CONTCFG11, 0x1FU, WUJI_AW_CONTCFG11_TRACK_MARGIN);
	if (rc != 0) {
		return rc;
	}

	/* Enforce & readback-verify 8.5 V boost hard cap */
	rc = wuji_aw86937_set_boost_mv(dev, WUJI_AW_BST_VOL_MAX_MV);
	if (rc != 0) {
		return rc;
	}

	/* Clear any power-on latched SYSINT bits */
	uint8_t dummy = 0U;
	(void)aw_rd8(dev, WUJI_AW_REG_SYSINT, &dummy);
	dev->last_sysint = dummy;

	dev->initialized = true;
	return 0;
}

int
wuji_aw86937_load_ram(struct wuji_aw86937 *dev)
{
	if (!dev || !dev->bus || !dev->initialized) {
		return WUJI_AW_ERR_INVAL;
	}
	dev->ram_loaded = false;

	int rc = wuji_aw86937_stop(dev);
	if (rc != 0) {
		return rc;
	}

	/* Enable SRAM init mode; MUST be cleared before returning on every path */
	rc = aw_rmw8(dev, WUJI_AW_REG_SYSCTRL3, WUJI_AW_SYSCTRL3_EN_RAMINIT, WUJI_AW_SYSCTRL3_EN_RAMINIT);
	if (rc != 0) {
		return rc;
	}
	aw_delay(dev, 2000U);

	/* Program SRAM base address 0x0800 in RTPCFG1/2 */
	rc = aw_rmw8(dev, WUJI_AW_REG_RTPCFG1, 0x1FU, (uint8_t)((WUJI_AW_RAM_BASE_ADDR >> 8) & 0x1FU));
	if (rc == 0) {
		rc = aw_wr8(dev, WUJI_AW_REG_RTPCFG2, (uint8_t)(WUJI_AW_RAM_BASE_ADDR & 0xFFU));
	}

	/* Set write pointer to 0x0800 and burst-write 146-byte waveform */
	uint8_t addr_be[2] = {
		(uint8_t)((WUJI_AW_RAM_BASE_ADDR >> 8) & 0x1FU),
		(uint8_t)(WUJI_AW_RAM_BASE_ADDR & 0xFFU),
	};
	if (rc == 0) {
		rc = wuji_geni_i2c_write_reg_burst(dev->bus, dev->addr, WUJI_AW_REG_RAMADDRH, addr_be, 2U);
	}
	for (size_t off = 0U; rc == 0 && off < WUJI_AW_RAM_WAVEFORM_LEN; off += WUJI_AW_RAM_CHUNK_BYTES) {
		size_t chunk = WUJI_AW_RAM_WAVEFORM_LEN - off;
		if (chunk > WUJI_AW_RAM_CHUNK_BYTES) {
			chunk = WUJI_AW_RAM_CHUNK_BYTES;
		}
		rc = wuji_geni_i2c_write_reg_burst(dev->bus, dev->addr, WUJI_AW_REG_RAMDATA,
		                                   kAw86937RamWaveform + off, chunk);
	}

	/* Rewind pointer to 0x0800 and readback-verify every single byte */
	if (rc == 0) {
		rc = wuji_geni_i2c_write_reg_burst(dev->bus, dev->addr, WUJI_AW_REG_RAMADDRH, addr_be, 2U);
	}
	uint8_t verify_buf[WUJI_AW_RAM_CHUNK_BYTES];
	for (size_t off = 0U; rc == 0 && off < WUJI_AW_RAM_WAVEFORM_LEN; off += WUJI_AW_RAM_CHUNK_BYTES) {
		size_t chunk = WUJI_AW_RAM_WAVEFORM_LEN - off;
		if (chunk > WUJI_AW_RAM_CHUNK_BYTES) {
			chunk = WUJI_AW_RAM_CHUNK_BYTES;
		}
		rc = wuji_geni_i2c_read_reg_burst(dev->bus, dev->addr, WUJI_AW_REG_RAMDATA,
		                                  verify_buf, chunk);
		if (rc != 0) {
			break;
		}
		for (size_t i = 0U; i < chunk; ++i) {
			if (verify_buf[i] != kAw86937RamWaveform[off + i]) {
				rc = WUJI_AW_ERR_ILSEQ;
				break;
			}
		}
	}

	/* Guaranteed cleanup: ALWAYS clear EN_RAMINIT regardless of pass/fail */
	int clr_rc = aw_rmw8(dev, WUJI_AW_REG_SYSCTRL3, WUJI_AW_SYSCTRL3_EN_RAMINIT, 0U);
	if (rc == 0 && clr_rc != 0) {
		rc = clr_rc;
	}

	if (rc == 0) {
		dev->ram_loaded = true;
	}
	return rc;
}

int
wuji_aw86937_cont_arm(struct wuji_aw86937 *dev, uint8_t drv1_lvl, uint8_t drv2_lvl,
                      uint8_t drv1_time, uint8_t drv2_time)
{
	if (!dev || !dev->bus || !dev->initialized) {
		return WUJI_AW_ERR_INVAL;
	}
	/* Re-assert & verify 8.5 V boost hard cap before every arm */
	int rc = wuji_aw86937_verify_boost_cap(dev);
	if (rc != 0) {
		return rc;
	}

	if (drv1_lvl > WUJI_AW_CONTCFG6_DRV1_MAX) {
		drv1_lvl = WUJI_AW_CONTCFG6_DRV1_MAX;
	}
	if (drv2_lvl > WUJI_AW_CONTCFG6_DRV1_MAX) {
		drv2_lvl = WUJI_AW_CONTCFG6_DRV1_MAX;
	}

	/* Match TB324ZC haptic.ko aw8693x_cont_config:
	 * PLAYCFG3[1:0]=2 (CONT), BRK_EN=1 (BIT 2), AUTO_BST=0, PLAYCFG1 BST_MODE=0 (bypass),
	 * VBATCTRL HW mode=1, CONTCFG6=TRACK_EN|drv1, CONTCFG7=drv2, CONTCFG8/9 timings. */
	rc = aw_rmw8(dev, WUJI_AW_REG_PLAYCFG3,
	             (uint8_t)(WUJI_AW_PLAYCFG3_MODE_MASK | WUJI_AW_PLAYCFG3_BRK_EN | WUJI_AW_PLAYCFG3_AUTO_BST),
	             (uint8_t)(WUJI_AW_PLAYCFG3_MODE_CONT | WUJI_AW_PLAYCFG3_BRK_EN));
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_PLAYCFG1, WUJI_AW_PLAYCFG1_BST_MODE_BIT, 0U);
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_VBATCTRL, WUJI_AW_VBATCTRL_HW_MODE, WUJI_AW_VBATCTRL_HW_MODE);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG2, WUJI_AW_CONTCFG2_F0_170HZ);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG6, (uint8_t)(WUJI_AW_CONTCFG6_TRACK_EN | drv1_lvl));
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG7, drv2_lvl);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_CONTCFG8, drv1_time ? drv1_time : WUJI_AW_CONTCFG8_DRV1_TIME);
	if (rc != 0) {
		return rc;
	}
	return aw_wr8(dev, WUJI_AW_REG_CONTCFG9, drv2_time ? drv2_time : WUJI_AW_CONTCFG9_DRV2_TIME_MAX);
}

int
wuji_aw86937_ram_arm(struct wuji_aw86937 *dev, uint8_t gain, uint8_t loops)
{
	if (!dev || !dev->bus || !dev->initialized || !dev->ram_loaded) {
		return WUJI_AW_ERR_INVAL;
	}
	/* Re-assert & verify 8.5 V boost hard cap before enabling boost stage */
	int rc = wuji_aw86937_verify_boost_cap(dev);
	if (rc != 0) {
		return rc;
	}

	if (loops == 0U) {
		loops = 1U;
	}
	if (loops > WUJI_AW_RAM_MAX_LOOPS) {
		loops = WUJI_AW_RAM_MAX_LOOPS;
	}

	/* Match TB324ZC haptic.ko RAM mode:
	 * PLAYCFG3[1:0]=0 (RAM), BRK_EN=0, AUTO_BST=1, PLAYCFG1 BST_MODE=1 (boost <= 8.5 V),
	 * PLAYCFG2=gain, WAVCFG1=1 (slot 1), WAVCFG2=0 (end), WAVCFG9[7:4]=(loops - 1). */
	rc = aw_rmw8(dev, WUJI_AW_REG_PLAYCFG3,
	             (uint8_t)(WUJI_AW_PLAYCFG3_MODE_MASK | WUJI_AW_PLAYCFG3_BRK_EN | WUJI_AW_PLAYCFG3_AUTO_BST),
	             (uint8_t)(WUJI_AW_PLAYCFG3_MODE_RAM | WUJI_AW_PLAYCFG3_AUTO_BST));
	if (rc != 0) {
		return rc;
	}
	rc = aw_rmw8(dev, WUJI_AW_REG_PLAYCFG1, WUJI_AW_PLAYCFG1_BST_MODE_BIT,
	             WUJI_AW_PLAYCFG1_BST_MODE_BIT);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_PLAYCFG2, gain);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_WAVCFG1, 0x01U);
	if (rc != 0) {
		return rc;
	}
	rc = aw_wr8(dev, WUJI_AW_REG_WAVCFG2, 0x00U);
	if (rc != 0) {
		return rc;
	}
	return aw_rmw8(dev, WUJI_AW_REG_WAVCFG9, 0xF0U, (uint8_t)(((uint32_t)(loops - 1U) & 0x0FU) << 4));
}

int
wuji_aw86937_go(struct wuji_aw86937 *dev)
{
	if (!dev || !dev->bus || !dev->initialized) {
		return WUJI_AW_ERR_INVAL;
	}
	int rc = aw_wr8(dev, WUJI_AW_REG_PLAYCFG4, WUJI_AW_PLAYCFG4_GO);
	if (rc == 0) {
		dev->play_count++;
	}
	return rc;
}
