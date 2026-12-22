#include <stdarg.h>
// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850 / TB324ZC) DWC3 High-Speed USB CDC-ACM Kernel Serial Console (r40-usb).
// Hardware addresses & bitfields verified against stock TB324ZC gcc-canoe.ko, dwc3-msm.ko,
// canoe_v2.dts, and xbl_config IORT (DWC3=0x0A600000, QSCRATCH=0x0A6F8800, SMMU SID=0x40).
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/kpi_socket.h>
#include "wuji_usb_cdc_proto.h"
#include "wuji_gpu_board.h"

/* XNU kernel console ring buffer (bsd/sys/msgbuf.h) */
struct wuji_xnu_msgbuf {
	int   msg_magic;
	int   msg_size;
	int   msg_bufx;
	int   msg_bufr;
	char *msg_bufc;
};
extern "C" struct wuji_xnu_msgbuf *msgbufp;
extern "C" unsigned int processor_avail_count;
extern "C" void wuji_input_get_stats(uint32_t *tch_frames, uint32_t *tch_active, uint32_t *btn_events);
extern "C" void wuji_input_dump_summary(void);
extern "C" void wuji_input_set_thresholds(int16_t press_peak, int16_t release_peak, int16_t *eff_press_out, int16_t *eff_rel_out);
extern "C" void wuji_input_set_axes(bool swap_xy, bool inv_x, bool inv_y);
extern "C" void wuji_input_trigger_recal(void);
extern "C" size_t wuji_input_format_matrix_diag(char *buf, size_t cap);
extern "C" bool wuji_spmi_write_reboot_bootloader(uint8_t *old_out, uint8_t *new_out, uint8_t *rb_out, int32_t *apid_out, uint8_t *own_out);
extern "C" bool wuji_spmi_write_reboot_reason(uint8_t reason, uint8_t *old_out, uint8_t *new_out, uint8_t *rb_out, int32_t *apid_out, uint8_t *own_out);
extern "C" void wuji_hw_probe_run_all(void);
extern "C" void wuji_hw_probe_backlight_set(uint32_t level_12bit);
extern "C" size_t wuji_backlight_format_diag(char *buf, size_t cap);
extern "C" void wuji_te_set_phase_us(uint32_t phase_us);
extern "C" void wuji_te_present_stats(uint32_t *imm_out, uint32_t *def_out, uint32_t *phase_out);
extern "C" void wuji_te_get_diag(uint32_t *hz_out, uint32_t *period_us_out, uint32_t *relocks_out);
extern "C" size_t wuji_cpufreq_format_diag(char *buf, size_t cap);
extern "C" void wuji_cpufreq_set_mode(uint32_t mode);
struct wuji_psci_cpu_stat {
	uint64_t wfi_cnt;
	uint64_t c4_cnt;
	uint64_t c4_ticks;
	uint64_t cl5_cnt;
	uint64_t cl5_ticks;
	uint64_t ss3_cnt;
	uint64_t ss3_ticks;
	uint32_t denied_cnt;
	uint32_t err_cnt;
	uint32_t last_err_state;
	int32_t  last_err_rc;
	uint32_t ufs_veto_cnt;
	uint32_t drv2_veto_cnt;
};
extern "C" uint32_t wuji_psci_idle_mode __attribute__((weak_import));
extern "C" uint32_t wuji_psci_idle_ready __attribute__((weak_import));
extern "C" int32_t  wuji_psci_osi_ok __attribute__((weak_import));
extern "C" int32_t  wuji_psci_osi_rc __attribute__((weak_import));
extern "C" struct wuji_psci_cpu_stat wuji_psci_stats[8] __attribute__((weak_import));
extern "C" size_t wuji_disp_format_diag(char *buf, size_t cap);
extern "C" size_t wuji_boot_log_copy(char *dst, size_t cap);
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
extern "C" int32_t wuji_hid_set_edge_bottom_px(int32_t px);
extern "C" void wuji_hid_get_edge_stats(uint32_t *calls, uint32_t *marked);
extern "C" uint32_t wuji_hid_get_last_edge_px(void);
extern "C" void wuji_wifi_init(void);
extern "C" int wuji_wifi_stage1_probe(void);
extern "C" int wuji_wifi_stage2_bringup(unsigned mode);
extern "C" int wuji_wifi_stage2_scan(void);
extern "C" size_t wuji_wifi_stage2_format_scan(char *buf, size_t len);
extern "C" void wuji_wifi_stage1_quiesce(const char *reason);
extern "C" size_t wuji_wifi_format_status(char *buf, size_t len);
#include "wuji_haptics.h"
#include "wuji_accel_service.h"
#include "wuji_bt.h"
#include "wuji_adsp_iface.h"
#include "wuji_sns_imu.h"
#include "wuji_audio.h"

/* --- Verified SM8850 USB High-Speed Physical Hardware Map --- */
static constexpr uint64_t kGccBase            = 0x00100000ULL;
static constexpr uint64_t kGccUsbMapSize      = 0x00040000ULL; /* Covers 0x39000..0x39100 */
static constexpr uint32_t kGccUsbGdsc         = 0x00039004U;   /* gcc_usb30_prim_gdsc (bit 31 PWR_ON, bit 0 SW_COLLAPSE) */
static constexpr uint32_t kGccUsbMasterCbcr   = 0x00039018U;   /* gcc_usb30_prim_master_clk */
static constexpr uint32_t kGccUsbSleepCbcr    = 0x00039028U;   /* gcc_usb30_prim_sleep_clk */
static constexpr uint32_t kGccUsbUtmiCbcr     = 0x0003902CU;   /* gcc_usb30_prim_mock_utmi_clk */
static constexpr uint32_t kGccUsbPipeCbcr     = 0x00039070U;   /* gcc_usb30_prim_phy_pipe_clk */
static constexpr uint32_t kGccUsbPipeClkSrc   = 0x00039074U;   /* gcc_usb30_prim_phy_pipe_clk_src (cfg=2 -> bi_tcxo!) */
static constexpr uint32_t kGccUsbCfgNocCbcr   = 0x00039090U;   /* gcc_cfg_noc_usb3_prim_axi_clk */
static constexpr uint32_t kGccUsbAggreCbcr    = 0x00039094U;   /* gcc_aggre_usb3_prim_axi_clk */

static constexpr uint64_t kTcsrUsb2RefPage    = 0x01FD5000ULL; /* tcsr_usb2_clkref_en = 0x01FD505C */
static constexpr uint32_t kTcsrUsb2RefOff     = 0x0000005CU;

static constexpr uint64_t kAppsSmmuBase       = 0x15000000ULL;
static constexpr uint64_t kAppsSmmuSize       = 0x00100000ULL;
static constexpr uint32_t kUsbSmmuSid         = 0x00000040U;   /* canoe_v2.dts iommus = <0x23 0x40 0x00> */

static constexpr uint64_t kDwc3Base           = 0x0A600000ULL;
static constexpr uint64_t kDwc3Size           = 0x00100000ULL; /* Includes QSCRATCH at +0xF8800 */

/* QSCRATCH offsets (verified from stock dwc3-msm.ko) */
static constexpr uint32_t kQscratchGenCfg     = 0x000F8808U;   /* bit 8=PIPE_UTMI_CLK_DIS, bit 3=PIPE3_PHYSTATUS_SW, bit 0=PIPE_UTMI_CLK_SEL */
static constexpr uint32_t kQscratchHsPhyCtrl  = 0x000F8810U;   /* bit 20=UTMI_OTG_VBUS_VALID, bit 23=SW_SESSVLD_SEL */
static constexpr uint32_t kQscratchSsPhyCtrl  = 0x000F8830U;   /* bit 24=LANE0_PWR_PRESENT */

/* Synopsys DWC3 Core & Device Registers */
static constexpr uint32_t kDwc3Gctl           = 0xC110U;
static constexpr uint32_t kDwc3Gsnpsid        = 0xC120U;
static constexpr uint32_t kDwc3Gusb2PhyCfg0   = 0xC200U;
static constexpr uint32_t kDwc3Gusb3PipeCtl0  = 0xC2C0U;
static constexpr uint32_t kDwc3GevntAdrLo0    = 0xC400U;
static constexpr uint32_t kDwc3GevntAdrHi0    = 0xC404U;
static constexpr uint32_t kDwc3GevntSiz0      = 0xC408U;
static constexpr uint32_t kDwc3GevntCount0    = 0xC40CU;

static constexpr uint32_t kDwc3Dcfg           = 0xC700U;
static constexpr uint32_t kDwc3Dctl           = 0xC704U;
static constexpr uint32_t kDwc3Devten         = 0xC708U;
static constexpr uint32_t kDwc3Dsts           = 0xC70CU;
static constexpr uint32_t kDwc3Dalepena       = 0xC720U;

static constexpr uint32_t kDwc3DepCmdBase     = 0xC800U;
static constexpr uint32_t kDwc3DepCmdStride   = 0x10U;

/* DWC3 Physical Endpoint Commands */
static constexpr uint32_t kDepCmdSetCfg       = 0x01U;
static constexpr uint32_t kDepCmdSetXferCfg   = 0x02U;
static constexpr uint32_t kDepCmdSetStall     = 0x04U;
static constexpr uint32_t kDepCmdStartXfer    = 0x06U;
static constexpr uint32_t kDepCmdEndXfer      = 0x08U;
static constexpr uint32_t kDepCmdStartCfg     = 0x09U;
static constexpr uint32_t kDepCmdAct          = (1U << 10);
static constexpr uint32_t kDepCmdForceRm      = (1U << 11);

/* 16 KiB physically contiguous DMA layout */
static constexpr size_t   kDmaTotalSize       = 16384U;
static constexpr size_t   kEvtBufOff          = 0x0000U; /* 4096 B event ring */
static constexpr size_t   kEvtBufSize         = 4096U;
static constexpr size_t   kTrbEp0OutOff       = 0x1000U; /* 16 B */
static constexpr size_t   kTrbEp0InOff        = 0x1040U; /* 16 B */
static constexpr size_t   kTrbBulkOutOff      = 0x1080U; /* 16 B */
static constexpr size_t   kTrbBulkInOff       = 0x10C0U; /* 16 B */
static constexpr size_t   kSetupBufOff        = 0x1100U; /* 64 B */
static constexpr size_t   kEp0DataBufOff      = 0x1200U; /* 512 B */
static constexpr size_t   kBulkOutBufOff      = 0x1400U; /* 1024 B */
static constexpr size_t   kBulkInBufOff       = 0x1800U; /* 1024 B */

enum WujiEp0Phase : uint8_t {
	kEp0Setup          = 0,
	kEp0WaitStatus2In  = 1,
	kEp0Status2In      = 2,
	kEp0DataIn         = 3,
	kEp0WaitStatus3Out = 4,
	kEp0Status3Out     = 5,
	kEp0DataOut        = 6,
	kEp0WaitStatus3In  = 7,
	kEp0Status3In      = 8,
};

struct WujiUsbCdcDriver {
	volatile uint32_t started;
	volatile uint8_t  stage;      /* 0=init, 1=U1_clk, 2=U2_smmu, 3=U3_id, 4=U4_dwc3, 5=U5_running */
	volatile uint8_t  errCode;    /* 0=ok, 1=gdsc, 2=cbcr, 3=smmu, 4=dma, 5=map, 6=id, 7=rst, 8=epcmd */
	int16_t           smmuSlot;
	int16_t           smmuBank;
	uint32_t          gsnpsid;
	uint32_t          lastDsts;
	uint32_t          gdscSnap;
	uint32_t          pipeSrcSnap;
	uint32_t          genCfgSnap;
	uint32_t          hsPhySnap;

	IOMemoryMap      *dwcMap;
	volatile uint8_t *dwc;

	IOBufferMemoryDescriptor *dmaDesc;
	uint8_t          *dmaVirt;
	uint64_t          dmaPhys;
	uint32_t          evtOff;

	struct wuji_usb_cdc_state cdc;
	WujiEp0Phase      ep0Phase;
	uint8_t           ep0OutRsc;
	uint8_t           ep0InRsc;
	uint8_t           bulkOutRsc;
	uint8_t           bulkInRsc;
	bool              bulkOutArmed;
	bool              bulkInBusy;
	bool              txForceEn;
	uint16_t          bulkOutReqLen;
	uint16_t          bulkInReqLen;

	volatile uint32_t txBytes;
	volatile uint32_t txPkts;
	volatile uint32_t rxBytes;
	volatile uint32_t evtCount;
	volatile uint32_t cmdErrs;

	int               msgCursor;
	bool              msgSynced;
	struct wuji_usb_cmd_parser cmdParser;
	struct wuji_log_ring ring;
	thread_call_t     pollCall;
};

static WujiUsbCdcDriver gUsb;

/* --- MMIO & ARM64 Cache Maintenance --- */
static inline uint32_t
mmio_rd32(volatile uint8_t *base, uint32_t off)
{
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void
mmio_wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static IOMemoryMap *
map_phys_nc(uint64_t phys, uint64_t size, volatile uint8_t **out_va)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
	if (!md) return nullptr;
	IOMemoryMap *map = md->map(kIOMapAnywhere | kIOMapInhibitCache);
	md->release();
	if (!map) return nullptr;
	*out_va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
	return map;
}

static inline void
dma_clean(const void *virt, size_t len)
{
	uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
	uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
	for (; a < end; a += 64U) {
		__asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline void
dma_inval(void *virt, size_t len)
{
	uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
	uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
	for (; a < end; a += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
usb_ring_puts(const char *s)
{
	if (!s) return;
	size_t n = 0;
	while (s[n] != '\0') n++;
	if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, s, n);
}

/* Pull newly written kernel printf() bytes from XNU msgbufp into our 64 KiB log ring */
static void
sync_xnu_msgbuf_to_ring(void)
{
	struct wuji_xnu_msgbuf *mb = msgbufp;
	if (!mb || mb->msg_magic != 0x063061 || !mb->msg_bufc ||
	    mb->msg_size <= 0 || mb->msg_size > 1048576) {
		return;
	}
	int sz = mb->msg_size;
	int wr = __atomic_load_n(&mb->msg_bufx, __ATOMIC_ACQUIRE);
	if (wr < 0 || wr >= sz) return;

	if (!gUsb.msgSynced) {
		/* On first attach, capture the newest tail (up to 48 KiB) of boot dmesg */
		int start = (wr > 49152) ? (wr - 49152) : 0;
		if (wr > start) {
			(void)wuji_log_ring_write(&gUsb.ring, mb->msg_bufc + start, (size_t)(wr - start));
		}
		gUsb.msgCursor = wr;
		gUsb.msgSynced = true;
		return;
	}
	int rd = gUsb.msgCursor;
	if (rd == wr) return;
	if (rd < 0 || rd >= sz) {
		gUsb.msgCursor = wr;
		return;
	}
	if (wr > rd) {
		(void)wuji_log_ring_write(&gUsb.ring, mb->msg_bufc + rd, (size_t)(wr - rd));
	} else {
		/* Wrapped around msg_size */
		(void)wuji_log_ring_write(&gUsb.ring, mb->msg_bufc + rd, (size_t)(sz - rd));
		if (wr > 0) {
			(void)wuji_log_ring_write(&gUsb.ring, mb->msg_bufc, (size_t)wr);
		}
	}
	gUsb.msgCursor = wr;
}

/* --- Stage U1: SM8850 GCC USB GDSC + TCSR RefClk + 5 CBCRs + HS-only PIPE Pseudo-Clock --- */
static bool
stage_u1_gcc_usb_clocks(void)
{
	printf("wuji: usb: U1 gdsc/clk\n");
	gUsb.stage = 1U;

	volatile uint8_t *tcsr = nullptr;
	IOMemoryMap *tmap = map_phys_nc(kTcsrUsb2RefPage, 0x1000ULL, &tcsr);
	if (tmap && tcsr) {
		uint32_t r = mmio_rd32(tcsr, kTcsrUsb2RefOff);
		if ((r & 1U) == 0U) mmio_wr32(tcsr, kTcsrUsb2RefOff, r | 1U);
		tmap->release();
	}

	volatile uint8_t *gcc = nullptr;
	IOMemoryMap *gmap = map_phys_nc(kGccBase, kGccUsbMapSize, &gcc);
	if (!gmap || !gcc) {
		gUsb.errCode = 1U;
		return false;
	}

	/* 1. Check / power on gcc_usb30_prim_gdsc (0x39004). NEVER touch 0x0A600000 unless PWR_ON (bit 31) == 1! */
	uint32_t gdsc = mmio_rd32(gcc, kGccUsbGdsc);
	if ((gdsc & (1U << 31)) == 0U) {
		mmio_wr32(gcc, kGccUsbGdsc, gdsc & ~1U);
		for (unsigned i = 0; i < 10000U; i++) {
			gdsc = mmio_rd32(gcc, kGccUsbGdsc);
			if ((gdsc & (1U << 31)) != 0U) break;
			IODelay(1);
		}
	}
	gUsb.gdscSnap = gdsc;
	if ((gdsc & (1U << 31)) == 0U) {
		printf("wuji: usb: U1 gdsc NOT powered (0x%08x) - abort\n", gdsc);
		gmap->release();
		gUsb.errCode = 1U;
		return false;
	}

	/* 2. Switch gcc_usb30_prim_phy_pipe_clk_src (0x39074) -> cfg=2 (bi_tcxo pseudo-clock, verified gcc-canoe.ko
	 * gcc_parent_map_12 = [(12,0),(0,2)]) so DWC3 works in High-Speed Only mode without QMP USB3 PHY! */
	mmio_wr32(gcc, kGccUsbPipeClkSrc, 2U);
	gUsb.pipeSrcSnap = mmio_rd32(gcc, kGccUsbPipeClkSrc);
	mmio_wr32(gcc, kGccUsbPipeCbcr, mmio_rd32(gcc, kGccUsbPipeCbcr) | 1U);

	/* 3. Enable & verify all 5 core CBCRs (verified enable_reg==cbcr_reg, bit 0 in gcc-canoe.ko) */
	static const uint32_t kCbcrs[5] = {
		kGccUsbMasterCbcr, kGccUsbCfgNocCbcr, kGccUsbAggreCbcr, kGccUsbUtmiCbcr, kGccUsbSleepCbcr
	};
	for (unsigned k = 0; k < 5U; k++) {
		uint32_t v = mmio_rd32(gcc, kCbcrs[k]);
		if ((v & 1U) == 0U) mmio_wr32(gcc, kCbcrs[k], v | 1U);
	}
	uint8_t fail = 0x1FU;
	for (unsigned t = 0; t < 2000U; t++) {
		fail = 0U;
		for (unsigned k = 0; k < 5U; k++) {
			if ((mmio_rd32(gcc, kCbcrs[k]) & (1U << 31)) != 0U) {
				fail |= (uint8_t)(1U << k);
			}
		}
		if (fail == 0U) break;
		IODelay(1);
	}
	gmap->release();
	if (fail != 0U) {
		printf("wuji: usb: U1 cbcr fail=0x%x - abort\n", (unsigned)fail);
		gUsb.errCode = 2U;
		return false;
	}
	printf("wuji: usb: U1 ok gdsc=0x%08x pipe=0x%x\n", gdsc, gUsb.pipeSrcSnap);
	return true;
}

/* --- Stage U2: SM8850 apps-smmu@15000000 Independent Bypass for SID=0x40 + 16 KiB DMA --- */
static bool
stage_u2_smmu_and_dma(void)
{
	printf("wuji: usb: U2 smmu(0x40)\n");
	gUsb.stage = 2U;
	gUsb.smmuSlot = -1;
	gUsb.smmuBank = -1;

	volatile uint8_t *smmu = nullptr;
	IOMemoryMap *smap = map_phys_nc(kAppsSmmuBase, kAppsSmmuSize, &smmu);
	if (!smap || !smmu) {
		gUsb.errCode = 3U;
		return false;
	}

	uint32_t idr0 = mmio_rd32(smmu, 0x20U);
	uint32_t idr1 = mmio_rd32(smmu, 0x24U);
	uint32_t idr2 = mmio_rd32(smmu, 0x28U);
	uint32_t count = idr0 & 0xFFU;
	uint32_t banks = idr1 & 0xFFU;
	uint32_t pages = 1U << (((idr1 >> 28) & 7U) + 1U);
	bool ok = false;

	if ((idr0 & (1U << 30)) && (idr2 & (1U << 12)) && !(idr1 >> 31) &&
	    count > 0U && pages <= 128U && banks >= 2U && banks <= 128U &&
	    (uint64_t)(pages + banks) * 4096ULL <= kAppsSmmuSize) {
		if (count > 128U) count = 128U;
		uint32_t smr_tbl[128], s2cr_tbl[128], sctlr_tbl[128];
		for (uint32_t i = 0; i < count; i++) {
			smr_tbl[i]  = mmio_rd32(smmu, 0x800U + 4U * i);
			s2cr_tbl[i] = mmio_rd32(smmu, 0xC00U + 4U * i);
		}
		for (uint32_t b = 0; b < banks; b++) {
			sctlr_tbl[b] = mmio_rd32(smmu, (pages + b) * 4096U);
		}
		struct wuji_smmu_plan plan = wuji_smmu_plan_bypass_slot(
		    kUsbSmmuSid, smr_tbl, s2cr_tbl, count, sctlr_tbl, banks);
		if (plan.ok) {
			uint32_t cb = (pages + plan.bank) * 4096U;
			bool good = true;
			if (!plan.reuse) {
				mmio_wr32(smmu, cb, 0U);
				if (mmio_rd32(smmu, cb) != 0U) good = false;
			}
			if (good && mmio_rd32(smmu, 0x1800U + 4U * plan.bank) != 1U) {
				mmio_wr32(smmu, 0x1800U + 4U * plan.bank, 1U);
			}
			if (good && !plan.reuse) {
				mmio_wr32(smmu, 0x1000U + 4U * plan.bank, 0x10000U);
			}
			if (good && (mmio_rd32(smmu, 0x1800U + 4U * plan.bank) != 1U ||
			             mmio_rd32(smmu, 0x1000U + 4U * plan.bank) != 0x10000U ||
			             mmio_rd32(smmu, cb) != 0U)) {
				good = false;
			}
			if (good && !plan.reuse) {
				mmio_wr32(smmu, 0xC00U + 4U * plan.slot, plan.bank);
				if (mmio_rd32(smmu, 0xC00U + 4U * plan.slot) != plan.bank) good = false;
			}
			if (good && !plan.reuse) {
				uint32_t want_smr = 0x80000000U | (kUsbSmmuSid & 0xFFFFU);
				mmio_wr32(smmu, 0x800U + 4U * plan.slot, want_smr);
				if (mmio_rd32(smmu, 0x800U + 4U * plan.slot) != want_smr) good = false;
			}
			if (good) {
				gUsb.smmuSlot = (int16_t)plan.slot;
				gUsb.smmuBank = (int16_t)plan.bank;
				ok = true;
			}
		}
	}
	smap->release();
	if (!ok) {
		printf("wuji: usb: U2 smmu bypass sid=0x%x FAILED - abort\n", kUsbSmmuSid);
		gUsb.errCode = 3U;
		return false;
	}

	gUsb.dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    kDmaTotalSize, 0xFFFFFFFFFFFFF000ULL);
	if (!gUsb.dmaDesc || gUsb.dmaDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		gUsb.errCode = 4U;
		return false;
	}
	IOByteCount seg = 0;
	gUsb.dmaPhys = gUsb.dmaDesc->getPhysicalSegment(0, &seg);
	gUsb.dmaVirt = reinterpret_cast<uint8_t *>(gUsb.dmaDesc->getBytesNoCopy());
	if (!gUsb.dmaPhys || !gUsb.dmaVirt || seg < kDmaTotalSize) {
		gUsb.errCode = 4U;
		return false;
	}
	memset(gUsb.dmaVirt, 0, kDmaTotalSize);
	dma_clean(gUsb.dmaVirt, kDmaTotalSize);
	printf("wuji: usb: U2 ok smmu=%d/%d dma=0x%llx\n", (int)gUsb.smmuSlot, (int)gUsb.smmuBank, gUsb.dmaPhys);
	return true;
}

/* --- DWC3 Physical Endpoint Command Helpers --- */
static bool
dwc3_ep_cmd(uint8_t phys_ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *out_cmd_reg)
{
	uint32_t base = kDwc3DepCmdBase + (uint32_t)phys_ep * kDwc3DepCmdStride;
	mmio_wr32(gUsb.dwc, base + 0x0U, p2);
	mmio_wr32(gUsb.dwc, base + 0x4U, p1);
	mmio_wr32(gUsb.dwc, base + 0x8U, p0);
	mmio_wr32(gUsb.dwc, base + 0xCU, cmd | kDepCmdAct);
	for (unsigned i = 0; i < 10000U; i++) {
		uint32_t v = mmio_rd32(gUsb.dwc, base + 0xCU);
		if ((v & kDepCmdAct) == 0U) {
			if (out_cmd_reg) *out_cmd_reg = v;
			return true;
		}
		IODelay(1);
	}
	__atomic_fetch_add(&gUsb.cmdErrs, 1U, __ATOMIC_RELAXED);
	return false;
}

static bool
dwc3_config_ep(uint8_t phys_ep, uint8_t ep_type, uint16_t mps, uint8_t fifo_num,
               uint8_t binterval_m1, bool xfer_nr_en, bool modify)
{
	uint32_t p0 = ((uint32_t)(ep_type & 3U) << 1) |
	              ((uint32_t)(mps & 0x7FFU) << 3) |
	              ((uint32_t)(fifo_num & 0x1FU) << 17) |
	              (modify ? (2U << 30) : 0U);
	uint32_t p1 = (1U << 8) /* XferCompleteEn */ |
	              (xfer_nr_en ? (1U << 10) : 0U) /* XferNotReadyEn */ |
	              ((uint32_t)binterval_m1 << 16) |
	              ((uint32_t)(phys_ep & 0x1FU) << 25);
	if (!dwc3_ep_cmd(phys_ep, kDepCmdSetCfg, p0, p1, 0U, nullptr)) return false;
	if (!modify) {
		if (!dwc3_ep_cmd(phys_ep, kDepCmdSetXferCfg, 1U, 0U, 0U, nullptr)) return false;
	}
	return true;
}

static bool
dwc3_start_trb(uint8_t phys_ep, size_t trb_off, uint64_t buf_phys, uint32_t len,
               uint32_t trbctl, uint32_t extra_flags, uint8_t *rsc_out)
{
	struct wuji_dwc3_trb *trb = reinterpret_cast<struct wuji_dwc3_trb *>(gUsb.dmaVirt + trb_off);
	wuji_dwc3_trb_fill(trb, buf_phys, len, trbctl, extra_flags);
	dma_clean(trb, sizeof(*trb));
	uint64_t trb_pa = gUsb.dmaPhys + trb_off;
	uint32_t cmd_val = 0;
	if (!dwc3_ep_cmd(phys_ep, kDepCmdStartXfer,
	                 (uint32_t)(trb_pa >> 32), (uint32_t)(trb_pa & 0xFFFFFFFFULL), 0U, &cmd_val)) {
		return false;
	}
	if (rsc_out) *rsc_out = (uint8_t)((cmd_val >> 16) & 0x7FU);
	return true;
}

static void
dwc3_end_xfer(uint8_t phys_ep, uint8_t *rsc_io)
{
	if (!rsc_io || *rsc_io == 0U) return;
	uint32_t cmd = kDepCmdEndXfer | kDepCmdForceRm | ((uint32_t)(*rsc_io & 0x7FU) << 16);
	(void)dwc3_ep_cmd(phys_ep, cmd, 0U, 0U, 0U, nullptr);
	*rsc_io = 0U;
}

static void
dwc3_arm_ep0_setup(void)
{
	gUsb.ep0Phase = kEp0Setup;
	dma_inval(gUsb.dmaVirt + kSetupBufOff, 64U);
	(void)dwc3_start_trb(WUJI_USB_EP0_OUT_PHYS, kTrbEp0OutOff,
	                     gUsb.dmaPhys + kSetupBufOff, 8U,
	                     DWC3_TRBCTL_CTRL_SETUP,
	                     DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI,
	                     &gUsb.ep0OutRsc);
}

static void
dwc3_arm_bulk_out(void)
{
	if (!gUsb.cdc.configured || gUsb.bulkOutArmed) return;
	uint16_t mps = gUsb.cdc.high_speed ? 512U : 64U;
	gUsb.bulkOutReqLen = mps;
	dma_inval(gUsb.dmaVirt + kBulkOutBufOff, mps);
	if (dwc3_start_trb(WUJI_USB_EP_BLK_OUT_PHYS, kTrbBulkOutOff,
	                   gUsb.dmaPhys + kBulkOutBufOff, mps,
	                   DWC3_TRBCTL_NORMAL,
	                   DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI,
	                   &gUsb.bulkOutRsc)) {
		gUsb.bulkOutArmed = true;
	}
}

static void
dwc3_try_kick_bulk_in(void)
{
	if (!gUsb.cdc.configured || gUsb.bulkInBusy) return;
	if (!gUsb.cdc.dtr && !gUsb.txForceEn) return;

	/* Strictly cap below Bulk MPS (500 < 512 HS, 60 < 64 FS) so every packet is a short packet
	 * and Windows usbser.sys delivers log lines to the COM port immediately without needing ZLP! */
	size_t max_chunk = gUsb.cdc.high_speed ? 500U : 60U;
	uint8_t *buf = gUsb.dmaVirt + kBulkInBufOff;
	size_t n = wuji_log_ring_read(&gUsb.ring, buf, max_chunk);
	if (n == 0U) return;

	dma_clean(buf, n);
	gUsb.bulkInReqLen = (uint16_t)n;
	if (dwc3_start_trb(WUJI_USB_EP_BLK_IN_PHYS, kTrbBulkInOff,
	                   gUsb.dmaPhys + kBulkInBufOff, (uint32_t)n,
	                   DWC3_TRBCTL_NORMAL,
	                   DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC,
	                   &gUsb.bulkInRsc)) {
		gUsb.bulkInBusy = true;
	}
}

static void
dwc3_apply_configuration(bool enable)
{
	if (gUsb.bulkOutArmed) { dwc3_end_xfer(WUJI_USB_EP_BLK_OUT_PHYS, &gUsb.bulkOutRsc); gUsb.bulkOutArmed = false; }
	if (gUsb.bulkInBusy)   { dwc3_end_xfer(WUJI_USB_EP_BLK_IN_PHYS,  &gUsb.bulkInRsc);  gUsb.bulkInBusy = false; }

	if (!enable) {
		mmio_wr32(gUsb.dwc, kDwc3Dalepena, 0x3U); /* Keep EP0 OUT/IN only */
		return;
	}
	uint16_t bmps = gUsb.cdc.high_speed ? 512U : 64U;
	/* Textbook DWC3 rule: DEPSTARTCFG with XferRscIdx=2 on phys EP0 before configuring non-EP0 endpoints! */
	(void)dwc3_ep_cmd(WUJI_USB_EP0_OUT_PHYS, kDepCmdStartCfg | (2U << 16), 0U, 0U, 0U, nullptr);
	(void)dwc3_config_ep(WUJI_USB_EP_INT_IN_PHYS,  3U /* Int */,  16U,  1U /* FIFO 1 */, 8U, false, false);
	(void)dwc3_config_ep(WUJI_USB_EP_BLK_OUT_PHYS, 2U /* Bulk */, bmps, 0U,              0U, false, false);
	(void)dwc3_config_ep(WUJI_USB_EP_BLK_IN_PHYS,  2U /* Bulk */, bmps, 2U /* FIFO 2 */, 0U, false, false);
	uint32_t mask = (1U << WUJI_USB_EP0_OUT_PHYS) | (1U << WUJI_USB_EP0_IN_PHYS) |
	                (1U << WUJI_USB_EP_INT_IN_PHYS) | (1U << WUJI_USB_EP_BLK_OUT_PHYS) |
	                (1U << WUJI_USB_EP_BLK_IN_PHYS);
	mmio_wr32(gUsb.dwc, kDwc3Dalepena, mask);
	dwc3_arm_bulk_out();
}

static void dwc3_handle_dev_event(uint32_t ev);
static void dwc3_handle_ep_event(uint32_t ev);

static void
usb_flush_before_reset(uint32_t wait_ms)
{
	dwc3_try_kick_bulk_in();
	for (uint32_t ms = 0; ms < wait_ms; ms++) {
		uint32_t cnt = mmio_rd32(gUsb.dwc, kDwc3GevntCount0) & 0xFFFCU;
		if (cnt > 0U) {
			if (cnt > kEvtBufSize) cnt = kEvtBufSize;
			dma_inval(gUsb.dmaVirt + kEvtBufOff, kEvtBufSize);
			uint32_t nwords = cnt / 4U;
			for (uint32_t i = 0; i < nwords; i++) {
				uint32_t ev = *reinterpret_cast<const uint32_t *>(gUsb.dmaVirt + kEvtBufOff + gUsb.evtOff);
				gUsb.evtOff = (gUsb.evtOff + 4U) & (kEvtBufSize - 1U);
				if ((ev & 1U) == 0U) {
					uint8_t phys_ep  = (uint8_t)((ev >> 1) & 0x1FU);
					uint8_t evt_type = (uint8_t)((ev >> 6) & 0xFU);
					if (phys_ep == WUJI_USB_EP_BLK_IN_PHYS && evt_type == 1U) {
						gUsb.bulkInBusy = false;
						gUsb.bulkInRsc = 0U;
						dwc3_try_kick_bulk_in();
					}
				}
			}
			mmio_wr32(gUsb.dwc, kDwc3GevntCount0, cnt);
		}
		IODelay(1000);
	}
}

static void __attribute__((noreturn))
psci_system_reset(void)
{
	/* canoe_v2.dts: psci { compatible = "arm,psci-1.0"; method = "smc"; } -> SYSTEM_RESET = 0x84000009 */
	register uint64_t x0 __asm__("x0") = 0x84000009ULL;
	register uint64_t x1 __asm__("x1") = 0ULL;
	register uint64_t x2 __asm__("x2") = 0ULL;
	register uint64_t x3 __asm__("x3") = 0ULL;
	__asm__ volatile("smc #0"
	                 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	                 :
	                 : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	                   "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	for (;;) {
		__asm__ volatile("wfe");
	}
}

static void
usb_handle_console_cmd(char ch)
{
	/* fix21: Read-only bare `bl` console status dump (zero changes to wuji_usb_cdc_proto.c). */
	if ((ch == '\r' || ch == '\n') && gUsb.cmdParser.overflow == 0U && gUsb.cmdParser.len >= 2U) {
		uint8_t bln = gUsb.cmdParser.len;
		while (bln > 0U && (gUsb.cmdParser.line[bln - 1U] == ' ' || gUsb.cmdParser.line[bln - 1U] == '\t')) {
			bln--;
		}
		if (bln == 2U &&
		    (gUsb.cmdParser.line[0] == 'b' || gUsb.cmdParser.line[0] == 'B') &&
		    (gUsb.cmdParser.line[1] == 'l' || gUsb.cmdParser.line[1] == 'L')) {
			gUsb.cmdParser.len = 0U;
			gUsb.cmdParser.overflow = 0U;
			char bbuf[320];
			size_t bn = wuji_backlight_format_diag(bbuf, sizeof(bbuf));
			usb_ring_puts("\r\n");
			if (bn > 0U) {
				(void)wuji_log_ring_write(&gUsb.ring, bbuf, bn);
			} else {
				usb_ring_puts("HW BL_SVC: unavailable");
			}
			usb_ring_puts("\r\n");
			return;
		}
	}
	struct wuji_usb_cmd_result cmd;
	if (!wuji_usb_cmd_parser_feed(&gUsb.cmdParser, ch, &cmd)) return;

	char line[512];
	switch (cmd.kind) {
	case WUJI_CMD_HEARTBEAT: {
		uint32_t tf = 0, ta = 0, be = 0;
		wuji_input_get_stats(&tf, &ta, &be);
		snprintf(line, sizeof(line),
		    "\r\n[wuji-usb] hb cpus=%u tch=%u/%u btn=%u usb(cfg=%u dtr=%u tx=%u/%u rx=%u err=%u)\r\n",
		    (unsigned)processor_avail_count,
		    (unsigned)tf, (unsigned)ta, (unsigned)be,
		    (unsigned)gUsb.cdc.configured, (unsigned)gUsb.cdc.dtr,
		    (unsigned)__atomic_load_n(&gUsb.txBytes, __ATOMIC_RELAXED),
		    (unsigned)__atomic_load_n(&gUsb.txPkts, __ATOMIC_RELAXED),
		    (unsigned)__atomic_load_n(&gUsb.rxBytes, __ATOMIC_RELAXED),
		    (unsigned)__atomic_load_n(&gUsb.cmdErrs, __ATOMIC_RELAXED));
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_TOUCH_DUMP:
		wuji_input_dump_summary();
		sync_xnu_msgbuf_to_ring();
		break;
	case WUJI_CMD_REGS: {
		if (!gUsb.dwc) {
			usb_ring_puts("\r\n[wuji-usb] regs: DWC3 is owned by AppleUSBXDCI (usb>=1)\r\n");
			break;
		}
		uint32_t dsts = mmio_rd32(gUsb.dwc, kDwc3Dsts);
		uint32_t dcfg = mmio_rd32(gUsb.dwc, kDwc3Dcfg);
		uint32_t dctl = mmio_rd32(gUsb.dwc, kDwc3Dctl);
		uint32_t gcfg = mmio_rd32(gUsb.dwc, kQscratchGenCfg);
		uint32_t hspc = mmio_rd32(gUsb.dwc, kQscratchHsPhyCtrl);
		snprintf(line, sizeof(line),
		    "\r\n[wuji-usb] regs id=0x%08x dsts=0x%08x dcfg=0x%08x dctl=0x%08x qgen=0x%08x qhs=0x%08x gdsc=0x%08x pipe=0x%x\r\n",
		    gUsb.gsnpsid, dsts, dcfg, dctl, gcfg, hspc, gUsb.gdscSnap, gUsb.pipeSrcSnap);
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_MATRIX: {
		size_t n = wuji_input_format_matrix_diag(line, sizeof(line));
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, line, n);
		break;
	}
	case WUJI_CMD_RECAL:
		wuji_input_trigger_recal();
		usb_ring_puts("\r\n[wuji-usb] recal triggered (32-frame baseline re-capture)\r\n");
		break;
	case WUJI_CMD_SET_THRESH: {
		int16_t ep = 0, er = 0;
		wuji_input_set_thresholds((int16_t)cmd.arg0, (int16_t)cmd.arg1, &ep, &er);
		snprintf(line, sizeof(line), "\r\n[wuji-usb] thresholds updated: press=%d rel=%d\r\n", (int)ep, (int)er);
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_SET_AXES:
		wuji_input_set_axes(cmd.arg0 != 0, cmd.arg1 != 0, cmd.arg2 != 0);
		snprintf(line, sizeof(line), "\r\n[wuji-usb] axes updated: swap=%d invx=%d invy=%d\r\n",
		    (int)cmd.arg0, (int)cmd.arg1, (int)cmd.arg2);
		usb_ring_puts(line);
		break;
	case WUJI_CMD_BOOTFB: {
		uint8_t old_v = 0xFFU, new_v = 0xFFU, rb_v = 0xFFU, own = 0xFFU;
		int32_t apid = -1;
		bool ok = wuji_spmi_write_reboot_bootloader(&old_v, &new_v, &rb_v, &apid, &own);
		if (!ok) {
			snprintf(line, sizeof(line),
			    "\r\n[wuji-usb] BOOTFB! REFUSED: sdam=0x7148 apid=%d own=%u old=0x%02x want=0x%02x rb=0x%02x (NO REBOOT!)\r\n",
			    (int)apid, (unsigned)own, (unsigned)old_v, (unsigned)new_v, (unsigned)rb_v);
			usb_ring_puts(line);
		} else {
			snprintf(line, sizeof(line),
			    "\r\n[wuji-usb] rebooting to fastboot (sdam=0x7148 apid=%d old=0x%02x val=0x%02x rb=0x%02x ok)\r\n",
			    (int)apid, (unsigned)old_v, (unsigned)new_v, (unsigned)rb_v);
			usb_ring_puts(line);
			if (gUsb.dwc) {
				usb_flush_before_reset(50U);
			} else {
				IOSleep(200); /* usbmux console: the reply is in the ring, the reset itself is the answer */
			}
			psci_system_reset();
		}
		break;
	}
	case WUJI_CMD_BOOTOS: {
		uint8_t old_v = 0xFFU, new_v = 0xFFU, rb_v = 0xFFU, own = 0xFFU;
		int32_t apid = -1;
		bool ok = wuji_spmi_write_reboot_reason(0x00U, &old_v, &new_v, &rb_v, &apid, &own);
		if (!ok) {
			snprintf(line, sizeof(line),
			    "\r\n[wuji-usb] BOOTOS! REFUSED: sdam=0x7148 apid=%d own=%u old=0x%02x want=0x%02x rb=0x%02x (NO REBOOT!)\r\n",
			    (int)apid, (unsigned)own, (unsigned)old_v, (unsigned)new_v, (unsigned)rb_v);
			usb_ring_puts(line);
		} else {
			snprintf(line, sizeof(line),
			    "\r\n[wuji-usb] clearing sdam=0x7148 & rebooting to Android (apid=%d old=0x%02x val=0x%02x rb=0x%02x ok)\r\n",
			    (int)apid, (unsigned)old_v, (unsigned)new_v, (unsigned)rb_v);
			usb_ring_puts(line);
			if (gUsb.dwc) {
				usb_flush_before_reset(50U);
			} else {
				IOSleep(200); /* usbmux console: the reply is in the ring, the reset itself is the answer */
			}
			psci_system_reset();
		}
		break;
	}
	case WUJI_CMD_GPU_STATUS: {
		static char gbuf[4096];
		size_t n = wuji_gpu_format_status(gbuf, sizeof(gbuf));
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, gbuf, n);
		size_t tn = wuji_gpu_drain_trace(gbuf, sizeof(gbuf));
		if (tn > 0U) (void)wuji_log_ring_write(&gUsb.ring, gbuf, tn);
		break;
	}
	case WUJI_CMD_GPU_TRACE: {
		static char tbuf[2048];
		size_t tn = wuji_gpu_drain_trace(tbuf, sizeof(tbuf));
		if (tn > 0U) (void)wuji_log_ring_write(&gUsb.ring, tbuf, tn);
		else usb_ring_puts("\r\n[wuji-gpu] (trace empty)\r\n");
		break;
	}
	case WUJI_CMD_GPU_STEP: {
		int rc = wuji_gpu_trigger_stage((uint8_t)cmd.arg0);
		snprintf(line, sizeof(line), "\r\n[wuji-gpu] trigger S%d -> rc=%d (0=started -1=busy -2=bad)\r\n",
		    (int)cmd.arg0, rc);
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_GPU_PROFILE: {
		int rc = wuji_gpu_set_profile((uint32_t)cmd.arg0);
		snprintf(line, sizeof(line), "\r\n[wuji-gpu] set profile=%d -> rc=%d\r\n", (int)cmd.arg0, rc);
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_SET_BACKLIGHT: {
		wuji_hw_probe_backlight_set((uint32_t)cmd.arg0);
		break;
	}
	case WUJI_CMD_HW_PROBE: {
		wuji_hw_probe_run_all();
		break;
	}
	case WUJI_CMD_SET_TE_PHASE: {
		wuji_te_set_phase_us((uint32_t)cmd.arg0);
		uint32_t imm = 0, def = 0, ph = 0, hz = 0, pus = 0, lck = 0;
		wuji_te_present_stats(&imm, &def, &ph);
		wuji_te_get_diag(&hz, &pus, &lck);
		snprintf(line, sizeof(line), "\r\n[wuji-te] phase=%uus hz=%u period=%uus locks=%u imm=%u def=%u\r\n",
		    (unsigned)ph, (unsigned)hz, (unsigned)pus, (unsigned)lck, (unsigned)imm, (unsigned)def);
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_CPUFREQ: {
		if (cmd.arg0 >= 0 && cmd.arg0 <= 2) {
			wuji_cpufreq_set_mode((uint32_t)cmd.arg0);
		}
		static char fbuf[1024];
		size_t n = wuji_cpufreq_format_diag(fbuf, sizeof(fbuf));
		usb_ring_puts("\r\n[wuji-cpufreq]\r\n");
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, fbuf, n);
		if (&wuji_psci_idle_mode != nullptr && (const void *)wuji_psci_stats != nullptr) {
			uint64_t wfi = 0, c4 = 0, cl5 = 0, ss3 = 0;
			uint32_t den = 0, err = 0;
			for (unsigned ci = 0; ci < 8U; ci++) {
				wfi += wuji_psci_stats[ci].wfi_cnt;
				c4  += wuji_psci_stats[ci].c4_cnt;
				cl5 += wuji_psci_stats[ci].cl5_cnt;
				ss3 += wuji_psci_stats[ci].ss3_cnt;
				den += wuji_psci_stats[ci].denied_cnt;
				err += wuji_psci_stats[ci].err_cnt;
			}
			char pbuf[192];
			int pn = snprintf(pbuf, sizeof(pbuf),
			    "  PSCI mode=%u rdy=%u osi=%d(%d) c4=%llu cl5=%llu ss3=%llu wfi=%llu den=%u err=%u\r\n",
			    (unsigned)wuji_psci_idle_mode,
			    (&wuji_psci_idle_ready != nullptr) ? (unsigned)wuji_psci_idle_ready : 0U,
			    (&wuji_psci_osi_ok != nullptr) ? (int)wuji_psci_osi_ok : 0,
			    (&wuji_psci_osi_rc != nullptr) ? (int)wuji_psci_osi_rc : -1,
			    (unsigned long long)c4, (unsigned long long)cl5,
			    (unsigned long long)ss3, (unsigned long long)wfi,
			    (unsigned)den, (unsigned)err);
			if (pn > 0) (void)wuji_log_ring_write(&gUsb.ring, pbuf, (size_t)pn);
		}
		break;
	}
	case WUJI_CMD_DISP_DIAG: {
		static char dbuf[1536];
		size_t n = wuji_disp_format_diag(dbuf, sizeof(dbuf));
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, dbuf, n);
		break;
	}
	case WUJI_CMD_BOOT_LOG: {
		static char bbuf[8192];
		size_t n = wuji_boot_log_copy(bbuf, sizeof(bbuf));
		usb_ring_puts("\r\n=== WUJI STICKY BOOT LOG ===\r\n");
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, bbuf, n);
		else usb_ring_puts("(empty)\r\n");
		break;
	}
	case WUJI_CMD_SET_EDGE: {
		int32_t eff = wuji_hid_set_edge_bottom_px(cmd.arg0);
		uint32_t ec = 0U, em = 0U;
		wuji_hid_get_edge_stats(&ec, &em);
		uint32_t le = wuji_hid_get_last_edge_px();
		snprintf(line, sizeof(line), "\r\n[wuji-edge] bottom_px=%d etip=%u/%u last_edge=(%u,%u)\r\n",
		    (int)eff, (unsigned)em, (unsigned)ec, (unsigned)(le >> 16), (unsigned)(le & 0xFFFFU));
		usb_ring_puts(line);
		break;
	}
	case WUJI_CMD_WIFI: {
		if (cmd.arg0 == 1) (void)wuji_wifi_stage1_probe();
		else if (cmd.arg0 == 2) (void)wuji_wifi_stage2_bringup(2U);
		else if (cmd.arg0 == 3) (void)wuji_wifi_stage2_bringup(3U);
		else if (cmd.arg0 == 0) wuji_wifi_stage1_quiesce("cmd");
		else if (cmd.arg0 == 10) {
			(void)wuji_wifi_stage2_scan();
			char sbuf[1024];
			size_t sn = wuji_wifi_stage2_format_scan(sbuf, sizeof(sbuf));
			if (sn > 0U) (void)wuji_log_ring_write(&gUsb.ring, sbuf, sn);
		}
		char wbuf[512];
		size_t n = wuji_wifi_format_status(wbuf, sizeof(wbuf));
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, wbuf, n);
		break;
	}
	case WUJI_CMD_VIB: {
		(void)wuji_haptics_cmd(cmd.text);
		break;
	}
	case WUJI_CMD_AUDIO: {
		(void)wuji_audio_cmd(cmd.text);
		break;
	}
	case WUJI_CMD_ROT: {
		if (cmd.arg0 == 10) {
			wuji_accel_set_live_mode(true);
		} else if (cmd.arg0 >= -1 && cmd.arg0 <= 3) {
			(void)wuji_accel_set_orientation(cmd.arg0);
		}
		char rbuf[192];
		size_t n = wuji_accel_format_status(rbuf, sizeof(rbuf));
		if (n > 0U) {
			(void)wuji_log_ring_write(&gUsb.ring, rbuf, n);
			usb_ring_puts("\r\n");
		}
		break;
	}
	case WUJI_CMD_BT: {
		if (cmd.arg0 == 1) (void)wuji_bt_stage1_probe();
		else if (cmd.arg0 == 2) (void)wuji_bt_bringup(2U);
		else if (cmd.arg0 == 3) (void)wuji_bt_bringup(3U);
		else if (cmd.arg0 == 0) (void)wuji_bt_quiesce("cmd");
		else if (cmd.arg0 == 10) {
			(void)wuji_bt_scan();
			char sbuf[1024];
			size_t sn = wuji_bt_format_scan(sbuf, sizeof(sbuf));
			if (sn > 0U) (void)wuji_log_ring_write(&gUsb.ring, sbuf, sn);
		}
		char bbuf[512];
		size_t n = wuji_bt_format_status(bbuf, sizeof(bbuf));
		if (n > 0U) (void)wuji_log_ring_write(&gUsb.ring, bbuf, n);
		break;
	}
	case WUJI_CMD_ADSP: {
		char abuf[320];
		size_t n = wuji_adsp_format_status(abuf, sizeof(abuf));
		if (n > 0U) {
			(void)wuji_log_ring_write(&gUsb.ring, abuf, n);
			usb_ring_puts("\r\n");
		}
		break;
	}
	case WUJI_CMD_IMU: {
		if (cmd.arg0 >= 0) {
			wuji_sns_imu_set_axis_mask((uint32_t)cmd.arg0);
		}
		char ibuf[512];
		size_t n = wuji_sns_imu_format_status(ibuf, sizeof(ibuf));
		if (n > 0U) {
			(void)wuji_log_ring_write(&gUsb.ring, ibuf, n);
			usb_ring_puts("\r\n");
		}
		n = wuji_gyro_format_status(ibuf, sizeof(ibuf));
		if (n > 0U) {
			(void)wuji_log_ring_write(&gUsb.ring, ibuf, n);
			usb_ring_puts("\r\n");
		}
		break;
	}
	case WUJI_CMD_HELP:
		usb_ring_puts("\r\n[wuji-usb] cmds: h=hb g=perf f=cpufreq 'f <0..2>' disp=fmt/te log=bootlog 'edge <0..100>' 'wifi [0..3|scan]' 'bt [0..3|scan|status]' 'vib [l|r|lr|test|stop]' 'audio [probe|test|vol <0..100>|stop]' 'rot [0..3|off|live]' adsp 'imu [axis <hex>]' t=touch m=matrix p=<us> 'bl [0..4095]' probe BOOTFB! BOOTOS!\r\n");
		break;
	case WUJI_CMD_INVALID:
		usb_ring_puts("\r\n[wuji-usb] invalid cmd (send ? for help)\r\n");
		break;
	default:
		break;
	}
}

/* --- DWC3 Event Processing --- */
static void
dwc3_handle_ep_event(uint32_t ev)
{
	uint8_t phys_ep  = (uint8_t)((ev >> 1) & 0x1FU);
	uint8_t evt_type = (uint8_t)((ev >> 6) & 0xFU);

	if (phys_ep == WUJI_USB_EP0_OUT_PHYS || phys_ep == WUJI_USB_EP0_IN_PHYS) {
		if (evt_type == 1U /* XFERCOMPLETE */) {
			if (phys_ep == WUJI_USB_EP0_OUT_PHYS && gUsb.ep0Phase == kEp0Setup) {
				dma_inval(gUsb.dmaVirt + kSetupBufOff, 64U);
				struct wuji_usb_setup_pkt req;
				struct wuji_ep0_result res;
				wuji_usb_parse_setup(gUsb.dmaVirt + kSetupBufOff, &req);
				wuji_usb_cdc_handle_setup(&gUsb.cdc, &req, &res);

				if (gUsb.cdc.set_addr_pending) {
					uint32_t dcfg = mmio_rd32(gUsb.dwc, kDwc3Dcfg);
					dcfg = (dcfg & ~(0x7FU << 3)) | ((uint32_t)(gUsb.cdc.address & 0x7FU) << 3);
					mmio_wr32(gUsb.dwc, kDwc3Dcfg, dcfg);
				}
				if (gUsb.cdc.set_cfg_changed) {
					dwc3_apply_configuration(gUsb.cdc.configured != 0U);
				}
				if (gUsb.cdc.dtr_rose) {
					sync_xnu_msgbuf_to_ring();
					usb_ring_puts("\r\n=== Wuji SM8850 XNU USB CDC-ACM Console Ready (h/t/m/c/e/a/r/BOOTFB!/?) ===\r\n");
				}

				if (res.action == WUJI_EP0_STALL) {
					(void)dwc3_ep_cmd(WUJI_USB_EP0_OUT_PHYS, kDepCmdSetStall, 0U, 0U, 0U, nullptr);
					dwc3_arm_ep0_setup();
				} else if (res.action == WUJI_EP0_STATUS_IN) {
					gUsb.ep0Phase = kEp0WaitStatus2In;
				} else if (res.action == WUJI_EP0_DATA_IN) {
					memcpy(gUsb.dmaVirt + kEp0DataBufOff, res.data, res.length);
					dma_clean(gUsb.dmaVirt + kEp0DataBufOff, res.length);
					gUsb.ep0Phase = kEp0DataIn;
					(void)dwc3_start_trb(WUJI_USB_EP0_IN_PHYS, kTrbEp0InOff,
					                     gUsb.dmaPhys + kEp0DataBufOff, res.length,
					                     DWC3_TRBCTL_CTRL_DATA,
					                     DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC,
					                     &gUsb.ep0InRsc);
				} else if (res.action == WUJI_EP0_DATA_OUT) {
					/* DWC3 rule: OUT TRB length must be multiple of EP0 MPS (64B) */
					uint32_t rlen = ((uint32_t)res.length + 63U) & ~63U;
					if (rlen == 0U) rlen = 64U;
					dma_inval(gUsb.dmaVirt + kEp0DataBufOff, rlen);
					gUsb.ep0Phase = kEp0DataOut;
					(void)dwc3_start_trb(WUJI_USB_EP0_OUT_PHYS, kTrbEp0OutOff,
					                     gUsb.dmaPhys + kEp0DataBufOff, rlen,
					                     DWC3_TRBCTL_CTRL_DATA,
					                     DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_ISP_IMI,
					                     &gUsb.ep0OutRsc);
				}
			} else if (phys_ep == WUJI_USB_EP0_IN_PHYS && gUsb.ep0Phase == kEp0DataIn) {
				gUsb.ep0Phase = kEp0WaitStatus3Out;
			} else if (phys_ep == WUJI_USB_EP0_OUT_PHYS && gUsb.ep0Phase == kEp0DataOut) {
				dma_inval(gUsb.dmaVirt + kEp0DataBufOff, 64U);
				(void)wuji_usb_cdc_handle_data_out(&gUsb.cdc, gUsb.dmaVirt + kEp0DataBufOff, gUsb.cdc.pending_out_len);
				gUsb.ep0Phase = kEp0WaitStatus3In;
			} else if ((phys_ep == WUJI_USB_EP0_IN_PHYS  && (gUsb.ep0Phase == kEp0Status2In || gUsb.ep0Phase == kEp0Status3In)) ||
			           (phys_ep == WUJI_USB_EP0_OUT_PHYS && gUsb.ep0Phase == kEp0Status3Out)) {
				dwc3_arm_ep0_setup();
			}
		} else if (evt_type == 3U /* XFERNOTREADY */) {
			if (phys_ep == WUJI_USB_EP0_IN_PHYS && gUsb.ep0Phase == kEp0WaitStatus2In) {
				gUsb.ep0Phase = kEp0Status2In;
				(void)dwc3_start_trb(WUJI_USB_EP0_IN_PHYS, kTrbEp0InOff,
				                     gUsb.dmaPhys + kEp0DataBufOff, 0U,
				                     DWC3_TRBCTL_CTRL_STATUS2,
				                     DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC,
				                     &gUsb.ep0InRsc);
			} else if (phys_ep == WUJI_USB_EP0_IN_PHYS && gUsb.ep0Phase == kEp0WaitStatus3In) {
				gUsb.ep0Phase = kEp0Status3In;
				(void)dwc3_start_trb(WUJI_USB_EP0_IN_PHYS, kTrbEp0InOff,
				                     gUsb.dmaPhys + kEp0DataBufOff, 0U,
				                     DWC3_TRBCTL_CTRL_STATUS3,
				                     DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC,
				                     &gUsb.ep0InRsc);
			} else if (phys_ep == WUJI_USB_EP0_OUT_PHYS && gUsb.ep0Phase == kEp0WaitStatus3Out) {
				gUsb.ep0Phase = kEp0Status3Out;
				(void)dwc3_start_trb(WUJI_USB_EP0_OUT_PHYS, kTrbEp0OutOff,
				                     gUsb.dmaPhys + kEp0DataBufOff, 0U,
				                     DWC3_TRBCTL_CTRL_STATUS3,
				                     DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC,
				                     &gUsb.ep0OutRsc);
			}
		}
		return;
	}

	if (phys_ep == WUJI_USB_EP_BLK_IN_PHYS && evt_type == 1U /* XFERCOMPLETE */) {
		gUsb.bulkInBusy = false;
		gUsb.bulkInRsc = 0U;
		__atomic_fetch_add(&gUsb.txBytes, gUsb.bulkInReqLen, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gUsb.txPkts, 1U, __ATOMIC_RELAXED);
		dwc3_try_kick_bulk_in();
		return;
	}

	if (phys_ep == WUJI_USB_EP_BLK_OUT_PHYS && evt_type == 1U /* XFERCOMPLETE */) {
		gUsb.bulkOutArmed = false;
		gUsb.bulkOutRsc = 0U;
		struct wuji_dwc3_trb *trb = reinterpret_cast<struct wuji_dwc3_trb *>(gUsb.dmaVirt + kTrbBulkOutOff);
		dma_inval(trb, sizeof(*trb));
		uint32_t rem = trb->size & 0x00FFFFFFU;
		uint32_t got = (rem <= gUsb.bulkOutReqLen) ? (gUsb.bulkOutReqLen - rem) : 0U;
		uint8_t local_rx[64];
		uint32_t copy_n = (got > sizeof(local_rx)) ? (uint32_t)sizeof(local_rx) : got;
		if (copy_n > 0U) {
			dma_inval(gUsb.dmaVirt + kBulkOutBufOff, copy_n);
			memcpy(local_rx, gUsb.dmaVirt + kBulkOutBufOff, copy_n);
		}
		/* Re-arm Bulk OUT IMMEDIATELY before running commands or flushing TX -> zero Write() timeout! */
		dwc3_arm_bulk_out();
		if (copy_n > 0U) {
			gUsb.txForceEn = true;
			__atomic_fetch_add(&gUsb.rxBytes, got, __ATOMIC_RELAXED);
			for (uint32_t i = 0; i < copy_n; i++) {
				usb_handle_console_cmd((char)local_rx[i]);
			}
		}
		dwc3_try_kick_bulk_in();
	}
}

static void
dwc3_handle_dev_event(uint32_t ev)
{
	uint8_t evt_type = (uint8_t)((ev >> 8) & 0xFU);
	if (evt_type == 1U /* USBRST */) {
		dwc3_apply_configuration(false);
		wuji_usb_cdc_state_reset(&gUsb.cdc);
		gUsb.txForceEn = false;
		uint32_t dcfg = mmio_rd32(gUsb.dwc, kDwc3Dcfg);
		mmio_wr32(gUsb.dwc, kDwc3Dcfg, dcfg & ~(0x7FU << 3)); /* addr = 0 */
		if (gUsb.ep0Phase != kEp0Setup) {
			dwc3_arm_ep0_setup();
		}
	} else if (evt_type == 2U /* CONNECTDONE */) {
		uint32_t dsts = mmio_rd32(gUsb.dwc, kDwc3Dsts);
		gUsb.lastDsts = dsts;
		uint32_t spd = dsts & 0x7U; /* 0=HS, 1=FS */
		gUsb.cdc.high_speed = (spd == 0U) ? 1U : 0U;
		(void)dwc3_config_ep(WUJI_USB_EP0_OUT_PHYS, 0U, 64U, 0U, 0U, true, true);
		(void)dwc3_config_ep(WUJI_USB_EP0_IN_PHYS,  0U, 64U, 0U, 0U, true, true);
	} else if (evt_type == 0U /* DISCONN */) {
		dwc3_apply_configuration(false);
		wuji_usb_cdc_state_reset(&gUsb.cdc);
		gUsb.txForceEn = false;
	}
}

static void
wuji_usb_poll_cb(thread_call_param_t, thread_call_param_t)
{
	if (!gUsb.dwc || gUsb.stage < 5U) return;

	/* 1. Pull any new XNU printf() bytes from msgbufp into our 64 KiB log ring */
	sync_xnu_msgbuf_to_ring();

	/* 2. Drain DWC3 Event Buffer 0 */
	uint32_t cnt = mmio_rd32(gUsb.dwc, kDwc3GevntCount0) & 0xFFFCU;
	bool active = (cnt > 0U);
	if (cnt > 0U) {
		if (cnt > kEvtBufSize) cnt = kEvtBufSize;
		dma_inval(gUsb.dmaVirt + kEvtBufOff, kEvtBufSize);
		uint32_t nwords = cnt / 4U;
		for (uint32_t i = 0; i < nwords; i++) {
			uint32_t ev = *reinterpret_cast<const uint32_t *>(gUsb.dmaVirt + kEvtBufOff + gUsb.evtOff);
			gUsb.evtOff = (gUsb.evtOff + 4U) & (kEvtBufSize - 1U);
			__atomic_fetch_add(&gUsb.evtCount, 1U, __ATOMIC_RELAXED);
			if (ev & 1U) {
				dwc3_handle_dev_event(ev);
			} else {
				dwc3_handle_ep_event(ev);
			}
		}
		mmio_wr32(gUsb.dwc, kDwc3GevntCount0, cnt);
	}
	gUsb.lastDsts = mmio_rd32(gUsb.dwc, kDwc3Dsts);

	/* 3. Stream queued logs over Bulk IN if host opened COM port */
	if (gUsb.cdc.configured && (gUsb.cdc.dtr || gUsb.txForceEn) && !gUsb.bulkInBusy &&
	    wuji_log_ring_available(&gUsb.ring) > 0U) {
		dwc3_try_kick_bulk_in();
		active = true;
	}

	if (gUsb.pollCall) {
		uint64_t dl = 0;
		uint32_t ms = (active || gUsb.bulkInBusy) ? 2U : (gUsb.cdc.configured ? 5U : 8U);
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gUsb.pollCall, dl);
	}
}

/* --- Main Staged Safe Probe (U1 -> U2 -> U3 -> U4 -> U5) --- */
static void
wuji_usb_cdc_probe(void)
{
	if (__atomic_exchange_n(&gUsb.started, 1U, __ATOMIC_ACQ_REL) != 0U) return;

	unsigned native_usb = 0U;
	if (PE_parse_boot_argn("usb", &native_usb, sizeof(native_usb)) && native_usb != 0U) {
		printf("wuji: usb-cdc: yielding DWC3 to native AppleUSBXDCI (usb=%u)\n", native_usb);
		return;
	}
	unsigned en = 1U;
	if (PE_parse_boot_argn("wuji-usb-cdc", &en, sizeof(en)) && en == 0U) {
		printf("wuji: usb: disabled by boot-arg\n");
		return;
	}
	wuji_log_ring_init(&gUsb.ring);
	wuji_usb_cdc_state_init(&gUsb.cdc);
	wuji_usb_cmd_parser_init(&gUsb.cmdParser);

	if (!stage_u1_gcc_usb_clocks()) return;
	if (!stage_u2_smmu_and_dma()) return;

	/* U3: Map DWC3 + QSCRATCH and read GSNPSID */
	printf("wuji: usb: U3 gsnpsid\n");
	gUsb.stage = 3U;
	gUsb.dwcMap = map_phys_nc(kDwc3Base, kDwc3Size, &gUsb.dwc);
	if (!gUsb.dwcMap || !gUsb.dwc) {
		gUsb.errCode = 5U;
		return;
	}
	gUsb.gsnpsid  = mmio_rd32(gUsb.dwc, kDwc3Gsnpsid);
	gUsb.lastDsts = mmio_rd32(gUsb.dwc, kDwc3Dsts);
	uint32_t id_hi = gUsb.gsnpsid >> 16;
	if (id_hi != 0x5533U && id_hi != 0x3331U && id_hi != 0x3332U) {
		printf("wuji: usb: U3 bad gsnpsid=0x%08x - abort\n", gUsb.gsnpsid);
		gUsb.errCode = 6U;
		return;
	}
	printf("wuji: usb: U3 ok id=0x%08x dsts=0x%08x\n", gUsb.gsnpsid, gUsb.lastDsts);

	/* U4: Non-destructive High-Speed Only Warm Attach (preserves UEFI M31 eUSB2 PHY + PTN3222!) */
	printf("wuji: usb: U4 dwc3_init\n");
	gUsb.stage = 4U;

	/* QSCRATCH utmi-as-pipe (verified dwc3-msm.ko 0x8a00..0x8a60) + HS VBUS override (0xa538..0xa5d8) */
	uint32_t qgen = mmio_rd32(gUsb.dwc, kQscratchGenCfg);
	mmio_wr32(gUsb.dwc, kQscratchGenCfg, qgen | 0x100U); /* PIPE_UTMI_CLK_DIS */
	IODelay(100);
	qgen = mmio_rd32(gUsb.dwc, kQscratchGenCfg);
	mmio_wr32(gUsb.dwc, kQscratchGenCfg, (qgen | 0x9U) & ~0x2U); /* PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW, DBM=0 */
	IODelay(100);
	qgen = mmio_rd32(gUsb.dwc, kQscratchGenCfg);
	mmio_wr32(gUsb.dwc, kQscratchGenCfg, qgen & ~0x100U); /* re-enable UTMI-as-PIPE clock */
	gUsb.genCfgSnap = mmio_rd32(gUsb.dwc, kQscratchGenCfg);

	uint32_t qhs = mmio_rd32(gUsb.dwc, kQscratchHsPhyCtrl);
	mmio_wr32(gUsb.dwc, kQscratchHsPhyCtrl, qhs | (1U << 20) | (1U << 23)); /* UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL */
	gUsb.hsPhySnap = mmio_rd32(gUsb.dwc, kQscratchHsPhyCtrl);

	uint32_t qss = mmio_rd32(gUsb.dwc, kQscratchSsPhyCtrl);
	mmio_wr32(gUsb.dwc, kQscratchSsPhyCtrl, qss & ~(1U << 24)); /* clear SS LANE0_PWR_PRESENT */

	/* Cleanly halt old UEFI Fastboot session so Windows drops Fastboot and re-enumerates CDC-ACM */
	uint32_t dctl = mmio_rd32(gUsb.dwc, kDwc3Dctl);
	mmio_wr32(gUsb.dwc, kDwc3Dctl, dctl & ~(1U << 31));
	for (unsigned i = 0; i < 50000U; i++) {
		if ((mmio_rd32(gUsb.dwc, kDwc3Dsts) & (1U << 22)) != 0U) break;
		IODelay(1);
	}
	IOSleep(25); /* Give host USB hub >= 25 ms SE0 disconnect window */

	/* Soft-reset DWC3 device core ONLY (DCTL.CSFTRST bit 30) — never touches M31 eUSB2 PHY! */
	mmio_wr32(gUsb.dwc, kDwc3Dctl, (1U << 30));
	bool rst_done = false;
	for (unsigned i = 0; i < 50000U; i++) {
		if ((mmio_rd32(gUsb.dwc, kDwc3Dctl) & (1U << 30)) == 0U) {
			rst_done = true;
			break;
		}
		IODelay(1);
	}
	if (!rst_done) {
		printf("wuji: usb: U4 CSFTRST timeout - abort\n");
		gUsb.errCode = 7U;
		return;
	}

	/* Device mode + disable clock gating & PHY suspend (matches canoe_v2.dts quirks) */
	uint32_t gctl = mmio_rd32(gUsb.dwc, kDwc3Gctl);
	gctl = (gctl & ~(3U << 12)) | (2U << 12) | 1U; /* PRTCAPDIR=Device(2), DSBLCLKGTNG=1 */
	mmio_wr32(gUsb.dwc, kDwc3Gctl, gctl);
	mmio_wr32(gUsb.dwc, kDwc3Gusb2PhyCfg0, mmio_rd32(gUsb.dwc, kDwc3Gusb2PhyCfg0) & ~((1U << 6) | (1U << 8)));
	mmio_wr32(gUsb.dwc, kDwc3Gusb3PipeCtl0, mmio_rd32(gUsb.dwc, kDwc3Gusb3PipeCtl0) & ~(1U << 17));

	/* Program Event Buffer 0 (masked for clean polling) */
	uint64_t evt_pa = gUsb.dmaPhys + kEvtBufOff;
	gUsb.evtOff = 0U;
	mmio_wr32(gUsb.dwc, kDwc3GevntAdrLo0, (uint32_t)(evt_pa & 0xFFFFFFFFULL));
	mmio_wr32(gUsb.dwc, kDwc3GevntAdrHi0, (uint32_t)(evt_pa >> 32));
	mmio_wr32(gUsb.dwc, kDwc3GevntSiz0,   (uint32_t)kEvtBufSize | (1U << 31));
	mmio_wr32(gUsb.dwc, kDwc3GevntCount0, 0U);

	/* DCFG: High-Speed Only (DEVSPD=0), addr=0, NUMP=4 */
	uint32_t dcfg = mmio_rd32(gUsb.dwc, kDwc3Dcfg);
	dcfg = (dcfg & ~((7U << 0) | (0x7FU << 3) | (0x1FU << 17))) | (0U << 0) | (4U << 17);
	mmio_wr32(gUsb.dwc, kDwc3Dcfg, dcfg);
	mmio_wr32(gUsb.dwc, kDwc3Devten, (1U << 0) | (1U << 1) | (1U << 2)); /* DISCONN | USBRST | CONNECTDONE */

	/* Initialize EP0 OUT (phys 0) & EP0 IN (phys 1) */
	if (!dwc3_ep_cmd(WUJI_USB_EP0_OUT_PHYS, kDepCmdStartCfg, 0U, 0U, 0U, nullptr) ||
	    !dwc3_config_ep(WUJI_USB_EP0_OUT_PHYS, 0U, 64U, 0U, 0U, true, false) ||
	    !dwc3_config_ep(WUJI_USB_EP0_IN_PHYS,  0U, 64U, 0U, 0U, true, false)) {
		printf("wuji: usb: U4 EP0 config failed - abort\n");
		gUsb.errCode = 8U;
		return;
	}
	mmio_wr32(gUsb.dwc, kDwc3Dalepena, 0x3U);
	dwc3_arm_ep0_setup();

	/* U5: Assert DCTL.RUN_STOP and start poll loop */
	printf("wuji: usb: U5 run_stop\n");
	gUsb.stage = 5U;
	mmio_wr32(gUsb.dwc, kDwc3Dctl, mmio_rd32(gUsb.dwc, kDwc3Dctl) | (1U << 31));
	gUsb.lastDsts = mmio_rd32(gUsb.dwc, kDwc3Dsts);
	sync_xnu_msgbuf_to_ring();

	gUsb.pollCall = thread_call_allocate(wuji_usb_poll_cb, nullptr);
	if (gUsb.pollCall) {
		uint64_t dl = 0;
		clock_interval_to_deadline(5U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gUsb.pollCall, dl);
	}
}

/*
 * --- usbmux diagnostic console (fix12) ---
 * With usb>=1 the DWC3 belongs to Apple's AppleUSBXDCI and the COM4 CDC console is gone. The same log ring
 * and command set are then served on a loopback TCP port (boot-arg wuji-diag-port=<port>), which a USB host
 * reaches through AppleUSBDeviceMux (usbmux Connect to that port). It needs neither lockdownd nor pairing:
 * the kernel message buffer and BOOTFB!/BOOTOS! stay reachable while user space is broken.
 * Loopback only; off unless the boot argument is present.
 */
static volatile uint32_t gDiagTcpSched = 0U;
static volatile uint32_t gDiagTcpSessions = 0U;

/* BSD socket address layouts (stable ABI), kept local so this file needs no netinet headers. */
struct wuji_sockaddr_in {
	uint8_t  len;
	uint8_t  family;
	uint16_t port;      /* network order */
	uint32_t addr;      /* network order */
	uint8_t  zero[8];
};
struct wuji_sockaddr_in6 {
	uint8_t  len;
	uint8_t  family;
	uint16_t port;      /* network order */
	uint32_t flowinfo;
	uint8_t  addr[16];
	uint32_t scope_id;
};
static_assert(sizeof(wuji_sockaddr_in) == 16, "sockaddr_in layout");
static_assert(sizeof(wuji_sockaddr_in6) == 28, "sockaddr_in6 layout");
static constexpr int kDiagIpProtoTcp = 6;

static bool
diag_tcp_send_all(socket_t so, const char *data, size_t len)
{
	while (len > 0U) {
		struct iovec iov;
		iov.iov_base = const_cast<char *>(data);
		iov.iov_len = len;
		struct msghdr msg = {};
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		size_t sent = 0;
		if (sock_send(so, &msg, 0, &sent) != 0 || sent == 0U || sent > len) {
			return false;
		}
		data += sent;
		len -= sent;
	}
	return true;
}

static void
diag_tcp_session(socket_t so)
{
	static char tx[4096];
	/* Every client starts with the newest 48 KiB of the kernel message buffer. */
	while (wuji_log_ring_read(&gUsb.ring, tx, sizeof(tx)) > 0U) {
	}
	gUsb.msgSynced = false;
	sync_xnu_msgbuf_to_ring();
	usb_ring_puts("\r\n[wuji-diag] kernel console over usbmux; send ? for commands\r\n");
	for (;;) {
		sync_xnu_msgbuf_to_ring();
		size_t n;
		while ((n = wuji_log_ring_read(&gUsb.ring, tx, sizeof(tx))) > 0U) {
			if (!diag_tcp_send_all(so, tx, n)) {
				return;
			}
		}
		char rx[64];
		struct iovec iov;
		iov.iov_base = rx;
		iov.iov_len = sizeof(rx);
		struct msghdr msg = {};
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		size_t got = 0;
		const errno_t e = sock_receive(so, &msg, MSG_DONTWAIT, &got);
		if (e == 0) {
			if (got == 0U || got > sizeof(rx)) {
				return; /* peer closed */
			}
			for (size_t i = 0; i < got; i++) {
				usb_handle_console_cmd(rx[i]);
			}
			continue;
		}
		if (e != EWOULDBLOCK && e != EINTR) {
			return;
		}
		IOSleep(20);
	}
}

static socket_t
diag_tcp_listen(bool v6, uint16_t port, errno_t *error_out)
{
	socket_t so = nullptr;
	errno_t e = sock_socket(v6 ? PF_INET6 : PF_INET, SOCK_STREAM, kDiagIpProtoTcp, nullptr, nullptr, &so);
	if (e == 0 && so) {
		int one = 1;
		(void)sock_setsockopt(so, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (v6) {
			wuji_sockaddr_in6 sin6 = {};
			sin6.len = sizeof(sin6);
			sin6.family = AF_INET6;
			sin6.port = OSSwapHostToBigInt16(port);
			sin6.addr[15] = 1; /* ::1 */
			e = sock_bind(so, reinterpret_cast<const struct sockaddr *>(&sin6));
		} else {
			wuji_sockaddr_in sin = {};
			sin.len = sizeof(sin);
			sin.family = AF_INET;
			sin.port = OSSwapHostToBigInt16(port);
			sin.addr = OSSwapHostToBigInt32(0x7F000001U); /* 127.0.0.1 */
			e = sock_bind(so, reinterpret_cast<const struct sockaddr *>(&sin));
		}
		if (e == 0) {
			e = sock_listen(so, 2);
		}
		if (e != 0) {
			sock_close(so);
			so = nullptr;
		}
	} else {
		so = nullptr;
	}
	if (error_out) *error_out = e;
	return so;
}

static void
wuji_diag_tcp_thread(void *, wait_result_t)
{
	unsigned port = 0U;
	(void)PE_parse_boot_argn("wuji-diag-port", &port, sizeof(port));
	if (port == 0U || port > 65535U) {
		thread_terminate(current_thread());
		return;
	}
	wuji_log_ring_init(&gUsb.ring);
	wuji_usb_cmd_parser_init(&gUsb.cmdParser);

	/* lo0 gets its addresses from user space, so the binds fail until launchd has run: keep trying. */
	socket_t listeners[2] = { nullptr, nullptr };
	for (unsigned attempt = 0U; !listeners[0] && !listeners[1]; attempt++) {
		IOSleep(attempt < 120U ? 500U : 5000U);
		errno_t e4 = 0, e6 = 0;
		listeners[0] = diag_tcp_listen(false, (uint16_t)port, &e4);
		listeners[1] = diag_tcp_listen(true, (uint16_t)port, &e6);
		if (!listeners[0] && !listeners[1] && (attempt % 40U) == 0U) {
			printf("wuji: diag: bind loopback:%u -> v4=%d v6=%d (retrying)\n", port, (int)e4, (int)e6);
		}
	}
	printf("wuji: diag: kernel console on loopback:%u (v4=%u v6=%u), reach it with usbmux Connect\n",
	    port, listeners[0] ? 1U : 0U, listeners[1] ? 1U : 0U);
	wuji_boot_log("wuji: diag: kernel console on loopback:%u (v4=%u v6=%u)\r\n",
	    port, listeners[0] ? 1U : 0U, listeners[1] ? 1U : 0U);

	for (;;) {
		bool served = false;
		for (unsigned i = 0U; i < 2U; i++) {
			if (!listeners[i]) continue;
			socket_t client = nullptr;
			if (sock_accept(listeners[i], nullptr, 0, MSG_DONTWAIT, nullptr, nullptr, &client) != 0 || !client) {
				continue;
			}
			__atomic_fetch_add(&gDiagTcpSessions, 1U, __ATOMIC_RELAXED);
			diag_tcp_session(client);
			(void)sock_shutdown(client, SHUT_RDWR);
			sock_close(client);
			served = true;
		}
		if (!served) {
			IOSleep(100);
		}
	}
}

static void
wuji_diag_tcp_schedule(void)
{
	unsigned port = 0U;
	if (!PE_parse_boot_argn("wuji-diag-port", &port, sizeof(port)) || port == 0U) return;
	if (__atomic_exchange_n(&gDiagTcpSched, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	thread_t thread = nullptr;
	if (kernel_thread_start(wuji_diag_tcp_thread, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static thread_call_t gUsbProbeCall = nullptr;
static volatile uint32_t gUsbProbeSched = 0U;

static void
wuji_usb_probe_thread(thread_call_param_t, thread_call_param_t)
{
	wuji_usb_cdc_probe();
}

extern "C" {

void
wuji_usb_cdc_schedule_probe(void)
{
	wuji_wifi_init();
	wuji_bt_init();
	unsigned native_usb = 0U;
	if (PE_parse_boot_argn("usb", &native_usb, sizeof(native_usb)) && native_usb != 0U) {
		/* AppleUSBXDCI owns the DWC3: serve the same console through usbmux instead (wuji-diag-port). */
		wuji_diag_tcp_schedule();
		return;
	}
	if (__atomic_exchange_n(&gUsbProbeSched, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	unsigned delay_ms = 12000U; /* 12s: safe post-UFS/APFS bring-up, 3s before touch SMMU probe */
	(void)PE_parse_boot_argn("wuji-usb-delay", &delay_ms, sizeof(delay_ms));
	gUsbProbeCall = thread_call_allocate(wuji_usb_probe_thread, nullptr);
	if (gUsbProbeCall) {
		uint64_t dl = 0;
		clock_interval_to_deadline(delay_ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gUsbProbeCall, dl);
	}
}

void
wuji_usb_log(const char *fmt, ...)
{
	if (!fmt) return;
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	usb_ring_puts(buf);
}

void
wuji_usb_cdc_dump_summary(void)
{
	printf("wuji: usb-cdc: st=%u smmu=%d/%d id=0x%08x dsts=0x%08x cfg=%u dtr=%u tx=%u/%u err=%u\n",
	    (unsigned)gUsb.stage,
	    (int)gUsb.smmuSlot, (int)gUsb.smmuBank,
	    gUsb.gsnpsid, gUsb.lastDsts,
	    (unsigned)gUsb.cdc.configured, (unsigned)gUsb.cdc.dtr,
	    (unsigned)__atomic_load_n(&gUsb.txBytes, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gUsb.txPkts, __ATOMIC_RELAXED),
	    (unsigned)gUsb.errCode);
}

}
