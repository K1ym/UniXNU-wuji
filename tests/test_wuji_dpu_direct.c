/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host ASan+UBSan unit tests for SM8850 DPU 13.0 direct scanout + Display SMMU page tables.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wuji_dpu_direct_proto.h"

static uint64_t
walk_iova(const uint64_t *pt_va, uint64_t pt_pa, uint32_t iova)
{
	uint64_t l1e = pt_va[iova >> 30];
	if ((l1e & 3ULL) != 3ULL) return 0ULL;
	uint64_t l2_page = ((l1e & 0xFFFFFFFFF000ULL) - pt_pa) >> 12;
	uint64_t l2e = pt_va[l2_page * 512U + ((iova >> 21) & 0x1FFU)];
	if ((l2e & 3ULL) != 3ULL) return 0ULL;
	uint64_t l3_page = ((l2e & 0xFFFFFFFFF000ULL) - pt_pa) >> 12;
	uint64_t l3e = pt_va[l3_page * 512U + ((iova >> 12) & 0x1FFU)];
	if ((l3e & 3ULL) != 3ULL) return 0ULL;
	return (l3e & 0xFFFFFFFFF000ULL) | (iova & 0xFFFU);
}

static void
test_vig_validation(void)
{
	struct wuji_dpu_vig_regs vig[2] = {
		{ 0xFC800000U, 6400U, (2560U << 16) | 800U, 0U },
		{ 0xFC800000U, 6400U, (2560U << 16) | 800U, 800U },
	};
	assert(wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));

	vig[1].stride = 6528U;
	assert(!wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
	vig[1].stride = 6400U;

	vig[1].xy = 0U;
	assert(!wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
	vig[1].xy = 800U;

	vig[0].addr = 0xB8000000U;
	assert(!wuji_dpu_validate_vig_pair(1600U, 2560U, 6400U, 0xFC800000U, vig));
}

static void
test_ctl_selection(void)
{
	struct wuji_dpu_ctl_regs ctls[WUJI_DPU_CTL_COUNT];
	memset(ctls, 0, sizeof(ctls));
	assert(wuji_dpu_pick_active_ctl(ctls) == -1);

	ctls[1].top = 1U;
	assert(wuji_dpu_pick_active_ctl(ctls) == 1);

	ctls[0].top = 1U;
	ctls[0].intf_active = 0x2U;
	ctls[0].fetch_active = WUJI_DPU_FETCH_VIG01_MASK;
	assert(wuji_dpu_pick_active_ctl(ctls) == 0);

	memset(ctls, 0xFF, sizeof(ctls));
	assert(wuji_dpu_pick_active_ctl(ctls) == -1);
}

static void
test_smr_matching(void)
{
	uint32_t smrs[8] = { 0 };
	uint32_t s2crs[8] = { 0 };
	/* Live TB324ZC Apps SMMU probe: slot 2 smr=0x80020800 (valid=1 mask=0x0002 id=0x0800) type=0 cb=2 */
	smrs[2]  = 0x80020800U;
	s2crs[2] = 0x00000002U;
	uint32_t idx = 0U, s2cr = 0U;
	assert(wuji_dpu_find_smr_bank(smrs, s2crs, 8U, 81U, WUJI_DPU_SMMU_SID, &idx, &s2cr) == 2U);
	assert(idx == 2U && s2cr == 2U);

	smrs[5]  = 0x80020800U;
	s2crs[5] = 0x00000003U;
	assert(wuji_dpu_find_smr_bank(smrs, s2crs, 8U, 81U, WUJI_DPU_SMMU_SID, &idx, &s2cr) == ~0U);
	smrs[5] = 0U;

	s2crs[2] = (1U << 16) | 2U;
	assert(wuji_dpu_find_smr_bank(smrs, s2crs, 8U, 81U, WUJI_DPU_SMMU_SID, &idx, &s2cr) == ~0U);
}

static void
test_page_tables(void)
{
	const uint32_t panel_pa = 0xFC800000U;
	const uint64_t panel_bytes = 6400ULL * 2560ULL;
	uint32_t slot_l3 = 0U, panel_l3 = 0U;
	uint32_t n_pages = wuji_dpu_pt_total_pages(panel_pa, panel_bytes, &slot_l3, &panel_l3);
	assert(slot_l3 == 64U);
	assert(panel_l3 == 8U);
	assert(n_pages == 3U + 64U + 8U);

	uint64_t *pt = (uint64_t *)calloc((size_t)n_pages * 512U, sizeof(uint64_t));
	assert(pt != NULL);
	const uint64_t fake_pt_pa = 0xA0000000ULL;
	assert(wuji_dpu_pt_init_tables(pt, fake_pt_pa, panel_pa, panel_bytes));

	assert(walk_iova(pt, fake_pt_pa, panel_pa) == panel_pa);
	assert(walk_iova(pt, fake_pt_pa, panel_pa + 0x123000U) == panel_pa + 0x123000U);
	assert(walk_iova(pt, fake_pt_pa, panel_pa + (uint32_t)panel_bytes - 0x1000U) ==
	       panel_pa + panel_bytes - 0x1000ULL);
	assert(walk_iova(pt, fake_pt_pa, panel_pa + (uint32_t)panel_bytes) == 0ULL);

	uint64_t *surf_pages = (uint64_t *)calloc(4000U, sizeof(uint64_t));
	assert(surf_pages != NULL);
	for (unsigned i = 0U; i < 4000U; i++) {
		surf_pages[i] = 0x880000000ULL + (uint64_t)i * 0x1000ULL;
	}
	uint32_t iova = wuji_dpu_pt_map_slot(pt, 2U, surf_pages, 4000U);
	assert(iova == WUJI_DPU_SLOT_BASE + 2U * WUJI_DPU_SLOT_BYTES);
	assert(walk_iova(pt, fake_pt_pa, iova) == 0x880000000ULL);
	assert(walk_iova(pt, fake_pt_pa, iova + 3999U * 0x1000U) == 0x880000000ULL + 3999ULL * 0x1000ULL);
	assert(walk_iova(pt, fake_pt_pa, iova + 4000U * 0x1000U) == 0ULL);
	assert(walk_iova(pt, fake_pt_pa, WUJI_DPU_SLOT_BASE + WUJI_DPU_SLOT_BYTES) == 0ULL);

	assert(wuji_dpu_pt_map_slot(pt, 2U, surf_pages, 10U) == iova);
	assert(walk_iova(pt, fake_pt_pa, iova + 9U * 0x1000U) == 0x880000000ULL + 9ULL * 0x1000ULL);
	assert(walk_iova(pt, fake_pt_pa, iova + 10U * 0x1000U) == 0ULL);

	assert(wuji_dpu_pt_map_slot(pt, 4U, surf_pages, 10U) == 0U);
	assert(wuji_dpu_pt_map_slot(pt, 0U, surf_pages, 0U) == 0U);
	assert(wuji_dpu_pt_map_slot(pt, 0U, surf_pages, WUJI_DPU_SLOT_PAGES + 1U) == 0U);

	free(surf_pages);
	free(pt);
}

int
main(void)
{
	test_vig_validation();
	test_ctl_selection();
	test_smr_matching();
	test_page_tables();
	printf("wuji sm8850 dpu 13.0 direct scanout + smmu page table tests: ALL PASS\n");
	return 0;
}
