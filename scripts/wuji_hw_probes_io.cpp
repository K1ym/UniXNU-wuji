/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (Lenovo Legion Y700 Wuji / TB324ZC) kernel-side hardware prober, live DSI0 internal-FIFO
 * backlight transmitter (RM693A0 AMOLED DCS 0x51), and delayed late-init launcher for WujiBacklight
 * and WujiBattery.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include "wuji_hw_probes.h"

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void wuji_usb_log(const char *fmt, ...);
extern "C" bool wuji_spmi_find_periph(uint8_t sid, uint8_t pid, int32_t *apid_out, uint8_t *owner_out);
extern "C" void wuji_backlight_static_init(void) __asm__("__GLOBAL__sub_I_wuji_backlight.cpp");
extern "C" void wuji_backlight_start(void);
extern "C" size_t wuji_backlight_format_diag(char *buf, size_t cap);
extern "C" void wuji_battery_static_init(void) __asm__("__GLOBAL__sub_I_wuji_battery.cpp");
extern "C" void wuji_battery_start(void);
extern "C" size_t wuji_battery_format_diag(char *buf, size_t cap);
extern "C" void wuji_accel_static_init(void) __asm__("__GLOBAL__sub_I_wuji_accel_service.cpp");
extern "C" void wuji_accel_start(void);
extern "C" size_t wuji_accel_format_status(char *buf, size_t cap);
extern "C" void wuji_haptics_start(void);
extern "C" size_t wuji_haptics_format_status(char *buf, size_t cap);
extern "C" void wuji_adsp_start(void);
extern "C" size_t wuji_adsp_format_status(char *buf, size_t cap);
extern "C" void wuji_sns_imu_start(void);
extern "C" size_t wuji_sns_imu_format_status(char *buf, size_t cap);
extern "C" void wuji_audio_start(void);
extern "C" size_t wuji_audio_format_status(char *buf, size_t cap);

static inline uint32_t mmio_rd32(uintptr_t base, uint32_t off) {
	volatile const uint32_t *p = (volatile const uint32_t *)(base + off);
	uint32_t v = *p;
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void mmio_wr32(uintptr_t base, uint32_t off, uint32_t val) {
	volatile uint32_t *p = (volatile uint32_t *)(base + off);
	*p = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static IOMemoryMap *map_phys(uint64_t pa, uint64_t len, bool cacheable) {
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
		(IOPhysicalAddress)pa, (IOByteCount)len, kIODirectionInOut);
	if (!md) return nullptr;
	IOOptionBits opts = cacheable ? (kIOMapAnywhere | kIOMapDefaultCache) : (kIOMapAnywhere | kIOMapInhibitCache);
	IOMemoryMap *map = md->map(opts);
	md->release();
	return map;
}

/* --- Verified SM8850 DSI0 (0x09ac0000) Internal Hardware FIFO Backlight Writer ---
 * Exact register sequence verified from stock SM8850 msm_drm.ko:
 *   dsi_ctrl_hw_cmn_kickoff_fifo_command / dsi_ctrl_hw_cmn_wait_for_cmd_mode_mdp_idle
 * Uses DSI0's internal 256-byte command FIFO (zero DMA buffers, zero SMMU setup required). */
static volatile uint32_t gDsiBlLock = 0U;
static IOMemoryMap *gDsi0Map = nullptr;
static uintptr_t gDsi0Base = 0U;

static uintptr_t ensure_dsi0_mapped(void) {
	uintptr_t b = __atomic_load_n(&gDsi0Base, __ATOMIC_ACQUIRE);
	if (b && gDsi0Map) return b;
	IOMemoryMap *m = map_phys(WUJI_PA_DSI0_CTRL, 0x1000ULL, false);
	if (!m) return 0U;
	gDsi0Map = m;
	b = (uintptr_t)m->getVirtualAddress();
	__atomic_store_n(&gDsi0Base, b, __ATOMIC_RELEASE);
	return b;
}

extern "C" bool wuji_dsi0_is_cmd_mode_active(uint32_t *ctrl_out, uint32_t *st_out) {
	while (__atomic_exchange_n(&gDsiBlLock, 1U, __ATOMIC_ACQUIRE) != 0U) {
		__asm__ volatile("yield" ::: "memory");
	}
	uintptr_t b = ensure_dsi0_mapped();
	bool active = false;
	uint32_t ctrl = 0U, st = 0U;
	if (b) {
		ctrl = mmio_rd32(b, WUJI_DSI_CTRL);
		st   = mmio_rd32(b, WUJI_DSI_STATUS);
		active = ((ctrl & 0x5U) == 0x5U); /* DSI_EN (bit 0) | CMD_MODE_EN (bit 2) */
	}
	__atomic_store_n(&gDsiBlLock, 0U, __ATOMIC_RELEASE);
	if (ctrl_out) *ctrl_out = ctrl;
	if (st_out)   *st_out   = st;
	return active;
}

extern "C" bool wuji_dsi0_set_backlight_dbv(uint16_t level_12bit, uint32_t *ctrl_out, uint32_t *st_out) {
	if (level_12bit > WUJI_BL_DBV_MAX) level_12bit = WUJI_BL_DBV_MAX;
	uint8_t pkt[8];
	wuji_dsi_build_dcs_bl_cmd(level_12bit, pkt);
	const uint32_t w0 = (uint32_t)pkt[0] | ((uint32_t)pkt[1] << 8) |
	                    ((uint32_t)pkt[2] << 16) | ((uint32_t)pkt[3] << 24);
	const uint32_t w1 = (uint32_t)pkt[4] | ((uint32_t)pkt[5] << 8) |
	                    ((uint32_t)pkt[6] << 16) | ((uint32_t)pkt[7] << 24);

	while (__atomic_exchange_n(&gDsiBlLock, 1U, __ATOMIC_ACQUIRE) != 0U) {
		__asm__ volatile("yield" ::: "memory");
	}
	bool ok = false;
	uint32_t ctrl = 0U, st = 0U;
	uintptr_t b = ensure_dsi0_mapped();
	if (b) {
		ctrl = mmio_rd32(b, WUJI_DSI_CTRL);
		st   = mmio_rd32(b, WUJI_DSI_STATUS);
		if ((ctrl & 0x5U) == 0x5U) {
			/* 1. Wait for CMD_MODE_MDP_BUSY (bit 2) and CMD_MODE_DMA_BUSY (bit 0) idle (<= 12 ms, >1 120Hz frame) */
			bool idle = false;
			for (unsigned i = 0; i < 1200U; i++) {
				st = mmio_rd32(b, WUJI_DSI_STATUS);
				if ((st & 0x5U) == 0U) { idle = true; break; }
				IODelay(10);
			}
			if (idle) {
				/* 2. Clear pending CMD_MODE_DMA_DONE_STAT (bit 0) in DSI_INT_CTRL (+0x110) */
				uint32_t ic = mmio_rd32(b, WUJI_DSI_INT_CTRL);
				mmio_wr32(b, WUJI_DSI_INT_CTRL, (ic & ~0x11000000U) | 0x1U);

				/* 3. Enable & flush DSI0 internal command FIFO (+0x15C) and push 8-byte DCS 0x51 packet (+0x17C) */
				mmio_wr32(b, WUJI_DSI_DMA_FIFO_CTRL, 0x00030006U);
				mmio_wr32(b, WUJI_DSI_DMA_FIFO_DATA, w0);
				mmio_wr32(b, WUJI_DSI_DMA_FIFO_DATA, w1);

				/* 4. Select EMBEDDED_MODE + FROM_FIFO in DSI_COMMAND_MODE_DMA_CTRL (+0x03C) & clear +0x390 bit 1 */
				uint32_t dmac = mmio_rd32(b, WUJI_DSI_CMD_MODE_DMA_CTRL);
				mmio_wr32(b, WUJI_DSI_CMD_MODE_DMA_CTRL, (dmac & 0x2BFFFFFFU) | 0x10000000U);
				uint32_t misc = mmio_rd32(b, WUJI_DSI_CMD_DMA_MISC);
				mmio_wr32(b, WUJI_DSI_CMD_DMA_MISC, misc & ~0x2U);

				/* 5. Commit length = 8 bytes (+0x04C) and trigger DSI_CMD_MODE_DMA_SW_TRIGGER (+0x090) */
				mmio_wr32(b, WUJI_DSI_DMA_CMD_LENGTH, 8U);
				mmio_wr32(b, WUJI_DSI_TRIG_DMA, 1U);

				/* 6. Poll CMD_MODE_DMA_DONE_STAT (bit 0 at +0x110) up to 5 ms, then clear */
				for (unsigned i = 0; i < 500U; i++) {
					uint32_t is = mmio_rd32(b, WUJI_DSI_INT_CTRL);
					if (is & 0x1U) {
						mmio_wr32(b, WUJI_DSI_INT_CTRL, (is & ~0x11000000U) | 0x1U);
						ok = true;
						break;
					}
					IODelay(10);
				}
				st = mmio_rd32(b, WUJI_DSI_STATUS);
			}
		}
	}
	__atomic_store_n(&gDsiBlLock, 0U, __ATOMIC_RELEASE);
	if (ctrl_out) *ctrl_out = ctrl;
	if (st_out)   *st_out   = st;
	return ok;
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

static bool cbcr_is_on(uintptr_t gcc_base, uint32_t cbcr_off, uint32_t *val_out) {
	uint32_t v = mmio_rd32(gcc_base, cbcr_off);
	if (val_out) *val_out = v;
	/* Bit 31 (CLK_OFF) == 0 means the clock branch is active and safe to access. */
	return (v & (1U << 31)) == 0U;
}

static void probe_geni_and_gpio(void) {
	/* Clock-gate ALL peripheral MMIO reads against SM8850 GCC CBCRs so unclocked blocks NEVER fault! */
	IOMemoryMap *gcc = map_phys(WUJI_PA_GCC_BASE, WUJI_GCC_MAP_SIZE, false);
	if (gcc) {
		uintptr_t gb = (uintptr_t)gcc->getVirtualAddress();
		uint32_t c_bt_core = 0, c_bt_se = 0;
		bool bt_on = cbcr_is_on(gb, WUJI_GCC_QUP3_CORE_CBCR, &c_bt_core) &&
		             cbcr_is_on(gb, WUJI_GCC_QUP3_S5_CBCR, &c_bt_se);
		if (bt_on) {
			IOMemoryMap *bt = map_phys(WUJI_PA_BT_HSUART0, 0x4000ULL, false);
			if (bt) {
				uintptr_t b = (uintptr_t)bt->getVirtualAddress();
				struct wuji_geni_fw_info fw;
				wuji_geni_decode_fw_rev(mmio_rd32(b, 0x68U), &fw);
				uint32_t st = mmio_rd32(b, 0x40U);
				wuji_usb_log("HW BT_UART(0x1994000): proto=%u rev=%u.%u status=0x%x\r\n",
				             fw.protocol, fw.major, fw.minor, st);
				bt->release();
			}
		} else {
			wuji_usb_log("HW BT_UART(0x1994000): clk_off (core=0x%08x se5=0x%08x)\r\n", c_bt_core, c_bt_se);
		}

		uint32_t c_pa_core = 0, c_pa_se = 0;
		bool pa_on = cbcr_is_on(gb, WUJI_GCC_QUP1_CORE_CBCR, &c_pa_core) &&
		             cbcr_is_on(gb, WUJI_GCC_QUP1_S4_CBCR, &c_pa_se);
		if (pa_on) {
			IOMemoryMap *pa = map_phys(WUJI_PA_AUDIO_I2C4, 0x4000ULL, false);
			if (pa) {
				uintptr_t b = (uintptr_t)pa->getVirtualAddress();
				struct wuji_geni_fw_info fw;
				wuji_geni_decode_fw_rev(mmio_rd32(b, 0x00U), &fw);
				wuji_usb_log("HW PA_I2C4(0x0a90000): proto=%u rev=%u.%u\r\n",
				             fw.protocol, fw.major, fw.minor);
				pa->release();
			}
		} else {
			wuji_usb_log("HW PA_I2C4(0x0a90000): clk_off (core=0x%08x se4=0x%08x)\r\n", c_pa_core, c_pa_se);
		}

		uint32_t c_pcie_cfg = 0, c_pcie_slv = 0;
		bool pcie_on = cbcr_is_on(gb, WUJI_GCC_PCIE0_CFG_CBCR, &c_pcie_cfg) &&
		               cbcr_is_on(gb, WUJI_GCC_PCIE0_SLV_CBCR, &c_pcie_slv);
		if (pcie_on) {
			IOMemoryMap *pcie = map_phys(WUJI_PA_PCIE0_PARF, 0x3000ULL, false);
			if (pcie) {
				uintptr_t b = (uintptr_t)pcie->getVirtualAddress();
				uint32_t sys = mmio_rd32(b, 0x0000U);
				uint32_t ltssm = mmio_rd32(b, 0x01B0U);
				wuji_usb_log("HW PCIE0(0x1c00000): sys=0x%08x ltssm=0x%08x\r\n", sys, ltssm);
				pcie->release();
			}
		} else {
			wuji_usb_log("HW PCIE0(0x1c00000): clk_off (cfg=0x%08x slv=0x%08x)\r\n", c_pcie_cfg, c_pcie_slv);
		}
		gcc->release();
	}

	/* Safe TLMM GPIOs at verified SM8850 base 0x0F100000 */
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

	/* PMK8850 vadc@9000 SPMI APID & owner diagnostic */
	int32_t vadc_apid = -1;
	uint8_t vadc_own = 0xFFU;
	bool vadc_found = wuji_spmi_find_periph(0U, 0x90U, &vadc_apid, &vadc_own);
	wuji_usb_log("HW SPMI VADC(0:0x90): found=%d apid=%d owner=%u\r\n",
	             vadc_found ? 1 : 0, (int)vadc_apid, (unsigned)vadc_own);
}

extern "C" void wuji_hw_probe_run_all(void) {
	wuji_usb_log("=== WUJI SM8850 FULL-SUBSYSTEM SAFE READ-ONLY PROBE ===\r\n");
	probe_smem_soccp();
	probe_dpu_and_smmu();
	probe_geni_and_gpio();
	uint32_t ctrl = 0, st = 0;
	bool active = wuji_dsi0_is_cmd_mode_active(&ctrl, &st);
	wuji_usb_log("HW DSI0(0x9ac0000): active=%d ctrl=0x%08x status=0x%08x\r\n",
	             active ? 1 : 0, ctrl, st);
	char diag[256];
	if (wuji_backlight_format_diag(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("%s\r\n", diag);
	}
	if (wuji_battery_format_diag(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("%s\r\n", diag);
	}
	if (wuji_haptics_format_status(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("HW HAPTICS: %s\r\n", diag);
	}
	if (wuji_accel_format_status(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("HW %s\r\n", diag);
	}
	if (wuji_adsp_format_status(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("HW %s\r\n", diag);
	}
	if (wuji_sns_imu_format_status(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("HW %s\r\n", diag);
	}
	if (wuji_audio_format_status(diag, sizeof(diag)) > 0U) {
		wuji_usb_log("HW %s\r\n", diag);
	}
}

extern "C" void wuji_hw_probe_backlight_set(uint32_t level_12bit) {
	if (level_12bit > WUJI_BL_DBV_MAX) level_12bit = WUJI_BL_DBV_MAX;
	uint32_t ctrl = 0U, st = 0U;
	bool ok = wuji_dsi0_set_backlight_dbv((uint16_t)level_12bit, &ctrl, &st);
	wuji_usb_log("HW BL: set lvl=%u (0x%03x) fifo_ok=%d ctrl=0x%08x st=0x%08x\r\n",
	             level_12bit, level_12bit, ok ? 1 : 0, ctrl, st);
}

/* --- Serialized Delayed Late-Init Dispatcher for WujiBacklight & WujiBattery ---
 * Running both OSMetaClass::preModLoad/postModLoad registrations sequentially on one
 * delayed thread_call (t=10s) guarantees AppleARMPlatform & IOPMrootDomain are ready
 * and prevents concurrent preModLoad races. */
static thread_call_t gPeriphsCall = nullptr;
static volatile uint32_t gPeriphsSched = 0U;
static volatile uint32_t gWantBacklight = 0U;
static volatile uint32_t gWantBattery = 0U;

static void wuji_periphs_late_cb(thread_call_param_t, thread_call_param_t) {
	if (__atomic_load_n(&gWantBacklight, __ATOMIC_ACQUIRE)) {
		uint32_t en = 1U;
		PE_parse_boot_argn("backlight", &en, sizeof(en));
		if (en != 0U) {
			void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
			if (h) {
				wuji_backlight_static_init();
				if (OSMetaClass::postModLoad(h) == kIOReturnSuccess) {
					wuji_backlight_start();
				}
			}
		}
	}
	if (__atomic_load_n(&gWantBattery, __ATOMIC_ACQUIRE)) {
		uint32_t en = 1U;
		PE_parse_boot_argn("battery", &en, sizeof(en));
		if (en != 0U) {
			void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
			if (h) {
				wuji_battery_static_init();
				if (OSMetaClass::postModLoad(h) == kIOReturnSuccess) {
					wuji_battery_start();
				}
			}
		}
	}
	/* WujiAccelService: native 24A446 IOHIDEventService (0xFF00/0x0003) for immediate rotation.
	 * Gated by boot-arg wuji-rot=1 (default enabled=1; wuji-rot=0 stays 100% inert). */
	{
		uint32_t rot_en = 1U;
		PE_parse_boot_argn("wuji-rot", &rot_en, sizeof(rot_en));
		if (rot_en != 0U) {
			void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
			if (h) {
				wuji_accel_static_init();
				if (OSMetaClass::postModLoad(h) == kIOReturnSuccess) {
					wuji_accel_start();
				}
			}
		}
	}
	/* Dual AW8693x Haptics (strictly inert when wuji-haptics=0/unset; 1=probe/ro; 2=active). */
	wuji_haptics_start();
	/* Register GLINK clients (IPCRTR, fastrpcglink-apps-dsp, adsp_apps) BEFORE booting ADSP PAS
	 * so zero remote OPEN messages are dropped during initial GLINK handshake.
	 * Each subsystem is strictly inert when its boot-arg is 0/unset. */
	wuji_sns_imu_start();
	wuji_audio_start();
	wuji_adsp_start();
}

static void schedule_periphs_once(void) {
	if (__atomic_exchange_n(&gPeriphsSched, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	gPeriphsCall = thread_call_allocate(wuji_periphs_late_cb, nullptr);
	if (gPeriphsCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(10000U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gPeriphsCall, dl);
	}
}

extern "C" void wuji_backlight_schedule_start(void) {
	__atomic_store_n(&gWantBacklight, 1U, __ATOMIC_RELEASE);
	schedule_periphs_once();
}

extern "C" void wuji_battery_schedule_start(void) {
	__atomic_store_n(&gWantBattery, 1U, __ATOMIC_RELEASE);
	schedule_periphs_once();
}
