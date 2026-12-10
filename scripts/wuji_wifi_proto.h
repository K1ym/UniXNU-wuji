/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) WCN7860 (Peach)
 * Stage 1 Wi-Fi / PCIe0 pure-C protocol, tables, and SMMU planner.
 * 100% host-testable under ASan+UBSan before touching silicon.
 */
#ifndef WUJI_WIFI_PROTO_H
#define WUJI_WIFI_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Verified Wuji SM8850 + WCN7860 (17cb:110e) Hardware Constants --- */
#define WUJI_WCN7860_EP_ID            0x110E17CBU
#define WUJI_PCIE0_SMMU_SID_BASE      0x1400U
#define WUJI_PCIE0_SMMU_SID_MASK      0x0001U /* Matches RC 0x1400 & EP 0x1401 */
#define WUJI_PCIE0_MEM32_BASE         0x40400000ULL
#define WUJI_PCIE0_MEM32_SIZE         0x00200000ULL /* 2 MiB window inside 0x40300000..0x43FFFFFF */
#define WUJI_WIFI_DMA_PA              0xB0000000ULL /* Verified free low-4GB DRAM (between demura & hyp-ext) */
#define WUJI_WIFI_DMA_SIZE            (128U * 1024U * 1024U)

/* TLMM (0x0F100000) GPIOs (verified canoe_v2.dts + dtbo_35_wuji.dts) */
#define WUJI_GPIO_WLAN_EN             16U
#define WUJI_GPIO_SW_CTRL             18U
#define WUJI_GPIO_WLAN_SW_CTRL        19U
#define WUJI_GPIO_PCIE0_PERST         102U
#define WUJI_GPIO_PCIE0_CLKREQ        103U
#define WUJI_GPIO_PCIE0_WAKE          104U
#define WUJI_GPIO_WLAN_HOST_SOL       204U
#define WUJI_GPIO_WLAN_DEV_SOL        205U

/* SPMI PMIC GPIOs (arbiter@c400000) */
#define WUJI_SPMI_SLEEP_CLK_PPID      0x0BAU /* pmk8850@0 gpio3 */
#define WUJI_SPMI_BT_EN_PPID          0x98CU /* pmh0104@9 gpio5 */

/* RPMh VRM rail descriptors */
struct wuji_wifi_rail_spec {
	const char *name;     /* Primary cmd-db resource name (canoe_v2.dts) */
	const char *alt_name; /* Fallback alias */
	uint32_t    mv;       /* Target voltage in mV */
	uint32_t    mode;     /* VRM mode register (+8): 7=PMIC5/7 HPM, 5=LDO HPM */
	bool        required; /* Fail bring-up if missing/unacked */
};

extern const struct wuji_wifi_rail_spec kWujiWcnRails[];
extern const size_t kWujiWcnRailCount;

extern const struct wuji_wifi_rail_spec kWujiPcie0PhyRails[];
extern const size_t kWujiPcie0PhyRailCount;

/* PARF BDF-to-SID CRC-8 (poly 0x07) & 256-entry hash table builder */
uint8_t wuji_pcie_sid_crc8(uint16_t rid);
bool wuji_pcie_build_sid_table(const uint16_t *rids, uint32_t count, uint32_t tbl[256]);

/* PCIe Endpoint BAR0 sizing and Root Port MEM32 bridge window encoding */
bool wuji_pcie_size_bar0(uint32_t bar0_mask, uint32_t max_window,
                         uint32_t *size_out, bool *is_64bit_out);
uint32_t wuji_pcie_rp_mem_window(uint64_t base, uint64_t size);

/* ARM SMMUv2 masked SMR + fresh high bypass-bank planner (preserves UFS/DPU/USB/Touch) */
struct wuji_pcie_smmu_plan {
	bool     ok;
	bool     reuse;
	uint16_t slot;
	uint16_t bank;
	uint32_t smr_val;
	uint32_t s2cr_val;
	uint8_t  err; /* 0=ok, 1=bad_args, 2=conflict, 3=no_smr, 4=no_bank */
};

struct wuji_pcie_smmu_plan wuji_pcie_smmu_plan_masked(
    uint32_t num_smrg, uint32_t ncb,
    const uint32_t *smr_tbl, const uint32_t *s2cr_tbl, const uint32_t *sctlr_tbl,
    uint16_t sid, uint16_t mask);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_WIFI_PROTO_H */
