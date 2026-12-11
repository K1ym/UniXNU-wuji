// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (Lenovo Legion Y700 Wuji / TB324ZC) DPU 13.0 Zero-Copy Direct Scanout, 120 Hz Autoref,
// and Command-Mode Hardware VBlank IRQ (INTF_1_TEAR_INTR on GICv3 SPI 83 / INTID 115).
// fix15:
//   - Decouple 120 Hz INTF1 TEAR_AUTOREF unlock (0x80000002 -> 0x80000001) so it works whenever
//     dpu-scanout>=1 and dpu-autoref=1, even without SMMU direct scanout.
//   - Never modify UEFI's low CB2 in place: allocate a fresh high unused HLOS context bank
//     (< ncb - 1, matching proven-working wuji_usb_xdci.cpp), program it offline with AArch64
//     T0SZ=28 / ASID=0 / L1[3] 1 GiB identity block + L1[2] 4x32 MiB L2/L3 slots, use
//     CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0)=1 (NEVER CB_TLBIALL 0x618!), verify SCTLR
//     readback, then atomically switch S2CR[smrIdx] -> newBank (1-write atomic rollback to CB2).
// Track A:
//   - SM8850 DPU 13.0 command-mode VBlank IRQ (INTF_1_TEAR_INTR at MDSS+0x18F800/804/808,
//     GICv3 SPI 83 / INTID 115 level-high) with full unused-source sanitization, TEAR_RD_PTR_IRQ_CFG
//     validation, lock-free seqlock snapshot, sleep/wake masking, and 64-spurious storm guard.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "wuji_dpu_direct_proto.h"

extern "C" {
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
void adreno830_dcvs_vsync(void);
uint64_t mach_continuous_time(void);

/* Exact C prototypes exported by UniXNU-27/drivers/ArmCpu/ArmCpu.cpp */
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
uint64_t armcpu_spi_count(uint32_t intid);

volatile uint32_t native_ufs_dpu_state = 0U;
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);

bool     wuji_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride, uint32_t mode);
bool     wuji_dpu_flip(uint32_t iova, uint32_t stride);
bool     wuji_dpu_flush_pending(uint32_t *raw_flush);
bool     wuji_dpu_faulted(void);
uint32_t wuji_dpu_vig0_addr(void);
uint32_t wuji_dpu_panel_iova(void);
uint32_t wuji_dpu_panel_stride(void);
int      wuji_dpu_vsync_irq_start(void (*cb)(void *), void *ctx, uint32_t mode);
void     wuji_dpu_vsync_irq_stop(void);
void     wuji_dpu_vsync_irq_set_sleep(bool sleeping);
bool     wuji_dpu_vsync_irq_active(void);
bool     wuji_dpu_vsync_irq_snapshot(struct wuji_dpu_vsync_snap *out);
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

void unmapMmio(MapWin &w) {
	if (w.map) {
		w.map->release();
		w.map = nullptr;
	}
	w.va = 0;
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
	MapWin mdss, smmu;
	uintptr_t cbVa = 0;
	IOBufferMemoryDescriptor *ptBuf = nullptr;
	uintptr_t ptVa = 0;
	uint64_t  ptPa = 0;
	uint32_t  panel = 0xFC800000U;
	uint32_t  stride = 6400U;
	uint32_t  width = 1600U;
	uint32_t  height = 2560U;
	uint32_t  oldBank = 0U;
	uint32_t  newBank = 0U;
	uint32_t  smrIdx = 0U;
	uint32_t  oldS2cr = 0U;
	int       ctlIdx = -1;
	uint32_t  ctlOff = WUJI_DPU_CTL_BASE;
	uint32_t  flushMask = WUJI_DPU_FLUSH_VIG01;
	bool      needCtlStart = false;
	int       intfIdx = -1;
	uint32_t  intfOff = WUJI_DPU_INTF_BASE;
	bool      live = false;
	bool      tried = false;
	uint32_t  faults = 0U;
	uint32_t  flips = 0U;
	uint32_t  hwHzBefore = 0U;
	uint32_t  hwHzAfter = 0U;
	uint32_t  autorefReg = 0U;
	char      status[256] = "not-started";
	char      census[384] = "";
} gDpu;

struct WujiVsyncIrqState {
	void (*cb)(void *) = nullptr;
	void *ctx = nullptr;
	uint64_t ticksPerSec = 19200000ULL;
	uint32_t mode = WUJI_DPU_VSYNC_MODE_OFF;
	uint32_t targetMask = 0U;
	uint32_t attachRb = 0U;
	uint64_t attachRouter = 0ULL;
	uint32_t spiAttached = 0U;
	uint32_t enabled = 0U;
	uint32_t sleeping = 0U;
	uint32_t isrActive = 0U;
	uint32_t seq = 0U;
	struct wuji_dpu_vsync_stats stats = {};
} gVsyncIrq;

static const uint32_t kVigRec0[2] = { WUJI_DPU_VIG0_REC0, WUJI_DPU_VIG1_REC0 };

/* SM8850 QSMMU-v500 (annibale): strictly CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0)=1.
 * NEVER write CB_TLBIALL (0x618)! Matches proven wuji_usb_xdci.cpp & A830Smmu.cpp. */
void tlbInvalidate(uintptr_t cbVa) {
	if (!cbVa) return;
	wr(cbVa, WUJI_DPU_SMMU_CB_TLBIASID, WUJI_DPU_SMMU_ASID);
	wr(cbVa, WUJI_DPU_SMMU_CB_TLBSYNC, 1U);
	for (int i = 0; i < 1000 && (rd(cbVa, WUJI_DPU_SMMU_CB_TLBSTATUS) & 1U); ++i) {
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

/* 1-write atomic rollback: restore S2CR[smrIdx] to UEFI's untouched oldBank (CB2),
 * then shut down our private high bank (newBank). */
void bankBack(void) {
	if (gDpu.smmu.va) {
		wr(gDpu.smmu.va, 0xC00U + 4U * gDpu.smrIdx, gDpu.oldS2cr);
	}
	if (gDpu.cbVa) {
		wr(gDpu.cbVa, 0x00U, 0U);
		tlbInvalidate(gDpu.cbVa);
		wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	}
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

void maybeUnlockAutoref120(void) {
	if (gDpu.intfIdx < 0 || !gDpu.mdss.va) return;
	uint32_t arArg = 1U;
	(void)PE_parse_boot_argn("dpu-autoref", &arArg, sizeof(arArg));
	const uint32_t ar0 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF);
	gDpu.autorefReg = ar0;
	const uint32_t bf0 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
	IOSleep(200);
	const uint32_t bf1 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
	gDpu.hwHzBefore = (bf1 - bf0) * 5U;
	gDpu.hwHzAfter  = gDpu.hwHzBefore;
	if (arArg == 1U && (ar0 & 0x80000000U) != 0U && (ar0 & 0xFFFFU) > 1U) {
		wr(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF, 0x80000001U);
		const uint32_t af0 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
		IOSleep(200);
		const uint32_t af1 = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES);
		if (af1 <= af0) {
			wr(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF, ar0);
			wuji_boot_log("wuji-dpu: 120Hz autoref reverted (ar0=0x%x af=%u->%u)\r\n",
			    ar0, af0, af1);
		} else {
			gDpu.autorefReg = rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_AUTOREF);
			gDpu.hwHzAfter  = (af1 - af0) * 5U;
			wuji_boot_log("wuji-dpu: 120Hz autoref ACTIVE (0x%x->0x%x hwHz=%u->%u)\r\n",
			    ar0, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		}
	}
}

void sanitizeStrayDsi(uint64_t pa, unsigned idx) {
	MapWin dsi;
	if (!mapMmio(dsi, pa, WUJI_DPU_DSI_SIZE)) {
		wuji_boot_log("wuji-vsync-irq: stray DSI%u map failed (pa=0x%llx)\r\n",
		    idx, (unsigned long long)pa);
		return;
	}
	const uint32_t before = rd(dsi.va, WUJI_DPU_DSI_INT_CTRL_OFF);
	wr(dsi.va, WUJI_DPU_DSI_ERR_INT_MASK0_OFF, 0xFFFFFFFFU);
	wr(dsi.va, WUJI_DPU_DSI_INT_CTRL_OFF, WUJI_DPU_DSI_INT_CTRL_W1C_MASK);
	wr(dsi.va, WUJI_DPU_DSI_INT_CTRL_OFF, 0U);
	const uint32_t after = rd(dsi.va, WUJI_DPU_DSI_INT_CTRL_OFF);
	unmapMmio(dsi);
	wuji_boot_log("wuji-vsync-irq: sanitized stray DSI%u INT_CTRL 0x%x->0x%x\r\n",
	    idx, before, after);
}

void sanitizeMdssIrqs(uintptr_t mdssVa, uint32_t initMdssSt) {
	/* Mask every unused MDP / MDP2 / HIST / INTF0..3 / INTF_TEAR source first. */
	wr(mdssVa, WUJI_DPU_MDP_INTR_EN, 0U);
	wr(mdssVa, WUJI_DPU_MDP_INTR2_EN, 0U);
	wr(mdssVa, WUJI_DPU_MDP_HIST_INTR_EN, 0U);
	for (uint32_t i = 0U; i < WUJI_DPU_INTF_COUNT; ++i) {
		const uint32_t io = WUJI_DPU_INTF_BASE + i * WUJI_DPU_INTF_STEP;
		wr(mdssVa, io + WUJI_DPU_INTF_INTR_EN_OFF, 0U);
	}
	wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
	wr(mdssVa, WUJI_DPU_INTF2_TEAR_INTR_EN, 0U);

	/* W1C clear all pending status bits across MDP / MDP2 / HIST / INTF0..3 / INTF_TEAR. */
	wr(mdssVa, WUJI_DPU_MDP_INTR_CLEAR, 0xFFFFFFFFU);
	wr(mdssVa, WUJI_DPU_MDP_INTR2_CLEAR, 0xFFFFFFFFU);
	wr(mdssVa, WUJI_DPU_MDP_HIST_INTR_CLEAR, 0xFFFFFFFFU);
	for (uint32_t i = 0U; i < WUJI_DPU_INTF_COUNT; ++i) {
		const uint32_t io = WUJI_DPU_INTF_BASE + i * WUJI_DPU_INTF_STEP;
		wr(mdssVa, io + WUJI_DPU_INTF_INTR_CLR_OFF, 0xFFFFFFFFU);
	}
	wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
	wr(mdssVa, WUJI_DPU_INTF2_TEAR_INTR_CLR, 0xFFFFFFFFU);

	/* Only map DSI0/DSI1 controllers if UEFI left stray DSI summary bits asserted. */
	if ((initMdssSt & WUJI_DPU_MDSS_HW_INTR_DSI0) != 0U) {
		sanitizeStrayDsi(WUJI_DPU_DSI0_PA, 0U);
	}
	if ((initMdssSt & WUJI_DPU_MDSS_HW_INTR_DSI1) != 0U) {
		sanitizeStrayDsi(WUJI_DPU_DSI1_PA, 1U);
	}
}

/* Primary GICv3 SPI 83 (INTID 115) ISR: O(1), zero locks, zero allocations, zero IOLog. */
void wujiMdssVsyncIsr(void *) {
	__atomic_fetch_add(&gVsyncIrq.isrActive, 1U, __ATOMIC_ACQ_REL);

	const uintptr_t mdssVa = gDpu.mdss.va;
	if (!mdssVa ||
	    __atomic_load_n(&gVsyncIrq.enabled, __ATOMIC_ACQUIRE) == 0U ||
	    __atomic_load_n(&gVsyncIrq.sleeping, __ATOMIC_ACQUIRE) != 0U ||
	    __atomic_load_n(&gVsyncIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) != 0U) {
		if (mdssVa) {
			wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
		}
		(void)armcpu_spi_mask(WUJI_DPU_MDSS_INTID, true);
		__atomic_fetch_sub(&gVsyncIrq.isrActive, 1U, __ATOMIC_RELEASE);
		return;
	}

	const uint32_t tearSt = rd(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_ST);
	if (tearSt != 0U) {
		wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_CLR, tearSt);
	}

	uint64_t absNow = 0ULL;
	uint64_t contNow = 0ULL;
	uint32_t frame = 0U;
	uint32_t rdptr = 0U;
	if ((tearSt & gVsyncIrq.targetMask) != 0U) {
		absNow  = mach_absolute_time();
		contNow = mach_continuous_time();
		frame   = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_INTF_FRAMES);
		rdptr   = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RDPTR) & 0xFFFFU;
	}

	/* Even/odd seqlock write around stats update for lock-free workloop snapshot reads. */
	__atomic_fetch_add(&gVsyncIrq.seq, 1U, __ATOMIC_ACQ_REL);
	const enum wuji_dpu_vsync_isr_action act = wuji_dpu_vsync_stats_step(
	    &gVsyncIrq.stats, tearSt, absNow, contNow, gVsyncIrq.ticksPerSec, frame, rdptr);
	__atomic_fetch_add(&gVsyncIrq.seq, 1U, __ATOMIC_RELEASE);

	if (act == WUJI_DPU_VSYNC_ACT_VBLANK) {
		void (*cb)(void *) = __atomic_load_n(&gVsyncIrq.cb, __ATOMIC_ACQUIRE);
		if (cb) {
			cb(gVsyncIrq.ctx);
		}
	} else if (act == WUJI_DPU_VSYNC_ACT_SPURIOUS) {
		/* Acknowledge any unexpected sibling MDP/INTF status bits on shared level-high SPI 83. */
		const uint32_t st1 = rd(mdssVa, WUJI_DPU_MDP_INTR_STATUS);
		if (st1 != 0U) wr(mdssVa, WUJI_DPU_MDP_INTR_CLEAR, st1);
		const uint32_t st2 = rd(mdssVa, WUJI_DPU_MDP_INTR2_STATUS);
		if (st2 != 0U) wr(mdssVa, WUJI_DPU_MDP_INTR2_CLEAR, st2);
		const uint32_t sth = rd(mdssVa, WUJI_DPU_MDP_HIST_INTR_STATUS);
		if (sth != 0U) wr(mdssVa, WUJI_DPU_MDP_HIST_INTR_CLEAR, sth);
		const uint32_t sti1 = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_INTF_INTR_ST_OFF);
		if (sti1 != 0U) wr(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_INTF_INTR_CLR_OFF, sti1);
		const uint32_t stt2 = rd(mdssVa, WUJI_DPU_INTF2_TEAR_INTR_ST);
		if (stt2 != 0U) wr(mdssVa, WUJI_DPU_INTF2_TEAR_INTR_CLR, stt2);
	} else if (act == WUJI_DPU_VSYNC_ACT_STORM) {
		wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
		wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
		(void)armcpu_spi_mask(WUJI_DPU_MDSS_INTID, true);
		__atomic_store_n(&gVsyncIrq.enabled, 0U, __ATOMIC_RELEASE);
		void (*cb)(void *) = __atomic_load_n(&gVsyncIrq.cb, __ATOMIC_ACQUIRE);
		if (cb) {
			cb(gVsyncIrq.ctx);
		}
	}

	__atomic_fetch_sub(&gVsyncIrq.isrActive, 1U, __ATOMIC_RELEASE);
}

void drainVsyncIsr(void) {
	for (int i = 0; i < 200; ++i) {
		if (__atomic_load_n(&gVsyncIrq.isrActive, __ATOMIC_ACQUIRE) == 0U) {
			break;
		}
		IODelay(10);
	}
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

	if ((!gDpu.mdss.va && !mapMmio(gDpu.mdss, WUJI_DPU_MDSS_PA, WUJI_DPU_MDSS_SIZE)) ||
	    (!gDpu.smmu.va && !mapMmio(gDpu.smmu, WUJI_DPU_SMMU_PA, WUJI_DPU_SMMU_SIZE))) {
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

	/* Read-only SMMU geometry & existing display bank census */
	const uint32_t id0 = rd(gDpu.smmu.va, 0x20U);
	const uint32_t id1 = rd(gDpu.smmu.va, 0x24U);
	const uint32_t nsmr = id0 & 0xFFU;
	const uint32_t ncb  = id1 & 0xFFU;
	const uint32_t page = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	const uint32_t numpage = 1U << (((id1 >> 28) & 7U) + 1U);
	const bool smmuGeomOk = ((id1 >> 31) == 0U && nsmr > 0U && ncb >= 3U && ncb <= 128U &&
	    numpage <= 128U && (uint64_t)(numpage + ncb) * page <= WUJI_DPU_SMMU_SIZE);

	uint32_t smrs[128] = {}, s2crs[128] = {}, sctlrs[128] = {};
	const uint32_t scan = (nsmr < 128U) ? nsmr : 128U;
	uint32_t smrIdx = ~0U, oldS2cr = 0U, oldBank = ~0U;
	uint32_t oldCbar = 0U, oldCba2r = 0U, oldSctlr = 0U;
	if (smmuGeomOk) {
		for (uint32_t i = 0U; i < scan; ++i) {
			smrs[i]  = rd(gDpu.smmu.va, 0x800U + 4U * i);
			s2crs[i] = rd(gDpu.smmu.va, 0xC00U + 4U * i);
		}
		for (uint32_t b = 0U; b < ncb; ++b) {
			sctlrs[b] = rd(gDpu.smmu.va, (numpage + b) * page);
		}
		oldBank = wuji_dpu_find_smr_bank(smrs, s2crs, scan, ncb, WUJI_DPU_SMMU_SID, &smrIdx, &oldS2cr);
		if (oldBank == ~0U) {
			oldBank = wuji_dpu_find_smr_bank(smrs, s2crs, scan, ncb, WUJI_DPU_SMMU_SID_ALT, &smrIdx, &oldS2cr);
		}
		if (oldBank < ncb) {
			oldCbar  = rd(gDpu.smmu.va, 0x1000U + 4U * oldBank);
			oldCba2r = rd(gDpu.smmu.va, 0x1800U + 4U * oldBank);
			oldSctlr = sctlrs[oldBank];
		}
	}

	size_t cpos = 0U;
	int cw = snprintf(gDpu.census, sizeof(gDpu.census),
	    "V0=%x/s%u/sz%x/xy%x V1=%x/s%u/xy%x ctl=%d cb%u(%x/%x/%x)",
	    vig[0].addr, vig[0].stride & 0xFFFFU, vig[0].size, vig[0].xy,
	    vig[1].addr, vig[1].stride & 0xFFFFU, vig[1].xy, gDpu.ctlIdx,
	    oldBank < ncb ? oldBank : 999U, oldCbar, oldCba2r, oldSctlr);
	if (cw > 0) cpos = ((size_t)cw < sizeof(gDpu.census)) ? (size_t)cw : sizeof(gDpu.census) - 1U;
	if (gDpu.intfIdx >= 0 && cpos + 40U < sizeof(gDpu.census)) {
		const int i = gDpu.intfIdx;
		cw = snprintf(gDpu.census + cpos, sizeof(gDpu.census) - cpos,
		    " I%d(f=%u->%u,p=%x->%x,ar=%x)", i, if_f0[i], if_f1[i], if_p0[i], if_p1[i], if_ar[i]);
		if (cw > 0) cpos += ((size_t)cw < sizeof(gDpu.census) - cpos) ? (size_t)cw : 0U;
	}
	wuji_boot_log("wuji-dpu: census %s\r\n", gDpu.census);

	/* Step 1 (independent of SMMU): unlock 120 Hz hardware OLED autorefresh (0x80000002 -> 0x80000001). */
	maybeUnlockAutoref120();

	if (mode < 2U) {
		snprintf(gDpu.status, sizeof(gDpu.status), "census-only(ar=%x,hwHz=%u->%u)",
		    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		return false;
	}

	if (!wuji_dpu_validate_vig_pair(width, height, stride, gDpu.panel, vig)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:vig-mismatch(ar=%x,hwHz=%u->%u)",
		    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED VIG geometry mismatch (want pa=%#llx %ux%u s=%u)\r\n",
		    (unsigned long long)panel_pa, width, height, stride);
		return false;
	}
	if (gDpu.ctlIdx < 0) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-active-ctl(ar=%x,hwHz=%u->%u)",
		    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED no active CTL0..5 found\r\n");
		return false;
	}
	if (!smmuGeomOk || oldBank >= ncb) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-smr(ar=%x,hwHz=%u->%u)",
		    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED no unique SMR for SID=0x%x (geom=%d nsmr=%u ncb=%u)\r\n",
		    WUJI_DPU_SMMU_SID, smmuGeomOk ? 1 : 0, nsmr, ncb);
		return false;
	}

	const uint32_t newBank = wuji_dpu_pick_free_bank(smrs, s2crs, scan, sctlrs, ncb);
	if (newBank >= ncb) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-free-cb(ar=%x,hwHz=%u->%u)",
		    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED no unused high SMMU bank (ncb=%u)\r\n", ncb);
		return false;
	}

	gDpu.oldBank = oldBank;
	gDpu.newBank = newBank;
	gDpu.smrIdx  = smrIdx;
	gDpu.oldS2cr = oldS2cr;
	gDpu.cbVa    = gDpu.smmu.va + (uintptr_t)(numpage + newBank) * page;

	const uint64_t panelBytes = (uint64_t)stride * height;
	const uint32_t nPages = wuji_dpu_pt_total_pages(gDpu.panel, panelBytes, nullptr, nullptr);
	const size_t totalBytes = (size_t)nPages * 0x1000U;

	gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
	    totalBytes, 0x000000FFFFFFF000ULL);
	if (!gDpu.ptBuf || gDpu.ptBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-alloc(%u)(ar=%x,hwHz=%u->%u)",
		    nPages, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED page table alloc failed (%u pages)\r\n", nPages);
		return false;
	}
	IOByteCount segLen = 0;
	gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
	if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes ||
	    !wuji_dpu_pt_init_tables(reinterpret_cast<uint64_t *>(gDpu.ptVa), gDpu.ptPa, gDpu.panel, panelBytes)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-init(ar=%x,hwHz=%u->%u)",
		    gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED page table init failed (pa=%#llx seg=%llu)\r\n",
		    (unsigned long long)gDpu.ptPa, (unsigned long long)segLen);
		return false;
	}
	cleanRange(gDpu.ptVa, totalBytes);

	/* Configure fresh high context bank COMPLETELY OFFLINE before touching S2CR[smrIdx].
	 * Uses exact proven register sequence from wuji_usb_xdci.cpp (SM8850 QSMMU-v500). */
	wr(gDpu.smmu.va, 0x1800U + 4U * newBank, WUJI_DPU_SMMU_CBA2R_VA64);
	wr(gDpu.smmu.va, 0x1000U + 4U * newBank, WUJI_DPU_SMMU_CBAR_S1_BYP);
	wr(gDpu.cbVa, 0x10U, WUJI_DPU_SMMU_TCR2_40BIT);
	wr(gDpu.cbVa, 0x30U, WUJI_DPU_SMMU_TCR_64GB);
	wr(gDpu.cbVa, 0x20U, (uint32_t)(gDpu.ptPa & 0xFFFFFFFFULL));
	wr(gDpu.cbVa, 0x24U, (uint32_t)(gDpu.ptPa >> 32));
	wr(gDpu.cbVa, 0x28U, 0U);
	wr(gDpu.cbVa, 0x2CU, 0U);
	wr(gDpu.cbVa, 0x38U, WUJI_DPU_SMMU_MAIR0);
	wr(gDpu.cbVa, 0x3CU, 0U);
	tlbInvalidate(gDpu.cbVa);
	wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	wr(gDpu.cbVa, 0x00U, WUJI_DPU_SMMU_SCTLR_ON);

	const uint32_t rbSctlr = rd(gDpu.cbVa, 0x00U);
	if ((rbSctlr & 1U) == 0U) {
		wr(gDpu.cbVa, 0x00U, 0U);
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:cb%u-rb=%x(ar=%x,hwHz=%u->%u)",
		    newBank, rbSctlr, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED CB%u SCTLR readback 0x%x (bit0=0)\r\n", newBank, rbSctlr);
		return false;
	}

	/* Atomically redirect SMR[smrIdx] (display SID 0x800/0x802) from oldBank (CB2) -> newBank. */
	const uint32_t newS2cr = (oldS2cr & ~0xFFU) | newBank;
	const uint32_t f0 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES) : 0U;
	const uint32_t p0 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_RDPTR) : 0U;
	wr(gDpu.smmu.va, 0xC00U + 4U * smrIdx, newS2cr);
	const uint32_t rbS2cr = rd(gDpu.smmu.va, 0xC00U + 4U * smrIdx);
	if ((rbS2cr & 0xFFU) != newBank) {
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:s2cr%u-rb=%x(ar=%x,hwHz=%u->%u)",
		    smrIdx, rbS2cr, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: REFUSED S2CR[%u] readback 0x%x (want cb=%u)\r\n", smrIdx, rbS2cr, newBank);
		return false;
	}

	for (int i = 0; i < 100; ++i) {
		IOSleep(1);
		if (rd(gDpu.cbVa, 0x58U) & WUJI_DPU_SMMU_FSR_FAULT) break;
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	const uint32_t f1 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_INTF_FRAMES) : 1U;
	const uint32_t p1 = (gDpu.intfIdx >= 0) ? rd(gDpu.mdss.va, gDpu.intfOff + WUJI_DPU_TEAR_RDPTR) : 1U;
	if ((fsr & WUJI_DPU_SMMU_FSR_FAULT) != 0U || (gDpu.intfIdx >= 0 && f1 == f0 && p1 == p0)) {
		const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
		const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:cb%u-fsr=%x-far=%x%08x-f=%u->%u(ar=%x,hwHz=%u->%u)",
		    newBank, fsr, farHi, farLo, f0, f1, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: FAULT/STALL on CB%u FSR=%08x FAR=%08x%08x f=%u->%u: reverted to CB%u\r\n",
		    newBank, fsr, farHi, farLo, f0, f1, oldBank);
		return false;
	}

	uint32_t flushRem = 0U;
	if (!probeFlushMode(&flushRem) || (rd(gDpu.cbVa, 0x58U) & WUJI_DPU_SMMU_FSR_FAULT) != 0U) {
		const uint32_t fsr2 = rd(gDpu.cbVa, 0x58U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:ctl%d-flush=%x-fsr=%x(ar=%x,hwHz=%u->%u)",
		    gDpu.ctlIdx, flushRem, fsr2, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
		wuji_boot_log("wuji-dpu: CTL%d flush test failed (rem=%08x fsr=%08x): reverted to CB%u\r\n",
		    gDpu.ctlIdx, flushRem, fsr2, oldBank);
		return false;
	}

	gDpu.live = true;
	__atomic_store_n(&native_ufs_dpu_state,
	    (1U << 31) | ((uint32_t)gDpu.ctlIdx << 16) | (gDpu.needCtlStart ? 0x100U : 0U) | gDpu.newBank,
	    __ATOMIC_RELEASE);
	snprintf(gDpu.status, sizeof(gDpu.status), "ACTIVE(cb=%u<-%u,smr=%u,ctl=%d,mask=0x%x,start=%u,ar=%x,hwHz=%u->%u)",
	    gDpu.newBank, gDpu.oldBank, gDpu.smrIdx, gDpu.ctlIdx, gDpu.flushMask,
	    gDpu.needCtlStart ? 1U : 0U, gDpu.autorefReg, gDpu.hwHzBefore, gDpu.hwHzAfter);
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
	uintptr_t l3Va = gDpu.ptVa + (uintptr_t)(WUJI_DPU_PT_L3_FIRST_PAGE + slot * WUJI_DPU_SLOT_L3_PER_SLOT) * 0x1000U;
	cleanRange(l3Va, (size_t)WUJI_DPU_SLOT_PAGES * sizeof(uint64_t));
	tlbInvalidate(gDpu.cbVa);
	return iova;
}

extern "C" bool
wuji_dpu_faulted(void)
{
	if (!gDpu.live) return true;
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	if ((fsr & WUJI_DPU_SMMU_FSR_FAULT) == 0U) return false;
	gDpu.faults++;
	const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
	const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
	wuji_boot_log("wuji-dpu: SMMU FAULT #%u FSR=%08x FAR=%08x%08x: reverting to CB%u/GOP\r\n",
	    gDpu.faults, fsr, farHi, farLo, gDpu.oldBank);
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
	if (!wuji_dpu_vsync_irq_active()) {
		adreno830_dcvs_vsync();
	}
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

extern "C" int
wuji_dpu_vsync_irq_start(void (*cb)(void *), void *ctx, uint32_t mode)
{
	const uint32_t mask = wuji_dpu_vsync_mode_mask(mode);
	if (mask == 0U) {
		return -2;
	}
	if (__atomic_load_n(&gVsyncIrq.enabled, __ATOMIC_ACQUIRE) != 0U) {
		wuji_dpu_vsync_irq_stop();
	}
	if (!gDpu.mdss.va && !mapMmio(gDpu.mdss, WUJI_DPU_MDSS_PA, WUJI_DPU_MDSS_SIZE)) {
		wuji_boot_log("wuji-vsync-irq: MDSS MMIO map failed\r\n");
		return -1;
	}

	uint64_t freq = 0ULL;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	if (freq == 0ULL) {
		freq = 19200000ULL;
	}

	const uintptr_t mdssVa = gDpu.mdss.va;
	const uint32_t initMdssSt = rd(mdssVa, WUJI_DPU_MDSS_HW_INTR_STATUS);
	const uint32_t initTearSt = rd(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_ST);
	const uint32_t teEn       = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_EN);
	const uint32_t teInit     = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_INIT) & 0xFFFFU;
	const uint32_t syncH      = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_SYNC_HEIGHT) & 0xFFFFU;
	const uint32_t rdPtrCfg0  = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG);
	const uint32_t wrPtrCfg0  = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_WR_PTR_IRQ_CFG);
	const uint32_t arReg      = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_AUTOREF);

	/* Mask & clear all unused MDP/MDP2/HIST/INTF/TEAR/stray-DSI sources before arming SPI 83. */
	sanitizeMdssIrqs(mdssVa, initMdssSt);

	uint32_t rdPtrCfg1 = rdPtrCfg0;
	if (mode == WUJI_DPU_VSYNC_MODE_RD_PTR) {
		const uint32_t wantCfg = wuji_dpu_vsync_rdptr_cfg_sanitize_v2(
		    rdPtrCfg0, teInit, syncH, gDpu.height ? gDpu.height : 2560U);
		if (wantCfg != rdPtrCfg0) {
			wr(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG, wantCfg);
			rdPtrCfg1 = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG);
		}
	}

	__atomic_fetch_add(&gVsyncIrq.seq, 1U, __ATOMIC_ACQ_REL);
	wuji_dpu_vsync_stats_init(&gVsyncIrq.stats, mode, WUJI_DPU_VSYNC_IRQ_STORM_LIMIT);
	gVsyncIrq.ticksPerSec = freq;
	gVsyncIrq.mode        = mode;
	gVsyncIrq.targetMask  = mask;
	gVsyncIrq.ctx         = ctx;
	__atomic_store_n(&gVsyncIrq.cb, cb, __ATOMIC_RELEASE);
	__atomic_store_n(&gVsyncIrq.sleeping, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gVsyncIrq.enabled, 1U, __ATOMIC_RELEASE);
	__atomic_fetch_add(&gVsyncIrq.seq, 1U, __ATOMIC_RELEASE);

	wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
	wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN, mask);

	IOReturn rc = kIOReturnSuccess;
	if (gVsyncIrq.spiAttached == 0U) {
		uint32_t rb = 0U;
		uint64_t router = 0ULL;
		rc = armcpu_spi_attach(WUJI_DPU_MDSS_INTID, false, &wujiMdssVsyncIsr, nullptr, &rb, &router);
		if (rc != kIOReturnSuccess) {
			wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
			__atomic_store_n(&gVsyncIrq.enabled, 0U, __ATOMIC_RELEASE);
			wuji_boot_log("wuji-vsync-irq: attach FAILED rc=0x%x intid=%u mode=%u mask=0x%x\r\n",
			    (unsigned)rc, WUJI_DPU_MDSS_INTID, mode, mask);
			return (int)rc;
		}
		gVsyncIrq.spiAttached  = 1U;
		gVsyncIrq.attachRb     = rb;
		gVsyncIrq.attachRouter = router;
	} else {
		rc = armcpu_spi_mask(WUJI_DPU_MDSS_INTID, false);
		if (rc != kIOReturnSuccess) {
			wr(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
			__atomic_store_n(&gVsyncIrq.enabled, 0U, __ATOMIC_RELEASE);
			wuji_boot_log("wuji-vsync-irq: unmask FAILED rc=0x%x intid=%u mode=%u\r\n",
			    (unsigned)rc, WUJI_DPU_MDSS_INTID, mode);
			return (int)rc;
		}
	}

	const uint32_t enRb = rd(mdssVa, WUJI_DPU_INTF1_TEAR_INTR_EN);
	wuji_boot_log("wuji-vsync-irq: attach rc=0 intid=%u rb=0x%x router=0x%llx mode=%u mask=0x%x "
	              "en_rb=0x%x mdss=0x%x tear_st=0x%x te_en=0x%x te_init=%u sync_h=0x%x "
	              "rd_cfg=%u->%u wr_cfg=%u ar=0x%x\r\n",
	    WUJI_DPU_MDSS_INTID, gVsyncIrq.attachRb, (unsigned long long)gVsyncIrq.attachRouter,
	    mode, mask, enRb, initMdssSt, initTearSt, teEn, teInit, syncH,
	    rdPtrCfg0, rdPtrCfg1, wrPtrCfg0, arReg);
	return 0;
}

extern "C" void
wuji_dpu_vsync_irq_stop(void)
{
	__atomic_store_n(&gVsyncIrq.enabled, 0U, __ATOMIC_RELEASE);
	if (gDpu.mdss.va) {
		wr(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
		wr(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
	}
	if (gVsyncIrq.spiAttached != 0U) {
		(void)armcpu_spi_mask(WUJI_DPU_MDSS_INTID, true);
	}
	drainVsyncIsr();
	__atomic_store_n(&gVsyncIrq.cb, static_cast<void (*)(void *)>(nullptr), __ATOMIC_RELEASE);
	gVsyncIrq.ctx = nullptr;
}

extern "C" void
wuji_dpu_vsync_irq_set_sleep(bool sleeping)
{
	if (gVsyncIrq.spiAttached == 0U || !gDpu.mdss.va) {
		return;
	}
	if (sleeping) {
		__atomic_store_n(&gVsyncIrq.sleeping, 1U, __ATOMIC_RELEASE);
		wr(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_EN, 0U);
		(void)armcpu_spi_mask(WUJI_DPU_MDSS_INTID, true);
		drainVsyncIsr();
		return;
	}
	if (__atomic_load_n(&gVsyncIrq.enabled, __ATOMIC_ACQUIRE) != 0U &&
	    __atomic_load_n(&gVsyncIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) == 0U &&
	    gVsyncIrq.targetMask != 0U) {
		if (gVsyncIrq.mode == WUJI_DPU_VSYNC_MODE_RD_PTR) {
			const uintptr_t mdssVa = gDpu.mdss.va;
			const uint32_t teInit  = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_INIT) & 0xFFFFU;
			const uint32_t syncH   = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_SYNC_HEIGHT) & 0xFFFFU;
			const uint32_t rdCfg   = rd(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG);
			const uint32_t wantCfg = wuji_dpu_vsync_rdptr_cfg_sanitize_v2(
			    rdCfg, teInit, syncH, gDpu.height ? gDpu.height : 2560U);
			if (wantCfg != rdCfg) {
				wr(mdssVa, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG, wantCfg);
			}
		}
		__atomic_fetch_add(&gVsyncIrq.seq, 1U, __ATOMIC_ACQ_REL);
		wuji_dpu_vsync_stats_on_wake(&gVsyncIrq.stats);
		__atomic_fetch_add(&gVsyncIrq.seq, 1U, __ATOMIC_RELEASE);
		wr(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
		wr(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_EN, gVsyncIrq.targetMask);
		__atomic_store_n(&gVsyncIrq.sleeping, 0U, __ATOMIC_RELEASE);
		(void)armcpu_spi_mask(WUJI_DPU_MDSS_INTID, false);
	} else {
		__atomic_store_n(&gVsyncIrq.sleeping, 0U, __ATOMIC_RELEASE);
	}
}

extern "C" bool
wuji_dpu_vsync_irq_active(void)
{
	/* Only suppress flip-driven DCVS / SW latch fallbacks once HW VSync IRQ is proven firing
	 * (count > 0); avoids starving A830Dcvs TE cadence if SPI delivery is silent. */
	return __atomic_load_n(&gVsyncIrq.enabled, __ATOMIC_ACQUIRE) != 0U &&
	       __atomic_load_n(&gVsyncIrq.sleeping, __ATOMIC_ACQUIRE) == 0U &&
	       __atomic_load_n(&gVsyncIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) == 0U &&
	       __atomic_load_n(&gVsyncIrq.stats.count, __ATOMIC_ACQUIRE) > 0ULL;
}

extern "C" bool
wuji_dpu_vsync_irq_snapshot(struct wuji_dpu_vsync_snap *out)
{
	if (!out) return false;
	if (gVsyncIrq.mode == WUJI_DPU_VSYNC_MODE_OFF) {
		wuji_dpu_vsync_stats_to_snap(nullptr, out);
		return false;
	}
	for (unsigned tries = 0U; tries < 64U; ++tries) {
		const uint32_t s0 = __atomic_load_n(&gVsyncIrq.seq, __ATOMIC_ACQUIRE);
		if ((s0 & 1U) != 0U) {
			__asm__ volatile("yield" ::: "memory");
			continue;
		}
		struct wuji_dpu_vsync_snap tmp;
		wuji_dpu_vsync_stats_to_snap(&gVsyncIrq.stats, &tmp);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		const uint32_t s1 = __atomic_load_n(&gVsyncIrq.seq, __ATOMIC_ACQUIRE);
		if (s0 == s1) {
			*out = tmp;
			return true;
		}
	}
	wuji_dpu_vsync_stats_to_snap(&gVsyncIrq.stats, out);
	return true;
}

extern "C" size_t
wuji_dpu_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0U;
	size_t used = 0U;
	int n = snprintf(buf, cap,
	    "  DIRECT-DPU13 %s flips=%u faults=%u | %s\r\n",
	    gDpu.status, gDpu.flips, gDpu.faults, gDpu.census);
	if (n > 0) {
		used = ((size_t)n < cap) ? (size_t)n : cap - 1U;
	}
	if (used + 32U < cap) {
		struct wuji_dpu_vsync_snap snap = {};
		(void)wuji_dpu_vsync_irq_snapshot(&snap);
		const unsigned en  = (__atomic_load_n(&gVsyncIrq.enabled, __ATOMIC_ACQUIRE) != 0U &&
		                      __atomic_load_n(&gVsyncIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) == 0U) ? 1U : 0U;
		const unsigned act = wuji_dpu_vsync_irq_active() ? 1U : 0U;
		const unsigned sl  = __atomic_load_n(&gVsyncIrq.sleeping, __ATOMIC_ACQUIRE) ? 1U : 0U;
		const uint64_t spiCnt = (gVsyncIrq.spiAttached != 0U) ? armcpu_spi_count(WUJI_DPU_MDSS_INTID) : 0ULL;
		uint32_t enReg = 0U, rdCfg = 0U, mdssSt = 0U, tearSt = 0U;
		if (gDpu.mdss.va && sl == 0U && gVsyncIrq.mode != WUJI_DPU_VSYNC_MODE_OFF) {
			enReg  = rd(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_EN);
			rdCfg  = rd(gDpu.mdss.va, WUJI_DPU_INTF1_BASE + WUJI_DPU_TEAR_RD_PTR_IRQ_CFG) & 0xFFFFU;
			mdssSt = rd(gDpu.mdss.va, WUJI_DPU_MDSS_HW_INTR_STATUS);
			tearSt = rd(gDpu.mdss.va, WUJI_DPU_INTF1_TEAR_INTR_ST);
		}
		int m = snprintf(buf + used, cap - used,
		    "  VSYNC-IRQ en=%u act=%u mode=%u sleep=%u cnt=%llu spi=%llu spurious=%u dt_last=%u dt_min=%u dt_max=%u storm=%u en_reg=0x%x rd_cfg=%u mdss=0x%x tear=0x%x\r\n",
		    en, act, gVsyncIrq.mode, sl,
		    (unsigned long long)snap.count, (unsigned long long)spiCnt,
		    snap.spurious, snap.dt_last_us, snap.dt_min_us, snap.dt_max_us, snap.storm_tripped,
		    enReg, rdCfg, mdssSt, tearSt);
		if (m > 0) {
			const size_t rem = cap - used;
			used += ((size_t)m < rem) ? (size_t)m : rem - 1U;
		}
	}
	return used;
}
