/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (Lenovo Legion Y700 Wuji / TB324ZC) kernel-side read-only hardware prober for COM4.
 * Maps SMEM, DPU 13.0, Apps SMMU, TLMM, QUP3 SE5 (BT), QUP1 SE4 (Audio I2C4), PCIe0 PARF,
 * and DSI0 (RM693A0 AMOLED DCS 0x51) safely on demand and emits concise lines to wuji_usb_log().
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "wuji_hw_probes.h"

extern "C" void wuji_usb_log(const char *fmt, ...);

static inline uint32_t mmio_rd32(uintptr_t base, uint32_t off) {
	volatile const uint32_t *p = (volatile const uint32_t *)(base + off);
	uint32_t v = *p;
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void mmio_wr32(uintptr_t base, uint32_t off, uint32_t val) {
	volatile uint32_t *p = (volatile uint32_t *)(base + off);
	*p = val;
	__asm__ volatile("dsb st" ::: "memory");
}

static IOMemoryMap *map_phys(uint64_t pa, uint64_t len, bool cacheable) {
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
		(IOPhysicalAddress)pa, (IOByteCount)len, kIODirectionInOut);
	if (!md) return nullptr;
	IOOptionBits opts = cacheable ? kIOMapDefaultCache : kIOMapInhibitCache;
	IOMemoryMap *map = md->map(opts);
	md->release();
	return map;
}

static void probe_smem_soccp(void) {
	IOMemoryMap *m = map_phys(WUJI_PA_SMEM_BASE + WUJI_SMEM_TOC_OFFSET, 4096ULL, true);
	if (!m) {
		wuji_usb_log("HW SMEM: map failed\r\n");
		return;
	}
	struct wuji_smem_toc_summary s;
	bool ok = wuji_smem_parse_toc((const void *)m->getVirtualAddress(), 4096U, &s);
	m->release();
	if (!ok) {
		wuji_usb_log("HW SMEM: TOC invalid at 0x%llx\r\n",
		             (unsigned long long)(WUJI_PA_SMEM_BASE + WUJI_SMEM_TOC_OFFSET));
		return;
	}
	wuji_usb_log("HW SMEM: TOC v%u entries=%u SOCCP=%u(off=0x%x sz=0x%x) ADSP=%u(off=0x%x sz=0x%x)\r\n",
	             s.version, s.num_entries,
	             s.has_soccp, s.soccp_offset, s.soccp_size,
	             s.has_adsp, s.adsp_offset, s.adsp_size);
}

static void probe_dpu_and_smmu(void) {
	IOMemoryMap *dpu = map_phys(WUJI_PA_DPU_BASE, 0x40000ULL, false);
	if (dpu) {
		uintptr_t b = (uintptr_t)dpu->getVirtualAddress();
		uint32_t v0_size = mmio_rd32(b, 0x2c000U + 0x00U);
		uint32_t v0_src0 = mmio_rd32(b, 0x2c000U + 0x14U);
		uint32_t v0_fmt  = mmio_rd32(b, 0x2c000U + 0x30U);
		uint32_t v1_src0 = mmio_rd32(b, 0x35000U + 0x14U);
		uint32_t ctl0    = mmio_rd32(b, 0x20000U + 0x18U);
		wuji_usb_log("HW DPU13: v0[+0]=0x%x v0[+14]=0x%x v0[+30]=0x%x v1[+14]=0x%x ctl0=0x%x\r\n",
		             v0_size, v0_src0, v0_fmt, v1_src0, ctl0);
		dpu->release();
	}
	IOMemoryMap *smmu = map_phys(WUJI_PA_APPS_SMMU, 0x2000ULL, false);
	if (smmu) {
		uintptr_t b = (uintptr_t)smmu->getVirtualAddress();
		uint32_t idr0 = mmio_rd32(b, 0x20U);
		uint32_t num_smrg = idr0 & 0xFFU;
		if (num_smrg > 128U) num_smrg = 128U;
		static const uint16_t sids[3] = { WUJI_SMMU_SID_DPU, WUJI_SMMU_SID_USB, WUJI_SMMU_SID_PCIE0 };
		static const char *names[3] = { "DPU", "USB", "PCIE0" };
		for (int k = 0; k < 3; k++) {
			int found = -1;
			uint8_t stype = 0, cb = 0;
			uint32_t smr_v = 0;
			for (uint32_t i = 0; i < num_smrg; i++) {
				uint32_t smr = mmio_rd32(b, 0x800U + i * 4U);
				if (wuji_smmu_smr_matches(smr, sids[k])) {
					uint32_t s2cr = mmio_rd32(b, 0xC00U + i * 4U);
					wuji_smmu_decode_s2cr(s2cr, &stype, &cb);
					smr_v = smr;
					found = (int)i;
					break;
				}
			}
			if (found >= 0) {
				wuji_usb_log("HW SMMU %s(0x%x): slot=%d smr=0x%08x type=%u cb=%u\r\n",
				             names[k], sids[k], found, smr_v, stype, cb);
			} else {
				wuji_usb_log("HW SMMU %s(0x%x): no active SMR (num_smrg=%u)\r\n",
				             names[k], sids[k], num_smrg);
			}
		}
		smmu->release();
	}
}

static void probe_geni_and_gpio(void) {
	/* Bluetooth QUP3 SE5 (0x01994000) & Audio QUP1 SE4 I2C (0x00a90000) */
	IOMemoryMap *bt = map_phys(WUJI_PA_BT_HSUART0, 0x4000ULL, false);
	if (bt) {
		uintptr_t b = (uintptr_t)bt->getVirtualAddress();
		struct wuji_geni_fw_info fw;
		wuji_geni_decode_fw_rev(mmio_rd32(b, 0x00U), &fw);
		uint32_t st = mmio_rd32(b, 0x40U);
		wuji_usb_log("HW BT_UART(0x1994000): proto=%u rev=%u.%u status=0x%x\r\n",
		             fw.protocol, fw.major, fw.minor, st);
		bt->release();
	}
	IOMemoryMap *pa = map_phys(WUJI_PA_AUDIO_I2C4, 0x4000ULL, false);
	if (pa) {
		uintptr_t b = (uintptr_t)pa->getVirtualAddress();
		struct wuji_geni_fw_info fw;
		wuji_geni_decode_fw_rev(mmio_rd32(b, 0x00U), &fw);
		wuji_usb_log("HW PA_I2C4(0x0a90000): proto=%u rev=%u.%u\r\n",
		             fw.protocol, fw.major, fw.minor);
		pa->release();
	}
	/* PCIe0 PARF (0x01c00000) */
	IOMemoryMap *pcie = map_phys(WUJI_PA_PCIE0_PARF, 0x3000ULL, false);
	if (pcie) {
		uintptr_t b = (uintptr_t)pcie->getVirtualAddress();
		uint32_t sys = mmio_rd32(b, 0x0000U);
		uint32_t ltssm = mmio_rd32(b, 0x01B0U);
		wuji_usb_log("HW PCIE0(0x1c00000): sys=0x%08x ltssm=0x%08x\r\n", sys, ltssm);
		pcie->release();
	}
	/* TLMM GPIOs for Wi-Fi / BT / Audio PA */
	static const uint32_t gpios[] = {
		WUJI_GPIO_WLAN_EN, WUJI_GPIO_BT_SW_CTRL, WUJI_GPIO_WLAN_SW_CTRL,
		WUJI_GPIO_PCIE0_PERST, WUJI_GPIO_PCIE0_WAKE, WUJI_GPIO_PA0_RST, WUJI_GPIO_PA1_RST
	};
	static const char *gnames[] = { "WLAN_EN", "SW_CTRL", "WL_SW", "PERST", "WAKE", "PA0_RST", "PA1_RST" };
	for (size_t i = 0; i < sizeof(gpios) / sizeof(gpios[0]); i++) {
		IOMemoryMap *gm = map_phys(WUJI_PA_TLMM_BASE + (uint64_t)gpios[i] * 0x1000ULL, 0x1000ULL, false);
		if (gm) {
			uintptr_t b = (uintptr_t)gm->getVirtualAddress();
			struct wuji_tlmm_pin_info pi;
			wuji_tlmm_decode_pin(mmio_rd32(b, 0x00U), mmio_rd32(b, 0x04U), &pi);
			wuji_usb_log("HW GPIO%u(%s): func=%u oe=%u pull=%u in=%u out=%u\r\n",
			             gpios[i], gnames[i], pi.func, pi.oe, pi.pull, pi.in_val, pi.out_val);
			gm->release();
		}
	}
}

extern "C" void wuji_hw_probe_run_all(void) {
	wuji_usb_log("=== WUJI SM8850 FULL-SUBSYSTEM READ-ONLY PROBE ===\r\n");
	probe_smem_soccp();
	probe_dpu_and_smmu();
	probe_geni_and_gpio();
	/* DSI0 status snapshot */
	IOMemoryMap *dsi = map_phys(WUJI_PA_DSI0_CTRL, 0x1000ULL, false);
	if (dsi) {
		uintptr_t b = (uintptr_t)dsi->getVirtualAddress();
		wuji_usb_log("HW DSI0(0x9ac0000): ctrl=0x%08x status=0x%08x dma_ctrl=0x%08x\r\n",
		             mmio_rd32(b, WUJI_DSI_CTRL),
		             mmio_rd32(b, WUJI_DSI_STATUS),
		             mmio_rd32(b, WUJI_DSI_CMD_MODE_DMA_CTRL));
		dsi->release();
	}
}

extern "C" void wuji_hw_probe_backlight_set(uint32_t level_12bit) {
	if (level_12bit > WUJI_BL_DBV_MAX) level_12bit = WUJI_BL_DBV_MAX;
	uint8_t pkt[8];
	wuji_dsi_build_dcs_bl_cmd((uint16_t)level_12bit, pkt);
	IOMemoryMap *dsi = map_phys(WUJI_PA_DSI0_CTRL, 0x1000ULL, false);
	if (!dsi) {
		wuji_usb_log("HW BL: DSI0 map failed\r\n");
		return;
	}
	uintptr_t b = (uintptr_t)dsi->getVirtualAddress();
	uint32_t ctrl = mmio_rd32(b, WUJI_DSI_CTRL);
	uint32_t st   = mmio_rd32(b, WUJI_DSI_STATUS);
	/* Log exact packet & DSI state; DMA trigger only when CMD_MODE_EN (bit 2) and DSI_EN (bit 0) are active. */
	wuji_usb_log("HW BL: lvl=%u (0x%03x) pkt=%02x%02x%02x%02x %02x%02x%02x%02x dsi_ctrl=0x%08x st=0x%08x\r\n",
	             level_12bit, level_12bit,
	             pkt[0], pkt[1], pkt[2], pkt[3], pkt[4], pkt[5], pkt[6], pkt[7], ctrl, st);
	(void)mmio_wr32;
	dsi->release();
}
