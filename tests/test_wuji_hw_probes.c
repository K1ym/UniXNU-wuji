/* Host ASan+UBSan unit tests for wuji_hw_probes.c */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../scripts/wuji_hw_probes.h"

static void wr_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
	p[2] = (uint8_t)((v >> 16) & 0xFFU);
	p[3] = (uint8_t)((v >> 24) & 0xFFU);
}
static void wr_le16(uint8_t *p, uint16_t v) {
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

int main(void) {
	/* 1. Backlight nits <-> 12-bit DBV & RM693A0 inverted DCS 0x51 packet */
	assert(wuji_bl_nits_to_dbv(0, 500) == 0);
	assert(wuji_bl_millinits_to_dbv(0, 500) == 0);
	assert(wuji_bl_millinits_to_dbv(-100, 500) == 0);
	assert(wuji_bl_millinits_to_dbv(1, 500) == 1);
	assert(wuji_bl_millinits_to_dbv(250000, 500) == 2048U);
	assert(wuji_bl_millinits_to_dbv(500000, 500) == 0x0FFFU);
	assert(wuji_bl_slider_to_dbv(0, 500U) == 0U);
	assert(wuji_bl_slider_to_dbv(-1, 500U) == 0U);
	assert(wuji_bl_slider_to_dbv(0x4000, 500U) == wuji_bl_nits_to_dbv(35 << 16, 500U));
	assert(wuji_bl_slider_to_dbv(0x8000, 500U) == wuji_bl_nits_to_dbv(140 << 16, 500U));
	assert(wuji_bl_slider_to_dbv(0xC000, 500U) == wuji_bl_nits_to_dbv(320 << 16, 500U));
	assert(wuji_bl_slider_to_dbv(0x10000, 500U) == 0x0FFFU);
	assert(wuji_bl_slider_to_dbv(0x20000, 500U) == 0x0FFFU);
	assert(wuji_bl_nits_to_dbv(-65536, 500) == 0);
	assert(wuji_bl_nits_to_dbv(1, 500) == 1); /* never rounds lit panel down to 0 */
	assert(wuji_bl_nits_to_dbv(500 << 16, 500) == 0x0FFFU);
	assert(wuji_bl_nits_to_dbv(999 << 16, 500) == 0x0FFFU);
	uint16_t mid = wuji_bl_nits_to_dbv(250 << 16, 500);
	assert(mid >= 2047U && mid <= 2048U);

	uint8_t pkt[8];
	assert(wuji_dsi_build_dcs_bl_cmd(0x0393U, pkt) == 8U);
	assert(pkt[0] == 0x03U && pkt[1] == 0x00U && pkt[2] == 0x39U && pkt[3] == 0xC0U);
	assert(pkt[4] == 0x51U && pkt[5] == 0x03U && pkt[6] == 0x93U && pkt[7] == 0xFFU);
	assert(wuji_dsi_build_dcs_bl_cmd(0xFFFFU, pkt) == 8U);
	assert(pkt[5] == 0x0FU && pkt[6] == 0xFFU);

	/* 2. SM8850 SMEM TOC parser (SOCCP host=19, ADSP host=2) */
	uint8_t page[4096];
	memset(page, 0, sizeof(page));
	struct wuji_smem_toc_summary sum;
	assert(!wuji_smem_parse_toc(page, sizeof(page), &sum));
	wr_le32(page + 0, WUJI_SMEM_TOC_MAGIC);
	wr_le32(page + 4, 1U);
	wr_le32(page + 8, 3U);
	/* Entry 0: APPS(0) <-> SOCCP(19), off=0x10000, size=0x20000 */
	wr_le32(page + 32 + 0, 0x10000U);
	wr_le32(page + 32 + 4, 0x20000U);
	wr_le16(page + 32 + 12, WUJI_SMEM_HOST_APPS);
	wr_le16(page + 32 + 14, WUJI_SMEM_HOST_SOCCP);
	/* Entry 1: ADSP(2) <-> APPS(0), off=0x40000, size=0x40000 */
	wr_le32(page + 64 + 0, 0x40000U);
	wr_le32(page + 64 + 4, 0x40000U);
	wr_le16(page + 64 + 12, WUJI_SMEM_HOST_ADSP);
	wr_le16(page + 64 + 14, WUJI_SMEM_HOST_APPS);
	/* Entry 2: out-of-bounds entry must be safely ignored */
	wr_le32(page + 96 + 0, 0x1F0000U);
	wr_le32(page + 96 + 4, 0x050000U);
	wr_le16(page + 96 + 12, 0U);
	wr_le16(page + 96 + 14, 19U);

	assert(wuji_smem_parse_toc(page, sizeof(page), &sum));
	assert(sum.valid == 1 && sum.num_entries == 3);
	assert(sum.has_soccp == 1 && sum.soccp_offset == 0x10000U && sum.soccp_size == 0x20000U);
	assert(sum.has_adsp == 1 && sum.adsp_offset == 0x40000U && sum.adsp_size == 0x40000U);

	/* 3. Apps SMMU SMR/S2CR matcher for DPU SID=0x800 mask=0x02 */
	uint32_t dpu_smr = (1U << 31) | (0x0002U << 16) | 0x0800U;
	assert(wuji_smmu_smr_matches(dpu_smr, 0x0800U));
	assert(wuji_smmu_smr_matches(dpu_smr, 0x0802U));
	assert(!wuji_smmu_smr_matches(dpu_smr, 0x0801U));
	assert(!wuji_smmu_smr_matches(dpu_smr & ~(1U << 31), 0x0800U));
	uint8_t stype = 9, cb = 99;
	wuji_smmu_decode_s2cr((1U << 16) | 7U, &stype, &cb);
	assert(stype == WUJI_SMMU_S2CR_BYPASS && cb == 7U);

	/* 4. GENI SE protocol decoder (BT UART = protocol 2, I2C = protocol 3) */
	struct wuji_geni_fw_info g;
	wuji_geni_decode_fw_rev(0x00000231U, &g);
	assert(g.protocol == WUJI_GENI_PROTO_UART && g.major == 3 && g.minor == 1);
	wuji_geni_decode_fw_rev(0x00000320U, &g);
	assert(g.protocol == WUJI_GENI_PROTO_I2C && g.major == 2 && g.minor == 0);

	/* 5. TLMM GPIO decoder */
	struct wuji_tlmm_pin_info pin;
	/* pull=3(up), func=2, drv=7(16mA), oe=1, in=1, out=1 */
	wuji_tlmm_decode_pin(3U | (2U << 2) | (7U << 6) | (1U << 9), 0x3U, &pin);
	assert(pin.pull == 3 && pin.func == 2 && pin.drv_ma == 16 && pin.oe == 1 && pin.in_val == 1 && pin.out_val == 1);

	/* 6. VADC VPH_PWR voltage converter (1:3 prescale -> 4200 mV ~= code 48933) */
	uint32_t mv = wuji_vadc_code_to_mv(48933U, 1U, 3U);
	assert(mv >= 4198U && mv <= 4202U);
	assert(wuji_vadc_code_to_mv(48933U, 0U, 3U) == 0U);

	/* 7. fix6/fix8: Verified SM8850 TLMM 0x0F100000, DSI0 SW trigger 0x0090, ADC5 Gen4 0x70E4 VPH_PWR & Li-Ion OCV */
	assert(WUJI_PA_TLMM_BASE == 0x0F100000ULL);
	assert(WUJI_DSI_TRIG_DMA == 0x0090U);
	uint32_t vph42 = wuji_adc5_gen4_code_to_vph_mv(21579U);
	assert(vph42 >= 4199U && vph42 <= 4201U);
	uint32_t vph38 = wuji_adc5_gen4_code_to_vph_mv(19524U);
	assert(vph38 >= 3799U && vph38 <= 3801U);
	uint32_t vph_live = wuji_adc5_gen4_code_to_vph_mv(0x4BA1U);
	assert(vph_live >= 3767U && vph_live <= 3770U);
	assert(wuji_vbat_mv_to_percent(vph_live) >= 28U && wuji_vbat_mv_to_percent(vph_live) <= 32U);
	assert(wuji_vbat_mv_to_percent(0U) == 0U);
	assert(wuji_vbat_mv_to_percent(3350U) == 1U);
	assert(wuji_vbat_mv_to_percent(3860U) == 50U);
	assert(wuji_vbat_mv_to_percent(4350U) == 100U);
	uint8_t prev_pct = 0;
	for (uint32_t m = 3400U; m <= 4350U; m += 10U) {
		uint8_t p = wuji_vbat_mv_to_percent(m);
		assert(p >= prev_pct && p >= 1U && p <= 100U);
		prev_pct = p;
	}
	/* 8. fix15: backlight wake-on-frame debounce helper */
	assert(!wuji_bl_should_wake_on_frame(258U, 0U, 1000ULL, 2000ULL, 220ULL));
	assert(!wuji_bl_should_wake_on_frame(0U, 1U, 0ULL, 2000ULL, 220ULL));
	assert(!wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 999ULL, 220ULL));
	assert(!wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 1219ULL, 220ULL));
	assert(wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 1220ULL, 220ULL));
	assert(wuji_bl_should_wake_on_frame(0U, 0U, 1000ULL, 1343ULL, 220ULL));
	/* fix21: 650ms debounce suppresses trailing lock fade-out swaps (+226/+229ms) while waking at >=650ms */
	assert(!wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 1226ULL, 650ULL));
	assert(!wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 1229ULL, 650ULL));
	assert(!wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 1649ULL, 650ULL));
	assert(wuji_bl_should_wake_on_frame(0U, 1U, 1000ULL, 1650ULL, 650ULL));
	printf("test_wuji_hw_probes: ALL PASS (bl_mid=%u, vph=%u mV, gen4=%u/%u mV)\n", mid, mv, vph42, vph38);
	return 0;
}
