/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (TB324ZC / qcom,canoe) DPU 13.0 + Apps SMMU v500 direct scanout pure helpers.
 * Freestanding C99: shared identically between XNU kernel and host ASan+UBSan tests.
 */
#ifndef WUJI_DPU_DIRECT_PROTO_H
#define WUJI_DPU_DIRECT_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified SM8850 (canoe_v2.dts + msm_drm.ko + live TB324ZC) MDSS/DPU 13.0 offsets */
#define WUJI_DPU_MDSS_PA           0x09800000ULL
#define WUJI_DPU_MDSS_SIZE         0x001C9000ULL

/* VIG0/VIG1 REC0 offsets relative to MDSS (qcom,sde-sspp-off + 0x1000 REC0 base) */
#define WUJI_DPU_VIG0_REC0         0x0002D000U
#define WUJI_DPU_VIG1_REC0         0x00036000U
#define WUJI_DPU_REC_SIZE          0x0014U  /* SRC_SIZE: (height << 16) | pipe_width */
#define WUJI_DPU_REC_XY            0x0018U  /* SRC_XY:   (y << 16) | x */
#define WUJI_DPU_REC_ADDR          0x004CU  /* SRC0_ADDR */
#define WUJI_DPU_REC_STRIDE        0x005CU  /* SRC_YSTRIDE0 */

/* CTL0..CTL5 offsets relative to MDSS (qcom,sde-ctl-off + msm_drm.ko verified) */
#define WUJI_DPU_CTL_BASE          0x00020000U
#define WUJI_DPU_CTL_STEP          0x00001000U
#define WUJI_DPU_CTL_COUNT         6U
#define WUJI_DPU_CTL_LAYER0        0x0000U
#define WUJI_DPU_CTL_LAYER1        0x0004U
#define WUJI_DPU_CTL_TOP           0x0014U
#define WUJI_DPU_CTL_FLUSH         0x0018U
#define WUJI_DPU_CTL_START         0x001CU
#define WUJI_DPU_CTL_INTF_ACTIVE   0x00F4U  /* sde_hw_ctl_get_intf_v1 */
#define WUJI_DPU_CTL_FETCH_ACTIVE  0x00FCU  /* sde_hw_ctl_get_active_fetch_pipes (bit16=VIG0, bit17=VIG1) */

#define WUJI_DPU_FLUSH_VIG01       ((1U << 0) | (1U << 1))
#define WUJI_DPU_FLUSH_VIG01_CTL   ((1U << 0) | (1U << 1) | (1U << 17))
#define WUJI_DPU_FETCH_VIG01_MASK  ((1U << 16) | (1U << 17))

/* INTF0..INTF3 offsets relative to MDSS (qcom,sde-intf-off) */
#define WUJI_DPU_INTF_BASE         0x0018E000U
#define WUJI_DPU_INTF_STEP         0x00001000U
#define WUJI_DPU_INTF_COUNT        4U
#define WUJI_DPU_INTF_ENGINE       0x0000U
#define WUJI_DPU_INTF_FRAMES       0x00ACU
#define WUJI_DPU_INTF_LINES        0x00B0U
#define WUJI_DPU_TEAR_EN           0x0284U
#define WUJI_DPU_TEAR_VSYNC        0x0288U
#define WUJI_DPU_TEAR_INIT         0x0294U
#define WUJI_DPU_TEAR_RDPTR        0x0298U
#define WUJI_DPU_TEAR_AUTOREF      0x02B4U

/* Verified Apps SMMU v500 (TB324ZC live probe: SID=0x0800 -> SMR slot 2 = 0x80020800 -> CB2).
 * Matches proven-working wuji_usb_xdci.cpp SM8850 QSMMU-v500 (annibale) context-bank programming:
 *   - Fresh high unused bank (< ncb - 1, leaving UEFI CB2 untouched for 1-write atomic rollback)
 *   - CBA2R = 1 (AArch64), CBAR = Stage-1 + Stage-2 bypass, T0SZ = 28 (64 GiB, L1 start), ASID = 0
 *   - CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0) = 1 (NEVER CB_TLBIALL 0x618!) */
#define WUJI_DPU_SMMU_PA           0x15000000ULL
#define WUJI_DPU_SMMU_SIZE         0x00100000ULL
#define WUJI_DPU_SMMU_SID          0x0800U
#define WUJI_DPU_SMMU_SID_ALT      0x1000U
#define WUJI_DPU_SMMU_FSR_FAULT    (0x000001FEU | (1U << 30) | (1U << 31))
#define WUJI_DPU_SMMU_CBA2R_VA64   1U
#define WUJI_DPU_SMMU_CBAR_S1_BYP  ((1U << 16) | (0xFU << 12) | (3U << 8))
#define WUJI_DPU_SMMU_SCTLR_ON     ((1U << 12) | (1U << 5) | (1U << 2) | (1U << 1) | (1U << 0))
#define WUJI_DPU_SMMU_TCR_64GB     ((1U << 23) | (3U << 12) | (1U << 10) | (1U << 8) | 28U)
#define WUJI_DPU_SMMU_TCR2_40BIT   (2U | (7U << 15))
#define WUJI_DPU_SMMU_MAIR0        (0x44U | (0xFFU << 8) | (0x04U << 16) | (0xF4U << 24))
#define WUJI_DPU_SMMU_ASID         0U
#define WUJI_DPU_SMMU_CB_TLBIASID  0x0610U
#define WUJI_DPU_SMMU_CB_TLBSYNC   0x07F0U
#define WUJI_DPU_SMMU_CB_TLBSTATUS 0x07F4U

/* Direct scanout IOVA window: 4 x 32 MiB slots at 0x80000000..0x87FFFFFF.
 * Page table layout (66 contiguous 4 KiB pages):
 *   Page 0     : L1 table (L1[2] -> Page 1 L2_slots, L1[3] -> 1 GiB identity block 0xC0000000..0xFFFFFFFF)
 *   Page 1     : L2_slots table (L2[0..63] -> Pages 2..65)
 *   Pages 2..65: 64 L3 tables (4 slots x 16 L3 tables/slot = 4 x 32 MiB at 4 KiB granularity) */
#define WUJI_DPU_SLOT_BASE         0x80000000U
#define WUJI_DPU_SLOT_BYTES        (32U << 20)
#define WUJI_DPU_SLOTS             4U
#define WUJI_DPU_SLOT_PAGES        (WUJI_DPU_SLOT_BYTES / 0x1000U)
#define WUJI_DPU_SLOT_L3_PER_SLOT  (WUJI_DPU_SLOT_BYTES >> 21)
#define WUJI_DPU_PT_L3_FIRST_PAGE  2U
#define WUJI_DPU_PT_TOTAL_PAGES    (WUJI_DPU_PT_L3_FIRST_PAGE + WUJI_DPU_SLOTS * WUJI_DPU_SLOT_L3_PER_SLOT)

struct wuji_dpu_vig_regs {
	uint32_t addr;
	uint32_t stride;
	uint32_t size;
	uint32_t xy;
};

struct wuji_dpu_ctl_regs {
	uint32_t layer0;
	uint32_t layer1;
	uint32_t top;
	uint32_t flush;
	uint32_t intf_active;
	uint32_t fetch_active;
};

uint64_t wuji_dpu_smmu_leaf(uint64_t pa);
uint64_t wuji_dpu_smmu_l1_block(uint64_t pa_1g);
bool     wuji_dpu_validate_vig_pair(uint32_t width, uint32_t height, uint32_t stride,
                                    uint32_t panel_pa, const struct wuji_dpu_vig_regs vig[2]);
int      wuji_dpu_pick_active_ctl(const struct wuji_dpu_ctl_regs ctls[WUJI_DPU_CTL_COUNT]);
uint32_t wuji_dpu_find_smr_bank(const uint32_t *smrs, const uint32_t *s2crs,
                                uint32_t nsmr, uint32_t ncb, uint16_t sid,
                                uint32_t *out_smr_idx, uint32_t *out_s2cr);
uint32_t wuji_dpu_pick_free_bank(const uint32_t *smrs, const uint32_t *s2crs,
                                 uint32_t nsmr, const uint32_t *cb_sctlr, uint32_t ncb);
uint32_t wuji_dpu_pt_total_pages(uint32_t panel_pa, uint64_t panel_bytes,
                                 uint32_t *out_slot_l3, uint32_t *out_panel_l3);
bool     wuji_dpu_pt_init_tables(uint64_t *pt_va, uint64_t pt_pa,
                                 uint32_t panel_pa, uint64_t panel_bytes);
uint32_t wuji_dpu_pt_map_slot(uint64_t *pt_va, unsigned slot,
                              const uint64_t *pages, unsigned count);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_DPU_DIRECT_PROTO_H */
