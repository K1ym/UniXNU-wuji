// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (Lenovo Legion Y700 Wuji / TB324ZC) DPU 13.0 Zero-Copy Direct Scanout via Display SMMU.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "wuji_dpu_direct_proto.h"

extern "C" {
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
void adreno830_dcvs_vsync(void);

volatile uint32_t native_ufs_dpu_state = 0U;
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);

bool     wuji_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride, uint32_t mode);
bool     wuji_dpu_flip(uint32_t iova, uint32_t stride);
bool     wuji_dpu_flush_pending(uint32_t *raw_flush);
bool     wuji_dpu_faulted(void);
uint32_t wuji_dpu_vig0_addr(void);
uint32_t wuji_dpu_panel_iova(void);
uint32_t wuji_dpu_panel_stride(void);
size_t   wuji_dpu_format_diag(char *buf, size_t cap);
}

namespace {

struct MapWin {
	IOMemoryMap *map = nullptr;
	uintptr_t va = 0;
};

bool mapMmio(MapWin &w, uint64_t pa, uint64_t sz) {
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) m->release();
	w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
	return w.va != 0;
}

inline uint32_t rd(uintptr_t b, uint32_t o) {
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + o);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void wr(uintptr_t b, uint32_t o, uint32_t v) {
	*reinterpret_cast<volatile uint32_t *>(b + o) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

void cleanRange(uintptr_t va, size_t size) {
	for (uintptr_t l = va & ~63ULL; l < va + size; l += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(l) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

struct WujiDpuState {
	MapWin mdss, gr0, gr1, cb;
	IOBufferMemoryDescriptor *ptBuf = nullptr;
	uintptr_t ptVa = 0;
	uint64_t  ptPa = 0;
	uint32_t  panel = 0xFC800000U;
	uint32_t  stride = 6400U;
	uint32_t  width = 1600U;
	uint32_t  height = 2560U;
	uint32_t  bank = 0U;
	uint32_t  smrIdx = 0U;
	int       ctlIdx = -1;
	uint32_t  ctlOff = WUJI_DPU_CTL_BASE;
	uint32_t  flushMask = WUJI_DPU_FLUSH_VIG01;
	bool      needCtlStart = false;
	int       intfIdx = -1;
	uint32_t  intfOff = WUJI_DPU_INTF_BASE;
	bool      va64 = false;
	bool      live = false;
	bool      tried = false;
	uint32_t  faults = 0U;
	uint32_t  flips = 0U;
	uint32_t  hwHzBefore = 0U;
	uint32_t  hwHzAfter = 0U;
	uint32_t  autorefReg = 0U;
	uint32_t  found[8] = {};
	char      status[256] = "not-started";
	char      census[384] = "";
} gDpu;

static const uint32_t kVigRec0[2] = { WUJI_DPU_VIG0_REC0, WUJI_DPU_VIG1_REC0 };

void tlbAll(void) {
	wr(gDpu.cb.va, 0x618U, 0U);
	wr(gDpu.cb.va, 0x7F0U, 0U);
	for (int i = 0; i < 1000 && (rd(gDpu.cb.va, 0x7F4U) & 1U); ++i) {
		IODelay(10);
	}
}

void writePipesAndFlush(uint32_t iova, uint32_t stride) {
	for (unsigned p = 0U; p < 2U; ++p) {
		const uint32_t r = kVigRec0[p];
		wr(gDpu.mdss.va, r + WUJI_DPU_REC_ADDR, iova);
		const uint32_t cur_str = rd(gDpu.mdss.va, r + WUJI_DPU_REC_STRIDE);
		if ((cur_str & 0xFFFFU) != (stride & 0xFFFFU)) {
			wr(gDpu.mdss.va, r + WUJI_DPU_REC_STRIDE, (cur_str & ~0xFFFFU) | (stride & 0xFFFFU));
		}
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH, gDpu.flushMask);
	if (gDpu.needCtlStart) {
		wr(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_START, 1U);
	}
}

bool waitFlushClear(uint32_t mask, int maxLoops500Us) {
	for (int i = 0; i < maxLoops500Us; ++i) {
		if ((rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH) & mask) == 0U) {
			return true;
		}
		IODelay(500);
	}
	return (rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH) & mask) == 0U;
}

void bankBack(void) {
	if (!gDpu.cb.va) return;
	wr(gDpu.cb.va, 0x00U, gDpu.found[6]);
	tlbAll();
	wr(gDpu.cb.va, 0x58U, rd(gDpu.cb.va, 0x58U));
	wr(gDpu.cb.va, 0x20U, gDpu.found[1]);
	wr(gDpu.cb.va, 0x24U, gDpu.found[2]);
	wr(gDpu.cb.va, 0x30U, gDpu.found[3]);
	wr(gDpu.cb.va, 0x38U, gDpu.found[4]);
	wr(gDpu.cb.va, 0x3CU, gDpu.found[5]);
	if (gDpu.va64) wr(gDpu.cb.va, 0x10U, gDpu.found[0]);
}

bool probeFlushMode(uint32_t *lastFlushOut) {
	wr(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH, WUJI_DPU_FLUSH_VIG01);
	if (waitFlushClear(WUJI_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = WUJI_DPU_FLUSH_VIG01;
		gDpu.needCtlStart = false;
		if (lastFlushOut) *lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH);
		return true;
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH, WUJI_DPU_FLUSH_VIG01_CTL);
	if (waitFlushClear(WUJI_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = WUJI_DPU_FLUSH_VIG01_CTL;
		gDpu.needCtlStart = false;
		if (lastFlushOut) *lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH);
		return true;
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_START, 1U);
	if (waitFlushClear(WUJI_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = WUJI_DPU_FLUSH_VIG01;
		gDpu.needCtlStart = true;
		if (lastFlushOut) *lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH);
		return true;
	}
	if (lastFlushOut) *lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH);
	return false;
}

} /* namespace */

extern "C" bool
wuji_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride, uint32_t mode)
{
	if (gDpu.live || gDpu.tried || mode == 0U) {
		return gDpu.live;
	}
	gDpu.tried = true;
	gDpu.panel = (uint32_t)panel_pa;
	gDpu.width = width;
	gDpu.height = height;
	gDpu.stride = stride;

	if (!mapMmio(gDpu.mdss, WUJI_DPU_MDSS_PA, WUJI_DPU_MDSS_SIZE) ||
	    !mapMmio(gDpu.gr0, WUJI_DPU_SMMU_PA, 0x1000ULL)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:mmio-map");
		wuji_boot_log("wuji-dpu: REFUSED MMIO map failed\r\n");
		return false;
	}

	struct wuji_dpu_vig_regs vig[2] = {};
	for (unsigned p = 0U; p < 2U; ++p) {
		const uint32_t r = kVigRec0[p];
		vig[p].addr   = rd(gDpu.mdss.va, r + WUJI_DPU_REC_ADDR);
		vig[p].stride = rd(gDpu.mdss.va, r + WUJI_DPU_REC_STRIDE);
		vig[p].size   = rd(gDpu.mdss.va, r + WUJI_DPU_REC_SIZE);
		vig[p].xy     = rd(gDpu.mdss.va, r + WUJI_DPU_REC_XY);
	}

	struct wuji_dpu_ctl_regs ctls[WUJI_DPU_CTL_COUNT] = {};
	for (unsigned c = 0U; c < WUJI_DPU_CTL_COUNT; ++c) {
		const uint32_t co = WUJI_DPU_CTL_BASE + c * WUJI_DPU_CTL_STEP;
		ctls[c].layer0       = rd(gDpu.mdss.va, co + WUJI_DPU_CTL_LAYER0);
		ctls[c].layer1       = rd(gDpu.mdss.va, co + WUJI_DPU_CTL_LAYER1);
		ctls[c].top          = rd(gDpu.mdss.va, co + WUJI_DPU_CTL_TOP);
		ctls[c].flush        = rd(gDpu.mdss.va, co + WUJI_DPU_CTL_FLUSH);
		ctls[c].intf_active  = rd(gDpu.mdss.va, co + WUJI_DPU_CTL_INTF_ACTIVE);
		ctls[c].fetch_active = rd(gDpu.mdss.va, co + WUJI_DPU_CTL_FETCH_ACTIVE);
	}

	uint32_t if_f0[WUJI_DPU_INTF_COUNT] = {}, if_p0[WUJI_DPU_INTF_COUNT] = {};
	for (unsigned i = 0U; i < WUJI_DPU_INTF_COUNT; ++i) {
		const uint32_t io = WUJI_DPU_INTF_BASE + i * WUJI_DPU_INTF_STEP;
		if_f0[i] = rd(gDpu.mdss.va, io + WUJI_DPU_INTF_FRAMES);
		if_p0[i] = rd(gDpu.mdss.va, io + WUJI_DPU_TEAR_RDPTR);
	}
	IOSleep(25);
	uint32_t if_f1[WUJI_DPU_INTF_COUNT] = {}, if_p1[WUJI_DPU_INTF_COUNT] = {}, if_ar[WUJI_DPU_INTF_COUNT] = {};
	for (unsigned i = 0U; i < WUJI_DPU_INTF_COUNT; ++i) {
		const uint32_t io = WUJI_DPU_INTF_BASE + i * WUJI_DPU_INTF_STEP;
		if_f1[i] = rd(gDpu.mdss.va, io + WUJI_DPU_INTF_FRAMES);
		if_p1[i] = rd(gDpu.mdss.va, io + WUJI_DPU_TEAR_RDPTR);
		if_ar[i] = rd(gDpu.mdss.va, io + WUJI_DPU_TEAR_AUTOREF);
		if (gDpu.intfIdx < 0 && if_f1[i] != 0xFFFFFFFFU && (if_f1[i] != if_f0[i] || if_p1[i] != if_p0[i])) {
			gDpu.intfIdx = (int)i;
			gDpu.intfOff = io;
		}
	}

	gDpu.ctlIdx = wuji_dpu_pick_active_ctl(ctls);
	if (gDpu.ctlIdx >= 0) {
		gDpu.ctlOff = WUJI_DPU_CTL_BASE + (uint32_t)gDpu.ctlIdx * WUJI_DPU_CTL_STEP;
	}

	size_t cpos = 0U;
	int cw = snprintf(gDpu.census, sizeof(gDpu.census),
	    "V0=%x/s%u/sz%x/xy%x V1=%x/s%u/xy%x ctl=%d",
	    vig[0].addr, vig[0].stride & 0xFFFFU, vig[0].size, vig[0].xy,
	    vig[1].addr, vig[1].stride & 0xFFFFU, vig[1].xy, gDpu.ctlIdx);
	if (cw > 0) cpos = (size_t)cw < sizeof(gDpu.census) ? (size_t)cw : sizeof(gDpu.census) - 1U;
	for (unsigned c = 0U; c < 4U && cpos + 44U < sizeof(gDpu.census); ++c) {
		if (ctls[c].top || ctls[c].intf_active || ctls[c].fetch_active || ctls[c].layer0) {
			cw = snprintf(gDpu.census + cpos, sizeof(gDpu.census) - cpos,
			    " C%u(t=%x,ia=%x,fa=%x,l0=%x)",
			    c, ctls[c].top, ctls[c].intf_active, ctls[c].fetch_active, ctls[c].layer0);
			if (cw > 0) cpos += (size_t)cw;
		}
	}
	if (gDpu.intfIdx >= 0 && cpos + 48U < sizeof(gDpu.census)) {
		int ii = gDpu.intfIdx;
		snprintf(gDpu.census + cpos, sizeof(gDpu.census) - cpos,
		    " I%d(f=%u->%u,p=%x->%x,ar=%x)",
		    ii, if_f0[ii], if_f1[ii], if_p0[ii] & 0xFFFFU, if_p1[ii] & 0xFFFFU, if_ar[ii]);
	}
	wuji_boot_log("wuji-dpu: census %s\r\n", gDpu.census);

	if (mode < 2U) {
		snprintf(gDpu.status, sizeof(gDpu.status), "census-only(mode=%u)", mode);
		return false;
	}

	if (panel_pa != 0xFC800000ULL || !wuji_dpu_validate_vig_pair(width, height, stride, (uint32_t)panel_pa, vig)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:vig-mismatch");
		wuji_boot_log("wuji-dpu: REFUSED VIG geometry mismatch (want pa=%#llx %ux%u s=%u)\r\n",
		    (unsigned long long)panel_pa, width, height, stride);
		return false;
	}
	if (gDpu.ctlIdx < 0) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-active-ctl");
		wuji_boot_log("wuji-dpu: REFUSED no active CTL0..5 found\r\n");
		return false;
	}

	const uint32_t id0 = rd(gDpu.gr0.va, 0x20U);
	const uint32_t id1 = rd(gDpu.gr0.va, 0x24U);
	const uint32_t nsmr = id0 & 0xFFU;
	const uint32_t ncb  = id1 & 0xFFU;
	const uint32_t page = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	const uint32_t numpage = 1U << (((id1 >> 28) & 7U) + 1U);

	uint32_t smrs[128] = {}, s2crs[128] = {};
	const uint32_t scan = (nsmr < 128U) ? nsmr : 128U;
	for (uint32_t i = 0U; i < scan; ++i) {
		smrs[i]  = rd(gDpu.gr0.va, 0x800U + 4U * i);
		s2crs[i] = rd(gDpu.gr0.va, 0xC00U + 4U * i);
	}
	uint32_t smrIdx = ~0U, s2cr = 0U;
	uint16_t usedSid = WUJI_DPU_SMMU_SID;
	uint32_t bank = wuji_dpu_find_smr_bank(smrs, s2crs, scan, ncb, usedSid, &smrIdx, &s2cr);
	if (bank == ~0U) {
		usedSid = WUJI_DPU_SMMU_SID_ALT;
		bank = wuji_dpu_find_smr_bank(smrs, s2crs, scan, ncb, usedSid, &smrIdx, &s2cr);
	}
	if (bank == ~0U) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-smr-sid0x800");
		wuji_boot_log("wuji-dpu: REFUSED no unique SMR for SID=0x%x/0x%x (nsmr=%u ncb=%u)\r\n",
		    WUJI_DPU_SMMU_SID, WUJI_DPU_SMMU_SID_ALT, nsmr, ncb);
		return false;
	}
	(void)usedSid;
	gDpu.bank   = bank;
	gDpu.smrIdx = smrIdx;

	if (!mapMmio(gDpu.gr1, WUJI_DPU_SMMU_PA + page, 0x1000ULL) ||
	    !mapMmio(gDpu.cb, WUJI_DPU_SMMU_PA + (uint64_t)(numpage + bank) * page, 0x1000ULL)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:cb%u-map", bank);
		wuji_boot_log("wuji-dpu: REFUSED CB%u map failed\r\n", bank);
		return false;
	}

	const uint32_t cbar = rd(gDpu.gr1.va, 4U * bank);
	gDpu.va64     = (rd(gDpu.gr1.va, 0x800U + 4U * bank) & 1U) != 0U;
	gDpu.found[0] = rd(gDpu.cb.va, 0x10U);
	gDpu.found[1] = rd(gDpu.cb.va, 0x20U);
	gDpu.found[2] = rd(gDpu.cb.va, 0x24U);
	gDpu.found[3] = rd(gDpu.cb.va, 0x30U);
	gDpu.found[4] = rd(gDpu.cb.va, 0x38U);
	gDpu.found[5] = rd(gDpu.cb.va, 0x3CU);
	gDpu.found[6] = rd(gDpu.cb.va, 0x00U);
	gDpu.found[7] = rd(gDpu.cb.va, 0x04U);

	if (((cbar >> 16) & 3U) != 1U || (gDpu.found[6] & 1U) != 0U) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:cb%u-cbar=%x-sctlr=%x", bank, cbar, gDpu.found[6]);
		wuji_boot_log("wuji-dpu: REFUSED CB%u not stage1-off (CBAR=%08x SCTLR=%08x)\r\n",
		    bank, cbar, gDpu.found[6]);
		return false;
	}

	const uint64_t panelBytes = (uint64_t)stride * height;
	const uint32_t nPages = wuji_dpu_pt_total_pages(gDpu.panel, panelBytes, nullptr, nullptr);
	const size_t totalBytes = (size_t)nPages * 0x1000U;

	gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
	    totalBytes, 0x000000FFFFFFF000ULL);
	if (!gDpu.ptBuf || gDpu.ptBuf->prepare() != kIOReturnSuccess) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-alloc(%u)", nPages);
		wuji_boot_log("wuji-dpu: REFUSED page table alloc failed (%u pages)\r\n", nPages);
		return false;
	}
	IOByteCount segLen = 0;
	gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
	if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes ||
	    !wuji_dpu_pt_init_tables(reinterpret_cast<uint64_t *>(gDpu.ptVa), gDpu.ptPa, gDpu.panel, panelBytes)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-init");
		wuji_boot_log("wuji-dpu: REFUSED page table init failed (pa=%#llx seg=%llu)\r\n",
		    (unsigned long long)gDpu.ptPa, (unsigned long long)segLen);
		return false;
	}
	cleanRange(gDpu.ptVa, totalBytes);

	if (gDpu.va64) wr(gDpu.cb.va, 0x10U, WUJI_DPU_SMMU_TCR2_40BIT);
	wr(gDpu.cb.va, 0x20U, (uint32_t)gDpu.ptPa);
	wr(gDpu.cb.va, 0x24U, (uint32_t)(gDpu.ptPa >> 32) | (WUJI_DPU_SMMU_ASID << 16));
	wr(gDpu.cb.va, 0x30U, gDpu.va64 ? WUJI_DPU_SMMU_TCR_32BIT : WUJI_DPU_SMMU_TCR_LPAE);
	wr(gDpu.cb.va, 0x38U, WUJI_DPU_SMMU_MAIR0);
	wr(gDpu.cb.va, 0x3CU, 0U);
	tlbAll();
	wr(gDpu.cb.va, 0x58U, rd(gDpu.cb.va, 0x58U));

	const uint32_t f0 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES) : 0U;
	const uint32_t p0 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_RDPTR) : 0U;
	wr(gDpu.cb.va, 0x00U, WUJI_DPU_SMMU_SCTLR_ON);

	for (int i = 0; i < 100; ++i) {
		IOSleep(1);
		if (rd(gDpu.cb.va, 0x58U) & WUJI_DPU_SMMU_FSR_FAULT) break;
	}
	const uint32_t fsr = rd(gDpu.cb.va, 0x58U);
	const uint32_t f1 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES) : 1U;
	const uint32_t p1 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_RDPTR) : 1U;
	if ((fsr & WUJI_DPU_SMMU_FSR_FAULT) != 0U || (gDpu.intfIdx >= 0 && f1 == f0 && p1 == p0)) {
		const uint32_t farHi = rd(gDpu.cb.va, 0x64U);
		const uint32_t farLo = rd(gDpu.cb.va, 0x60U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:smmu-fsr=%x-far=%x%08x-f=%u->%u",
		    fsr, farHi, farLo, f0, f1);
		wuji_boot_log("wuji-dpu: FAULT/STALL after CB%u enable FSR=%08x FAR=%08x%08x f=%u->%u: reverted\r\n",
		    bank, fsr, farHi, farLo, f0, f1);
		return false;
	}

	uint32_t flushRem = 0U;
	if (!probeFlushMode(&flushRem) || (rd(gDpu.cb.va, 0x58U) & WUJI_DPU_SMMU_FSR_FAULT) != 0U) {
		const uint32_t fsr2 = rd(gDpu.cb.va, 0x58U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:ctl%d-flush-stuck=%x-fsr=%x",
		    gDpu.ctlIdx, flushRem, fsr2);
		wuji_boot_log("wuji-dpu: CTL%d flush test did not clear (rem=%08x fsr=%08x): reverted\r\n",
		    gDpu.ctlIdx, flushRem, fsr2);
		return false;
	}

	/* Optional safe 120 Hz hardware autorefresh unlock: UEFI sets INTF_TEAR_AUTOREF (0x2B4) = 0x80000002
	 * (every 2nd TE pulse = 60 Hz panel transfer!). Changing frame_count 2 -> 1 (0x80000001) transfers
	 * every TE pulse = true 120 Hz OLED refresh, verified live via 100 ms INTF frame counter! */
	if (gDpu.intfIdx >= 0) {
		uint32_t arArg = 1U;
		(void)PE_parse_boot_argn("dpu-autoref", &arArg, sizeof(arArg));
		const uint32_t ar0 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF);
		gDpu.autorefReg = ar0;
		const uint32_t bf0 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
		IOSleep(100);
		const uint32_t bf1 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
		gDpu.hwHzBefore = (bf1 - bf0) * 10U;
		gDpu.hwHzAfter  = gDpu.hwHzBefore;
		if (arArg == 1U && (ar0 & 0x80000000U) != 0U && (ar0 & 0xFFFFU) > 1U) {
			wr(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF, 0x80000001U);
			const uint32_t af0 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
			IOSleep(100);
			const uint32_t af1 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
			const uint32_t fsrAr = rd(gDpu.cb.va, 0x58U);
			if ((fsrAr & WUJI_DPU_SMMU_FSR_FAULT) != 0U || af1 <= af0) {
				wr(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF, ar0);
				wuji_boot_log("wuji-dpu: 120Hz autoref reverted (ar0=0x%x af=%u->%u fsr=0x%x)\r\n",
				    ar0, af0, af1, fsrAr);
			} else {
				gDpu.autorefReg = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF);
				gDpu.hwHzAfter  = (af1 - af0) * 10U;
				wuji_boot_log("wuji-dpu: 120Hz autoref ACTIVE (0x%x->0x%x hwHz=%u->%u)\r\n",
				    ar0, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
			}
		}
	}

	gDpu.live = true;
	__atomic_store_n(&native_ufs_dpu_state,
	    (1U << 31) | ((uint32_t)gDpu.ctlIdx << 16) | (gDpu.needCtlStart ? 0x100U : 0U) | gDpu.bank,
	    __ATOMIC_RELEASE);
	snprintf(gDpu.status, sizeof(gDpu.status), "ACTIVE(cb=%u,smr=%u,ctl=%d,mask=0x%x,start=%u,ar=%x,hwHz=%u->%u)",
	    gDpu.bank, gDpu.smrIdx, gDpu.ctlIdx, gDpu.flushMask, gDpu.needCtlStart ? 1U : 0U,
	    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
	wuji_boot_log("wuji-dpu: %s\r\n", gDpu.status);
	return true;
}

extern "C" uint32_t
native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count)
{
	if (!gDpu.live || !gDpu.ptVa) return 0U;
	uint64_t *pt = reinterpret_cast<uint64_t *>(gDpu.ptVa);
	const uint32_t iova = wuji_dpu_pt_map_slot(pt, slot, pages, count);
	if (!iova) return 0U;
	uintptr_t l3Va = gDpu.ptVa + (uintptr_t)(3U + slot * WUJI_DPU_SLOT_L3_PER_SLOT) * 0x1000U;
	cleanRange(l3Va, (size_t)WUJI_DPU_SLOT_PAGES * sizeof(uint64_t));
	tlbAll();
	return iova;
}

extern "C" bool
wuji_dpu_faulted(void)
{
	if (!gDpu.live) return true;
	const uint32_t fsr = rd(gDpu.cb.va, 0x58U);
	if ((fsr & WUJI_DPU_SMMU_FSR_FAULT) == 0U) return false;
	gDpu.faults++;
	const uint32_t farHi = rd(gDpu.cb.va, 0x64U);
	const uint32_t farLo = rd(gDpu.cb.va, 0x60U);
	wuji_boot_log("wuji-dpu: SMMU FAULT #%u FSR=%08x FAR=%08x%08x: reverting to GOP\r\n",
	    gDpu.faults, fsr, farHi, farLo);
	snprintf(gDpu.status, sizeof(gDpu.status), "fault-reverted(#%u,fsr=%x,far=%x%08x)",
	    gDpu.faults, fsr, farHi, farLo);
	gDpu.live = false;
	__atomic_store_n(&native_ufs_dpu_state, 0U, __ATOMIC_RELEASE);
	writePipesAndFlush(gDpu.panel, gDpu.stride);
	(void)waitFlushClear(WUJI_DPU_FLUSH_VIG01, 60);
	bankBack();
	return true;
}

extern "C" bool
wuji_dpu_flip(uint32_t iova, uint32_t stride)
{
	if (!gDpu.live || wuji_dpu_faulted()) return false;
	writePipesAndFlush(iova, stride ? stride : gDpu.stride);
	gDpu.flips++;
	adreno830_dcvs_vsync();
	return true;
}

extern "C" bool
wuji_dpu_flush_pending(uint32_t *raw_flush)
{
	if (!gDpu.live) {
		if (raw_flush) *raw_flush = 0U;
		return false;
	}
	if (wuji_dpu_faulted()) {
		if (raw_flush) *raw_flush = 0U;
		return false;
	}
	const uint32_t fl = rd(gDpu.mdss.va, gDpu.ctlOff + WUJI_DPU_CTL_FLUSH);
	if (raw_flush) *raw_flush = fl;
	return (fl & WUJI_DPU_FLUSH_VIG01) != 0U;
}

extern "C" uint32_t
wuji_dpu_vig0_addr(void)
{
	if (!gDpu.mdss.va) return 0U;
	return rd(gDpu.mdss.va, WUJI_DPU_VIG0_REC0 + WUJI_DPU_REC_ADDR);
}

extern "C" uint32_t
wuji_dpu_panel_iova(void)
{
	return gDpu.panel;
}

extern "C" uint32_t
wuji_dpu_panel_stride(void)
{
	return gDpu.stride;
}

extern "C" size_t
wuji_dpu_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0U;
	int n = snprintf(buf, cap,
	    "  DIRECT-DPU13 %s flips=%u faults=%u | %s\r\n",
	    gDpu.status, gDpu.flips, gDpu.faults, gDpu.census);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
