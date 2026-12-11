/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (Lenovo Legion Y700 Wuji / TB324ZC) freestanding hardware probe & protocol helpers.
 * Pure C99: shared identically between XNU COM4 runtime probes and ASan+UBSan host unit tests.
 *
 * Verified physical bases from stock canoe_v2.dts + dtbo_a.img[35] (ZUXOS 2.0.10.262):
 *   MDSS DPU 13.0   : 0x09800000 (VIG0 +0x2c000, VIG1 +0x35000, CTL0 +0x20000, CTL1 +0x21000)
 *   DSI0 Controller : 0x09ac0000 (qcom,dsi-ctrl-hw-v2.10; RM693A0 AMOLED DCS 0x51 inverted 12-bit)
 *   Apps SMMU v500  : 0x15000000 (DPU SID=0x800, USB SID=0x40, PCIe0 SID=0x1400)
 *   TLMM pinctrl    : 0x0f000000 (stride 0x1000; WLAN_EN=16, SW_CTRL=18, PERST=102, WAKE=104, PA_RST=69/114)
 *   SMEM region     : 0x81d00000 (size 0x200000, TOC at +0x1ff000; SOCCP pid=19, ADSP pid=2/3)
 *   QUP3 SE5 HSUART : 0x01994000 (Peach/Bramble BT UART, SPI 587)
 *   QUP1 SE4 I2C    : 0x00a90000 (Awinic aw882xx Smart PA @0x34/@0x37)
 *   PCIe0 PARF      : 0x01c00000 (FastConnect 7900 / Peach WLAN 0x110e)
 */
#ifndef WUJI_HW_PROBES_H
#define WUJI_HW_PROBES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Verified SM8850 Physical Bases --- */
#define WUJI_PA_DPU_BASE        0x09800000ULL
#define WUJI_PA_DSI0_CTRL       0x09AC0000ULL
#define WUJI_PA_TLMM_BASE       0x0F100000ULL /* Live-verified SM8850 TLMM; NEVER 0x0F000000! */
#define WUJI_PA_GCC_BASE        0x00100000ULL
#define WUJI_GCC_MAP_SIZE       0x000B0000ULL
#define WUJI_GCC_QUP1_S4_CBCR   0x000183CCU   /* Audio PA I2C4 (gcc-canoe.ko verified) */
#define WUJI_GCC_QUP1_CORE_CBCR 0x00023148U
#define WUJI_GCC_QUP3_S5_CBCR   0x000A8630U   /* BT HSUART0 (gcc-canoe.ko verified) */
#define WUJI_GCC_QUP3_CORE_CBCR 0x000233F8U
#define WUJI_GCC_PCIE0_CFG_CBCR 0x0006B040U   /* PCIe0 PARF (gcc-canoe.ko verified) */
#define WUJI_GCC_PCIE0_SLV_CBCR 0x0006B020U
#define WUJI_PA_APPS_SMMU       0x15000000ULL
#define WUJI_PA_SMEM_BASE       0x81D00000ULL
#define WUJI_SMEM_SIZE          0x00200000U
#define WUJI_SMEM_TOC_OFFSET    (WUJI_SMEM_SIZE - 4096U)
#define WUJI_PA_BT_HSUART0      0x01994000ULL
#define WUJI_PA_AUDIO_I2C4      0x00A90000ULL
#define WUJI_PA_PCIE0_PARF      0x01C00000ULL

/* --- Verified SM8850 SMMU Stream IDs --- */
#define WUJI_SMMU_SID_USB       0x0040U
#define WUJI_SMMU_SID_DPU       0x0800U
#define WUJI_SMMU_SID_DPU_V2    0x1000U /* Live-verified SM8850 TB324ZC DPU SID (SMR slot 2, CB2) */
#define WUJI_SMMU_SID_PCIE0     0x1400U

/* --- Verified SM8850 TLMM GPIOs (dtbo_a.img[35]) --- */
#define WUJI_GPIO_WLAN_EN       16U
#define WUJI_GPIO_BT_SW_CTRL    18U
#define WUJI_GPIO_WLAN_SW_CTRL  19U
#define WUJI_GPIO_PA1_RST       69U   /* aw882xx@37 */
#define WUJI_GPIO_PANEL_TE      86U
#define WUJI_GPIO_PCIE0_PERST   102U
#define WUJI_GPIO_PCIE0_WAKE    104U
#define WUJI_GPIO_PA0_RST       114U  /* aw882xx@34 */

/* --- RM693A0 Tianma AMOLED Backlight (MIPI DSI DCS 0x51, inverted 12-bit DBV) --- */
#define WUJI_BL_DBV_MAX         0x0FFFU /* 4095 */
#define WUJI_BL_DBV_DEFAULT     0x0393U /* 915 */
#define WUJI_BL_NITS_MIN        2U
#define WUJI_BL_NITS_MID        140U
#define WUJI_BL_NITS_MAX        500U

/* Qualcomm DSI v2.10 register offsets (relative to WUJI_PA_DSI0_CTRL) */
#define WUJI_DSI_CTRL                0x0004U
#define WUJI_DSI_STATUS              0x0008U
#define WUJI_DSI_CMD_MODE_DMA_CTRL   0x003CU
#define WUJI_DSI_DMA_CMD_OFFSET      0x0048U
#define WUJI_DSI_DMA_CMD_LENGTH      0x004CU
#define WUJI_DSI_TRIG_DMA            0x0090U /* DSI_CMD_MODE_DMA_SW_TRIGGER (msm_drm.ko verified!) */
#define WUJI_DSI_INT_CTRL            0x0110U
#define WUJI_DSI_DMA_FIFO_CTRL       0x015CU /* DSI_TPG_DMA_FIFO_CTRL */
#define WUJI_DSI_DMA_FIFO_DATA       0x017CU /* DSI_TPG_DMA_FIFO_CMD_DATA */
#define WUJI_DSI_CMD_DMA_MISC        0x0390U

uint16_t wuji_bl_nits_to_dbv(int32_t fixed_nits_16_16, uint32_t max_nits);
uint16_t wuji_bl_millinits_to_dbv(int32_t milli_nits, uint32_t max_nits);
uint16_t wuji_bl_slider_to_dbv(int32_t fixed_frac_16_16, uint32_t max_nits);
size_t   wuji_dsi_build_dcs_bl_cmd(uint16_t level_12bit, uint8_t out_pkt[8]);

/* --- Qualcomm SMEM TOC (v11/v12) Parser --- */
#define WUJI_SMEM_TOC_MAGIC     0x434F5424U /* "$TOC" LE */
#define WUJI_SMEM_HOST_APPS     0U
#define WUJI_SMEM_HOST_ADSP     2U
#define WUJI_SMEM_HOST_SOCCP    19U         /* 0x13: PMIC_RTR_SOCCP_APPS on SM8850 */

struct wuji_smem_toc_summary {
	uint8_t  valid;
	uint32_t version;
	uint32_t num_entries;
	uint8_t  has_soccp;
	uint32_t soccp_offset;
	uint32_t soccp_size;
	uint8_t  has_adsp;
	uint32_t adsp_offset;
	uint32_t adsp_size;
};

bool wuji_smem_parse_toc(const void *toc_page, size_t len, struct wuji_smem_toc_summary *out);

/* --- ARM SMMUv2 / QSMMU-v500 SMR & S2CR Decoders --- */
enum wuji_smmu_s2cr_type {
	WUJI_SMMU_S2CR_TRANS  = 0,
	WUJI_SMMU_S2CR_BYPASS = 1,
	WUJI_SMMU_S2CR_FAULT  = 2,
};

bool wuji_smmu_smr_matches(uint32_t smr, uint16_t target_sid);
void wuji_smmu_decode_s2cr(uint32_t s2cr, uint8_t *out_type, uint8_t *out_cbndx);

/* --- Qualcomm GENI SE Firmware Revision Decoder --- */
#define WUJI_GENI_PROTO_NONE    0U
#define WUJI_GENI_PROTO_SPI     1U
#define WUJI_GENI_PROTO_UART    2U
#define WUJI_GENI_PROTO_I2C     3U

struct wuji_geni_fw_info {
	uint8_t protocol;
	uint8_t major;
	uint8_t minor;
};

void wuji_geni_decode_fw_rev(uint32_t fw_rev_reg, struct wuji_geni_fw_info *out);

/* --- Qualcomm TLMM GPIO Pin Decoder --- */
struct wuji_tlmm_pin_info {
	uint8_t pull;     /* 0=none, 1=down, 2=keeper, 3=up */
	uint8_t func;     /* 4-bit mux function */
	uint8_t drv_ma;   /* 2..16 mA */
	uint8_t oe;       /* 1=output enabled */
	uint8_t in_val;   /* sampled input bit */
	uint8_t out_val;  /* output latch bit */
};

void wuji_tlmm_decode_pin(uint32_t cfg_reg, uint32_t io_reg, struct wuji_tlmm_pin_info *out);

/* --- PMK8850 SPMI ADC5-Gen4 VPH_PWR / Battery Voltage Helper --- */
#define WUJI_VADC_CH_PMH0101_VPH_PWR  0x018EU
uint32_t wuji_vadc_code_to_mv(uint16_t raw_code, uint32_t prescale_num, uint32_t prescale_den);
uint32_t wuji_adc5_gen4_code_to_vph_mv(uint16_t raw_code);
uint8_t  wuji_vbat_mv_to_percent(uint32_t mv);
bool     wuji_bl_should_wake_on_frame(uint32_t last_dbv, uint32_t sleeping,
                                      uint64_t zero_ms, uint64_t now_ms, uint64_t debounce_ms);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_HW_PROBES_H */
