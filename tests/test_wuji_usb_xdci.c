/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan+UBSan unit tests for SM8850 AppleUSBXDCI Stage-1 SMMU identity planner. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wuji_usb_xdci_proto.h"

static void
test_reuse_uefi_slot_and_avoid_bypass_bank(void)
{
	uint32_t smr[128] = {0}, s2cr[128] = {0}, sctlr[80] = {0};
	/* Simulate live SM8850 UEFI state:
	 *  slot 0: UFS SID=0x100 -> bank 0 (Stage-1 active)
	 *  slot 1: USB SID=0x40  -> bank 79 (UEFI shared bypass bank!)
	 *  slot 2: DPU SID=0x800 -> bank 2 (Stage-1 active) */
	smr[0] = 0x80000100U; s2cr[0] = 0U;  sctlr[0] = 1U;
	smr[1] = 0x80000040U; s2cr[1] = 79U; sctlr[79] = 0U;
	smr[2] = 0x80000800U; s2cr[2] = 2U;  sctlr[2] = 1U;

	struct wuji_xdci_smmu_plan p = wuji_smmu_plan_stage1_identity(0x40U, smr, s2cr, 128U, sctlr, 80U);
	assert(p.ok);
	assert(p.reused_slot);
	assert(p.slot == 1U);  /* MUST reuse UEFI's SMR[1] instead of failing! */
	assert(p.bank == 78U); /* MUST skip bank 79 (shared bypass) and pick highest free bank 78 */
}

static void
test_skip_busy_banks_and_fresh_slot(void)
{
	uint32_t smr[128] = {0}, s2cr[128] = {0}, sctlr[80] = {0};
	smr[0] = 0x80000100U; s2cr[0] = 78U; sctlr[78] = 0U; /* bank 78 owned by another device */
	sctlr[77] = 1U;                                       /* bank 77 enabled by firmware */

	struct wuji_xdci_smmu_plan p = wuji_smmu_plan_stage1_identity(0x40U, smr, s2cr, 128U, sctlr, 80U);
	assert(p.ok);
	assert(!p.reused_slot);
	assert(p.slot == 1U);  /* first free SMR slot */
	assert(p.bank == 76U); /* skipped 79 (bypass), 78 (used S2CR), 77 (SCTLR.M=1) */
}

static void
test_reject_ambiguous_masked_match(void)
{
	uint32_t smr[16] = {0}, s2cr[16] = {0}, sctlr[16] = {0};
	smr[0] = 0x80000000U | (0x000FU << 16) | 0x40U; /* masked SMR covering 0x40..0x4F */
	s2cr[0] = 15U;

	struct wuji_xdci_smmu_plan p = wuji_smmu_plan_stage1_identity(0x40U, smr, s2cr, 16U, sctlr, 16U);
	assert(!p.ok);
}

static void
test_l1_identity_table(void)
{
	uint64_t tbl[512];
	memset(tbl, 0xAA, sizeof(tbl));
	wuji_smmu_fill_l1_identity_table(tbl);

	/* 0..2 GiB unmapped */
	assert(tbl[0] == 0ULL);
	assert(tbl[1] == 0ULL);
	/* 2..64 GiB mapped 1:1 as 1 GiB WB-ISH RW blocks */
	for (uint64_t i = 2ULL; i < 64ULL; i++) {
		uint64_t want = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
		assert(tbl[i] == want);
	}
	/* 64..512 GiB unmapped */
	for (uint32_t i = 64U; i < 512U; i++) {
		assert(tbl[i] == 0ULL);
	}
}

static void
test_configuration_is_kernel_built(void)
{
	/* fix12: the nub must name a type the kernel's own IOUSBDeviceConfigurator personalities match. */
	assert(wuji_xdci_configuration_is_kernel_built(WUJI_XDCI_CONFIGURATION));
	assert(strcmp(WUJI_XDCI_CONFIGURATION, "standardBringup") == 0);
	assert(sizeof(WUJI_XDCI_CONFIGURATION) == 16U);
	/* fix11's value waits for configd and stays off the bus. */
	assert(!wuji_xdci_configuration_is_kernel_built("standardMuxOnly"));
	assert(!wuji_xdci_configuration_is_kernel_built("standardBringu"));
	assert(!wuji_xdci_configuration_is_kernel_built("standardBringupX"));
	assert(!wuji_xdci_configuration_is_kernel_built(""));
	assert(!wuji_xdci_configuration_is_kernel_built(NULL));
	assert(wuji_xdci_configuration_is_kernel_built("ncmAuxOnlyBringup"));
}

int
main(void)
{
	test_configuration_is_kernel_built();
	test_reuse_uefi_slot_and_avoid_bypass_bank();
	test_skip_busy_banks_and_fresh_slot();
	test_reject_ambiguous_masked_match();
	test_l1_identity_table();
	printf("wuji sm8850 apple-usb-xdci stage-1 smmu + l1 identity table tests: ALL PASS\n");
	return 0;
}
