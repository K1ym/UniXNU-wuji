/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure, host-testable SM8850 apps-smmu Stage-1 WB-IS identity planner for AppleUSBXDCI (SID=0x40). */
#ifndef WUJI_USB_XDCI_PROTO_H
#define WUJI_USB_XDCI_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wuji_xdci_smmu_plan {
	bool     ok;
	bool     reused_slot;
	uint32_t slot;
	uint32_t bank;
};

/*
 * Plan an apps-smmu@15000000 Stage-1 WB-IS identity mapping for `sid` (SM8850 DWC3 = 0x40):
 *  - If an active SMR already matches `sid` (exact mask == 0, e.g. UEFI Fastboot slot 1 -> bank 79),
 *    reuse that exact SMR slot so we cleanly redirect SID=0x40 from UEFI's non-coherent bypass bank
 *    to our coherent Stage-1 identity bank without hitting "stream already mapped"!
 *  - Otherwise pick the first free SMR slot.
 *  - Never touch `bank_count - 1` (UEFI's shared bypass bank) and never touch any bank that is
 *    referenced by another stream's S2CR or already has Stage-1 MMU enabled (SCTLR bit 0 == 1).
 */
static inline struct wuji_xdci_smmu_plan
wuji_smmu_plan_stage1_identity(uint32_t sid,
                               const uint32_t *smr_table,
                               const uint32_t *s2cr_table,
                               uint32_t smr_count,
                               const uint32_t *cb_sctlr,
                               uint32_t bank_count)
{
	struct wuji_xdci_smmu_plan plan = { false, false, 0U, 0U };
	if (!smr_table || !s2cr_table || !cb_sctlr || smr_count == 0U || bank_count < 2U) {
		return plan;
	}
	if (smr_count > 128U) smr_count = 128U;
	if (bank_count > 128U) bank_count = 128U;

	uint64_t used_banks[2] = { 0ULL, 0ULL };
	uint32_t free_slot     = 0xFFFFFFFFU;
	uint32_t existing_slot = 0xFFFFFFFFU;
	uint32_t match_count   = 0U;

	for (uint32_t i = 0U; i < smr_count; i++) {
		uint32_t smr = smr_table[i];
		if ((smr & 0x80000000U) == 0U) {
			if (free_slot == 0xFFFFFFFFU) free_slot = i;
			continue;
		}
		uint32_t s2cr = s2cr_table[i];
		uint32_t mask = (smr >> 16) & 0x7FFFU;
		bool matches = (((smr ^ sid) & 0xFFFFU & ~mask) == 0U);
		if (matches) {
			match_count++;
			if (mask == 0U && existing_slot == 0xFFFFFFFFU) {
				existing_slot = i;
			} else {
				/* Ambiguous masked match or duplicate SMR entry for SID */
				return plan;
			}
		}
		/* Mark any bank translated by any SMR as in use (including old bypass bank of sid) */
		if (((s2cr >> 16) & 3U) == 0U) {
			uint32_t cb = s2cr & 127U;
			used_banks[cb / 64U] |= (1ULL << (cb % 64U));
		}
	}

	uint32_t chosen_slot = (existing_slot != 0xFFFFFFFFU) ? existing_slot : free_slot;
	if (chosen_slot == 0xFFFFFFFFU || match_count > 1U) {
		return plan;
	}

	/* Pick the highest unused non-bypass bank (strictly < bank_count - 1) with SCTLR.M == 0 */
	uint32_t chosen_bank = 0xFFFFFFFFU;
	for (uint32_t b = bank_count - 1U; b-- > 0U;) {
		if (((used_banks[b / 64U] >> (b % 64U)) & 1ULL) != 0ULL) continue;
		if ((cb_sctlr[b] & 1U) != 0U) continue;
		chosen_bank = b;
		break;
	}
	if (chosen_bank == 0xFFFFFFFFU) {
		return plan;
	}

	plan.ok          = true;
	plan.reused_slot = (existing_slot != 0xFFFFFFFFU);
	plan.slot        = chosen_slot;
	plan.bank        = chosen_bank;
	return plan;
}

/*
 * Build 4 KiB ARMv8-A Stage-1 L1 identity page table (T0SZ=28 -> 64 GiB VA space, 1 GiB blocks).
 * Entries 0..1 (0..2 GiB) remain unmapped (0) so stray NULL/low-addr DMA faults cleanly.
 * Entries 2..63 (2..64 GiB) map 1:1 with Normal Write-Back (AttrIndx=0, MAIR0=0xFF),
 * Inner Shareable (SH=3), AP=RW unprivileged (1<<6), Access Flag (AF=1<<10), Block desc (1).
 */
static inline void
wuji_smmu_fill_l1_identity_table(uint64_t *table_512)
{
	if (!table_512) return;
	for (uint32_t i = 0U; i < 512U; i++) {
		table_512[i] = 0ULL;
	}
	for (uint64_t i = 2ULL; i < 64ULL; i++) {
		table_512[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
	}
}

/*
 * The provider nub's configuration-string becomes IOUSBDeviceController's ConfigurationType (24A446
 * IOUSBDeviceController::prepareDefaults; the boot arguments <nub>-configuration and
 * IOUSBDeviceController-configuration override it).
 *
 * "standardMuxOnly" (fix11) matches no kernel personality: the family then waits for configd's
 * USBDeviceConfiguration plug-in to send SetDeviceDescription, which never arrived on wuji, so the
 * controller stayed off the bus (pwrOn=0, "goOnBus: not on bus").
 *
 * The *Bringup types below are the IOPropertyMatch values of the IOUSBDeviceConfigurator personalities in
 * IOUSBDeviceFamily's own Info.plist: IOUSBDeviceConfigurator::start calls createUSBDevice() from the
 * kernel task (no entitlement needed, skipped under -restore). Hardware result with the fix11 kernel and
 * IOUSBDeviceController-configuration=standardBringup: 05ac:12ab enumerates 26 s after fastboot boot,
 * usbmuxd lists DLXWUJI00001 and AppleUSBDeviceMux answers connects in both directions.
 */
#define WUJI_XDCI_CONFIGURATION "standardBringup" /* one configuration, one interface: AppleUSBMux */

static inline bool
wuji_xdci_configuration_is_kernel_built(const char *name)
{
	static const char *const kernel_built[] = {
		"standardBringup", "ncmBringup", "ncmAuxBringup", "ncmAuxOnlyBringup", "iBridgeBringup",
	};
	if (!name) return false;
	for (size_t i = 0U; i < sizeof(kernel_built) / sizeof(kernel_built[0]); i++) {
		const char *a = kernel_built[i];
		const char *b = name;
		while (*a != '\0' && *a == *b) {
			a++;
			b++;
		}
		if (*a == '\0' && *b == '\0') return true;
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* WUJI_USB_XDCI_PROTO_H */
