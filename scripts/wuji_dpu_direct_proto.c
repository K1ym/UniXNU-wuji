/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (TB324ZC / qcom,canoe) DPU 13.0 + Apps SMMU v500 direct scanout & VBlank IRQ pure helpers.
 */
#include "wuji_dpu_direct_proto.h"

uint64_t
wuji_dpu_smmu_leaf(uint64_t pa)
{
	/* ARMv8 4K stage-1 page descriptor: valid+page (3), AF (bit10), SH=Outer (2<<8),
	 * AP=RW/EL0+EL1 (1<<6), nG (bit11), PXN+UXN (3<<53), AttrIndx=0 (Normal NC). */
	return (pa & 0xFFFFFFFFF000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) |
	       (1ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

uint64_t
wuji_dpu_smmu_l1_block(uint64_t pa_1g)
{
	/* ARMv8 4K stage-1 L1 1 GiB block descriptor: valid+block (1), AF (bit10), SH=Outer (2<<8),
	 * AP=RW/EL0+EL1 (1<<6), nG (bit11), PXN+UXN (3<<53), AttrIndx=0 (Normal NC). */
	return (pa_1g & 0xFFFFC0000000ULL) | 1ULL | (1ULL << 10) | (2ULL << 8) |
	       (1ULL << 6) | (1ULL << 11) | (3ULL << 53);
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
wuji_dpu_pick_free_bank(const uint32_t *smrs, const uint32_t *s2crs,
                        uint32_t nsmr, const uint32_t *cb_sctlr, uint32_t ncb)
{
	if (!smrs || !s2crs || !cb_sctlr || nsmr == 0U || ncb < 3U) return ~0U;
	if (nsmr > 128U) nsmr = 128U;
	if (ncb > 128U)  ncb  = 128U;

	uint64_t used[2] = { 0ULL, 0ULL };
	for (uint32_t i = 0U; i < nsmr; i++) {
		if ((smrs[i] & 0x80000000U) == 0U) continue;
		if (((s2crs[i] >> 16) & 3U) != 0U) continue;
		uint32_t cb = s2crs[i] & 127U;
		used[cb / 64U] |= (1ULL << (cb % 64U));
	}

	/* Scan down from ncb - 2 (strictly < ncb - 1 so UEFI's shared bypass bank is never touched),
	 * skipping bank 0 and any bank referenced by an active S2CR or with SCTLR.M == 1. */
	for (uint32_t b = ncb - 1U; b-- > 1U;) {
		if (((used[b / 64U] >> (b % 64U)) & 1ULL) != 0ULL) continue;
		if ((cb_sctlr[b] & 1U) != 0U) continue;
		return b;
	}
	return ~0U;
}

uint32_t
wuji_dpu_pt_total_pages(uint32_t panel_pa, uint64_t panel_bytes,
                        uint32_t *out_slot_l3, uint32_t *out_panel_l3)
{
	(void)panel_pa;
	(void)panel_bytes;
	const uint32_t slot_l3 = WUJI_DPU_SLOTS * WUJI_DPU_SLOT_L3_PER_SLOT; /* 4 * 16 = 64 */
	if (out_slot_l3)  *out_slot_l3  = slot_l3;
	if (out_panel_l3) *out_panel_l3 = 0U; /* panel 1 GiB window mapped via L1 block */
	return WUJI_DPU_PT_L3_FIRST_PAGE + slot_l3; /* 2 + 64 = 66 pages */
}

bool
wuji_dpu_pt_init_tables(uint64_t *pt_va, uint64_t pt_pa,
                        uint32_t panel_pa, uint64_t panel_bytes)
{
	if (!pt_va || pt_pa == 0ULL || (pt_pa & 0xFFFULL) != 0ULL || panel_bytes == 0ULL) {
		return false;
	}
	const uint32_t slot_l1_idx  = WUJI_DPU_SLOT_BASE >> 30;
	const uint32_t panel_l1_idx = panel_pa >> 30;
	if (slot_l1_idx == panel_l1_idx || panel_l1_idx >= 64U) {
		return false;
	}
	uint32_t slot_l3 = 0U;
	const uint32_t total_pages = wuji_dpu_pt_total_pages(panel_pa, panel_bytes, &slot_l3, NULL);
	const uint32_t slot_l2_idx = (WUJI_DPU_SLOT_BASE >> 21) & 0x1FFU;
	if (slot_l2_idx + slot_l3 > 512U) {
		return false;
	}

	const size_t n_u64 = (size_t)total_pages * 512U;
	for (size_t i = 0U; i < n_u64; i++) {
		pt_va[i] = 0ULL;
	}

	uint64_t *l1       = pt_va + (size_t)0U * 512U;
	uint64_t *l2_slots = pt_va + (size_t)1U * 512U;

	/* L1[2] (0x80000000..0xBFFFFFFF) -> L2 table for 4 x 32 MiB 4K IOSurface scanout slots.
	 * L1[panel_l1_idx] (0xC0000000..0xFFFFFFFF) -> 1 GiB identity block covering the entire
	 * cont_splash_region (0xFC800000 / 43 MiB) and any adjacent display buffers cleanly. */
	l1[slot_l1_idx]  = (pt_pa + 1ULL * 0x1000ULL) | 3ULL;
	l1[panel_l1_idx] = wuji_dpu_smmu_l1_block((uint64_t)panel_l1_idx << 30);

	for (uint32_t k = 0U; k < slot_l3; k++) {
		l2_slots[slot_l2_idx + k] =
		    (pt_pa + (uint64_t)(WUJI_DPU_PT_L3_FIRST_PAGE + k) * 0x1000ULL) | 3ULL;
	}
	return true;
}

uint32_t
wuji_dpu_pt_map_slot(uint64_t *pt_va, unsigned slot, const uint64_t *pages, unsigned count)
{
	if (!pt_va || !pages || slot >= WUJI_DPU_SLOTS || count == 0U || count > WUJI_DPU_SLOT_PAGES) {
		return 0U;
	}
	uint64_t *l3 = pt_va + (size_t)(WUJI_DPU_PT_L3_FIRST_PAGE + slot * WUJI_DPU_SLOT_L3_PER_SLOT) * 512U;
	for (unsigned i = 0U; i < WUJI_DPU_SLOT_PAGES; i++) {
		l3[i] = (i < count) ? wuji_dpu_smmu_leaf(pages[i]) : 0ULL;
	}
	return WUJI_DPU_SLOT_BASE + (uint32_t)slot * WUJI_DPU_SLOT_BYTES;
}

uint32_t
wuji_dpu_vsync_mode_mask(uint32_t mode)
{
	switch (mode) {
	case WUJI_DPU_VSYNC_MODE_RD_PTR:
		return WUJI_DPU_TEAR_IRQ_RD_PTR;
	case WUJI_DPU_VSYNC_MODE_AR_DONE:
		return WUJI_DPU_TEAR_IRQ_AR_DONE;
	case WUJI_DPU_VSYNC_MODE_TE_ASSERT:
		return WUJI_DPU_TEAR_IRQ_TE_ASSERT;
	case WUJI_DPU_VSYNC_MODE_WR_PTR:
		return WUJI_DPU_TEAR_IRQ_WR_PTR;
	default:
		return 0U;
	}
}

uint32_t
wuji_dpu_vsync_rdptr_cfg_sanitize_v2(uint32_t cur_cfg,
                                     uint32_t tear_init,
                                     uint32_t sync_height,
                                     uint32_t panel_height)
{
	const uint32_t cfg   = cur_cfg & 0xFFFFU;
	const uint32_t init  = tear_init & 0xFFFFU;
	const uint32_t sh    = sync_height & 0xFFFFU;
	const uint32_t h     = (panel_height > 0U && panel_height <= 0xFFFEU) ? panel_height : 2560U;

	/* SM8850 DPU 13.0 command mode (_sde_encoder_phys_cmd_pingpong_config):
	 *   TEAR_SYNC_CONFIG_HEIGHT (0x28C) = 0xFFF0
	 *   TEAR_VSYNC_INIT_VAL     (0x294) = vdisplay (2560)
	 *   TEAR_RD_PTR_IRQ_CFG     (0x2A4) = vdisplay + 1 (2561)
	 * On every TE rising edge HW reloads RD_PTR to tear_init and counts upward toward
	 * sync_height (~2560..~3500) before the next TE reloads tear_init; lines below
	 * tear_init (such as 1) are never visited and permanently silence RD_PTR IRQ. */
	if (init >= 1U) {
		const uint32_t want  = (init < 0xFFFFU) ? (init + 1U) : init;
		const uint32_t upper = (sh > init) ? sh
		                                   : ((init <= 0xFFEFU) ? (init + 16U) : 0xFFFFU);
		if (cfg >= want && cfg <= upper) {
			return cfg;
		}
		return want;
	}
	const uint32_t upper = (sh >= 1U) ? sh : (h + 1U);
	if (cfg >= 1U && cfg <= upper) {
		return cfg;
	}
	return 1U;
}

uint32_t
wuji_dpu_vsync_rdptr_cfg_sanitize(uint32_t cur_cfg, uint32_t panel_height)
{
	const uint32_t h = (panel_height > 0U && panel_height <= 0xFFFEU) ? panel_height : 2560U;
	return wuji_dpu_vsync_rdptr_cfg_sanitize_v2(cur_cfg, h, 0xFFF0U, h);
}

uint32_t
wuji_dpu_ticks_to_us(uint64_t dt_ticks, uint64_t ticks_per_sec)
{
	if (ticks_per_sec == 0ULL) {
		return 0U;
	}
	const uint64_t whole_s = dt_ticks / ticks_per_sec;
	const uint64_t rem     = dt_ticks % ticks_per_sec;
	if (whole_s >= 4294ULL) {
		return 0xFFFFFFFFU;
	}
	const uint64_t us = whole_s * 1000000ULL + (rem * 1000000ULL) / ticks_per_sec;
	return (us > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)us;
}

void
wuji_dpu_vsync_stats_init(struct wuji_dpu_vsync_stats *s, uint32_t mode, uint32_t storm_limit)
{
	if (!s) return;
	uint8_t *p = (uint8_t *)s;
	for (size_t i = 0U; i < sizeof(*s); i++) {
		p[i] = 0U;
	}
	s->mode        = mode;
	s->target_mask = wuji_dpu_vsync_mode_mask(mode);
	s->storm_limit = (storm_limit > 0U) ? storm_limit : WUJI_DPU_VSYNC_IRQ_STORM_LIMIT;
}

void
wuji_dpu_vsync_stats_on_wake(struct wuji_dpu_vsync_stats *s)
{
	if (!s) return;
	/* Clear prior timestamp so screen-off sleep duration does not inflate dt_max_us. */
	s->last_abs        = 0ULL;
	s->spurious_streak = 0U;
}

enum wuji_dpu_vsync_isr_action
wuji_dpu_vsync_stats_step(struct wuji_dpu_vsync_stats *s,
                          uint32_t tear_st,
                          uint64_t abs_now,
                          uint64_t cont_now,
                          uint64_t ticks_per_sec,
                          uint32_t frame,
                          uint32_t rdptr)
{
	if (!s || s->target_mask == 0U || s->storm_tripped != 0U) {
		return WUJI_DPU_VSYNC_ACT_NONE;
	}
	s->last_raw_st = tear_st;

	if ((tear_st & s->target_mask) != 0U) {
		if (s->last_abs != 0ULL && abs_now >= s->last_abs && ticks_per_sec > 0ULL) {
			const uint32_t dt_us = wuji_dpu_ticks_to_us(abs_now - s->last_abs, ticks_per_sec);
			s->dt_last_us = dt_us;
			if (s->dt_samples == 0U || dt_us < s->dt_min_us) {
				s->dt_min_us = dt_us;
			}
			if (s->dt_samples == 0U || dt_us > s->dt_max_us) {
				s->dt_max_us = dt_us;
			}
			s->dt_samples++;
		}
		s->last_abs        = abs_now;
		s->last_cont       = cont_now;
		s->last_frame      = frame;
		s->last_rdptr      = rdptr;
		s->count++;
		s->spurious_streak = 0U;
		return WUJI_DPU_VSYNC_ACT_VBLANK;
	}

	s->spurious_total++;
	s->spurious_streak++;
	if (s->spurious_streak >= s->storm_limit) {
		s->storm_tripped = 1U;
		return WUJI_DPU_VSYNC_ACT_STORM;
	}
	return WUJI_DPU_VSYNC_ACT_SPURIOUS;
}

void
wuji_dpu_vsync_stats_to_snap(const struct wuji_dpu_vsync_stats *s,
                             struct wuji_dpu_vsync_snap *out)
{
	if (!out) return;
	if (!s) {
		uint8_t *p = (uint8_t *)out;
		for (size_t i = 0U; i < sizeof(*out); i++) {
			p[i] = 0U;
		}
		return;
	}
	out->abs_time      = s->last_abs;
	out->cont_time     = s->last_cont;
	out->count         = s->count;
	out->frame         = s->last_frame;
	out->rdptr         = s->last_rdptr;
	out->dt_last_us    = s->dt_last_us;
	out->dt_min_us     = s->dt_min_us;
	out->dt_max_us     = s->dt_max_us;
	out->spurious      = s->spurious_total;
	out->storm_tripped = s->storm_tripped;
	out->mode          = s->mode;
}

