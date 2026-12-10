/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host ASan+UBSan unit tests for SM8850 (TB324ZC / Wuji) DPU 13.0 direct scanout helpers.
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

int
main(void)
{
	test_vig_validation();
	test_ctl_selection();
	test_smr_and_free_bank_selection();
	test_page_tables_and_slot_mapping();
	printf("test_wuji_dpu_direct: ALL PASS\n");
	return 0;
}
