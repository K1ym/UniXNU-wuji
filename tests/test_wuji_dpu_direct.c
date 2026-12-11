/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host ASan+UBSan unit tests for SM8850 (TB324ZC / Wuji) DPU 13.0 direct scanout & VBlank IRQ helpers.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wuji_dpu_direct_proto.h"

static void
test_vig_validation(void)
{
	struct wuji_dpu_vig_regs vig[2] = {
		{ .addr = 0xFC800000U, .stride = 6400U, .size = (2560U << 16) | 800U, .xy = 0U },
		{ .addr = 0xFC800000U, .stride = 6400U, .size = (2560U << 16) | 800U, .xy = 800U },
	};
	assert(wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));

	vig[0].stride = 0x19001900U;
	assert(wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
	vig[0].stride = 6400U;

	vig[1].xy = 0U;
	assert(!wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
	vig[1].xy = 800U;

	vig[0].addr = 0xB8000000U;
	assert(!wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
	vig[0].addr = 0xFC800000U;

	vig[1].size = (2560U << 16) | 1600U;
	assert(!wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
}

static void
test_ctl_selection(void)
{
	struct wuji_dpu_ctl_regs ctls[WUJI_DPU_CTL_COUNT];
	memset(ctls, 0, sizeof(ctls));
	assert(wuji_dpu_pick_active_ctl(ctls) == -1);

	/* Live TB324ZC readout: CTL0 owns VIG0+VIG1 (0x30000) and INTF1 (ia=2). */
	ctls[0].top          = 0xF0020000U;
	ctls[0].intf_active  = 0x00000002U;
	ctls[0].fetch_active = WUJI_DPU_FETCH_VIG01_MASK;
	ctls[1].top          = 0xF0000000U;
	assert(wuji_dpu_pick_active_ctl(ctls) == 0);

	memset(ctls, 0, sizeof(ctls));
	ctls[2].intf_active  = 0x00000002U;
	ctls[2].fetch_active = WUJI_DPU_FETCH_VIG01_MASK;
	assert(wuji_dpu_pick_active_ctl(ctls) == 2);
}

static void
test_smr_and_free_bank_selection(void)
{
	uint32_t smrs[8] = { 0 };
	uint32_t s2crs[8] = { 0 };
	uint32_t sctlrs[81] = { 0 };

	/* Live TB324ZC Apps SMMU probe: slot 1 USB -> CB79, slot 2 DPU(0x800/0x802) -> CB2. */
	smrs[1]  = 0x80000040U;
	s2crs[1] = 79U;
	smrs[2]  = 0x80020800U;
	s2crs[2] = 2U;
	sctlrs[79] = WUJI_DPU_SMMU_SCTLR_ON;

	uint32_t idx = 0U, s2cr = 0U;
	assert(wuji_dpu_find_smr_bank(smrs, s2crs, 8U, 81U, WUJI_DPU_SMMU_SID, &idx, &s2cr) == 2U);
	assert(idx == 2U && s2cr == 2U);

	/* Must skip CB80 (ncb-1 UEFI bypass) and CB79 (USB in-use) -> pick CB78! */
	assert(wuji_dpu_pick_free_bank(smrs, s2crs, 8U, sctlrs, 81U) == 78U);

	/* If USB hasn't started yet (slot 1 empty, CB79 SCTLR=0), picks CB79 (strictly < 80). */
	smrs[1] = 0U;
	s2crs[1] = 0U;
	sctlrs[79] = 0U;
	assert(wuji_dpu_pick_free_bank(smrs, s2crs, 8U, sctlrs, 81U) == 79U);

	/* Duplicate SMR must be rejected. */
	smrs[5]  = 0x80020800U;
	s2crs[5] = 3U;
	assert(wuji_dpu_find_smr_bank(smrs, s2crs, 8U, 81U, WUJI_DPU_SMMU_SID, &idx, &s2cr) == ~0U);
	smrs[5] = 0U;

	/* Bypass S2CR (type != 0) rejected by find_smr_bank. */
	s2crs[2] = (1U << 16) | 2U;
	assert(wuji_dpu_find_smr_bank(smrs, s2crs, 8U, 81U, WUJI_DPU_SMMU_SID, &idx, &s2cr) == ~0U);
}

static uint64_t
walk_va(const uint64_t *pt_va, uint64_t pt_pa, uint32_t va)
{
	const uint64_t l1e = pt_va[va >> 30];
	if ((l1e & 3ULL) == 1ULL) {
		/* 1 GiB L1 block descriptor */
		return (l1e & 0xFFFFC0000000ULL) | (va & 0x3FFFFFFFULL);
	}
	if ((l1e & 3ULL) != 3ULL) return 0ULL;
	const uint64_t l2_off = ((l1e & 0xFFFFFFFFF000ULL) - pt_pa) / 8ULL;
	const uint64_t l2e = pt_va[l2_off + ((va >> 21) & 0x1FFU)];
	if ((l2e & 3ULL) != 3ULL) return 0ULL;
	const uint64_t l3_off = ((l2e & 0xFFFFFFFFF000ULL) - pt_pa) / 8ULL;
	const uint64_t l3e = pt_va[l3_off + ((va >> 12) & 0x1FFU)];
	if ((l3e & 3ULL) != 3ULL) return 0ULL;
	return (l3e & 0xFFFFFFFFF000ULL) | (va & 0xFFFU);
}

static void
test_page_tables_and_slot_mapping(void)
{
	const uint32_t panel_pa = 0xFC800000U;
	const uint64_t panel_bytes = 6400ULL * 2560ULL;
	uint32_t slot_l3 = 0U, panel_l3 = 0U;
	const uint32_t n_pages = wuji_dpu_pt_total_pages(panel_pa, panel_bytes, &slot_l3, &panel_l3);
	assert(slot_l3 == 64U);
	assert(panel_l3 == 0U);
	assert(n_pages == 66U);

	uint64_t *pt = (uint64_t *)calloc((size_t)n_pages * 512U, sizeof(uint64_t));
	assert(pt != NULL);
	const uint64_t pt_pa = 0x900000000ULL;

	assert(wuji_dpu_pt_init_tables(pt, pt_pa, panel_pa, panel_bytes));

	/* Verify entire 0xC0000000..0xFFFFFFFF (including 0xFC800000..0xFF2FFFFF splash) is identity-mapped */
	assert(walk_va(pt, pt_pa, panel_pa) == panel_pa);
	assert(walk_va(pt, pt_pa, panel_pa + 0x1234U) == panel_pa + 0x1234U);
	assert(walk_va(pt, pt_pa, (uint32_t)(panel_pa + panel_bytes - 0x1000ULL)) == panel_pa + panel_bytes - 0x1000ULL);
	assert(walk_va(pt, pt_pa, 0xFF2FF000U) == 0xFF2FF000U);
	assert(walk_va(pt, pt_pa, 0x00001000U) == 0ULL);

	/* Verify L1[3] block descriptor has AF, nG, RW, PXN|UXN, Normal-NC */
	const uint64_t l1_3 = pt[3];
	assert((l1_3 & 3ULL) == 1ULL);
	assert((l1_3 & (1ULL << 10)) != 0ULL);
	assert((l1_3 & (1ULL << 11)) != 0ULL);
	assert(((l1_3 >> 6) & 3ULL) == 1ULL);

	/* Map a 4000-page (16 MiB) discontiguous IOSurface into slot 2 */
	uint64_t pages[4000];
	for (unsigned i = 0U; i < 4000U; i++) {
		pages[i] = 0xA80000000ULL + (uint64_t)(4000U - i) * 0x4000ULL;
	}
	const uint32_t iova = wuji_dpu_pt_map_slot(pt, 2U, pages, 4000U);
	assert(iova == 0x84000000U);
	assert(walk_va(pt, pt_pa, iova) == pages[0]);
	assert(walk_va(pt, pt_pa, iova + 1024U * 0x1000U + 0x456U) == pages[1024] + 0x456U);
	assert(walk_va(pt, pt_pa, iova + 3999U * 0x1000U) == pages[3999]);
	assert(walk_va(pt, pt_pa, iova + 4000U * 0x1000U) == 0ULL);
	assert(walk_va(pt, pt_pa, 0x80000000U) == 0ULL);

	/* Invalid slot or count rejected cleanly */
	assert(wuji_dpu_pt_map_slot(pt, 4U, pages, 1U) == 0U);
	assert(wuji_dpu_pt_map_slot(pt, 0U, pages, 0U) == 0U);
	assert(wuji_dpu_pt_map_slot(pt, 0U, pages, WUJI_DPU_SLOT_PAGES + 1U) == 0U);

	free(pt);
}

static void
test_vsync_irq_register_map_and_mode_helpers(void)
{
	/* Verify SM8850 (canoe_v2.dts + msm_drm.ko) DPU 13.0 IRQ constants */
	assert(WUJI_DPU_MDSS_SPI == 83U);
	assert(WUJI_DPU_MDSS_INTID == 115U);
	assert(WUJI_DPU_INTF1_TEAR_INTR_EN == 0x18F800U);
	assert(WUJI_DPU_INTF1_TEAR_INTR_ST == 0x18F804U);
	assert(WUJI_DPU_INTF1_TEAR_INTR_CLR == 0x18F808U);
	assert(WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG == 0x18F2A4U);
	assert(WUJI_DPU_DSI0_PA == 0x09AC0000ULL);
	assert(WUJI_DPU_DSI1_PA == 0x09AC3000ULL);
	assert(WUJI_DPU_VSYNC_IRQ_STORM_LIMIT == 64U);

	/* Mode -> INTF_1_TEAR_INTR bitmask mapping */
	assert(wuji_dpu_vsync_mode_mask(WUJI_DPU_VSYNC_MODE_OFF) == 0U);
	assert(wuji_dpu_vsync_mode_mask(WUJI_DPU_VSYNC_MODE_RD_PTR) == (1U << 2));
	assert(wuji_dpu_vsync_mode_mask(WUJI_DPU_VSYNC_MODE_AR_DONE) == (1U << 0));
	assert(wuji_dpu_vsync_mode_mask(WUJI_DPU_VSYNC_MODE_TE_ASSERT) == (1U << 3));
	assert(wuji_dpu_vsync_mode_mask(WUJI_DPU_VSYNC_MODE_WR_PTR) == (1U << 1));
	assert(wuji_dpu_vsync_mode_mask(5U) == 0U);
	assert(wuji_dpu_vsync_mode_mask(99U) == 0U);

	/* TEAR_RD_PTR_IRQ_CFG sanitization (SM8850 cmd-mode: TEAR_INIT=2560, SYNC_H=0xFFF0, RD_PTR=2561) */
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(2561U, 2560U, 0xFFF0U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(2600U, 2560U, 0xFFF0U, 2560U) == 2600U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(0U, 2560U, 0xFFF0U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(1U, 2560U, 0xFFF0U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(2560U, 2560U, 0xFFF0U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(0xFFFFU, 2560U, 0xFFF0U, 2560U) == 2561U);
	/* Zero-init counter fallback (tear_init=0): valid lines [1..sync_height] */
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(1U, 0U, 2560U, 2560U) == 1U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(120U, 0U, 2560U, 2560U) == 120U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(0U, 0U, 2560U, 2560U) == 1U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize_v2(0xFFFFU, 0U, 2560U, 2560U) == 1U);
	/* Legacy wrapper assumes SM8850 defaults (tear_init=panel_height, sync_height=0xFFF0) */
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize(2561U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize(1U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize(0U, 2560U) == 2561U);
	assert(wuji_dpu_vsync_rdptr_cfg_sanitize(2561U, 0U) == 2561U);

	/* Overflow-safe tick -> microsecond conversion at SM8850 19.2 MHz */
	assert(wuji_dpu_ticks_to_us(0ULL, 19200000ULL) == 0U);
	assert(wuji_dpu_ticks_to_us(160000ULL, 0ULL) == 0U);
	assert(wuji_dpu_ticks_to_us(160000ULL, 19200000ULL) == 8333U);   /* 120 Hz */
	assert(wuji_dpu_ticks_to_us(320000ULL, 19200000ULL) == 16666U);  /* 60 Hz */
	assert(wuji_dpu_ticks_to_us(19200000ULL * 5000ULL, 19200000ULL) == 0xFFFFFFFFU);
}

static void
test_vsync_irq_stats_cadence_and_sleep_wake(void)
{
	const uint64_t freq = 19200000ULL;
	struct wuji_dpu_vsync_stats s;
	wuji_dpu_vsync_stats_init(&s, WUJI_DPU_VSYNC_MODE_RD_PTR, 0U);
	assert(s.mode == WUJI_DPU_VSYNC_MODE_RD_PTR);
	assert(s.target_mask == WUJI_DPU_TEAR_IRQ_RD_PTR);
	assert(s.storm_limit == WUJI_DPU_VSYNC_IRQ_STORM_LIMIT);

	/* Tick 1: first valid VBlank establishes baseline timestamp, no dt sample yet */
	uint64_t t = 10ULL * freq;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, t, t + 100ULL, freq, 1000U, 1U) ==
	       WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.count == 1ULL && s.dt_samples == 0U && s.dt_last_us == 0U);

	/* Tick 2: +8333 us (120 Hz nominal) */
	t += 160000ULL;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, t, t + 100ULL, freq, 1001U, 2U) ==
	       WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.count == 2ULL && s.dt_samples == 1U);
	assert(s.dt_last_us == 8333U && s.dt_min_us == 8333U && s.dt_max_us == 8333U);

	/* Tick 3: +8250 us (min updates) */
	t += 158400ULL;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, t, t + 100ULL, freq, 1002U, 1U) ==
	       WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.dt_last_us == 8250U && s.dt_min_us == 8250U && s.dt_max_us == 8333U);

	/* Tick 4: +8500 us (max updates) */
	t += 163200ULL;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, t, t + 100ULL, freq, 1003U, 3U) ==
	       WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.dt_last_us == 8500U && s.dt_min_us == 8250U && s.dt_max_us == 8500U);

	/* 5 spurious ticks (wrong bit) increment streak & total, then a valid tick resets streak only */
	for (unsigned i = 0U; i < 5U; i++) {
		assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_AR_DONE, t, t, freq, 1003U, 3U) ==
		       WUJI_DPU_VSYNC_ACT_SPURIOUS);
	}
	assert(s.spurious_total == 5U && s.spurious_streak == 5U && s.storm_tripped == 0U);

	t += 160000ULL;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR | WUJI_DPU_TEAR_IRQ_AR_DONE,
	                                 t, t + 100ULL, freq, 1004U, 1U) == WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.spurious_total == 5U && s.spurious_streak == 0U && s.count == 5ULL);

	/* Sleep for 30 s + wake: on_wake clears last_abs so sleep gap never pollutes dt_max_us */
	wuji_dpu_vsync_stats_on_wake(&s);
	t += 30ULL * freq;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, t, t + 100ULL, freq, 1005U, 1U) ==
	       WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.dt_max_us == 8500U);
	t += 160000ULL;
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, t, t + 100ULL, freq, 1006U, 1U) ==
	       WUJI_DPU_VSYNC_ACT_VBLANK);
	assert(s.dt_last_us == 8333U && s.dt_min_us == 8250U && s.dt_max_us == 8500U);

	/* Snapshot extraction */
	struct wuji_dpu_vsync_snap snap;
	wuji_dpu_vsync_stats_to_snap(&s, &snap);
	assert(snap.count == 7ULL && snap.frame == 1006U && snap.rdptr == 1U);
	assert(snap.abs_time == t && snap.cont_time == t + 100ULL);
	assert(snap.dt_last_us == 8333U && snap.dt_min_us == 8250U && snap.dt_max_us == 8500U);
	assert(snap.spurious == 5U && snap.storm_tripped == 0U && snap.mode == 1U);

	wuji_dpu_vsync_stats_to_snap(NULL, &snap);
	assert(snap.count == 0ULL && snap.mode == 0U && snap.dt_max_us == 0U);
}

static void
test_vsync_irq_storm_guard(void)
{
	const uint64_t freq = 19200000ULL;
	struct wuji_dpu_vsync_stats s;
	wuji_dpu_vsync_stats_init(&s, WUJI_DPU_VSYNC_MODE_RD_PTR, 0U);

	/* 63 consecutive spurious interrupts: below threshold 64 */
	for (unsigned i = 0U; i < 63U; i++) {
		assert(wuji_dpu_vsync_stats_step(&s, 0U, 1000ULL + i, 1000ULL + i, freq, 0U, 0U) ==
		       WUJI_DPU_VSYNC_ACT_SPURIOUS);
		assert(s.storm_tripped == 0U);
	}
	assert(s.spurious_streak == 63U && s.spurious_total == 63U);

	/* 64th consecutive spurious interrupt trips storm guard! */
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_TE_ASSERT, 2000ULL, 2000ULL, freq, 0U, 0U) ==
	       WUJI_DPU_VSYNC_ACT_STORM);
	assert(s.storm_tripped == 1U && s.spurious_total == 64U);

	/* Once tripped, further ticks (even matching bit) return NONE */
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, 3000ULL, 3000ULL, freq, 1U, 1U) ==
	       WUJI_DPU_VSYNC_ACT_NONE);
	assert(s.count == 0ULL);

	/* Disabled mode (mode=0) returns NONE */
	wuji_dpu_vsync_stats_init(&s, WUJI_DPU_VSYNC_MODE_OFF, 0U);
	assert(wuji_dpu_vsync_stats_step(&s, WUJI_DPU_TEAR_IRQ_RD_PTR, 3000ULL, 3000ULL, freq, 1U, 1U) ==
	       WUJI_DPU_VSYNC_ACT_NONE);
}

int
main(void)
{
	test_vig_validation();
	test_ctl_selection();
	test_smr_and_free_bank_selection();
	test_page_tables_and_slot_mapping();
	test_vsync_irq_register_map_and_mode_helpers();
	test_vsync_irq_stats_cadence_and_sleep_wake();
	test_vsync_irq_storm_guard();
	printf("test_wuji_dpu_direct: ALL PASS\n");
	return 0;
}
