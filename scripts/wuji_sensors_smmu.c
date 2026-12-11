/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) APPS SMMU Stage-1 4K Context Bank
 * Planner & Programmer (-mgeneral-regs-only, zero FP/SIMD, ASan+UBSan tested).
 */
#include "wuji_sensors_smmu.h"

#define SMMU_MAX_SMRG 128U
#define SMMU_MAX_CB   128U
#define SMMU_PA_LIMIT (1ULL << 36)

/* AArch64 4K Stage-1 descriptors */
#define PTE_TYPE_TABLE (3ULL << 0)
#define PTE_TYPE_PAGE  (3ULL << 0)
#define PTE_ATTR_IDX0  (0ULL << 2)  /* MAIR0[7:0] = 0x44 Normal NC */
#define PTE_AP_RW      (1ULL << 6)  /* EL1/EL0 RW */
#define PTE_SH_IS      (3ULL << 8)  /* Inner Shareable */
#define PTE_AF         (1ULL << 10) /* Access Flag */
#define PTE_NG         (1ULL << 11) /* non-Global (ASID-tagged) */
#define PTE_PXN        (1ULL << 53)
#define PTE_UXN        (1ULL << 54)

static const uint16_t kTargetSids[WUJI_SNS_SMMU_NUM_SIDS] = {
	WUJI_SNS_SMMU_SID0, WUJI_SNS_SMMU_SID1, WUJI_SNS_SMMU_SID2, WUJI_SNS_SMMU_SID3,
};

static bool
smr_matches_sid(uint32_t smr, uint16_t sid)
{
	if ((smr & (1U << 31)) == 0U) {
		return false; /* SMR invalid */
	}
	const uint16_t id   = (uint16_t)(smr & 0x7FFFU);
	const uint16_t mask = (uint16_t)((smr >> 16) & 0x7FFFU);
	return (uint16_t)(sid & ~mask) == (uint16_t)(id & ~mask);
}

int
wuji_sns_smmu_plan(const struct wuji_sns_smmu_io *io, struct wuji_sns_smmu_plan *out)
{
	if (!io || !io->rd32 || !io->wr32 || !out) {
		return WUJI_SNS_SMMU_ERR_ARG;
	}
	*out = (struct wuji_sns_smmu_plan){ 0 };

	const uint32_t idr0 = io->rd32(io->ctx, WUJI_SMMU_GR0_IDR0);
	const uint32_t idr1 = io->rd32(io->ctx, WUJI_SMMU_GR0_IDR1);
	const uint32_t num_smrg = idr0 & 0xFFU;
	const uint32_t num_cb   = idr1 & 0xFFU;
	const uint32_t pg_shift = ((idr1 >> 31) & 1U) ? 16U : 12U;
	const uint32_t pg_size  = 1U << pg_shift;
	const uint32_t num_pages = 1U << (((idr1 >> 28) & 7U) + 1U);

	if (num_smrg < 24U || num_smrg > SMMU_MAX_SMRG || num_cb < 20U || num_cb > SMMU_MAX_CB) {
		return WUJI_SNS_SMMU_ERR_GEOM;
	}

	out->page_size = pg_size;
	out->num_pages = num_pages;
	out->num_smrg  = num_smrg;
	out->num_cb    = num_cb;
	out->gr1_off   = pg_size;

	uint8_t cb_used[SMMU_MAX_CB];
	for (uint32_t i = 0U; i < SMMU_MAX_CB; ++i) cb_used[i] = 0U;

	/* 1. Scan ALL SMRs: assert ZERO overlap with our 4 sensor SIDs, and record busy CBs. */
	uint32_t free_slots = 0U;
	for (uint32_t i = 0U; i < num_smrg; ++i) {
		const uint32_t smr  = io->rd32(io->ctx, WUJI_SMMU_GR0_SMR(i));
		const uint32_t s2cr = io->rd32(io->ctx, WUJI_SMMU_GR0_S2CR(i));
		if (smr & (1U << 31)) {
			for (uint32_t k = 0U; k < WUJI_SNS_SMMU_NUM_SIDS; ++k) {
				if (smr_matches_sid(smr, kTargetSids[k])) {
					return WUJI_SNS_SMMU_ERR_CONFLICT;
				}
			}
			const uint32_t type = (s2cr >> 16) & 3U;
			if (type == 0U /* TRANS */) {
				const uint32_t cbidx = s2cr & 0xFFU;
				if (cbidx < SMMU_MAX_CB) cb_used[cbidx] = 1U;
			}
		} else if (i >= 16U && free_slots < WUJI_SNS_SMMU_NUM_SIDS) {
			out->smr_slots[free_slots] = (uint16_t)i;
			out->sids[free_slots]      = kTargetSids[free_slots];
			free_slots++;
		}
	}
	if (free_slots < WUJI_SNS_SMMU_NUM_SIDS) {
		return WUJI_SNS_SMMU_ERR_NO_SMR;
	}

	/* 2. Scan active CBs to record active ASIDs and find a clean top-down CB (< num_cb - 1). */
	uint8_t asid_used[256];
	for (uint32_t a = 0U; a < 256U; ++a) asid_used[a] = 0U;
	asid_used[0] = 1U; /* Reserve ASID 0 (used by DPU/USB/UEFI) */

	for (uint32_t b = 0U; b < num_cb; ++b) {
		const uint32_t cb_off = (num_pages + b) * pg_size;
		const uint32_t sctlr  = io->rd32(io->ctx, cb_off + WUJI_SMMU_CB_SCTLR);
		const uint32_t cbar   = io->rd32(io->ctx, out->gr1_off + WUJI_SMMU_GR1_CBAR(b));
		if ((sctlr & 1U) != 0U) {
			const uint32_t ttbr_hi = io->rd32(io->ctx, cb_off + WUJI_SMMU_CB_TTBR0_HI);
			const uint32_t asid    = (ttbr_hi >> 16) & 0xFFU;
			asid_used[asid] = 1U;
			cb_used[b] = 1U;
		}
		if (cbar != 0U) {
			cb_used[b] = 1U;
		}
	}

	/* Strictly skip num_cb - 1 (UEFI shared bypass bank) and CB0..15 */
	bool found_cb = false;
	for (uint32_t b = num_cb - 2U; b >= 16U; --b) {
		if (!cb_used[b]) {
			out->cb     = b;
			out->cb_off = (num_pages + b) * pg_size;
			found_cb    = true;
			break;
		}
	}
	if (!found_cb) {
		return WUJI_SNS_SMMU_ERR_NO_CB;
	}

	/* Pick first unused non-zero ASID (prefer 3) */
	uint16_t chosen_asid = 0U;
	if (!asid_used[3]) {
		chosen_asid = 3U;
	} else {
		for (uint32_t a = 1U; a < 256U; ++a) {
			if (!asid_used[a]) {
				chosen_asid = (uint16_t)a;
				break;
			}
		}
	}
	if (chosen_asid == 0U) {
		return WUJI_SNS_SMMU_ERR_NO_ASID;
	}
	out->asid = chosen_asid;
	return WUJI_SNS_SMMU_OK;
}

int
wuji_sns_smmu_build_pt(uint64_t *l1_va, uint64_t l1_pa,
                       uint64_t *l2_va, uint64_t l2_pa,
                       uint64_t *l3_va, uint64_t l3_pa,
                       uint64_t arena_pa, uint32_t arena_size)
{
	if (!l1_va || !l2_va || !l3_va) return WUJI_SNS_SMMU_ERR_ARG;
	if ((l1_pa & 0xFFFULL) || (l2_pa & 0xFFFULL) || (l3_pa & 0xFFFULL) || (arena_pa & 0xFFFULL)) {
		return WUJI_SNS_SMMU_ERR_ARG;
	}
	if (arena_size == 0U || arena_size > WUJI_SNS_IOVA_SIZE || (arena_size & 0xFFFU)) {
		return WUJI_SNS_SMMU_ERR_ARG;
	}
	if (l1_pa >= SMMU_PA_LIMIT || l2_pa >= SMMU_PA_LIMIT || l3_pa >= SMMU_PA_LIMIT ||
	    arena_pa >= SMMU_PA_LIMIT || arena_pa + arena_size > SMMU_PA_LIMIT) {
		return WUJI_SNS_SMMU_ERR_PA_RANGE;
	}

	for (uint32_t i = 0U; i < 512U; ++i) {
		l1_va[i] = 0ULL;
		l2_va[i] = 0ULL;
		l3_va[i] = 0ULL;
	}

	/* IOVA 0x10000000: L1 index = (0x10000000 >> 30) & 0x1FF = 0
	 *                  L2 index = (0x10000000 >> 21) & 0x1FF = 128 (0x80)
	 *                  L3 index = 0..511 (each 4 KiB -> 2 MiB total) */
	const uint32_t l1_idx = (WUJI_SNS_IOVA_BASE >> 30) & 0x1FFU;
	const uint32_t l2_idx = (WUJI_SNS_IOVA_BASE >> 21) & 0x1FFU;

	l1_va[l1_idx] = (l2_pa & 0x0000FFFFFFFFF000ULL) | PTE_TYPE_TABLE;
	l2_va[l2_idx] = (l3_pa & 0x0000FFFFFFFFF000ULL) | PTE_TYPE_TABLE;

	const uint32_t npages = arena_size / 4096U;
	const uint64_t leaf_attrs =
		PTE_UXN | PTE_PXN | PTE_NG | PTE_AF | PTE_SH_IS | PTE_AP_RW | PTE_ATTR_IDX0 | PTE_TYPE_PAGE;
	for (uint32_t p = 0U; p < npages; ++p) {
		const uint64_t pa = arena_pa + (uint64_t)p * 4096ULL;
		l3_va[p] = (pa & 0x0000FFFFFFFFF000ULL) | leaf_attrs;
	}
	return WUJI_SNS_SMMU_OK;
}

int
wuji_sns_smmu_commit(const struct wuji_sns_smmu_io *io,
                     const struct wuji_sns_smmu_plan *plan,
                     uint64_t l1_pa)
{
	if (!io || !io->rd32 || !io->wr32 || !plan) return WUJI_SNS_SMMU_ERR_ARG;
	if ((l1_pa & 0xFFFULL) || l1_pa >= SMMU_PA_LIMIT) return WUJI_SNS_SMMU_ERR_PA_RANGE;

	const uint32_t cb    = plan->cb;
	const uint32_t cboff = plan->cb_off;

	/* Phase 1: Program context bank completely offline before wiring any SMR */
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_SCTLR, 0U);
	io->wr32(io->ctx, plan->gr1_off + WUJI_SMMU_GR1_CBA2R(cb), 1U); /* VA64 = 1 */
	/* CBAR: TYPE=0x01 (Stage-1 with Stage-2 bypass), VMID = cb + 1 (non-zero) */
	io->wr32(io->ctx, plan->gr1_off + WUJI_SMMU_GR1_CBAR(cb), (1U << 16) | ((cb + 1U) & 0xFFU));

	/* Clear any stale faults */
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_FSR, 0xFFFFFFFFU);

	/* TTBR0: 36-bit PA | ASID << 48 */
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_TTBR0_LO, (uint32_t)(l1_pa & 0xFFFFFFFFULL));
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_TTBR0_HI,
	         (uint32_t)((l1_pa >> 32) & 0xFFFFULL) | ((uint32_t)plan->asid << 16));
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_CONTEXTIDR, (uint32_t)plan->asid);

	/* TCR: T0SZ = 25 (39-bit 3-level L1->L2->L3), TG0=4K (0), SH0=IS (3), ORGN0=WBWA (1), IRGN0=WBWA (1), EPD1=1 */
	const uint32_t tcr = 25U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23);
	/* TCR2: SEP=3 (36-bit), PASize=1 (36-bit), AS=0 (8-bit ASID) */
	const uint32_t tcr2 = (3U << 0) | (1U << 5);
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_TCR, tcr);
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_TCR2, tcr2);
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_MAIR0, WUJI_SMMU_MAIR0_NC);
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_MAIR1, 0U);

	/* SM8850 QSMMU-v500 TLB invariant: STRICTLY CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0) */
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_TLBIASID, (uint32_t)plan->asid);
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_TLBSYNC, 1U);
	bool synced = false;
	for (unsigned i = 0U; i < 1000U; ++i) {
		if ((io->rd32(io->ctx, cboff + WUJI_SMMU_CB_TLBSTATUS) & 1U) == 0U) {
			synced = true;
			break;
		}
		if (io->delay_us) io->delay_us(io->ctx, 1U);
	}
	if (!synced) return WUJI_SNS_SMMU_ERR_TLBSYNC;

	/* Enable Stage-1 translation and readback verify */
	io->wr32(io->ctx, cboff + WUJI_SMMU_CB_SCTLR, WUJI_SMMU_SCTLR_S1);
	if ((io->rd32(io->ctx, cboff + WUJI_SMMU_CB_SCTLR) & 1U) == 0U) {
		return WUJI_SNS_SMMU_ERR_VERIFY;
	}

	/* Phase 2: Two-phase SMR commit: write S2CR[slot] BEFORE SMR[slot] for all 4 SIDs */
	for (uint32_t k = 0U; k < WUJI_SNS_SMMU_NUM_SIDS; ++k) {
		const uint32_t slot = plan->smr_slots[k];
		const uint32_t s2cr = cb & 0xFFU; /* TYPE=0 (TRANS), CBNDX=cb */
		const uint32_t smr  = (1U << 31) | ((uint32_t)plan->sids[k] & 0x7FFFU);
		io->wr32(io->ctx, WUJI_SMMU_GR0_S2CR(slot), s2cr);
		io->wr32(io->ctx, WUJI_SMMU_GR0_SMR(slot), smr);
		if ((io->rd32(io->ctx, WUJI_SMMU_GR0_SMR(slot)) & 0x80007FFFU) != smr) {
			return WUJI_SNS_SMMU_ERR_VERIFY;
		}
	}
	return WUJI_SNS_SMMU_OK;
}

void
wuji_sns_smmu_read_faults(const struct wuji_sns_smmu_io *io,
                          const struct wuji_sns_smmu_plan *plan,
                          uint32_t *gfsr_out, uint32_t *fsr_out, uint64_t *far_out)
{
	if (!io || !io->rd32 || !plan) return;
	if (gfsr_out) *gfsr_out = io->rd32(io->ctx, WUJI_SMMU_GR0_GFSR);
	if (fsr_out)  *fsr_out  = io->rd32(io->ctx, plan->cb_off + WUJI_SMMU_CB_FSR);
	if (far_out) {
		const uint64_t lo = io->rd32(io->ctx, plan->cb_off + WUJI_SMMU_CB_FAR_LO);
		const uint64_t hi = io->rd32(io->ctx, plan->cb_off + WUJI_SMMU_CB_FAR_HI);
		*far_out = lo | (hi << 32);
	}
}
