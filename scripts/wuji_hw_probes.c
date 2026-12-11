/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (Lenovo Legion Y700 Wuji / TB324ZC) freestanding hardware probe & protocol helpers.
 */
#include "wuji_hw_probes.h"

static uint32_t rd_le32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p) {
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

uint16_t wuji_bl_nits_to_dbv(int32_t fixed_nits_16_16, uint32_t max_nits) {
	if (fixed_nits_16_16 <= 0) {
		return 0U;
	}
	if (max_nits == 0U) {
		max_nits = WUJI_BL_NITS_MAX;
	}
	uint64_t denom = (uint64_t)max_nits << 16;
	uint64_t numer = (uint64_t)(uint32_t)fixed_nits_16_16 * (uint64_t)WUJI_BL_DBV_MAX + (denom / 2U);
	uint64_t lvl = numer / denom;
	if (lvl < 1U) {
		lvl = 1U; /* Lit panel never rounds down to 0 (off) */
	}
	if (lvl > WUJI_BL_DBV_MAX) {
		lvl = WUJI_BL_DBV_MAX;
	}
	return (uint16_t)lvl;
}

uint16_t wuji_bl_millinits_to_dbv(int32_t milli_nits, uint32_t max_nits) {
	if (milli_nits <= 0) {
		return 0U;
	}
	if (max_nits == 0U) {
		max_nits = WUJI_BL_NITS_MAX;
	}
	uint64_t denom = (uint64_t)max_nits * 1000ULL;
	uint64_t numer = (uint64_t)(uint32_t)milli_nits * (uint64_t)WUJI_BL_DBV_MAX + (denom / 2U);
	uint64_t lvl = numer / denom;
	if (lvl < 1U) {
		lvl = 1U;
	}
	if (lvl > WUJI_BL_DBV_MAX) {
		lvl = WUJI_BL_DBV_MAX;
	}
	return (uint16_t)lvl;
}

uint16_t wuji_bl_slider_to_dbv(int32_t fixed_frac_16_16, uint32_t max_nits) {
	if (fixed_frac_16_16 <= 0) {
		return 0U;
	}
	if (max_nits == 0U) {
		max_nits = WUJI_BL_NITS_MAX;
	}
	uint32_t f = (uint32_t)fixed_frac_16_16;
	if (f > 0x10000U) {
		f = 0x10000U;
	}
	/* Piecewise-linear interpolation matching backlight-marketing-table:
	 *   0.00 -> 2, 0.25 -> 35, 0.50 -> 140, 0.75 -> 320, 1.00 -> max_nits (500). */
	const uint32_t knots[5] = { WUJI_BL_NITS_MIN, 35U, WUJI_BL_NITS_MID, 320U, max_nits };
	uint32_t seg = (f == 0x10000U) ? 3U : (f >> 14); /* 0..3 (quarter steps of 0x4000) */
	uint32_t rem = (f == 0x10000U) ? 0x4000U : (f & 0x3FFFU);
	uint64_t n0 = (uint64_t)knots[seg] << 16;
	uint64_t n1 = (uint64_t)knots[seg + 1U] << 16;
	uint64_t nits_16_16 = n0 + ((n1 - n0) * (uint64_t)rem) / 0x4000ULL;
	return wuji_bl_nits_to_dbv((int32_t)nits_16_16, max_nits);
}

size_t wuji_dsi_build_dcs_bl_cmd(uint16_t level_12bit, uint8_t out_pkt[8]) {
	if (!out_pkt) {
		return 0U;
	}
	if (level_12bit > WUJI_BL_DBV_MAX) {
		level_12bit = WUJI_BL_DBV_MAX;
	}
	/* Qualcomm DSI v2.10 CMD_DMA 4-byte packet header (LE), verified from stock msm_drm.ko
	 * dsi_message_tx (0x195528..0x1955e4):
	 *   byte 0: WC_lo (3 bytes payload: 0x51, DBV_hi, DBV_lo)
	 *   byte 1: WC_hi (0)
	 *   byte 2: DT (0x39 = MIPI_DSI_DCS_LONG_WRITE) | (VC=0 << 6)
	 *   byte 3: Flags (0x80 = DSI_CMD_LAST | 0x40 = DSI_CMD_LONG_PACKET -> 0xC0!)
	 *           Missing bit 6 (0x40) makes CMD_DMA treat the entry as a 4-byte short packet
	 *           and drop the 0x51 DBV_hi DBV_lo payload.
	 * Payload (qcom,mdss-dsi-bl-inverted-dbv: big-endian 12-bit DBV):
	 *   byte 4: 0x51 (MIPI_DCS_SET_DISPLAY_BRIGHTNESS)
	 *   byte 5: (level >> 8) & 0x0F
	 *   byte 6: level & 0xFF
	 *   byte 7: 0xFF (stock 4-byte DMA padding) */
	out_pkt[0] = 0x03U;
	out_pkt[1] = 0x00U;
	out_pkt[2] = 0x39U;
	out_pkt[3] = 0xC0U;
	out_pkt[4] = 0x51U;
	out_pkt[5] = (uint8_t)((level_12bit >> 8) & 0x0FU);
	out_pkt[6] = (uint8_t)(level_12bit & 0xFFU);
	out_pkt[7] = 0xFFU;
	return 8U;
}

bool wuji_smem_parse_toc(const void *toc_page, size_t len, struct wuji_smem_toc_summary *out) {
	if (!out) {
		return false;
	}
	out->valid = 0U;
	out->version = 0U;
	out->num_entries = 0U;
	out->has_soccp = 0U;
	out->soccp_offset = 0U;
	out->soccp_size = 0U;
	out->has_adsp = 0U;
	out->adsp_offset = 0U;
	out->adsp_size = 0U;

	if (!toc_page || len < 32U) {
		return false;
	}
	const uint8_t *b = (const uint8_t *)toc_page;
	uint32_t magic = rd_le32(b + 0U);
	if (magic != WUJI_SMEM_TOC_MAGIC) {
		return false;
	}
	uint32_t ver = rd_le32(b + 4U);
	uint32_t num = rd_le32(b + 8U);
	if (ver != 1U) {
		return false;
	}
	/* Standard Qualcomm smem_ptable_hdr is 32 bytes; each smem_ptable_entry is 32 bytes:
	 *   +0x00 offset (u32), +0x04 size (u32), +0x08 flags (u32),
	 *   +0x0c host0 (u16), +0x0e host1 (u16), +0x10 cacheline (u32), +0x14..0x1f reserved */
	size_t max_entries = (len - 32U) / 32U;
	if (num > max_entries) {
		num = (uint32_t)max_entries;
	}
	out->valid = 1U;
	out->version = ver;
	out->num_entries = num;

	for (uint32_t i = 0; i < num; i++) {
		const uint8_t *e = b + 32U + (size_t)i * 32U;
		uint32_t off = rd_le32(e + 0U);
		uint32_t sz  = rd_le32(e + 4U);
		uint16_t h0  = rd_le16(e + 12U);
		uint16_t h1  = rd_le16(e + 14U);
		if (sz == 0U || off >= WUJI_SMEM_SIZE || sz > WUJI_SMEM_SIZE - off) {
			continue;
		}
		bool apps_pair = (h0 == WUJI_SMEM_HOST_APPS || h1 == WUJI_SMEM_HOST_APPS);
		if (!apps_pair) {
			continue;
		}
		uint16_t peer = (h0 == WUJI_SMEM_HOST_APPS) ? h1 : h0;
		if (peer == WUJI_SMEM_HOST_SOCCP && !out->has_soccp) {
			out->has_soccp = 1U;
			out->soccp_offset = off;
			out->soccp_size = sz;
		} else if ((peer == WUJI_SMEM_HOST_ADSP || peer == 3U) && !out->has_adsp) {
			out->has_adsp = 1U;
			out->adsp_offset = off;
			out->adsp_size = sz;
		}
	}
	return true;
}

bool wuji_smmu_smr_matches(uint32_t smr, uint16_t target_sid) {
	if ((smr & (1U << 31)) == 0U) {
		return false;
	}
	uint16_t id   = (uint16_t)(smr & 0x7FFFU);
	uint16_t mask = (uint16_t)((smr >> 16) & 0x7FFFU);
	return ((uint16_t)(target_sid & (uint16_t)(~mask))) ==
	       ((uint16_t)(id & (uint16_t)(~mask)));
}

void wuji_smmu_decode_s2cr(uint32_t s2cr, uint8_t *out_type, uint8_t *out_cbndx) {
	if (out_type) {
		*out_type = (uint8_t)((s2cr >> 16) & 0x3U);
	}
	if (out_cbndx) {
		*out_cbndx = (uint8_t)(s2cr & 0xFFU);
	}
}

void wuji_geni_decode_fw_rev(uint32_t fw_rev_reg, struct wuji_geni_fw_info *out) {
	if (!out) {
		return;
	}
	/* Qualcomm GENI_FW_REVISION_RO:
	 *   bits [31:28] = protocol (1=SPI, 2=UART, 3=I2C) on v2.x SE_GENI_FW_REVISION_RO?
	 *   Standard qcom-geni-se.h: FW_REV_PROTOCOL_MSK = GENMASK(11, 8), VERSION_MSK = GENMASK(7, 0) */
	out->protocol = (uint8_t)((fw_rev_reg >> 8) & 0x0FU);
	out->major    = (uint8_t)((fw_rev_reg >> 4) & 0x0FU);
	out->minor    = (uint8_t)(fw_rev_reg & 0x0FU);
}

void wuji_tlmm_decode_pin(uint32_t cfg_reg, uint32_t io_reg, struct wuji_tlmm_pin_info *out) {
	if (!out) {
		return;
	}
	out->pull    = (uint8_t)(cfg_reg & 0x3U);
	out->func    = (uint8_t)((cfg_reg >> 2) & 0x0FU);
	out->drv_ma  = (uint8_t)((((cfg_reg >> 6) & 0x7U) + 1U) * 2U);
	out->oe      = (uint8_t)((cfg_reg >> 9) & 0x1U);
	out->in_val  = (uint8_t)(io_reg & 0x1U);
	out->out_val = (uint8_t)((io_reg >> 1) & 0x1U);
}

uint32_t wuji_vadc_code_to_mv(uint16_t raw_code, uint32_t prescale_num, uint32_t prescale_den) {
	if (prescale_num == 0U || prescale_den == 0U) {
		return 0U;
	}
	/* ADC5-gen4 full-scale Vref = 1875 mV across 15-bit signed positive / 0x4000 or 0x8000 scale.
	 * In qcom-spmi-adc5-gen3/gen4 (PMK8850), 16-bit unsigned code scales over 1875000 uV / 65535
	 * multiplied by prescale_den / prescale_num (for VPH_PWR: prescale 1/3 -> *3). */
	uint64_t uv = ((uint64_t)raw_code * 1875000ULL * (uint64_t)prescale_den) /
	              (65535ULL * (uint64_t)prescale_num);
	return (uint32_t)((uv + 500ULL) / 1000ULL);
}

uint32_t wuji_adc5_gen4_code_to_vph_mv(uint16_t raw_code) {
	/* Stock SM8850 qcom-spmi-adc5-gen3.ko (PMK8850 vadc@9000, ch 0x18e pmh0101_vph_pwr):
	 * adc5_gen4_data_pmic.full_scale_code_volt = 0x70E4 (28900) over 1875 mV Vref,
	 * adc5_gen4_chans_pmic[0x8e] prescale = 1:3 => 5625 mV / 28900 per LSB. */
	return (uint32_t)(((uint64_t)raw_code * 5625ULL + 14450ULL) / 28900ULL);
}

uint8_t wuji_vbat_mv_to_percent(uint32_t mv) {
	static const uint16_t kOcvMv[12]  = { 3400, 3550, 3650, 3720, 3770, 3810, 3860, 3920, 3990, 4080, 4190, 4320 };
	static const uint8_t  kOcvPct[12] = {    1,    5,   10,   20,   30,   40,   50,   60,   70,   80,   90,  100 };
	if (mv == 0U) return 0U;
	if (mv <= kOcvMv[0])  return kOcvPct[0];
	if (mv >= kOcvMv[11]) return kOcvPct[11];
	for (unsigned i = 0; i < 11U; i++) {
		if (mv <= kOcvMv[i + 1U]) {
			uint32_t span_mv  = (uint32_t)(kOcvMv[i + 1U] - kOcvMv[i]);
			uint32_t span_pct = (uint32_t)(kOcvPct[i + 1U] - kOcvPct[i]);
			uint32_t pct = (uint32_t)kOcvPct[i] + ((mv - kOcvMv[i]) * span_pct + span_mv / 2U) / span_mv;
			return (uint8_t)(pct > 100U ? 100U : (pct < 1U ? 1U : pct));
		}
	}
	return 100U;
}

bool wuji_bl_should_wake_on_frame(uint32_t last_dbv, uint32_t sleeping,
                                  uint64_t zero_ms, uint64_t now_ms, uint64_t debounce_ms) {
	if (sleeping == 0U && last_dbv != 0U) {
		return false;
	}
	if (zero_ms == 0ULL || now_ms < zero_ms) {
		return false;
	}
	return (now_ms - zero_ms) >= debounce_ms;
}
