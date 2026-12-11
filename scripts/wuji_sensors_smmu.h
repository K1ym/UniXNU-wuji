/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) APPS SMMU (0x15000000) Stage-1 4K
 * Context Bank Planner & Programmer for FastRPC Sensor PD (compute-cb@4).
 *
 * Verified from canoe_v2.dts:9795 (compute-cb@4, pd-type=5, reg=6):
 *   - 4 exact unmasked SIDs: { 0x1006, 0x1046, 0x1066, 0x1086 }
 *   - 2 MiB IOVA WC arena at 0x10000000..0x10200000 (512 x 4 KiB pages)
 *   - Strictly CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0) on SM8850 QSMMU-v500
 *     (NEVER CB_TLBIALL 0x618!)
 *   - Zero overlap with UFS SMR0, USB xDCI, DPU, Touch QUP4, or Wi-Fi 0x1400/1;
 *     top-down clean CB scan (< ncb - 1) strictly avoids UEFI shared bypass bank.
 *
 * Pure freestanding C11, -mgeneral-regs-only, host-testable under ASan+UBSan.
 */
#ifndef WUJI_SENSORS_SMMU_H
#define WUJI_SENSORS_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WUJI_SMMU_PA_BASE          0x15000000ULL
#define WUJI_SMMU_MAP_SIZE         0x00100000ULL /* 1 MiB covers GR0/GR1 + up to 128 CBs @ 4K */

#define WUJI_SNS_SMMU_NUM_SIDS     4U
#define WUJI_SNS_SMMU_SID0         0x1006U
#define WUJI_SNS_SMMU_SID1         0x1046U
#define WUJI_SNS_SMMU_SID2         0x1066U
#define WUJI_SNS_SMMU_SID3         0x1086U

#define WUJI_SNS_IOVA_BASE         0x10000000U
#define WUJI_SNS_IOVA_SIZE         0x00200000U /* 2 MiB = 512 x 4 KiB pages */
#define WUJI_SNS_IOVA_PAGES        (WUJI_SNS_IOVA_SIZE / 4096U)

/* SMMU Global Register offsets (GR0 = +0x0000, GR1 = +page_size) */
#define WUJI_SMMU_GR0_IDR0         0x0020U
#define WUJI_SMMU_GR0_IDR1         0x0024U
#define WUJI_SMMU_GR0_IDR2         0x0028U
#define WUJI_SMMU_GR0_GFSR         0x0048U
#define WUJI_SMMU_GR0_SMR(n)       (0x0800U + 4U * (n))
#define WUJI_SMMU_GR0_S2CR(n)      (0x0C00U + 4U * (n))

#define WUJI_SMMU_GR1_CBAR(b)      (0x0000U + 4U * (b))
#define WUJI_SMMU_GR1_CBA2R(b)     (0x0800U + 4U * (b))

/* Context Bank register offsets (relative to CB base) */
#define WUJI_SMMU_CB_SCTLR         0x0000U
#define WUJI_SMMU_CB_TTBR0_LO      0x0020U
#define WUJI_SMMU_CB_TTBR0_HI      0x0024U
#define WUJI_SMMU_CB_TCR           0x0030U
#define WUJI_SMMU_CB_TCR2          0x0010U
#define WUJI_SMMU_CB_CONTEXTIDR    0x0034U
#define WUJI_SMMU_CB_MAIR0         0x0038U
#define WUJI_SMMU_CB_MAIR1         0x003CU
#define WUJI_SMMU_CB_FSR           0x0058U
#define WUJI_SMMU_CB_FAR_LO        0x0060U
#define WUJI_SMMU_CB_FAR_HI        0x0064U
#define WUJI_SMMU_CB_FSYNR0        0x0068U
#define WUJI_SMMU_CB_TLBIASID      0x0610U /* SAFE on SM8850 QSMMU-v500 */
#define WUJI_SMMU_CB_TLBSYNC       0x07F0U
#define WUJI_SMMU_CB_TLBSTATUS     0x07F4U

/* Verified SM8850 Stage-1 4K normal-NC attributes */
#define WUJI_SMMU_MAIR0_NC         0x0000FF44U /* AttrIndx 0 = 0x44 (Normal NC) */
#define WUJI_SMMU_SCTLR_S1         0x00001067U /* HUPCF|CFIE|CFRE|AFE|TRE|M */

enum wuji_sns_smmu_err {
	WUJI_SNS_SMMU_OK           = 0,
	WUJI_SNS_SMMU_ERR_ARG      = -1,
	WUJI_SNS_SMMU_ERR_GEOM     = -2,
	WUJI_SNS_SMMU_ERR_CONFLICT = -3,
	WUJI_SNS_SMMU_ERR_NO_SMR   = -4,
	WUJI_SNS_SMMU_ERR_NO_CB    = -5,
	WUJI_SNS_SMMU_ERR_NO_ASID  = -6,
	WUJI_SNS_SMMU_ERR_VERIFY   = -7,
	WUJI_SNS_SMMU_ERR_TLBSYNC  = -8,
	WUJI_SNS_SMMU_ERR_PA_RANGE = -9,
};

struct wuji_sns_smmu_io {
	void *ctx;
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void (*wr32)(void *ctx, uint32_t off, uint32_t val);
	void (*delay_us)(void *ctx, uint32_t us);
};

struct wuji_sns_smmu_plan {
	uint32_t page_size;    /* 4096 or 65536 */
	uint32_t num_pages;    /* GR0 + GR1 global pages before CB0 */
	uint32_t num_smrg;
	uint32_t num_cb;
	uint32_t cb;
	uint16_t asid;
	uint16_t smr_slots[WUJI_SNS_SMMU_NUM_SIDS];
	uint16_t sids[WUJI_SNS_SMMU_NUM_SIDS];
	uint32_t cb_off;       /* byte offset of chosen CB from SMMU base */
	uint32_t gr1_off;      /* byte offset of GR1 from SMMU base */
};

/* Inspect live SMMU hardware state and pick collision-free SMRs, CB (< ncb-1), and ASID. */
int wuji_sns_smmu_plan(const struct wuji_sns_smmu_io *io, struct wuji_sns_smmu_plan *out);

/* Build 3-level AArch64 4K Stage-1 page tables (L1, L2, L3 = 3 x 4 KiB pages)
 * mapping [WUJI_SNS_IOVA_BASE, WUJI_SNS_IOVA_BASE + 2 MiB) -> contiguous arena_pa.
 * All physical addresses must lie below 36-bit PA (0x1000000000ULL). */
int wuji_sns_smmu_build_pt(uint64_t *l1_va, uint64_t l1_pa,
                           uint64_t *l2_va, uint64_t l2_pa,
                           uint64_t *l3_va, uint64_t l3_pa,
                           uint64_t arena_pa, uint32_t arena_size);

/* Two-phase commit: program CB offline -> TLBIASID+TLBSYNC -> SCTLR verify -> S2CR -> SMR. */
int wuji_sns_smmu_commit(const struct wuji_sns_smmu_io *io,
                         const struct wuji_sns_smmu_plan *plan,
                         uint64_t l1_pa);

/* Read current GFSR and CB FSR/FSYNR0/FAR diagnostics. */
void wuji_sns_smmu_read_faults(const struct wuji_sns_smmu_io *io,
                               const struct wuji_sns_smmu_plan *plan,
                               uint32_t *gfsr_out, uint32_t *fsr_out, uint64_t *far_out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_SENSORS_SMMU_H */
