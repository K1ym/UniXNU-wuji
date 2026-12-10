// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850 / TB324ZC / qcom,canoe) Native AppleUSBXDCI Device Controller (fix11).
//
// Reuses the proven SM8850 USB 2.0 High-Speed hardware bring-up (GCC clocks + TCSR refclk +
// UEFI-initialized M31 eUSB2 PHY & NXP PTN3222 repeater + QSCRATCH UTMI-as-PIPE & HS VBUS
// override) and binds Apple's unmodified AppleUSBXDCI / IOUSBDeviceFamily / AppleUSBDeviceMux
// stack via:
//   - Register window : 0x0A60C000 (size 0x1000, DWC3 global/device regs)
//   - Interrupt       : GICv3 SPI INTID 165 Level (133 + 32, verified live /proc/interrupts)
//   - Coherent DMA    : apps-smmu@15000000 SID 0x40 -> Stage-1 WB-IS identity map (reusing UEFI SMR)
//
// Gated behind boot-arg `usb=1` (or `usb=2` for verbose periodic telemetry); `usb=0` leaves
// DWC3 exclusively to wuji_usb_cdc.cpp (COM4 serial console).
#include "OriginalUsbXdciABI.h"
#include "wuji_usb_xdci_proto.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);

/*
 * Runtime telemetry matching UniXNU/QcomDwc3 layout:
 *  [0]  stage (negative = failed step, 9 = HW ready, 12 = published & started)
 *  [1]  GSNPSID
 *  [2]  GHWPARAMS0   [3] GHWPARAMS3   [4] GHWPARAMS7
 *  [5]  GDSC USB30   [6] PIPE clk src
 *  [7]  SMMU slot | (bank << 16) | (reused_slot << 31)
 *  [10] QSCRATCH HS_PHY_CTRL after vbusOverride
 *  [11] GIC INTID 165 interrupt count
 *  [12] powerOn calls  [13] powerOff calls  [14] controllerReset result
 *  [15] DSTS at powerOn  [16] DCFG after reset  [17] GCTL after reset  [18] GUSB2PHYCFG
 *  [19] AppleUSBXDCI::start result  [20] changePowerStateTo(4) result  [21] kext load result
 *  [22] GSBUSCFG0  [23] GSBUSCFG1  [24] GUCTL1  [25] SMMU global GFSR
 *  [26] live DSTS  [27] DALEPENA  [28] GEVNTCOUNT  [29] EP0 OUT DEPCMD  [30] SMMU CB FSR  [31] GEVNTSIZ
 */
volatile uint32_t native_usb_stats[54];
}

namespace {

/* Verified SM8850 (TB324ZC) physical addresses */
constexpr uint64_t kCoreBase         = 0x0A600000ULL;
constexpr uint64_t kAppleWindow      = kCoreBase + 0xC000ULL;
constexpr uint64_t kQscratchPage     = 0x0A6F8000ULL;
constexpr uint32_t kQscratchOff      = 0x00000800U; /* 0x0A6F8800 */
constexpr uint64_t kGccBase          = 0x00100000ULL;
constexpr uint64_t kGccMapSize       = 0x00040000ULL;
constexpr uint64_t kTcsrPage         = 0x01FD5000ULL;
constexpr uint32_t kTcsrUsb2RefOff   = 0x0000005CU;
constexpr uint64_t kAppsSmmuBase     = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize     = 0x00100000ULL;

/* Verified SM8850 GCC USB30_PRIM registers (gcc-canoe.ko) */
constexpr uint32_t kGccUsbGdsc       = 0x00039004U;
constexpr uint32_t kGccUsbMasterCbcr = 0x00039018U;
constexpr uint32_t kGccUsbSleepCbcr  = 0x00039028U;
constexpr uint32_t kGccUsbUtmiCbcr   = 0x0003902CU;
constexpr uint32_t kGccUsbPipeCbcr   = 0x00039070U;
constexpr uint32_t kGccUsbPipeClkSrc = 0x00039074U;
constexpr uint32_t kGccUsbCfgNocCbcr = 0x00039090U;
constexpr uint32_t kGccUsbAggreCbcr  = 0x00039094U;

/* Verified SM8850 QSCRATCH offsets (dwc3-msm.ko) */
constexpr uint32_t kQsGenCfg         = 0x08U;
constexpr uint32_t kQsHsPhyCtrl      = 0x10U;
constexpr uint32_t kQsSsPhyCtrl      = 0x30U;

/* Verified SM8850 IRQ & SMMU Stream ID */
constexpr uint32_t kUsbIrq           = 133U + 32U; /* GICv3 INTID 165 Level */
constexpr uint32_t kUsbSmmuSid       = 0x00000040U;

/* ARM SMMU-500 context bank offsets */
constexpr uint32_t kCbSctlr          = 0x000U;
constexpr uint32_t kCbTcr2           = 0x010U;
constexpr uint32_t kCbTtbr0          = 0x020U;
constexpr uint32_t kCbTtbr1          = 0x028U;
constexpr uint32_t kCbTcr            = 0x030U;
constexpr uint32_t kCbMair0          = 0x038U;
constexpr uint32_t kCbMair1          = 0x03CU;
constexpr uint32_t kCbFsr            = 0x058U;
constexpr uint32_t kCbTlbiAsid       = 0x610U;
constexpr uint32_t kCbTlbSync        = 0x7F0U;
constexpr uint32_t kCbTlbStatus      = 0x7F4U;

struct Region {
	IOMemoryMap       *map;
	volatile uint32_t *va;
};

Region gScratch = {};
Region gSmmu    = {};
IOBufferMemoryDescriptor *gSmmuTable = nullptr;
uint32_t gSmmuBank  = 0U;
uint32_t gSmmuPages = 0U;

static inline void
barrier(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline void
setStage(int v)
{
	native_usb_stats[0] = (uint32_t)v;
}

static bool
mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
	IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
	r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	OSSafeReleaseNULL(d);
	r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
	return r.va != nullptr;
}

/* Stage U1: Verify/enable SM8850 USB GDSC, TCSR refclk, HS-only PIPE pseudo-clock, and 5 core CBCRs.
 * Does NOT reset M31 eUSB2 PHY or PTN3222 repeater (UEFI already initialized the HS link). */
static bool
enableSm8850Clocks(void)
{
	Region tcsr = {};
	if (mapRegion(tcsr, kTcsrPage, 0x1000ULL)) {
		uint32_t r = tcsr.va[kTcsrUsb2RefOff / 4U];
		if ((r & 1U) == 0U) {
			tcsr.va[kTcsrUsb2RefOff / 4U] = r | 1U;
			barrier();
		}
		tcsr.map->release();
	}

	Region gcc = {};
	if (!mapRegion(gcc, kGccBase, kGccMapSize)) {
		return false;
	}

	/* 1. Check / power on gcc_usb30_prim_gdsc (0x39004, bit 31 PWR_ON) */
	uint32_t gdsc = gcc.va[kGccUsbGdsc / 4U];
	if ((gdsc & (1U << 31)) == 0U) {
		gcc.va[kGccUsbGdsc / 4U] = gdsc & ~1U;
		barrier();
		for (unsigned i = 0; i < 10000U; i++) {
			gdsc = gcc.va[kGccUsbGdsc / 4U];
			if ((gdsc & (1U << 31)) != 0U) break;
			IODelay(1);
		}
	}
	native_usb_stats[5] = gdsc;
	if ((gdsc & (1U << 31)) == 0U) {
		gcc.map->release();
		return false;
	}

	/* 2. Switch PIPE clock source to bi_tcxo pseudo-clock (cfg=2, verified gcc-canoe.ko) for HS-only */
	gcc.va[kGccUsbPipeClkSrc / 4U] = 2U;
	barrier();
	native_usb_stats[6] = gcc.va[kGccUsbPipeClkSrc / 4U];
	gcc.va[kGccUsbPipeCbcr / 4U] = gcc.va[kGccUsbPipeCbcr / 4U] | 1U;
	barrier();

	/* 3. Enable & verify all 5 core CBCRs */
	static const uint32_t kCbcrs[5] = {
		kGccUsbMasterCbcr, kGccUsbCfgNocCbcr, kGccUsbAggreCbcr, kGccUsbUtmiCbcr, kGccUsbSleepCbcr
	};
	for (unsigned k = 0; k < 5U; k++) {
		uint32_t v = gcc.va[kCbcrs[k] / 4U];
		if ((v & 1U) == 0U) {
			gcc.va[kCbcrs[k] / 4U] = v | 1U;
		}
	}
	barrier();

	uint32_t fail = 0x1FU;
	for (unsigned t = 0; t < 2000U; t++) {
		fail = 0U;
		for (unsigned k = 0; k < 5U; k++) {
			if ((gcc.va[kCbcrs[k] / 4U] & (1U << 31)) != 0U) {
				fail |= (1U << k);
			}
		}
		if (fail == 0U) break;
		IODelay(1);
	}
	gcc.map->release();
	return fail == 0U;
}

/* Stage U2: Coherent Stage-1 WB-IS identity map on apps-smmu@15000000 for SID=0x40.
 * AppleUSBXDCI does not perform manual cache maintenance; Stage-1 WB-IS makes DMA coherent. */
static bool
setupSmmuIdentity(void)
{
	if (!mapRegion(gSmmu, kAppsSmmuBase, kAppsSmmuSize)) {
		return false;
	}

	const uint32_t idr0 = gSmmu.va[0x20U / 4U];
	const uint32_t idr1 = gSmmu.va[0x24U / 4U];
	uint32_t groups = idr0 & 0xFFU;
	if (groups > 128U) groups = 128U;
	const uint32_t banks = idr1 & 0xFFU;
	const uint32_t pages = 1U << (((idr1 >> 28) & 7U) + 1U);
	if ((idr1 >> 31) != 0U || groups == 0U || banks < 2U || banks > 128U ||
	    pages > 128U || (uint64_t)(pages + banks) * 4096ULL > kAppsSmmuSize) {
		return false;
	}

	uint32_t smr_tbl[128], s2cr_tbl[128], sctlr_tbl[128];
	for (uint32_t i = 0U; i < groups; i++) {
		smr_tbl[i]  = gSmmu.va[(0x800U + 4U * i) / 4U];
		s2cr_tbl[i] = gSmmu.va[(0xC00U + 4U * i) / 4U];
	}
	for (uint32_t b = 0U; b < banks; b++) {
		sctlr_tbl[b] = gSmmu.va[(pages + b) * 1024U];
	}

	const struct wuji_xdci_smmu_plan plan = wuji_smmu_plan_stage1_identity(
	    kUsbSmmuSid, smr_tbl, s2cr_tbl, groups, sctlr_tbl, banks);
	if (!plan.ok) {
		printf("wuji: xdci: SMMU plan failed (groups=%u banks=%u)\n", groups, banks);
		return false;
	}

	gSmmuTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    4096U, 0xFFFFFFFFFFFFF000ULL);
	if (!gSmmuTable || gSmmuTable->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		return false;
	}

	uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
	if (!table) {
		return false;
	}
	wuji_smmu_fill_l1_identity_table(table);
	for (uintptr_t at = reinterpret_cast<uintptr_t>(table);
	     at < reinterpret_cast<uintptr_t>(table) + 4096U;
	     at += 64U) {
		__asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
	}
	barrier();

	IOByteCount segLen = 0;
	const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, &segLen);
	if (tablePa == 0ULL || segLen < 4096U) {
		return false;
	}

	const uint32_t bank = plan.bank;
	const uint32_t slot = plan.slot;
	volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024U;

	/* Configure new Stage-1 context bank BEFORE switching S2CR[slot] */
	gSmmu.va[(0x1800U + 4U * bank) / 4U] = 1U;                                           /* CBA2R: AArch64 */
	gSmmu.va[(0x1000U + 4U * bank) / 4U] = (1U << 16) | (0xFU << 12) | (3U << 8);        /* CBAR: S1 + S2 bypass */
	cb[kCbTcr2 / 4U]  = 2U | (7U << 15);                                                 /* 40-bit PA */
	cb[kCbTcr / 4U]   = 28U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23);          /* 64 GiB, WB-ISH walk, 4K, EPD1 */
	cb[kCbTtbr0 / 4U] = (uint32_t)(tablePa & 0xFFFFFFFFULL);
	cb[kCbTtbr0 / 4U + 1U] = (uint32_t)(tablePa >> 32);
	cb[kCbTtbr1 / 4U] = 0U;
	cb[kCbTtbr1 / 4U + 1U] = 0U;
	cb[kCbMair0 / 4U] = 0xFFU;                                                           /* Attr0: Normal WB-RWA */
	cb[kCbMair1 / 4U] = 0U;
	barrier();

	cb[kCbTlbiAsid / 4U] = 0U;
	cb[kCbTlbSync / 4U]  = 0U;
	barrier();
	for (unsigned i = 0; i < 1000U && (cb[kCbTlbStatus / 4U] & 1U) != 0U; i++) {
		IODelay(10);
	}
	cb[kCbFsr / 4U]   = cb[kCbFsr / 4U];                                                 /* Clear stale faults */
	cb[kCbSctlr / 4U] = 1U | (1U << 1) | (1U << 2) | (1U << 5) | (1U << 12);             /* M, TRE, AFE, CFRE, ASIDPNE */
	barrier();

	/* Atomically bind SID 0x40 to the coherent Stage-1 bank */
	gSmmu.va[(0xC00U + 4U * slot) / 4U] = bank;
	barrier();
	gSmmu.va[(0x800U + 4U * slot) / 4U] = 0x80000000U | kUsbSmmuSid;
	barrier();

	gSmmuBank  = bank;
	gSmmuPages = pages;
	native_usb_stats[7] = slot | (bank << 16) | (plan.reused_slot ? 0x80000000U : 0U);

	const uint32_t rbSctlr = cb[kCbSctlr / 4U];
	const uint32_t rbS2cr  = gSmmu.va[(0xC00U + 4U * slot) / 4U];
	const uint32_t rbSmr   = gSmmu.va[(0x800U + 4U * slot) / 4U];
	const bool ok = ((rbSctlr & 1U) != 0U) &&
	                ((rbS2cr & 0xFFU) == bank) &&
	                (rbSmr == (0x80000000U | kUsbSmmuSid));
	if (!ok) {
		printf("wuji: xdci: SMMU readback mismatch sctlr=0x%x s2cr=0x%x smr=0x%x\n",
		       rbSctlr, rbS2cr, rbSmr);
	}
	return ok;
}

/* SM8850 QSCRATCH UTMI-as-PIPE clock selection (verified from stock dwc3-msm.ko) */
static void
selectUtmiClock(void)
{
	volatile uint32_t *cfg = gScratch.va + kQsGenCfg / 4U;
	*cfg = *cfg | 0x100U; /* PIPE_UTMI_CLK_DIS */
	barrier();
	IODelay(100);
	*cfg = (*cfg | 0x9U) & ~0x2U; /* PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW, clear DBM */
	barrier();
	IODelay(100);
	*cfg = *cfg & ~0x100U;
	barrier();
}

/* SM8850 QSCRATCH High-Speed VBUS override (verified from stock dwc3-msm.ko & wuji_usb_cdc.cpp) */
static void
vbusOverride(bool on)
{
	if (!gScratch.va) return;
	volatile uint32_t *hs = gScratch.va + kQsHsPhyCtrl / 4U;
	volatile uint32_t *ss = gScratch.va + kQsSsPhyCtrl / 4U;
	if (on) {
		*hs = *hs | (1U << 20) | (1U << 23); /* UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL */
	} else {
		*hs = *hs & ~(1U << 20);
	}
	*ss = *ss & ~(1U << 24); /* Clear SS LANE0_PWR_PRESENT in HS-only mode */
	barrier();
	native_usb_stats[10] = *hs;
}

}  // namespace

/* --- Provider Nub: Register Window (0x0A60C000) + GICv3 SPI INTID 165 Level --- */
class QcomDwc3Nub;
static QcomDwc3Nub *volatile gActiveNub = nullptr;
static bool gLineAttached = false;

class QcomDwc3Nub : public IOService {
	OSDeclareDefaultStructors(QcomDwc3Nub)
	IOInterruptAction action  = nullptr;
	OSObject         *target  = nullptr;
	void             *refcon  = nullptr;
	bool              enabled = false;

	static void primary(void *) {
		QcomDwc3Nub *self = gActiveNub;
		native_usb_stats[11] = native_usb_stats[11] + 1U;
		if (self && self->action) {
			self->action(self->target, self->refcon, self, 0);
		}
	}

	void unmask(void) {
		if (gActiveNub == this) {
			armcpu_spi_mask(kUsbIrq, !enabled);
		}
	}

public:
	static void route(QcomDwc3Nub *nub) {
		armcpu_spi_mask(kUsbIrq, true);
		gActiveNub = nub;
		__asm__ volatile("dmb ish" ::: "memory");
		if (nub) nub->unmask();
	}

	IOReturn getInterruptType(int source, int *type) override {
		if (source != 0 || !type) return kIOReturnNoInterrupt;
		*type = kIOInterruptTypeLevel;
		return kIOReturnSuccess;
	}

	IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
		if (source != 0 || !handler) return kIOReturnNoInterrupt;
		if (action) return kIOReturnNoResources;
		target = owner;
		refcon = context;
		action = handler;
		enabled = false;
		__asm__ volatile("dmb ish" ::: "memory");
		if (!gLineAttached) {
			if (armcpu_spi_attach(kUsbIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
				action = nullptr;
				return kIOReturnNoResources;
			}
			gLineAttached = true;
		}
		unmask();
		return kIOReturnSuccess;
	}

	IOReturn unregisterInterrupt(int source) override {
		if (source != 0) return kIOReturnNoInterrupt;
		enabled = false;
		unmask();
		action = nullptr;
		target = nullptr;
		refcon = nullptr;
		return kIOReturnSuccess;
	}

	IOReturn enableInterrupt(int source) override {
		if (source != 0) return kIOReturnNoInterrupt;
		enabled = true;
		unmask();
		return kIOReturnSuccess;
	}

	IOReturn disableInterrupt(int source) override {
		if (source != 0) return kIOReturnNoInterrupt;
		enabled = false;
		unmask();
		return kIOReturnSuccess;
	}
};
OSDefineMetaClassAndStructors(QcomDwc3Nub, IOService)

/* --- AppleUSBXDCI Subclass (exact class name QcomDwc3Xdci matching PAC vtable audit) --- */
class QcomDwc3Xdci : public AppleUSBXDCI {
	OSDeclareDefaultStructors(QcomDwc3Xdci)

	uint32_t readReg(uint32_t offset) {
		return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4U];
	}

	void writeReg(uint32_t offset, uint32_t value) {
		(*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4U] = value;
		barrier();
	}

public:
	bool start(IOService *provider) override {
		uint8_t *self = reinterpret_cast<uint8_t *>(this);
		IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
		if (!map) return false;
		*reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
		*reinterpret_cast<uint64_t *>(self + 0x450) = map->getVirtualAddress();
		return AppleUSBXDCI::start(provider);
	}

	/* No IOPort transport object: return false so IOUSBDeviceController builds its configuration list. */
	bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
	bool XDCI_TRANSPORT_ACTIVE() override { return true; }
	uint32_t XDCI_DESIRED_POWER() override { return AppleUSBXDCI::XDCI_DESIRED_POWER(); }

	IOReturn XDCI_POWER_ON() override {
		native_usb_stats[12] = native_usb_stats[12] + 1U;
		vbusOverride(true);
		native_usb_stats[15] = readReg(0x70CU);
		if (native_usb_stats[12] == 1U) {
			printf("wuji: xdci: power on (going on bus) dsts=0x%x\n", native_usb_stats[15]);
			wuji_boot_log("wuji: xdci: power on (going on bus) dsts=0x%x\r\n", native_usb_stats[15]);
		}
		return kIOReturnSuccess;
	}

	IOReturn XDCI_POWER_OFF() override {
		native_usb_stats[13] = native_usb_stats[13] + 1U;
		vbusOverride(false);
		return kIOReturnSuccess;
	}

	void XDCI_PARAMETERS() override {
		uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
		fields[0] = 1U;
		fields[1] = 0U;
		fields[2] = 4U;
		fields[3] = 4U;
	}

	IOReturn XDCI_CONTROLLER_RESET() override {
		const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
		native_usb_stats[14] = (uint32_t)result;
		if (result != kIOReturnSuccess) return result;

		uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
		const uint32_t gctl = readReg(0x110U);
		fields[1] = gctl >> 19;
		/* Device mode (PRTCAPDIR=2) + disable clock gating (DSBLCLKGTNG=1) matching SM8850 quirks */
		writeReg(0x110U, (gctl & ~(3U << 12)) | (2U << 12) | 1U);

		const uint32_t hw0 = readReg(0x140U);
		const uint32_t hw6 = readReg(0x158U);
		const uint32_t hw7 = readReg(0x15CU);
		const uint32_t mdwidth = ((hw0 >> 8) & 0xFFU) | (((hw6 >> 8) & 3U) << 8);
		const uint32_t ram2 = hw7 >> 16;
		uint32_t nump = (ram2 * mdwidth / 8U > 40U) ? ((ram2 * mdwidth / 8U - 40U) / 1024U) : 1U;
		fields[2] = (nump > 16U) ? 16U : (nump ? nump : 1U);
		native_usb_stats[2] = hw0;
		native_usb_stats[3] = readReg(0x14CU);
		native_usb_stats[4] = hw7;

		/* SM8850 snps,dis_u2_susphy_quirk & snps,dis_enblslpm_quirk */
		writeReg(0x200U, readReg(0x200U) & ~((1U << 6) | (1U << 8)));
		writeReg(0x2C0U, readReg(0x2C0U) & ~(1U << 17));
		/* High-Speed Only (DEVSPD = 0) */
		writeReg(0x700U, readReg(0x700U) & ~7U);

		native_usb_stats[16] = readReg(0x700U);
		native_usb_stats[17] = readReg(0x110U);
		native_usb_stats[18] = readReg(0x200U);
		return result;
	}

	IOReturn setCableConnected(bool connected) {
		return changePowerStateTo(connected ? 4UL : 0UL);
	}

	uint32_t XDCI_PERIODIC_USAGE() override {
		return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58C) != 0U;
	}

	void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(QcomDwc3Xdci, AppleUSBXDCI)

extern "C" {

bool
wuji_usb_xdci_bring_up(void)
{
	setStage(1);
	if (!mapRegion(gScratch, kQscratchPage, 0x1000ULL)) {
		setStage(-1);
		return false;
	}
	gScratch.va += kQscratchOff / 4U;

	setStage(2);
	if (!enableSm8850Clocks()) {
		setStage(-2);
		return false;
	}

	setStage(5);
	if (!setupSmmuIdentity()) {
		setStage(-5);
		return false;
	}

	setStage(7);
	selectUtmiClock();
	vbusOverride(true);

	setStage(8);
	Region window = {};
	if (!mapRegion(window, kAppleWindow, 0x1000ULL)) {
		setStage(-8);
		return false;
	}
	const uint32_t id = window.va[0x120U / 4U];
	native_usb_stats[1] = id;
	const uint32_t id_hi = id >> 16;
	if (id_hi != 0x5533U && id_hi != 0x3331U && id_hi != 0x3332U) {
		window.map->release();
		setStage(-9);
		return false;
	}

	/* Cleanly halt stale UEFI Fastboot session so host drops Fastboot and re-enumerates iPad */
	uint32_t dctl = window.va[0x704U / 4U];
	if ((dctl & (1U << 31)) != 0U) {
		window.va[0x704U / 4U] = dctl & ~(1U << 31);
		barrier();
		for (unsigned i = 0; i < 50000U; i++) {
			if ((window.va[0x70CU / 4U] & (1U << 22)) != 0U) break;
			IODelay(1);
		}
		IOSleep(30);
	}
	window.map->release();

	setStage(9);
	printf("wuji: xdci: HW ready id=0x%08x smmu=0x%08x gdsc=0x%08x hs=0x%08x\n",
	       native_usb_stats[1], native_usb_stats[7], native_usb_stats[5], native_usb_stats[10]);
	wuji_boot_log("wuji: xdci: HW ready id=0x%08x smmu=0x%08x gdsc=0x%08x hs=0x%08x\r\n",
	              native_usb_stats[1], native_usb_stats[7], native_usb_stats[5], native_usb_stats[10]);
	return true;
}

void
wuji_usb_xdci_publish(void)
{
	do {
		OSData *zero = OSData::withBytes("\0\0\0\0", 1);
		QcomDwc3Nub *nub = OSTypeAlloc(QcomDwc3Nub);
		IOService *platform = IOService::getPlatform();
		IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, 0x1000ULL);
		const OSObject *rangeObj = range;
		OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
		if (!nub || !nub->init() || !ranges || !zero || !platform) {
			OSSafeReleaseNULL(ranges);
			OSSafeReleaseNULL(range);
			OSSafeReleaseNULL(zero);
			OSSafeReleaseNULL(nub);
			setStage(-12);
			break;
		}
		nub->setDeviceMemory(ranges);
		nub->setName("usb-drd0");
		nub->setProperty("bus-number", zero);
		/* Kernel-built description (IOUSBDeviceConfigurator): see WUJI_XDCI_CONFIGURATION in wuji_usb_xdci_proto.h. */
		static char configuration[] = WUJI_XDCI_CONFIGURATION;
		nub->setProperty("configuration-string", configuration, (unsigned int)sizeof(configuration));
		nub->setProperty("u1-init-disable", true);
		nub->setProperty("u2-init-disable", true);
		OSSafeReleaseNULL(ranges);
		OSSafeReleaseNULL(range);
		OSSafeReleaseNULL(zero);
		if (!nub->attach(platform)) {
			nub->release();
			setStage(-13);
			break;
		}
		nub->registerService();
		setStage(10);

		QcomDwc3Xdci *controller = OSTypeAlloc(QcomDwc3Xdci);
		if (!controller || !controller->init()) {
			OSSafeReleaseNULL(controller);
			setStage(-14);
			break;
		}
		if (!controller->attach(nub)) {
			controller->release();
			setStage(-15);
			break;
		}
		QcomDwc3Nub::route(nub);
		const bool started = controller->start(nub);
		native_usb_stats[19] = started ? 1U : 0U;
		if (!started) {
			controller->detach(nub);
			controller->release();
			setStage(-16);
			break;
		}
		setStage(11);

		/* Tell lockdownd/configd a USB host is connected, then request power state 4 (bus on). */
		IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
		native_usb_stats[20] = (uint32_t)controller->setCableConnected(true);
		setStage(12);

		printf("wuji: xdci: published st=12 start=%u pwr=0x%x rst=0x%x dcfg=0x%x gctl=0x%x dsts=0x%x\n",
		       native_usb_stats[19], native_usb_stats[20], native_usb_stats[14],
		       native_usb_stats[16], native_usb_stats[17], native_usb_stats[15]);
		wuji_boot_log("wuji: xdci: published st=12 start=%u pwr=0x%x rst=0x%x dcfg=0x%x dsts=0x%x\r\n",
		              native_usb_stats[19], native_usb_stats[20], native_usb_stats[14],
		              native_usb_stats[16], native_usb_stats[15]);
	} while (false);
}

void
wuji_usb_xdci_diag(void)
{
	Region window = {};
	if (!mapRegion(window, kAppleWindow, 0x1000ULL) || !gSmmu.va) return;
	const uint32_t pages = gSmmuPages;
	const uint32_t bank  = gSmmuBank;
	for (uint32_t tick = 0;; ++tick) {
		native_usb_stats[22] = window.va[0x100U / 4U];
		native_usb_stats[23] = window.va[0x104U / 4U];
		native_usb_stats[24] = window.va[0x11CU / 4U];
		native_usb_stats[25] = gSmmu.va[0x48U / 4U];
		native_usb_stats[26] = window.va[0x70CU / 4U];
		native_usb_stats[27] = window.va[0x720U / 4U];
		native_usb_stats[28] = window.va[0x40CU / 4U];
		native_usb_stats[29] = window.va[0x80CU / 4U];
		native_usb_stats[30] = gSmmu.va[(pages + bank) * 1024U + kCbFsr / 4U];
		native_usb_stats[31] = window.va[0x408U / 4U];
		printf("wuji: xdci-diag[%u]: st=%d irq=%u pwrOn=%u dsts=0x%x dalep=0x%x evcnt=0x%x ep0=0x%x smmu_gfsr=0x%x cb_fsr=0x%x\n",
		       tick, (int)native_usb_stats[0], native_usb_stats[11], native_usb_stats[12],
		       native_usb_stats[26], native_usb_stats[27], native_usb_stats[28],
		       native_usb_stats[29], native_usb_stats[25], native_usb_stats[30]);
		IOSleep(5000);
	}
}

}  // extern "C"
