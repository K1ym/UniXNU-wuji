/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (TB324ZC / qcom,canoe) DPU 13.0 + Apps SMMU v500 direct scanout pure helpers.
 */
#include "wuji_dpu_direct_proto.h"

uint64_t
wuji_dpu_smmu_leaf(uint64_t pa)
{
	/* ARMv8 4K stage-1 page descriptor: valid+page (3), AF (bit10), SH=Outer (2<<8),
	 * AP=RO/EL0+EL1 (3<<6), nG (bit11), PXN+UXN (3<<53), AttrIndx=0 (Normal NC). */
	return (pa & 0xFFFFFFFFF000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) |
	       (3ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

bool
wuji_dpu_validate_vig_pair(uint32_t width, uint32_t height, uint32_t stride,
                           uint32_t panel_pa, const struct wuji_dpu_vig_regs vig[2])
{
	if (!vig || width == 0U || (width & 1U) != 0U || height == 0U || stride < width * 4U) {
		return false;
	}
	const uint32_t half_w = width / 2U;
	const uint32_t want_size = (height << 16) | half_w;
	for (unsigned p = 0U; p < 2U; p++) {
		if (vig[p].addr != panel_pa) return false;
		if ((vig[p].stride & 0xFFFFU) != (stride & 0xFFFFU)) return false;
		if (vig[p].size != want_size) return false;
		if (vig[p].xy != p * half_w) return false;
	}
	return true;
}

int
wuji_dpu_pick_active_ctl(const struct wuji_dpu_ctl_regs ctls[WUJI_DPU_CTL_COUNT])
{
	if (!ctls) return -1;
	int best = -1;
	uint32_t best_score = 0U;
	for (int c = 0; c < (int)WUJI_DPU_CTL_COUNT; c++) {
		if (ctls[c].top == 0xFFFFFFFFU && ctls[c].intf_active == 0xFFFFFFFFU) continue;
		uint32_t score = 0U;
		if ((ctls[c].fetch_active & WUJI_DPU_FETCH_VIG01_MASK) == WUJI_DPU_FETCH_VIG01_MASK) {
			score += 1000U;
		} else if ((ctls[c].fetch_active & WUJI_DPU_FETCH_VIG01_MASK) != 0U) {
			score += 400U;
		}
		if (ctls[c].intf_active != 0U && ctls[c].intf_active != 0xFFFFFFFFU) {
			score += 500U;
		}
		if (ctls[c].layer0 != 0U && ctls[c].layer0 != 0xFFFFFFFFU) {
			score += 100U;
		}
		if (ctls[c].layer1 != 0U && ctls[c].layer1 != 0xFFFFFFFFU) {
			score += 100U;
		}
		if (ctls[c].top != 0U && ctls[c].top != 0xFFFFFFFFU) {
			score += 50U;
		}
		if (score > best_score) {
			best_score = score;
			best = c;
		}
	}
	return best;
}

uint32_t
wuji_dpu_find_smr_bank(const uint32_t *smrs, const uint32_t *s2crs,
                       uint32_t nsmr, uint32_t ncb, uint16_t sid,
                       uint32_t *out_smr_idx, uint32_t *out_s2cr)
{
	if (!smrs || !s2crs || nsmr == 0U || ncb == 0U) return ~0U;
	if (nsmr > 128U) nsmr = 128U;
	uint32_t found_idx = ~0U;
	uint32_t found_s2cr = 0U;
	for (uint32_t i = 0U; i < nsmr; i++) {
		uint32_t smr = smrs[i];
		if ((smr >> 31) == 0U) continue;
		uint32_t mask = (smr >> 16) & 0x7FFFU;
		uint32_t id   = smr & 0x7FFFU;
		if ((((uint32_t)sid ^ id) & ~mask & 0x7FFFU) == 0U) {
			if (found_idx != ~0U) {
				return ~0U;
			}
			found_idx  = i;
			found_s2cr = s2crs[i];
		}
	}
	if (found_idx == ~0U) return ~0U;
	uint32_t type = (found_s2cr >> 16) & 3U;
	uint32_t bank = found_s2cr & 0xFFU;
	if (type != 0U || bank >= ncb) return ~0U;
	if (out_smr_idx) *out_smr_idx = found_idx;
	if (out_s2cr)    *out_s2cr    = found_s2cr;
	return bank;
}

uint32_t
wuji_dpu_pt_total_pages(uint32_t panel_pa, uint64_t panel_bytes,
                        uint32_t *out_slot_l3, uint32_t *out_panel_l3)
{
	const uint32_t slot_l3 = WUJI_DPU_SLOTS * WUJI_DPU_SLOT_L3_PER_SLOT; /* 4 * 16 = 64 */
	const uint64_t span = (uint64_t)(panel_pa & 0x1FFFFFU) + panel_bytes;
	const uint32_t panel_l3 = (uint32_t)((span + 0x1FFFFFULL) >> 21);
	if (out_slot_l3)  *out_slot_l3  = slot_l3;
	if (out_panel_l3) *out_panel_l3 = panel_l3;
	return 3U + slot_l3 + panel_l3;
}

bool
wuji_dpu_pt_init_tables(uint64_t *pt_va, uint64_t pt_pa,
                        uint32_t panel_pa, uint64_t panel_bytes)
{
	if (!pt_va || pt_pa == 0ULL || (pt_pa & 0xFFFULL) != 0ULL || panel_bytes == 0ULL) {
		return false;
	}
	if ((WUJI_DPU_SLOT_BASE >> 30) == (panel_pa >> 30)) {
		return false;
	}
	uint32_t slot_l3 = 0U, panel_l3 = 0U;
	const uint32_t total_pages = wuji_dpu_pt_total_pages(panel_pa, panel_bytes, &slot_l3, &panel_l3);
	const uint32_t panel_l2_idx = (panel_pa >> 21) & 0x1FFU;
	const uint32_t slot_l2_idx  = (WUJI_DPU_SLOT_BASE >> 21) & 0x1FFU;
	if (panel_l3 == 0U || panel_l2_idx + panel_l3 > 512U || slot_l2_idx + slot_l3 > 512U) {
		return false;
	}

	const size_t n_u64 = (size_t)total_pages * 512U;
	for (size_t i = 0U; i < n_u64; i++) {
		pt_va[i] = 0ULL;
	}

	uint64_t *l1       = pt_va + (size_t)0U * 512U;
	uint64_t *l2_slots = pt_va + (size_t)1U * 512U;
	uint64_t *l2_panel = pt_va + (size_t)2U * 512U;

	l1[WUJI_DPU_SLOT_BASE >> 30] = (pt_pa + 1ULL * 0x1000ULL) | 3ULL;
	l1[panel_pa >> 30]           = (pt_pa + 2ULL * 0x1000ULL) | 3ULL;

	for (uint32_t k = 0U; k < slot_l3; k++) {
		l2_slots[slot_l2_idx + k] = (pt_pa + (uint64_t)(3U + k) * 0x1000ULL) | 3ULL;
	}
	for (uint32_t k = 0U; k < panel_l3; k++) {
		l2_panel[panel_l2_idx + k] = (pt_pa + (uint64_t)(3U + slot_l3 + k) * 0x1000ULL) | 3ULL;
	}

	uint64_t *panel_l3_base = pt_va + (size_t)(3U + slot_l3) * 512U;
	const uint32_t first_l3 = (panel_pa >> 12) & 0x1FFU;
	for (uint64_t off = 0ULL; off < panel_bytes; off += 0x1000ULL) {
		panel_l3_base[first_l3 + (size_t)(off >> 12)] = wuji_dpu_smmu_leaf((uint64_t)panel_pa + off);
	}
	return true;
}

uint32_t
wuji_dpu_pt_map_slot(uint64_t *pt_va, unsigned slot, const uint64_t *pages, unsigned count)
{
	if (!pt_va || !pages || slot >= WUJI_DPU_SLOTS || count == 0U || count > WUJI_DPU_SLOT_PAGES) {
		return 0U;
	}
	uint64_t *l3 = pt_va + (size_t)(3U + slot * WUJI_DPU_SLOT_L3_PER_SLOT) * 512U;
	for (unsigned i = 0U; i < WUJI_DPU_SLOT_PAGES; i++) {
		l3[i] = (i < count) ? wuji_dpu_smmu_leaf(pages[i]) : 0ULL;
	}
	return WUJI_DPU_SLOT_BASE + (uint32_t)slot * WUJI_DPU_SLOT_BYTES;
}
