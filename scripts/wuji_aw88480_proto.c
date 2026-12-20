/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Dual Awinic AW88480 (PID 0x2418)
 * SmartPA Protocol State Machine, ACF v1.0.0.0 Parser, and QUP1 SE4 + TLMM + GCC
 * Hardware Layer Implementation.
 */
#include "wuji_aw88480_proto.h"

#include <string.h>

/* --- Internal Little-Endian Readers for ACF v1.0.0.0 Parsing --- */
static uint16_t
rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static void
dev_delay(const struct wuji_aw88480_dev *dev, uint32_t us)
{
	if (dev && dev->bus.delay_us && us > 0U) {
		dev->bus.delay_us(dev->bus.ctx, us);
	}
}

static void
hw_delay(const struct wuji_aw88480_hw *hw, uint32_t us)
{
	if (hw && hw->ops.delay_us && us > 0U) {
		hw->ops.delay_us(hw->ops.delay_ctx, us);
	}
}

static uint32_t
reg_rd32(const struct wuji_aud_reg_io *io, uint32_t off)
{
	return (io && io->rd32) ? io->rd32(io->ctx, off) : 0U;
}

static void
reg_wr32(const struct wuji_aud_reg_io *io, uint32_t off, uint32_t val)
{
	if (io && io->wr32) {
		io->wr32(io->ctx, off, val);
	}
}

/* --- Pure Safety & Helper Builders --- */

uint16_t
wuji_aw88480_clamp_atten(uint16_t steps)
{
	if (steps < WUJI_AW88480_MIN_ATTEN_CAP) {
		return WUJI_AW88480_MIN_ATTEN_CAP;
	}
	if (steps > WUJI_AW88480_VOL_MUTE) {
		return WUJI_AW88480_VOL_MUTE;
	}
	return steps;
}

uint16_t
wuji_aw88480_vol_pct_to_atten(uint8_t pct)
{
	if (pct == 0U) {
		return WUJI_AW88480_VOL_MUTE;
	}
	if (pct >= 100U) {
		return WUJI_AW88480_MIN_ATTEN_CAP;
	}
	/* Linear dB curve from 1% (-60.0 dB = 480 steps) to 100% (-6.0 dB = 48 steps) */
	uint32_t span = (uint32_t)(WUJI_AW88480_QUIET_FLOOR_ATTEN - WUJI_AW88480_MIN_ATTEN_CAP);
	uint32_t atten = (uint32_t)WUJI_AW88480_MIN_ATTEN_CAP +
	                 (((uint32_t)(100U - pct) * span) + 49U) / 99U;
	return wuji_aw88480_clamp_atten((uint16_t)atten);
}

uint32_t
wuji_aud_tlmm_build_i2c_cfg(uint32_t before_ctl, uint32_t func)
{
	/* Preserve unrelated high bits; set pull=PU (3), func=1, drv=2mA (0), OE=0, I2C_PULL=BIT(13) */
	uint32_t ctl = before_ctl;
	ctl &= ~((0x3U << 0) | (0xFU << 2) | (0x7U << 6) | WUJI_AUD_TLMM_OE_BIT);
	ctl |= (WUJI_AUD_TLMM_PULL_UP & 0x3U);
	ctl |= ((func & 0xFU) << 2);
	ctl |= ((WUJI_AUD_TLMM_DRV_2MA & 0x7U) << 6);
	ctl |= WUJI_AUD_TLMM_I2C_PULL_BIT;
	return ctl;
}

uint32_t
wuji_aud_tlmm_build_rst_cfg(uint32_t before_ctl)
{
	/* GPIO 114 & GPIO 69 are standard Main TLMM (< 210): NEVER set EGPIO_ENABLE BIT(12).
	 * Output enabled (OE=BIT 9), func=0 (GPIO), pull=NONE, drv=2mA, I2C_PULL=0. */
	uint32_t ctl = before_ctl;
	ctl &= ~((0x3U << 0) | (0xFU << 2) | (0x7U << 6) |
	         WUJI_AUD_TLMM_EGPIO_ENABLE | WUJI_AUD_TLMM_I2C_PULL_BIT);
	ctl |= (WUJI_AUD_TLMM_PULL_NONE & 0x3U);
	ctl |= ((WUJI_AUD_TLMM_DRV_2MA & 0x7U) << 6);
	ctl |= WUJI_AUD_TLMM_OE_BIT;
	return ctl;
}

uint16_t
wuji_aw88480_build_i2sctrl1(uint32_t rate_hz, uint16_t slot_bits)
{
	/* Default verified Wuji 48 kHz / 32-bit / 64fs Philips I2S RX (0x24E8). */
	uint16_t sr = 8U; /* 48 kHz */
	if (rate_hz == 44100U) {
		sr = 7U;
	} else if (rate_hz == 32000U) {
		sr = 6U;
	} else if (rate_hz == 96000U) {
		sr = 9U;
	}
	uint16_t bck = (slot_bits <= 16U) ? 0U : 2U; /* 0 = 32fs, 2 = 64fs */
	uint16_t fs  = (slot_bits <= 16U) ? 0U : ((slot_bits <= 24U) ? 2U : 3U); /* 0=16b, 2=24b, 3=32b */
	/* I2SMD=0 (Philips I2S), CHSEL=1 (BIT 10), I2SRXEN=1 (BIT 13) */
	return (uint16_t)((1U << 13) | (1U << 10) | ((fs & 0x3U) << 6) | ((bck & 0x3U) << 4) | (sr & 0xFU));
}

/* --- Pure ACF v1.0.0.0 Parser (Zero Blobs in Git) --- */
#define ACF_HDR_SIZE        80U
#define ACF_HDR_DDT_NUM_OFF 0x38U
#define ACF_HDR_OFF_OFF     0x3CU
#define ACF_DDE_SIZE        96U
#define ACF_DDE_PROF_OFF    0x08U
#define ACF_DDE_PROF_LEN    32U
#define ACF_DDE_DEVIDX_OFF  0x28U
#define ACF_DDE_CHIPID_OFF  0x34U
#define ACF_DDE_SIZE_OFF    0x38U
#define ACF_DDE_DATA_OFF    0x3CU
#define ACF_BIN_HDR_SIZE    60U
#define ACF_BIN_DTYPE_OFF   0x08U
#define ACF_BIN_VLEN_OFF    0x2CU
#define ACF_BIN_VADDR_OFF   0x30U
#define ACF_BIN_REGNUM_OFF  0x34U
#define ACF_DTYPE_REG       0x0000U
#define ACF_DTYPE_MULTIBIN  0x2000U

static bool
profile_name_is_music(const uint8_t *name, size_t cap)
{
	const char want[] = "Music";
	if (cap < sizeof(want)) {
		return false;
	}
	for (size_t i = 0U; i < sizeof(want); ++i) {
		if ((char)name[i] != want[i]) {
			return false;
		}
	}
	return true;
}

static int
extract_reg_subbin(const uint8_t *sub, size_t sub_len, struct wuji_aw88480_acf_profile *out)
{
	if (sub_len < ACF_BIN_HDR_SIZE) {
		return WUJI_AWPA_ERR_BADFMT;
	}
	uint32_t dtype  = rd_le32(sub + ACF_BIN_DTYPE_OFF);
	uint32_t vlen   = rd_le32(sub + ACF_BIN_VLEN_OFF);
	uint32_t vaddr  = rd_le32(sub + ACF_BIN_VADDR_OFF);
	uint32_t regnum = rd_le32(sub + ACF_BIN_REGNUM_OFF);
	if (dtype != ACF_DTYPE_REG) {
		return WUJI_AWPA_ERR_BADFMT;
	}
	if (vaddr < ACF_BIN_HDR_SIZE || vaddr > sub_len) {
		return WUJI_AWPA_ERR_BADFMT;
	}
	if (vlen > sub_len - vaddr || (vlen % 4U) != 0U) {
		return WUJI_AWPA_ERR_BADFMT;
	}
	uint32_t pairs = vlen / 4U;
	if (regnum != 0U && regnum < pairs) {
		pairs = regnum;
	}
	if (pairs == 0U || pairs > WUJI_AW88480_ACF_MAX_REGS) {
		return WUJI_AWPA_ERR_BADFMT;
	}

	const uint8_t *p = sub + vaddr;
	uint32_t count = 0U;
	for (uint32_t i = 0U; i < pairs; ++i) {
		uint16_t reg = rd_le16(p + i * 4U);
		uint16_t val = rd_le16(p + i * 4U + 2U);
		/* Never allow an ACF register entry to hit ID/soft-reset reg 0x00 or > 0xFF */
		if (reg == WUJI_AW88480_REG_ID || reg > 0xFFU) {
			continue;
		}
		out->regs[count].reg = reg;
		out->regs[count].val = val;
		count++;
	}
	if (count == 0U) {
		return WUJI_AWPA_ERR_BADFMT;
	}
	out->reg_count = count;
	return 0;
}

int
wuji_aw88480_acf_extract_music(const uint8_t *blob, size_t blob_len,
                               uint32_t dev_index,
                               struct wuji_aw88480_acf_profile *out)
{
	if (!blob || !out || blob_len < ACF_HDR_SIZE || dev_index > 7U) {
		return WUJI_AWPA_ERR_INVAL;
	}
	memset(out, 0, sizeof(*out));

	uint32_t ddt_num = rd_le32(blob + ACF_HDR_DDT_NUM_OFF);
	uint32_t hdr_off = rd_le32(blob + ACF_HDR_OFF_OFF);
	if (ddt_num == 0U || ddt_num > 32U || hdr_off < ACF_HDR_SIZE || hdr_off > blob_len) {
		return WUJI_AWPA_ERR_BADFMT;
	}
	size_t table_bytes = (size_t)ddt_num * ACF_DDE_SIZE;
	if (table_bytes > blob_len - hdr_off) {
		return WUJI_AWPA_ERR_BADFMT;
	}

	for (uint32_t i = 0U; i < ddt_num; ++i) {
		const uint8_t *dde = blob + hdr_off + (size_t)i * ACF_DDE_SIZE;
		uint32_t d_idx     = rd_le32(dde + ACF_DDE_DEVIDX_OFF);
		uint32_t chip_id   = rd_le32(dde + ACF_DDE_CHIPID_OFF);
		uint32_t data_sz   = rd_le32(dde + ACF_DDE_SIZE_OFF);
		uint32_t data_off  = rd_le32(dde + ACF_DDE_DATA_OFF);

		if (d_idx != dev_index || chip_id != WUJI_AW88480_CHIP_ID) {
			continue;
		}
		if (!profile_name_is_music(dde + ACF_DDE_PROF_OFF, ACF_DDE_PROF_LEN)) {
			continue;
		}
		if (data_off > blob_len || data_sz < ACF_BIN_HDR_SIZE || data_sz > blob_len - data_off) {
			return WUJI_AWPA_ERR_BADFMT;
		}

		const uint8_t *payload = blob + data_off;
		uint32_t dtype = rd_le32(payload + ACF_BIN_DTYPE_OFF);
		out->chip_id   = (uint16_t)chip_id;
		out->dev_index = d_idx;

		if (dtype == ACF_DTYPE_REG) {
			return extract_reg_subbin(payload, data_sz, out);
		}
		if (dtype == ACF_DTYPE_MULTIBIN) {
			if (data_sz < ACF_BIN_HDR_SIZE + 8U) {
				return WUJI_AWPA_ERR_BADFMT;
			}
			uint32_t bin_num = rd_le32(payload + ACF_BIN_HDR_SIZE);
			if (bin_num == 0U || bin_num > 16U) {
				return WUJI_AWPA_ERR_BADFMT;
			}
			uint32_t rel_off = rd_le32(payload + ACF_BIN_HDR_SIZE + 4U);
			size_t sub_off = (size_t)ACF_BIN_HDR_SIZE + (size_t)rel_off;
			if (sub_off >= data_sz) {
				return WUJI_AWPA_ERR_BADFMT;
			}
			return extract_reg_subbin(payload + sub_off, data_sz - sub_off, out);
		}
		return WUJI_AWPA_ERR_BADFMT;
	}

	return WUJI_AWPA_ERR_NODEV;
}

/* --- GENI I2C 16-bit Big-Endian Wire Adapter --- */

int
wuji_aw88480_geni_read16(struct wuji_geni_i2c *i2c, uint8_t addr,
                         uint8_t reg, uint16_t *val_out)
{
	if (!i2c || !val_out) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint8_t rx[2] = { 0U, 0U };
	int rc = wuji_geni_i2c_write_read(i2c, addr, &reg, 1U, rx, sizeof(rx));
	if (rc != 0) {
		return rc;
	}
	*val_out = (uint16_t)(((uint16_t)rx[0] << 8) | (uint16_t)rx[1]);
	return 0;
}

int
wuji_aw88480_geni_write16(struct wuji_geni_i2c *i2c, uint8_t addr,
                          uint8_t reg, uint16_t val)
{
	if (!i2c) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint8_t tx[3] = {
		reg,
		(uint8_t)((val >> 8) & 0xFFU),
		(uint8_t)(val & 0xFFU),
	};
	return wuji_geni_i2c_write(i2c, addr, tx, sizeof(tx));
}

/* --- Internal Per-Device Register Helpers --- */

static int
aw_rd16(struct wuji_aw88480_dev *dev, uint8_t reg, uint16_t *val_out)
{
	if (!dev || !dev->bus.reg_read16 || !val_out) {
		return WUJI_AWPA_ERR_INVAL;
	}
	int rc = dev->bus.reg_read16(dev->bus.ctx, dev->addr, reg, val_out);
	if (rc != 0) {
		dev->last_err = rc;
	}
	return rc;
}

static int
aw_wr16(struct wuji_aw88480_dev *dev, uint8_t reg, uint16_t val)
{
	if (!dev || !dev->bus.reg_write16) {
		return WUJI_AWPA_ERR_INVAL;
	}
	int rc = dev->bus.reg_write16(dev->bus.ctx, dev->addr, reg, val);
	if (rc != 0) {
		dev->last_err = rc;
	}
	return rc;
}

static int
aw_write_atten_direct(struct wuji_aw88480_dev *dev, uint16_t atten)
{
	uint16_t clamped = wuji_aw88480_clamp_atten(atten);
	uint16_t reg_val = (uint16_t)((dev->sysctrl2_upper & WUJI_AW88480_VOL_UPPER_MASK) |
	                              (clamped & WUJI_AW88480_VOL_MASK));
	int rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL2, reg_val);
	if (rc == 0) {
		dev->cur_atten = clamped;
	}
	return rc;
}

static int
aw_ramp_atten(struct wuji_aw88480_dev *dev, uint16_t dst_atten)
{
	uint16_t dst = wuji_aw88480_clamp_atten(dst_atten);
	uint16_t cur = dev->cur_atten;
	if (cur < WUJI_AW88480_MIN_ATTEN_CAP || cur > WUJI_AW88480_VOL_MUTE) {
		cur = WUJI_AW88480_VOL_MUTE;
	}
	while (cur != dst) {
		if (cur < dst) {
			uint16_t diff = (uint16_t)(dst - cur);
			cur = (diff > WUJI_AW88480_VOL_RAMP_STEP) ?
			      (uint16_t)(cur + WUJI_AW88480_VOL_RAMP_STEP) : dst;
		} else {
			uint16_t diff = (uint16_t)(cur - dst);
			cur = (diff > WUJI_AW88480_VOL_RAMP_STEP) ?
			      (uint16_t)(cur - WUJI_AW88480_VOL_RAMP_STEP) : dst;
		}
		int rc = aw_write_atten_direct(dev, cur);
		if (rc != 0) {
			return rc;
		}
		if (cur != dst) {
			dev_delay(dev, WUJI_AW88480_VOL_RAMP_DELAY_US);
		}
	}
	return 0;
}

static void
aw_force_safe_off(struct wuji_aw88480_dev *dev)
{
	uint16_t safe_ctrl = (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_SAFE_OFF);
	(void)aw_write_atten_direct(dev, WUJI_AW88480_VOL_MUTE);
	(void)aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, safe_ctrl);
}

/* --- Public Per-Device AW88480 Protocol API --- */

void
wuji_aw88480_dev_setup(struct wuji_aw88480_dev *dev,
                       uint8_t addr, uint8_t channel,
                       const struct wuji_aw88480_bus_ops *bus)
{
	if (!dev) {
		return;
	}
	memset(dev, 0, sizeof(*dev));
	if (bus) {
		dev->bus = *bus;
	}
	dev->addr           = addr;
	dev->channel        = channel;
	dev->state          = WUJI_AW88480_ST_UNINIT;
	dev->sysctrl_base   = (uint16_t)(WUJI_AW88480_SYSCTRL_MUSIC & ~WUJI_AW88480_SYSCTRL_SAFE_OFF);
	dev->sysctrl2_upper = WUJI_AW88480_SYSCTRL2_UPPER;
	dev->target_atten   = WUJI_AW88480_DEFAULT_ATTEN;
	dev->cur_atten      = WUJI_AW88480_VOL_MUTE;
	dev->muted          = true;
}

int
wuji_aw88480_probe(struct wuji_aw88480_dev *dev)
{
	if (!dev || !dev->bus.reg_read16) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint16_t id = 0U;
	int rc = aw_rd16(dev, WUJI_AW88480_REG_ID, &id);
	if (rc != 0) {
		return rc;
	}
	dev->chip_id = id;
	if (id != WUJI_AW88480_CHIP_ID) {
		dev->last_err = WUJI_AWPA_ERR_NODEV;
		return WUJI_AWPA_ERR_NODEV;
	}
	(void)aw_rd16(dev, WUJI_AW88480_REG_SYSST, &dev->last_sysst);
	(void)aw_rd16(dev, WUJI_AW88480_REG_I2SCTRL1, &dev->i2sctrl1);
	(void)aw_rd16(dev, WUJI_AW88480_REG_I2SCTRL2, &dev->i2sctrl2);
	if (dev->state == WUJI_AW88480_ST_UNINIT) {
		dev->state = WUJI_AW88480_ST_PROBED;
	}
	dev->last_err = 0;
	return 0;
}

int
wuji_aw88480_init(struct wuji_aw88480_dev *dev,
                  const struct wuji_aw88480_acf_profile *acf_opt,
                  uint16_t slot_bits)
{
	if (!dev || !dev->bus.reg_read16 || !dev->bus.reg_write16) {
		return WUJI_AWPA_ERR_INVAL;
	}
	int rc = wuji_aw88480_probe(dev);
	if (rc != 0) {
		return rc;
	}

	/* Soft reset (0x55AA -> reg 0x00) and re-verify chip ID 0x2418 */
	rc = aw_wr16(dev, WUJI_AW88480_REG_ID, WUJI_AW88480_SOFT_RESET_VAL);
	if (rc != 0) {
		return rc;
	}
	dev_delay(dev, WUJI_AW88480_SRST_WAIT_US);

	uint16_t id2 = 0U;
	rc = aw_rd16(dev, WUJI_AW88480_REG_ID, &id2);
	if (rc != 0 || id2 != WUJI_AW88480_CHIP_ID) {
		dev->last_err = (rc != 0) ? rc : WUJI_AWPA_ERR_NODEV;
		return dev->last_err;
	}

	/* Mask all interrupts (polled mode) */
	rc = aw_wr16(dev, WUJI_AW88480_REG_SYSINTM, WUJI_AW88480_SYSINTM_MASK_ALL);
	if (rc != 0) {
		return rc;
	}

	dev->acf_regs_applied = 0U;
	dev->sysctrl_base     = (uint16_t)(WUJI_AW88480_SYSCTRL_MUSIC & ~WUJI_AW88480_SYSCTRL_SAFE_OFF);
	dev->sysctrl2_upper   = WUJI_AW88480_SYSCTRL2_UPPER;

	if (acf_opt && acf_opt->chip_id == WUJI_AW88480_CHIP_ID && acf_opt->reg_count > 0U) {
		/* Apply runtime-loaded ACF Music table, ALWAYS enforcing safe muted/powered-down state! */
		for (uint32_t i = 0U; i < acf_opt->reg_count; ++i) {
			uint8_t  reg = (uint8_t)acf_opt->regs[i].reg;
			uint16_t val = acf_opt->regs[i].val;
			if (reg == WUJI_AW88480_REG_ID) {
				continue;
			}
			if (reg == WUJI_AW88480_REG_SYSCTRL) {
				dev->sysctrl_base = (uint16_t)(val & ~WUJI_AW88480_SYSCTRL_SAFE_OFF);
				val |= WUJI_AW88480_SYSCTRL_SAFE_OFF;
			} else if (reg == WUJI_AW88480_REG_SYSCTRL2) {
				dev->sysctrl2_upper = (uint16_t)(val & WUJI_AW88480_VOL_UPPER_MASK);
				val = (uint16_t)(dev->sysctrl2_upper | WUJI_AW88480_VOL_MUTE);
			} else if (reg == WUJI_AW88480_REG_I2SCTRL3) {
				/* Keep TXEN (BIT 5 on 0x2418) disabled while TX IV-sense graph is unused */
				val &= (uint16_t)(~WUJI_AW88480_I2SCTRL3_TXEN);
			}
			rc = aw_wr16(dev, reg, val);
			if (rc != 0) {
				return rc;
			}
			dev->acf_regs_applied++;
		}
	} else {
		/* Deterministic open PCM/I2S init verified against Wuji aw882xx_dlkm.ko + acdb */
		uint16_t i2s1 = wuji_aw88480_build_i2sctrl1(48000U, slot_bits ? slot_bits : 32U);
		uint16_t i2s2 = (dev->channel == 0U) ? WUJI_AW88480_I2SCTRL2_LEFT : WUJI_AW88480_I2SCTRL2_RIGHT;
		uint16_t i2s3 = (dev->channel == 0U) ? WUJI_AW88480_I2SCTRL3_LEFT_RX : WUJI_AW88480_I2SCTRL3_RIGHT_RX;

		rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
		             (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_SAFE_OFF));
		if (rc != 0) return rc;
		rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL2,
		             (uint16_t)(dev->sysctrl2_upper | WUJI_AW88480_VOL_MUTE));
		if (rc != 0) return rc;
		rc = aw_wr16(dev, WUJI_AW88480_REG_I2SCTRL1, i2s1);
		if (rc != 0) return rc;
		rc = aw_wr16(dev, WUJI_AW88480_REG_I2SCTRL2, i2s2);
		if (rc != 0) return rc;
		rc = aw_wr16(dev, WUJI_AW88480_REG_I2SCTRL3, i2s3);
		if (rc != 0) return rc;
		rc = aw_wr16(dev, WUJI_AW88480_REG_NGCTRL, WUJI_AW88480_NGCTRL_DEFAULT);
		if (rc != 0) return rc;
	}

	/* Ensure hardware-enforced safe standby regardless of ACF contents */
	rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL2,
	             (uint16_t)(dev->sysctrl2_upper | WUJI_AW88480_VOL_MUTE));
	if (rc != 0) return rc;
	rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
	             (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_SAFE_OFF));
	if (rc != 0) return rc;

	(void)aw_rd16(dev, WUJI_AW88480_REG_SYSST, &dev->last_sysst);
	(void)aw_rd16(dev, WUJI_AW88480_REG_SYSCTRL, &dev->last_sysctrl);
	(void)aw_rd16(dev, WUJI_AW88480_REG_NGCTRL, &dev->last_ngctrl);
	(void)aw_rd16(dev, WUJI_AW88480_REG_I2SCTRL1, &dev->i2sctrl1);
	(void)aw_rd16(dev, WUJI_AW88480_REG_I2SCTRL2, &dev->i2sctrl2);

	dev->cur_atten   = WUJI_AW88480_VOL_MUTE;
	dev->muted       = true;
	dev->initialized = true;
	dev->state       = WUJI_AW88480_ST_STANDBY;
	dev->last_err    = 0;
	return 0;
}

int
wuji_aw88480_start(struct wuji_aw88480_dev *dev)
{
	if (!dev || !dev->initialized) {
		return WUJI_AWPA_ERR_INVAL;
	}
	if (dev->state == WUJI_AW88480_ST_RUNNING) {
		return 0;
	}

	/* Step 1: Keep volume muted and clear PWDN only (keep AMPPD | HMUTE | ULS_HMUTE set). */
	int rc = aw_write_atten_direct(dev, WUJI_AW88480_VOL_MUTE);
	if (rc != 0) {
		return rc;
	}
	uint16_t ctrl_pll = (uint16_t)(dev->sysctrl_base |
	                               WUJI_AW88480_SYSCTRL_AMPPD |
	                               WUJI_AW88480_SYSCTRL_HMUTE |
	                               WUJI_AW88480_SYSCTRL_ULS_HMUTE);
	rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, ctrl_pll);
	if (rc != 0) {
		return rc;
	}

	/* Step 2: Poll SYSST & 0x0011 (PLLS | CLKS) up to 10 x 2 ms = 20 ms. */
	uint16_t st = 0U;
	bool pll_ok = false;
	for (uint32_t i = 0U; i < WUJI_AW88480_PLL_POLL_TRIES; ++i) {
		dev_delay(dev, WUJI_AW88480_PLL_POLL_STEP_US);
		rc = aw_rd16(dev, WUJI_AW88480_REG_SYSST, &st);
		if (rc != 0) {
			aw_force_safe_off(dev);
			dev->state = WUJI_AW88480_ST_STANDBY;
			return rc;
		}
		dev->last_sysst = st;
		if ((st & WUJI_AW88480_SYSST_PLL_LOCK) == WUJI_AW88480_SYSST_PLL_LOCK) {
			pll_ok = true;
			break;
		}
	}
	if (!pll_ok) {
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_FAULT;
		dev->last_err = WUJI_AWPA_ERR_TIMEDOUT;
		return WUJI_AWPA_ERR_TIMEDOUT;
	}

	/* Step 3: Clear AMPPD while keeping HMUTE | ULS_HMUTE set, then settle 1 ms. */
	uint16_t ctrl_amp = (uint16_t)(dev->sysctrl_base |
	                               WUJI_AW88480_SYSCTRL_HMUTE |
	                               WUJI_AW88480_SYSCTRL_ULS_HMUTE);
	rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, ctrl_amp);
	if (rc != 0) {
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_STANDBY;
		return rc;
	}
	dev->last_sysctrl = ctrl_amp;
	dev_delay(dev, WUJI_AW88480_AMPPD_WAIT_US);

	/* Step 4: Match stock Wuji aw882xx_dlkm.ko aw_dev_sysst_check (0x68b8..0x6998):
	 * Read NGCTRL (REG 0x52). When Noise Gate BIT(0) is enabled, Class-D switching (SWS)
	 * stays 0 during silence/HMUTE, so healthy SYSST requires 0x0211 (BSTS | CLKS | PLLS).
	 * When Noise Gate is disabled, SWS must assert -> require 0x0311 (SWS | BSTS | CLKS | PLLS). */
	uint16_t ngctrl = 0U;
	rc = aw_rd16(dev, WUJI_AW88480_REG_NGCTRL, &ngctrl);
	if (rc != 0) {
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_STANDBY;
		return rc;
	}
	dev->last_ngctrl = ngctrl;
	const uint16_t ready_bits = ((ngctrl & WUJI_AW88480_NGCTRL_EN) != 0U)
	                                ? WUJI_AW88480_SYSST_NG_READY
	                                : WUJI_AW88480_SYSST_FULL_READY;

	bool pwr_ok = false;
	for (uint32_t i = 0U; i < WUJI_AW88480_PLL_POLL_TRIES; ++i) {
		rc = aw_rd16(dev, WUJI_AW88480_REG_SYSST, &st);
		if (rc != 0) {
			aw_force_safe_off(dev);
			dev->state = WUJI_AW88480_ST_STANDBY;
			return rc;
		}
		dev->last_sysst = st;
		if ((st & WUJI_AW88480_SYSST_FAULT_MASK) != 0U) {
			dev->last_fault_mask = (uint16_t)(st & WUJI_AW88480_SYSST_FAULT_MASK);
			aw_force_safe_off(dev);
			dev->state = WUJI_AW88480_ST_FAULT;
			dev->last_err = WUJI_AWPA_ERR_FAULT;
			return WUJI_AWPA_ERR_FAULT;
		}
		if ((st & ready_bits) == ready_bits) {
			pwr_ok = true;
			break;
		}
		dev_delay(dev, WUJI_AW88480_PLL_POLL_STEP_US);
	}
	if (!pwr_ok) {
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_FAULT;
		dev->last_err = WUJI_AWPA_ERR_TIMEDOUT;
		return WUJI_AWPA_ERR_TIMEDOUT;
	}

	/* Step 5: Mandatory fault check (SYSST & 0x482A == 0) before unmuting! */
	uint16_t faults = (uint16_t)(st & WUJI_AW88480_SYSST_FAULT_MASK);
	dev->last_fault_mask = faults;
	if (faults != 0U) {
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_FAULT;
		dev->last_err = WUJI_AWPA_ERR_FAULT;
		return WUJI_AWPA_ERR_FAULT;
	}

	/* Step 6: Start at safe -32 dB (or quieter target), clear ULS_HMUTE then HMUTE
	 * (matching stock aw882xx_device_start order), then ramp smoothly to target. */
	uint16_t clamped_target = wuji_aw88480_clamp_atten(dev->target_atten);
	uint16_t initial_atten = (clamped_target > WUJI_AW88480_DEFAULT_ATTEN) ?
	                         clamped_target : WUJI_AW88480_DEFAULT_ATTEN;
	rc = aw_write_atten_direct(dev, initial_atten);
	if (rc != 0) {
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_STANDBY;
		return rc;
	}

	if (!dev->muted && clamped_target < WUJI_AW88480_VOL_MUTE) {
		uint16_t ctrl_nouls = (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_HMUTE);
		rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, ctrl_nouls);
		if (rc == 0) {
			rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, dev->sysctrl_base);
		}
		if (rc != 0) {
			aw_force_safe_off(dev);
			dev->state = WUJI_AW88480_ST_STANDBY;
			return rc;
		}
		dev->last_sysctrl = dev->sysctrl_base;
		rc = aw_ramp_atten(dev, clamped_target);
		if (rc != 0) {
			aw_force_safe_off(dev);
			dev->state = WUJI_AW88480_ST_STANDBY;
			return rc;
		}
	}
	(void)aw_rd16(dev, WUJI_AW88480_REG_SYSST, &dev->last_sysst);

	dev->state = WUJI_AW88480_ST_RUNNING;
	dev->last_err = 0;
	return 0;
}

int
wuji_aw88480_stop(struct wuji_aw88480_dev *dev)
{
	if (!dev || !dev->initialized) {
		return WUJI_AWPA_ERR_INVAL;
	}

	/* Mandatory click-free stop order:
	 * 1. Set ULS_HMUTE
	 * 2. Ramp volume to 0x3FF (mute)
	 * 3. Set HMUTE + sleep 10 ms
	 * 4. Set AMPPD | PWDN */
	int rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
	                 (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_ULS_HMUTE));
	if (rc == 0) {
		rc = aw_ramp_atten(dev, WUJI_AW88480_VOL_MUTE);
	}
	if (rc == 0) {
		rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
		             (uint16_t)(dev->sysctrl_base |
		                        WUJI_AW88480_SYSCTRL_ULS_HMUTE |
		                        WUJI_AW88480_SYSCTRL_HMUTE));
	}
	dev_delay(dev, WUJI_AW88480_STOP_MUTE_US);
	int rc_off = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
	                     (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_SAFE_OFF));
	if (rc == 0) {
		rc = rc_off;
	}
	dev->state = WUJI_AW88480_ST_STANDBY;
	dev->last_err = rc;
	return rc;
}

int
wuji_aw88480_set_mute(struct wuji_aw88480_dev *dev, bool mute)
{
	if (!dev || !dev->initialized) {
		return WUJI_AWPA_ERR_INVAL;
	}
	dev->muted = mute;
	if (dev->state != WUJI_AW88480_ST_RUNNING) {
		return 0;
	}
	if (mute) {
		int rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
		                 (uint16_t)(dev->sysctrl_base | WUJI_AW88480_SYSCTRL_ULS_HMUTE));
		if (rc != 0) return rc;
		rc = aw_ramp_atten(dev, WUJI_AW88480_VOL_MUTE);
		if (rc != 0) return rc;
		return aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
		               (uint16_t)(dev->sysctrl_base |
		                          WUJI_AW88480_SYSCTRL_ULS_HMUTE |
		                          WUJI_AW88480_SYSCTRL_HMUTE));
	} else {
		uint16_t target = wuji_aw88480_clamp_atten(dev->target_atten);
		if (target >= WUJI_AW88480_VOL_MUTE) {
			return 0;
		}
		int rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, dev->sysctrl_base);
		if (rc != 0) return rc;
		return aw_ramp_atten(dev, target);
	}
}

int
wuji_aw88480_set_atten(struct wuji_aw88480_dev *dev, uint16_t atten_steps)
{
	if (!dev || !dev->initialized) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint16_t clamped = wuji_aw88480_clamp_atten(atten_steps);
	dev->target_atten = clamped;
	if (dev->state != WUJI_AW88480_ST_RUNNING || dev->muted) {
		return 0;
	}
	if (clamped >= WUJI_AW88480_VOL_MUTE) {
		int rc = aw_ramp_atten(dev, WUJI_AW88480_VOL_MUTE);
		if (rc != 0) return rc;
		return aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL,
		               (uint16_t)(dev->sysctrl_base |
		                          WUJI_AW88480_SYSCTRL_HMUTE |
		                          WUJI_AW88480_SYSCTRL_ULS_HMUTE));
	}
	int rc = aw_wr16(dev, WUJI_AW88480_REG_SYSCTRL, dev->sysctrl_base);
	if (rc != 0) return rc;
	return aw_ramp_atten(dev, clamped);
}

int
wuji_aw88480_set_volume_pct(struct wuji_aw88480_dev *dev, uint8_t pct)
{
	if (!dev || !dev->initialized) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint16_t atten = wuji_aw88480_vol_pct_to_atten(pct);
	if (pct == 0U) {
		dev->target_atten = WUJI_AW88480_VOL_MUTE;
		return wuji_aw88480_set_mute(dev, true);
	}
	dev->muted = false;
	return wuji_aw88480_set_atten(dev, atten);
}

int
wuji_aw88480_check_health(struct wuji_aw88480_dev *dev, uint16_t *sysst_out,
                          uint16_t *faults_out)
{
	if (!dev || !dev->bus.reg_read16) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint16_t st = 0U;
	int rc = aw_rd16(dev, WUJI_AW88480_REG_SYSST, &st);
	if (rc != 0) {
		return rc;
	}
	uint16_t faults = (uint16_t)(st & WUJI_AW88480_SYSST_FAULT_MASK);
	dev->last_sysst = st;
	dev->last_fault_mask = faults;
	if (sysst_out) {
		*sysst_out = st;
	}
	if (faults_out) {
		*faults_out = faults;
	}
	if (faults != 0U && dev->state == WUJI_AW88480_ST_RUNNING) {
		/* Auto-protect speaker on any thermal/overcurrent/UVLO/no-clock fault! */
		aw_force_safe_off(dev);
		dev->state = WUJI_AW88480_ST_FAULT;
		dev->last_err = WUJI_AWPA_ERR_FAULT;
		return WUJI_AWPA_ERR_FAULT;
	}
	return 0;
}

/* --- SM8850 Hardware Layer (GCC SE4 + QUP1 SE4 GENI I2C + TLMM) --- */

static uint32_t
gcc_rd32_adapter(void *ctx, uint32_t reg_off)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	return reg_rd32(&hw->ops.gcc, reg_off);
}

static void
gcc_wr32_adapter(void *ctx, uint32_t reg_off, uint32_t val)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	reg_wr32(&hw->ops.gcc, reg_off, val);
}

static uint32_t
se4_rd32_adapter(void *ctx, uint32_t reg_off)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	return reg_rd32(&hw->ops.se4, reg_off);
}

static void
se4_wr32_adapter(void *ctx, uint32_t reg_off, uint32_t val)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	reg_wr32(&hw->ops.se4, reg_off, val);
}

static void
se4_delay_adapter(void *ctx, uint32_t us)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	hw_delay(hw, us);
}

static int
hw_bus_rd16(void *ctx, uint8_t addr, uint8_t reg, uint16_t *val_out)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	return wuji_aw88480_geni_read16(&hw->i2c, addr, reg, val_out);
}

static int
hw_bus_wr16(void *ctx, uint8_t addr, uint8_t reg, uint16_t val)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	return wuji_aw88480_geni_write16(&hw->i2c, addr, reg, val);
}

static void
hw_bus_delay(void *ctx, uint32_t us)
{
	struct wuji_aw88480_hw *hw = (struct wuji_aw88480_hw *)ctx;
	hw_delay(hw, us);
}

static int
poll_cbcr_on(struct wuji_aw88480_hw *hw, uint32_t cbcr_off, bool allow_hw_ctl)
{
	for (uint32_t i = 0U; i < 200U; ++i) {
		uint32_t v = reg_rd32(&hw->ops.gcc, cbcr_off);
		if ((v & WUJI_AUD_GCC_CBCR_CLK_OFF) == 0U) {
			return 0;
		}
		if (allow_hw_ctl && (v & WUJI_AUD_GCC_CBCR_HW_CTL) != 0U) {
			return 0;
		}
		hw_delay(hw, 10U);
	}
	return WUJI_AWPA_ERR_TIMEDOUT;
}

static void
save_pin(const struct wuji_aud_reg_io *io, struct wuji_aud_saved_pin *dst)
{
	if (!io || !io->rd32 || !dst || dst->valid) {
		return;
	}
	dst->ctl   = reg_rd32(io, WUJI_AUD_TLMM_CTL_OFF);
	dst->io    = reg_rd32(io, WUJI_AUD_TLMM_IO_OFF);
	dst->valid = true;
}

static void
restore_pin(const struct wuji_aud_reg_io *io, struct wuji_aud_saved_pin *src)
{
	if (!io || !io->wr32 || !src || !src->valid) {
		return;
	}
	reg_wr32(io, WUJI_AUD_TLMM_IO_OFF, src->io);
	reg_wr32(io, WUJI_AUD_TLMM_CTL_OFF, src->ctl);
	src->valid = false;
}

void
wuji_aw88480_hw_init_struct(struct wuji_aw88480_hw *hw,
                            const struct wuji_aw88480_hw_ops *ops)
{
	if (!hw) {
		return;
	}
	memset(hw, 0, sizeof(*hw));
	if (ops) {
		hw->ops = *ops;
	}

	hw->i2c.ops.ctx      = hw;
	hw->i2c.ops.rd32     = se4_rd32_adapter;
	hw->i2c.ops.wr32     = se4_wr32_adapter;
	hw->i2c.ops.delay_us = se4_delay_adapter;
	hw->i2c.bus_khz      = 400U;
	hw->i2c.poll_only    = true;

	struct wuji_aw88480_bus_ops bus = {
		.ctx         = hw,
		.reg_read16  = hw_bus_rd16,
		.reg_write16 = hw_bus_wr16,
		.delay_us    = hw_bus_delay,
	};
	wuji_aw88480_dev_setup(&hw->left, WUJI_AW88480_ADDR_LEFT, 0U, &bus);
	wuji_aw88480_dev_setup(&hw->right, WUJI_AW88480_ADDR_RIGHT, 1U, &bus);
	hw->volume_pct = 50U;
	hw->muted      = true;
}

int
wuji_aw88480_hw_enable_clocks(struct wuji_aw88480_hw *hw)
{
	if (!hw || !hw->ops.gcc.rd32 || !hw->ops.gcc.wr32) {
		return WUJI_AWPA_ERR_INVAL;
	}
	if (hw->clocks_enabled) {
		return 0;
	}

	/* Configure QUP1 SE4 RCG to 19.2 MHz bi_tcxo bypass (CFG_RCGR = 0) */
	hw->saved_rcg_cfg = reg_rd32(&hw->ops.gcc, WUJI_AUD_GCC_RCG_CFG);
	reg_wr32(&hw->ops.gcc, WUJI_AUD_GCC_RCG_CFG, 0U);
	reg_wr32(&hw->ops.gcc, WUJI_AUD_GCC_RCG_CMD, WUJI_AUD_GCC_RCG_UPDATE);
	bool rcg_ok = false;
	for (uint32_t i = 0U; i < 200U; ++i) {
		if ((reg_rd32(&hw->ops.gcc, WUJI_AUD_GCC_RCG_CMD) & WUJI_AUD_GCC_RCG_UPDATE) == 0U) {
			rcg_ok = true;
			break;
		}
		hw_delay(hw, 10U);
	}
	if (!rcg_ok) {
		hw->last_err = WUJI_AWPA_ERR_TIMEDOUT;
		return WUJI_AWPA_ERR_TIMEDOUT;
	}

	/* Vote QUP1 common (18..21) + SE4 (BIT 26) via lock-free shared GCC+0x52008 arbiter */
	uint32_t before = 0U, after = 0U;
	int rc = wuji_gcc_52008_rmw(hw->ops.gcc_owner_word,
	                            WUJI_GCC_OWNER_AUDI,
	                            WUJI_GCC_VOTE_REG_52008,
	                            WUJI_GCC_52008_AUDIO_ALL,
	                            0U,
	                            0U,
	                            gcc_rd32_adapter,
	                            gcc_wr32_adapter,
	                            hw,
	                            &before,
	                            &after);
	if (rc != 0) {
		hw->last_err = rc;
		return rc;
	}
	hw->saved_gcc_52008 = before;

	rc = poll_cbcr_on(hw, WUJI_AUD_GCC_CBCR_M_AXI, true);
	if (rc == 0) rc = poll_cbcr_on(hw, WUJI_AUD_GCC_CBCR_S_AHB, true);
	if (rc == 0) rc = poll_cbcr_on(hw, WUJI_AUD_GCC_CBCR_CORE, false);
	if (rc == 0) rc = poll_cbcr_on(hw, WUJI_AUD_GCC_CBCR_CORE_2X, false);
	if (rc == 0) rc = poll_cbcr_on(hw, WUJI_AUD_GCC_CBCR_SE4, false);
	if (rc != 0) {
		hw->clocks_enabled = true;
		wuji_aw88480_hw_release_clocks(hw);
		hw->last_err = rc;
		return rc;
	}

	hw->clocks_enabled = true;
	hw->last_err = 0;
	return 0;
}

void
wuji_aw88480_hw_release_clocks(struct wuji_aw88480_hw *hw)
{
	if (!hw || !hw->clocks_enabled || !hw->ops.gcc.rd32 || !hw->ops.gcc.wr32) {
		return;
	}
	uint32_t live_52008 = reg_rd32(&hw->ops.gcc, WUJI_GCC_VOTE_REG_52008);
	uint32_t live_52010 = reg_rd32(&hw->ops.gcc, WUJI_GCC_VOTE_REG_52010);
	uint32_t clr_mask   = wuji_gcc_52008_qup1_se4_release_mask(
		hw->saved_gcc_52008, live_52008, live_52010);
	if (clr_mask != 0U) {
		(void)wuji_gcc_52008_rmw(hw->ops.gcc_owner_word,
		                         WUJI_GCC_OWNER_AUDI,
		                         WUJI_GCC_VOTE_REG_52008,
		                         0U,
		                         clr_mask,
		                         0U,
		                         gcc_rd32_adapter,
		                         gcc_wr32_adapter,
		                         hw,
		                         NULL,
		                         NULL);
	}
	hw->clocks_enabled = false;
}

int
wuji_aw88480_hw_configure_i2c_pins(struct wuji_aw88480_hw *hw, bool pulse_reset)
{
	if (!hw || !hw->ops.tlmm_sda.rd32 || !hw->ops.tlmm_sda.wr32 ||
	    !hw->ops.tlmm_scl.rd32 || !hw->ops.tlmm_scl.wr32) {
		return WUJI_AWPA_ERR_INVAL;
	}

	save_pin(&hw->ops.tlmm_sda, &hw->saved_sda);
	save_pin(&hw->ops.tlmm_scl, &hw->saved_scl);

	uint32_t sda_ctl = wuji_aud_tlmm_build_i2c_cfg(hw->saved_sda.ctl, 1U);
	uint32_t scl_ctl = wuji_aud_tlmm_build_i2c_cfg(hw->saved_scl.ctl, 1U);
	reg_wr32(&hw->ops.tlmm_sda, WUJI_AUD_TLMM_CTL_OFF, sda_ctl);
	reg_wr32(&hw->ops.tlmm_scl, WUJI_AUD_TLMM_CTL_OFF, scl_ctl);

	/* Active-low reset on GPIO 114 (Left) and GPIO 69 (Right):
	 * ALWAYS write IO=0 BEFORE enabling OE (BIT 9) to prevent glitches!
	 * Standard TLMM (< 210): NEVER set EGPIO_ENABLE BIT(12). */
	if (pulse_reset && hw->ops.tlmm_rst_l.wr32 && hw->ops.tlmm_rst_r.wr32) {
		save_pin(&hw->ops.tlmm_rst_l, &hw->saved_rst_l);
		save_pin(&hw->ops.tlmm_rst_r, &hw->saved_rst_r);

		uint32_t rst_l_ctl = wuji_aud_tlmm_build_rst_cfg(hw->saved_rst_l.ctl);
		uint32_t rst_r_ctl = wuji_aud_tlmm_build_rst_cfg(hw->saved_rst_r.ctl);

		/* Assert active-low reset (IO=0 before OE=1) */
		reg_wr32(&hw->ops.tlmm_rst_l, WUJI_AUD_TLMM_IO_OFF, 0U);
		reg_wr32(&hw->ops.tlmm_rst_r, WUJI_AUD_TLMM_IO_OFF, 0U);
		reg_wr32(&hw->ops.tlmm_rst_l, WUJI_AUD_TLMM_CTL_OFF, rst_l_ctl);
		reg_wr32(&hw->ops.tlmm_rst_r, WUJI_AUD_TLMM_CTL_OFF, rst_r_ctl);
		hw_delay(hw, WUJI_AW88480_RST_LOW_US);

		/* Release reset (IO=BIT 1 = HIGH) and wait >= 3 ms for I2C readiness */
		reg_wr32(&hw->ops.tlmm_rst_l, WUJI_AUD_TLMM_IO_OFF, WUJI_AUD_TLMM_IO_OUT_BIT);
		reg_wr32(&hw->ops.tlmm_rst_r, WUJI_AUD_TLMM_IO_OFF, WUJI_AUD_TLMM_IO_OUT_BIT);
		hw_delay(hw, WUJI_AW88480_RST_HIGH_US);
	}

	hw->i2c_pins_configured = true;
	return 0;
}

void
wuji_aw88480_hw_restore_i2c_pins(struct wuji_aw88480_hw *hw)
{
	if (!hw || !hw->i2c_pins_configured) {
		return;
	}
	restore_pin(&hw->ops.tlmm_rst_l, &hw->saved_rst_l);
	restore_pin(&hw->ops.tlmm_rst_r, &hw->saved_rst_r);
	restore_pin(&hw->ops.tlmm_sda, &hw->saved_sda);
	restore_pin(&hw->ops.tlmm_scl, &hw->saved_scl);
	hw->i2c_pins_configured = false;
}

int
wuji_aw88480_hw_configure_mi2s_pins(struct wuji_aw88480_hw *hw, bool active)
{
	if (!hw) {
		return WUJI_AWPA_ERR_INVAL;
	}
	uint32_t ctl = active ? WUJI_AUD_TLMM_MI2S_ACTIVE_CTL : WUJI_AUD_TLMM_MI2S_SLEEP_CTL;
	for (unsigned i = 0U; i < 4U; ++i) {
		if (!hw->ops.tlmm_mi2s[i].wr32) {
			return WUJI_AWPA_ERR_INVAL;
		}
		if (active) {
			save_pin(&hw->ops.tlmm_mi2s[i], &hw->saved_mi2s[i]);
		}
		reg_wr32(&hw->ops.tlmm_mi2s[i], WUJI_AUD_TLMM_CTL_OFF, ctl);
	}
	hw->mi2s_pins_active = active;
	return 0;
}

int
wuji_aw88480_hw_bringup(struct wuji_aw88480_hw *hw, bool read_only,
                        const uint8_t *acf_blob, size_t acf_len,
                        uint16_t slot_bits)
{
	if (!hw) {
		return WUJI_AWPA_ERR_INVAL;
	}
	hw->read_only  = read_only;
	hw->ready_mask = 0U;

	int rc = wuji_aw88480_hw_enable_clocks(hw);
	if (rc != 0) {
		return rc;
	}
	rc = wuji_aw88480_hw_configure_i2c_pins(hw, !read_only);
	if (rc != 0) {
		wuji_aw88480_hw_release_clocks(hw);
		return rc;
	}
	rc = wuji_geni_i2c_init(&hw->i2c);
	if (rc != 0) {
		wuji_aw88480_hw_restore_i2c_pins(hw);
		wuji_aw88480_hw_release_clocks(hw);
		hw->last_err = rc;
		return rc;
	}

	int rc_l = 0, rc_r = 0;
	if (read_only) {
		rc_l = wuji_aw88480_probe(&hw->left);
		rc_r = wuji_aw88480_probe(&hw->right);
		/* If both NACK because amps were held in reset by UEFI, release reset once and retry probe. */
		if (rc_l != 0 && rc_r != 0 && hw->ops.tlmm_rst_l.wr32 && hw->ops.tlmm_rst_r.wr32) {
			(void)wuji_aw88480_hw_configure_i2c_pins(hw, true);
			rc_l = wuji_aw88480_probe(&hw->left);
			rc_r = wuji_aw88480_probe(&hw->right);
		}
	} else {
		struct wuji_aw88480_acf_profile prof_l;
		struct wuji_aw88480_acf_profile prof_r;
		const struct wuji_aw88480_acf_profile *pl = NULL;
		const struct wuji_aw88480_acf_profile *pr = NULL;
		if (acf_blob && acf_len >= ACF_HDR_SIZE) {
			if (wuji_aw88480_acf_extract_music(acf_blob, acf_len, 0U, &prof_l) == 0) {
				pl = &prof_l;
			}
			if (wuji_aw88480_acf_extract_music(acf_blob, acf_len, 1U, &prof_r) == 0) {
				pr = &prof_r;
			}
		}
		rc_l = wuji_aw88480_init(&hw->left, pl, slot_bits);
		rc_r = wuji_aw88480_init(&hw->right, pr, slot_bits);
	}

	if (rc_l == 0) {
		hw->ready_mask |= WUJI_AUD_CH_LEFT;
	}
	if (rc_r == 0) {
		hw->ready_mask |= WUJI_AUD_CH_RIGHT;
	}

	/* Fallback once to 100 kHz I2C if 400 kHz hit a bus/protocol error on both amps */
	if (hw->ready_mask == 0U && hw->i2c.bus_khz != 100U) {
		if (wuji_geni_i2c_set_bus_khz(&hw->i2c, 100U) == 0) {
			if (read_only) {
				rc_l = wuji_aw88480_probe(&hw->left);
				rc_r = wuji_aw88480_probe(&hw->right);
			} else {
				struct wuji_aw88480_acf_profile prof_l;
				struct wuji_aw88480_acf_profile prof_r;
				const struct wuji_aw88480_acf_profile *pl = NULL;
				const struct wuji_aw88480_acf_profile *pr = NULL;
				if (acf_blob && acf_len >= ACF_HDR_SIZE) {
					if (wuji_aw88480_acf_extract_music(acf_blob, acf_len, 0U, &prof_l) == 0) pl = &prof_l;
					if (wuji_aw88480_acf_extract_music(acf_blob, acf_len, 1U, &prof_r) == 0) pr = &prof_r;
				}
				rc_l = wuji_aw88480_init(&hw->left, pl, slot_bits);
				rc_r = wuji_aw88480_init(&hw->right, pr, slot_bits);
			}
			if (rc_l == 0) hw->ready_mask |= WUJI_AUD_CH_LEFT;
			if (rc_r == 0) hw->ready_mask |= WUJI_AUD_CH_RIGHT;
		}
	}

	if (hw->ready_mask == 0U) {
		wuji_aw88480_hw_teardown(hw);
		hw->last_err = (rc_l != 0) ? rc_l : WUJI_AWPA_ERR_NODEV;
		return hw->last_err;
	}

	hw->last_err = 0;
	return 0;
}

int
wuji_aw88480_hw_start_amps(struct wuji_aw88480_hw *hw)
{
	if (!hw || hw->read_only || hw->ready_mask == 0U) {
		return WUJI_AWPA_ERR_PERM;
	}
	int rc_l = 0, rc_r = 0;
	if ((hw->ready_mask & WUJI_AUD_CH_LEFT) != 0U) {
		hw->left.target_atten = wuji_aw88480_vol_pct_to_atten(hw->volume_pct);
		hw->left.muted        = hw->muted;
		rc_l = wuji_aw88480_start(&hw->left);
	}
	if ((hw->ready_mask & WUJI_AUD_CH_RIGHT) != 0U) {
		hw->right.target_atten = wuji_aw88480_vol_pct_to_atten(hw->volume_pct);
		hw->right.muted        = hw->muted;
		rc_r = wuji_aw88480_start(&hw->right);
	}
	hw->last_err = (rc_l != 0) ? rc_l : rc_r;
	return hw->last_err;
}

int
wuji_aw88480_hw_stop_amps(struct wuji_aw88480_hw *hw)
{
	if (!hw) {
		return WUJI_AWPA_ERR_INVAL;
	}
	int rc = 0;
	if (hw->left.initialized) {
		int r = wuji_aw88480_stop(&hw->left);
		if (r != 0) rc = r;
	}
	if (hw->right.initialized) {
		int r = wuji_aw88480_stop(&hw->right);
		if (r != 0 && rc == 0) rc = r;
	}
	return rc;
}

int
wuji_aw88480_hw_set_volume(struct wuji_aw88480_hw *hw, uint8_t pct)
{
	if (!hw) {
		return WUJI_AWPA_ERR_INVAL;
	}
	if (pct > 100U) {
		pct = 100U;
	}
	hw->volume_pct = pct;
	hw->muted      = (pct == 0U);
	if (hw->read_only) {
		return 0;
	}
	int rc = 0;
	if (hw->left.initialized) {
		int r = wuji_aw88480_set_volume_pct(&hw->left, pct);
		if (r != 0) rc = r;
	}
	if (hw->right.initialized) {
		int r = wuji_aw88480_set_volume_pct(&hw->right, pct);
		if (r != 0 && rc == 0) rc = r;
	}
	return rc;
}

int
wuji_aw88480_hw_set_mute(struct wuji_aw88480_hw *hw, bool mute)
{
	if (!hw) {
		return WUJI_AWPA_ERR_INVAL;
	}
	hw->muted = mute;
	if (hw->read_only) {
		return 0;
	}
	int rc = 0;
	if (hw->left.initialized) {
		int r = wuji_aw88480_set_mute(&hw->left, mute);
		if (r != 0) rc = r;
	}
	if (hw->right.initialized) {
		int r = wuji_aw88480_set_mute(&hw->right, mute);
		if (r != 0 && rc == 0) rc = r;
	}
	return rc;
}

void
wuji_aw88480_hw_teardown(struct wuji_aw88480_hw *hw)
{
	if (!hw) {
		return;
	}
	if (!hw->read_only) {
		(void)wuji_aw88480_hw_stop_amps(hw);
	}
	if (hw->mi2s_pins_active) {
		for (unsigned i = 0U; i < 4U; ++i) {
			restore_pin(&hw->ops.tlmm_mi2s[i], &hw->saved_mi2s[i]);
		}
		hw->mi2s_pins_active = false;
	}
	hw->ready_mask      = 0U;
	hw->i2c.initialized = false;
	wuji_aw88480_hw_restore_i2c_pins(hw);
	wuji_aw88480_hw_release_clocks(hw);
}
