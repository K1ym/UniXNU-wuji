/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (TB324ZC / qcom,canoe) DPU 13.0 + Apps SMMU v500 direct scanout & VBlank IRQ pure helpers.
 * Freestanding C11: shared identically between XNU kernel and host ASan+UBSan tests.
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
#define WUJI_DPU_MDSS_PA               0x09800000ULL
#define WUJI_DPU_MDSS_SIZE             0x001C9000ULL

/* VIG0/VIG1 REC0 offsets relative to MDSS (qcom,sde-sspp-off + 0x1000 REC0 base) */
#define WUJI_DPU_VIG0_REC0             0x0002D000U
#define WUJI_DPU_VIG1_REC0             0x00036000U
#define WUJI_DPU_REC_SIZE              0x0014U  /* SRC_SIZE: (height << 16) | pipe_width */
#define WUJI_DPU_REC_XY                0x0018U  /* SRC_XY:   (y << 16) | x */
#define WUJI_DPU_REC_ADDR              0x004CU  /* SRC0_ADDR */
#define WUJI_DPU_REC_STRIDE            0x005CU  /* SRC_YSTRIDE0 */

/* CTL0..CTL5 offsets relative to MDSS (qcom,sde-ctl-off + msm_drm.ko verified) */
#define WUJI_DPU_CTL_BASE              0x00020000U
#define WUJI_DPU_CTL_STEP              0x00001000U
#define WUJI_DPU_CTL_COUNT             6U
#define WUJI_DPU_CTL_LAYER0            0x0000U
#define WUJI_DPU_CTL_LAYER1            0x0004U
#define WUJI_DPU_CTL_TOP               0x0014U
#define WUJI_DPU_CTL_FLUSH             0x0018U
#define WUJI_DPU_CTL_START             0x001CU
#define WUJI_DPU_CTL_INTF_ACTIVE       0x00F4U  /* sde_hw_ctl_get_intf_v1 */
#define WUJI_DPU_CTL_FETCH_ACTIVE      0x00FCU  /* sde_hw_ctl_get_active_fetch_pipes (bit16=VIG0, bit17=VIG1) */

#define WUJI_DPU_FLUSH_VIG01           ((1U << 0) | (1U << 1))
#define WUJI_DPU_FLUSH_VIG01_CTL       ((1U << 0) | (1U << 1) | (1U << 17))
#define WUJI_DPU_FETCH_VIG01_MASK      ((1U << 16) | (1U << 17))

/* INTF0..INTF3 offsets relative to MDSS (qcom,sde-intf-off) */
#define WUJI_DPU_INTF_BASE             0x0018E000U
#define WUJI_DPU_INTF_STEP             0x00001000U
#define WUJI_DPU_INTF_COUNT            4U
#define WUJI_DPU_INTF1_BASE            (WUJI_DPU_INTF_BASE + WUJI_DPU_INTF_STEP) /* 0x0018F000U */
#define WUJI_DPU_INTF_ENGINE           0x0000U
#define WUJI_DPU_INTF_FRAMES           0x00ACU
#define WUJI_DPU_INTF_LINES            0x00B0U
#define WUJI_DPU_TEAR_EN               0x0284U
#define WUJI_DPU_TEAR_VSYNC            0x0288U
#define WUJI_DPU_TEAR_SYNC_HEIGHT      0x028CU  /* sde_hw_intf_setup_te_config: 0xFFF0 in cmd mode */
#define WUJI_DPU_TEAR_INIT             0x0294U
#define WUJI_DPU_TEAR_RDPTR            0x0298U
#define WUJI_DPU_TEAR_RD_PTR_IRQ_CFG   0x02A4U  /* sde_hw_intf_setup_te_config: RD_PTR line match */
#define WUJI_DPU_TEAR_WR_PTR_IRQ_CFG   0x02A8U  /* sde_hw_intf_setup_te_config: WR_PTR line match */
#define WUJI_DPU_TEAR_AUTOREF          0x02B4U

/* Verified SM8850 (canoe_v2.dts + stock msm_drm.ko) DPU 13.0 Command-Mode VBlank IRQ map.
 * NOTE: Wuji uses an RM693A0 command-mode AMOLED on INTF_1; video-mode MDP_INTR bit 27 never fires. */
#define WUJI_DPU_MDSS_SPI              83U
#define WUJI_DPU_MDSS_INTID            (WUJI_DPU_MDSS_SPI + 32U) /* GICv3 INTID 115, level-high */
#define WUJI_DPU_MDSS_HW_INTR_STATUS   0x000010U /* bit 0=MDP/SDE (incl. INTF_TEAR), bit 4=DSI0, bit 5=DSI1 */
#define WUJI_DPU_MDSS_HW_INTR_MDP      (1U << 0)
#define WUJI_DPU_MDSS_HW_INTR_DSI0     (1U << 4)
#define WUJI_DPU_MDSS_HW_INTR_DSI1     (1U << 5)

#define WUJI_DPU_MDP_INTR2_EN          0x001008U
#define WUJI_DPU_MDP_INTR2_STATUS      0x00100CU
#define WUJI_DPU_MDP_INTR2_CLEAR       0x00102CU
#define WUJI_DPU_MDP_INTR_EN           0x001010U
#define WUJI_DPU_MDP_INTR_STATUS       0x001014U
#define WUJI_DPU_MDP_INTR_CLEAR        0x001018U
#define WUJI_DPU_MDP_HIST_INTR_EN      0x00101CU
#define WUJI_DPU_MDP_HIST_INTR_STATUS  0x001020U
#define WUJI_DPU_MDP_HIST_INTR_CLEAR   0x001024U

#define WUJI_DPU_INTF_INTR_EN_OFF      0x0001C0U /* +0x1C0/+0x1C4/+0x1C8 relative to INTF_i */
#define WUJI_DPU_INTF_INTR_ST_OFF      0x0001C4U
#define WUJI_DPU_INTF_INTR_CLR_OFF     0x0001C8U

#define WUJI_DPU_INTF1_TEAR_INTR_EN    0x0018F800U /* qcom,sde-intf-tear-irq-off[1] */
#define WUJI_DPU_INTF1_TEAR_INTR_ST    0x0018F804U
#define WUJI_DPU_INTF1_TEAR_INTR_CLR   0x0018F808U
#define WUJI_DPU_INTF2_TEAR_INTR_EN    0x00190800U /* qcom,sde-intf-tear-irq-off[2] */
#define WUJI_DPU_INTF2_TEAR_INTR_ST    0x00190804U
#define WUJI_DPU_INTF2_TEAR_INTR_CLR   0x00190808U

/* msm_drm.ko .rodata sde_irq_intf_te_map */
#define WUJI_DPU_TEAR_IRQ_AR_DONE      (1U << 0) /* Autorefresh done (dpu-vsync-irq=2) */
#define WUJI_DPU_TEAR_IRQ_WR_PTR       (1U << 1) /* Write pointer (dpu-vsync-irq=4) */
#define WUJI_DPU_TEAR_IRQ_RD_PTR       (1U << 2) /* Official command-mode VBlank (dpu-vsync-irq=1) */
#define WUJI_DPU_TEAR_IRQ_TE_ASSERT    (1U << 3) /* Panel TE rising edge (dpu-vsync-irq=3) */
#define WUJI_DPU_TEAR_IRQ_TEAR_DETECT  (1U << 4)
#define WUJI_DPU_TEAR_IRQ_TE_DEASSERT  (1U << 6)

/* Separate SM8850 DSI v2.10 controller MMIO (canoe_v2.dts + msm_drm.ko dsi_ctrl_hw_cmn_*) */
#define WUJI_DPU_DSI0_PA               0x09AC0000ULL
#define WUJI_DPU_DSI1_PA               0x09AC3000ULL
#define WUJI_DPU_DSI_SIZE              0x00001000ULL
#define WUJI_DPU_DSI_ERR_INT_MASK0_OFF 0x00010CU
#define WUJI_DPU_DSI_INT_CTRL_OFF      0x000110U
#define WUJI_DPU_DSI_INT_CTRL_W1C_MASK 0x51115501U /* even W1C status bits=1, all odd enable bits=0 */

/* Boot-arg dpu-vsync-irq modes & consecutive spurious storm-guard threshold */
#define WUJI_DPU_VSYNC_MODE_OFF        0U
#define WUJI_DPU_VSYNC_MODE_RD_PTR     1U
#define WUJI_DPU_VSYNC_MODE_AR_DONE    2U
#define WUJI_DPU_VSYNC_MODE_TE_ASSERT  3U
#define WUJI_DPU_VSYNC_MODE_WR_PTR     4U
#define WUJI_DPU_VSYNC_IRQ_STORM_LIMIT 64U

/* Verified Apps SMMU v500 (TB324ZC live probe: SID=0x0800 -> SMR slot 2 = 0x80020800 -> CB2).
 * Matches proven-working wuji_usb_xdci.cpp SM8850 QSMMU-v500 (annibale) context-bank programming:
 *   - Fresh high unused bank (< ncb - 1, leaving UEFI CB2 untouched for 1-write atomic rollback)
 *   - CBA2R = 1 (AArch64), CBAR = Stage-1 + Stage-2 bypass, T0SZ = 28 (64 GiB, L1 start), ASID = 0
 *   - CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0) = 1 (NEVER CB_TLBIALL 0x618!) */
#define WUJI_DPU_SMMU_PA               0x15000000ULL
#define WUJI_DPU_SMMU_SIZE             0x00100000ULL
#define WUJI_DPU_SMMU_SID              0x0800U
#define WUJI_DPU_SMMU_SID_ALT          0x1000U
#define WUJI_DPU_SMMU_FSR_FAULT        (0x000001FEU | (1U << 30) | (1U << 31))
#define WUJI_DPU_SMMU_CBA2R_VA64       1U
#define WUJI_DPU_SMMU_CBAR_S1_BYP      ((1U << 16) | (0xFU << 12) | (3U << 8))
#define WUJI_DPU_SMMU_SCTLR_ON         ((1U << 12) | (1U << 5) | (1U << 2) | (1U << 1) | (1U << 0))
#define WUJI_DPU_SMMU_TCR_64GB         ((1U << 23) | (3U << 12) | (1U << 10) | (1U << 8) | 28U)
#define WUJI_DPU_SMMU_TCR2_40BIT       (2U | (7U << 15))
#define WUJI_DPU_SMMU_MAIR0            (0x44U | (0xFFU << 8) | (0x04U << 16) | (0xF4U << 24))
#define WUJI_DPU_SMMU_ASID             0U
#define WUJI_DPU_SMMU_CB_TLBIASID      0x0610U
#define WUJI_DPU_SMMU_CB_TLBSYNC       0x07F0U
#define WUJI_DPU_SMMU_CB_TLBSTATUS     0x07F4U

/* Direct scanout IOVA window: 4 x 32 MiB slots at 0x80000000..0x87FFFFFF.
 * Page table layout (66 contiguous 4 KiB pages):
 *   Page 0     : L1 table (L1[2] -> Page 1 L2_slots, L1[3] -> 1 GiB identity block 0xC0000000..0xFFFFFFFF)
 *   Page 1     : L2_slots table (L2[0..63] -> Pages 2..65)
 *   Pages 2..65: 64 L3 tables (4 slots x 16 L3 tables/slot = 4 x 32 MiB at 4 KiB granularity) */
#define WUJI_DPU_SLOT_BASE             0x80000000U
#define WUJI_DPU_SLOT_BYTES            (32U << 20)
#define WUJI_DPU_SLOTS                 4U
#define WUJI_DPU_SLOT_PAGES            (WUJI_DPU_SLOT_BYTES / 0x1000U)
#define WUJI_DPU_SLOT_L3_PER_SLOT      (WUJI_DPU_SLOT_BYTES >> 21)
#define WUJI_DPU_PT_L3_FIRST_PAGE      2U
#define WUJI_DPU_PT_TOTAL_PAGES        (WUJI_DPU_PT_L3_FIRST_PAGE + WUJI_DPU_SLOTS * WUJI_DPU_SLOT_L3_PER_SLOT)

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

enum wuji_dpu_vsync_isr_action {
	WUJI_DPU_VSYNC_ACT_NONE     = 0,
	WUJI_DPU_VSYNC_ACT_VBLANK   = 1,
	WUJI_DPU_VSYNC_ACT_SPURIOUS = 2,
	WUJI_DPU_VSYNC_ACT_STORM    = 3,
};

struct wuji_dpu_vsync_stats {
	uint32_t mode;
	uint32_t target_mask;
	uint32_t storm_limit;
	uint32_t spurious_streak;
	uint32_t spurious_total;
	uint32_t storm_tripped;
	uint32_t dt_samples;
	uint32_t dt_last_us;
	uint32_t dt_min_us;
	uint32_t dt_max_us;
	uint64_t count;
	uint64_t last_abs;
	uint64_t last_cont;
	uint32_t last_frame;
	uint32_t last_rdptr;
	uint32_t last_raw_st;
};

struct wuji_dpu_vsync_snap {
	uint64_t abs_time;
	uint64_t cont_time;
	uint64_t count;
	uint32_t frame;
	uint32_t rdptr;
	uint32_t dt_last_us;
	uint32_t dt_min_us;
	uint32_t dt_max_us;
	uint32_t spurious;
	uint32_t storm_tripped;
	uint32_t mode;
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

uint32_t wuji_dpu_vsync_mode_mask(uint32_t mode);
uint32_t wuji_dpu_vsync_rdptr_cfg_sanitize(uint32_t cur_cfg, uint32_t panel_height);
uint32_t wuji_dpu_vsync_rdptr_cfg_sanitize_v2(uint32_t cur_cfg,
                                              uint32_t tear_init,
                                              uint32_t sync_height,
                                              uint32_t panel_height);
uint32_t wuji_dpu_ticks_to_us(uint64_t dt_ticks, uint64_t ticks_per_sec);
void     wuji_dpu_vsync_stats_init(struct wuji_dpu_vsync_stats *s, uint32_t mode, uint32_t storm_limit);
void     wuji_dpu_vsync_stats_on_wake(struct wuji_dpu_vsync_stats *s);
enum wuji_dpu_vsync_isr_action wuji_dpu_vsync_stats_step(struct wuji_dpu_vsync_stats *s,
                                                         uint32_t tear_st,
                                                         uint64_t abs_now,
                                                         uint64_t cont_now,
                                                         uint64_t ticks_per_sec,
                                                         uint32_t frame,
                                                         uint32_t rdptr);
void     wuji_dpu_vsync_stats_to_snap(const struct wuji_dpu_vsync_stats *s,
                                      struct wuji_dpu_vsync_snap *out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_DPU_DIRECT_PROTO_H */

