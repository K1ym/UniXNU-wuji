/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) WCN7860 (Peach)
 * Stage 1 Wi-Fi / PCIe0 Bring-Up Probe & Symmetric Quiesce.
 *
 * Strictly opt-in:
 *   - Default (wuji-wifi=0): touches NOTHING at boot.
 *   - wuji-wifi=1 or USB console "wifi 1":
 *       1. Vote 7 Wuji WCN7860 RPMh VRM rails (L2G/L3G/S1J/S2J/S7F/S8F + Wuji L3K_E1)
 *          + vrm.wcal + C1A_E0 rfclk + QPC0 BCM via APPS RSC drv-2 (0x18920000).
 *       2. Verify & enable pmk8850 gpio3 sleep_clk and hold pmh0104 gpio5 BT_EN low
 *          via SPMI v8 (strict read-only PERPH_TYPE==0x10 safety check before any write).
 *       3. Configure TLMM (0x0F100000) WCN/PCIe0 pins and pulse WLAN_EN (GPIO 16).
 *       4. Vote PCIe0 QMP PHY rails (L3I_E0 880 mV, L1D_E0 1200 mV) + GCC GDSCs/clocks
 *          + TCSR_CC 0x01FD5044 bit 0.
 *       5. Program PARF (0x01C00000) + Wuji 0x4b0 QMP PHY (0x01C06000, 197 entries),
 *          release PERST# (GPIO 102), poll LTSSM L0.
 *       6. Program BDF->SID table (0x0000->0x1400, 0x0100->0x1401), iATU CFG0, verify
 *          WCN7860 hw2.0 EP ID == 0x110e17cb (17cb:110e), size & map BAR0 @ 0x40400000.
 *       7. Allocate free Apps-SMMU SMR + high bypass bank (CB76) for SID 0x1400/mask 0x1,
 *          verifying UFS SMR0/S2CR0/CB0 remain 100% unchanged before & after.
 *   - USB console "wifi 0": symmetric quiesce restoring clocks/GDSCs/SMMU/PERST#/WLAN_EN.
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

#include "wuji_goodix_proto.h"
#include "wuji_wifi_proto.h"
#include "wuji_pcie0_phy_table.h"
#include "wuji_gcc_arbiter.h"
#include "wuji_wifi_stage2.h"
#include "wuji_wifi_net.h"

extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
extern "C" int wuji_wifi_stage1_probe(void);
extern "C" int wuji_wifi_stage2_bringup(unsigned mode);

namespace {

/* Verified SM8850 (canoe_v2.dts + gcc-canoe.ko) MMIO bases */
constexpr uint64_t kCmdDbBase       = 0x81C60000ULL;
constexpr uint64_t kCmdDbSize       = 0x00020000ULL;
constexpr uint64_t kAppsRscDrv2Base = 0x18920000ULL;
constexpr uint64_t kAppsRscDrv2Size = 0x00010000ULL;
constexpr uint32_t kAppsRscTcsOff   = 0x0D00U;

constexpr uint64_t kSpmiCoreBase    = 0x0C400000ULL;
constexpr uint64_t kSpmiChnlMapBase = 0x0C403000ULL;
constexpr uint64_t kSpmiOwner0Base  = 0x0C42A000ULL;
constexpr uint64_t kSpmiOwner1Base  = 0x0C43B000ULL;
constexpr uint64_t kSpmiObsrvrBase  = 0x0C4C0000ULL;
constexpr uint64_t kSpmiChnlsBase   = 0x0C900000ULL;

constexpr uint64_t kGccBase         = 0x00100000ULL;
constexpr uint64_t kTlmmBase        = 0x0F100000ULL; /* Live-verified on Wuji; NEVER 0x0F000000! */
constexpr uint64_t kParfBase        = 0x01C00000ULL;
constexpr uint64_t kPhyBase         = 0x01C06000ULL;
constexpr uint64_t kTcsrCcBase      = 0x01FD5000ULL;
constexpr uint64_t kDmCoreBase      = 0x0400000000ULL;
constexpr uint64_t kIatuBase        = 0x0410000000ULL;
constexpr uint64_t kAppsSmmuBase    = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize    = 0x00100000ULL;

/* GCC PCIe0 offsets verified bit-for-bit against stock gcc-canoe.ko */
constexpr uint32_t kVoteAggreOff        = 0x52000U;
constexpr uint32_t kVoteAggreBits       = (1U << 12) | (1U << 19) | (1U << 20) | (1U << 22);
constexpr uint32_t kVotePcie0Off        = 0x52008U;
constexpr uint32_t kVotePcie0Bits       = 0x6FU; /* slv|mstr|cfg|aux|slv_q2a|cnoc_sf */
constexpr uint32_t kVotePcie0PipeBit    = (1U << 4);
constexpr uint32_t kVotePhyAuxOff       = 0x52018U;
constexpr uint32_t kVotePhyAuxBit       = (1U << 31);

constexpr uint32_t kGccPcieWinBase      = 0x6B000U;
constexpr uint32_t kPcie0BcrOff         = 0x6B000U;
constexpr uint32_t kPcie0GdscOff        = 0x6B004U;
constexpr uint32_t kPcie0SlvHalt        = 0x6B020U;
constexpr uint32_t kPcie0MstrHalt       = 0x6B030U;
constexpr uint32_t kPcie0CfgHalt        = 0x6B040U;
constexpr uint32_t kPcie0AuxHalt        = 0x6B044U;
constexpr uint32_t kPcie0PhyAuxHalt     = 0x6B054U;
constexpr uint32_t kPcie0PipeHalt       = 0x6B064U;
constexpr uint32_t kPcie0PhyRchngHalt   = 0x6B074U;
constexpr uint32_t kPcie0PhyRchngCmd    = 0x6B078U;
constexpr uint32_t kPcie0PhyRchngCfg    = 0x6B07CU;
constexpr uint32_t kPcie0PipeMux        = 0x6B090U;
constexpr uint32_t kPcie0PhyGdscOff     = 0x6C000U;
constexpr uint32_t kPcie0PhyBcrOff      = 0x6C01CU;
constexpr uint32_t kPcie0PhyNocsrBcrOff = 0x6C028U;

/* PARF & DBI offsets */
constexpr uint32_t kParfSysCtrl     = 0x0000U;
constexpr uint32_t kParfPmCtrl      = 0x0020U;
constexpr uint32_t kParfPhyCtrl     = 0x0040U;
constexpr uint32_t kParfMhiClkReset = 0x0174U;
constexpr uint32_t kParfAxiHalt     = 0x01A8U;
constexpr uint32_t kParfLtssm       = 0x01B0U;
constexpr uint32_t kParfDbiBase     = 0x0350U;
constexpr uint32_t kParfDbiBaseHi   = 0x0354U;
constexpr uint32_t kParfSlvSpace    = 0x0358U;
constexpr uint32_t kParfSlvSpaceHi  = 0x035CU;
constexpr uint32_t kParfAtuBase     = 0x0634U;
constexpr uint32_t kParfAtuBaseHi   = 0x0638U;
constexpr uint32_t kParfDeviceType  = 0x1000U;

constexpr uint32_t kDbiBusNumbers   = 0x0018U;
constexpr uint32_t kDbiDebug0       = 0x0728U;
constexpr uint32_t kDbiDebug1       = 0x072CU;

enum : uint32_t {
	kDoneRail  = 1U << 0,
	kDonePwr   = 1U << 1,
	kDoneGdsc  = 1U << 2,
	kDoneClk   = 1U << 3,
	kDoneD2    = 1U << 4,
	kDonePhy   = 1U << 5,
	kDoneLtssm = 1U << 6,
	kDoneSid   = 1U << 7,
	kDoneAtu0  = 1U << 8,
	kDoneBar0  = 1U << 9,
	kDoneSmmu  = 1U << 10,
};

struct RegWin {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

bool mapWin(RegWin &w, uint64_t phys, uint64_t size) {
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
	if (!m) return false;
	w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
	m->release();
	if (!w.map) return false;
	w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
	return w.va != nullptr;
}

void unmapWin(RegWin &w) {
	if (w.map) w.map->release();
	w.map = nullptr;
	w.va = nullptr;
}

inline uint32_t rd32(volatile uint8_t *b, uint32_t off) {
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(b + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

void wlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void wlog(const char *fmt, ...) {
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	wuji_boot_log("%s", buf);
}

struct WifiSaved {
	uint32_t c16, i16;
	uint32_t c102, i102;
	uint32_t g0, g1;
	uint32_t v0, v8, v18, t0;
	uint32_t rcg, mux, pd;
	uint32_t sidCfg;
	uint32_t sidTbl[256];
	uint32_t rpXcap, rpCmd, rpWin;
	uint32_t epCmd, bar0, bar1;
	bool     bar64;
	uint32_t ufsCensus[4];
	bool     ufsCensusValid;
	uint32_t smmuOldSmr, smmuOldS2cr;
};

struct WifiState {
	IOLock       *lock;
	thread_call_t bootCall;
	uint32_t      bootSched;
	RegWin        gccVote, gccPcie, tcsr;
	RegWin        tlmmWlan, tlmmPerst, tlmmSol;
	RegWin        parf, phy, dmCore, iatu, epCfg, bar0, smmu;
	WifiSaved     saved;
	struct wuji_pcie_smmu_plan smmuPlan;
	uint32_t      smmuPages;
	uint32_t      ufsCbOff;
	uint32_t      done;
	uint32_t      railMask;
	uint32_t      phyRailMask;
	uint32_t      lnkSta;
	uint32_t      linkMs;
	uint32_t      epId;
	uint32_t      bar0Addr;
	uint32_t      bar0Size;
	uint32_t      bar0Word0;
	uint16_t      epPcieCap;
	uint16_t      epMsiCap;
	unsigned      bootMode;
	int32_t       lastErr;
	char          lastStage[40];
};

/* Pure .bss zero-initialized state (no C++ global constructor) */
static WifiState gWifi;

IOLock *getLock() {
	IOLock *l = __atomic_load_n(&gWifi.lock, __ATOMIC_ACQUIRE);
	if (l) return l;
	IOLock *cand = IOLockAlloc();
	if (!cand) return nullptr;
	if (!__atomic_compare_exchange_n(&gWifi.lock, &l, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLockFree(cand);
		return l;
	}
	return cand;
}

void setStage(const char *st, int32_t err) {
	strlcpy(gWifi.lastStage, st, sizeof(gWifi.lastStage));
	gWifi.lastErr = err;
}

/* --- cmd-db lookup (81c60000) & APPS RSC v3 active writes (18920000) --- */
uint32_t cmdDbFind(volatile uint8_t *db, const char *name) {
	if (!db || !name) return 0U;
	if (rd32(db, 0x04U) != WUJI_CMD_DB_MAGIC) return 0U;
	char key[8];
	memset(key, 0, sizeof(key));
	for (size_t i = 0; i < 8U && name[i]; ++i) key[i] = name[i];

	for (uint32_t r = 0; r < 8U; ++r) {
		uint32_t rh = WUJI_CMD_DB_RSC_HDR_OFF + r * WUJI_CMD_DB_RSC_HDR_STRIDE;
		uint32_t w0 = rd32(db, rh);
		uint32_t w1 = rd32(db, rh + 4U);
		uint16_t slv  = (uint16_t)(w0 & 0xFFFFU);
		uint16_t hoff = (uint16_t)((w0 >> 16) & 0xFFFFU);
		uint16_t cnt  = (uint16_t)((w1 >> 16) & 0xFFFFU);
		if (slv == 0U) break;
		if (cnt == 0U || cnt > 1024U) continue;
		uint32_t base = WUJI_CMD_DB_DATA_OFF + (uint32_t)hoff;
		for (uint32_t e = 0; e < cnt; ++e) {
			uint32_t eo = base + e * WUJI_CMD_DB_ENTRY_STRIDE;
			if (eo + WUJI_CMD_DB_ENTRY_STRIDE > kCmdDbSize) break;
			uint32_t nw0 = rd32(db, eo);
			uint32_t nw1 = rd32(db, eo + 4U);
			char cur[8];
			memcpy(cur, &nw0, 4U);
			memcpy(cur + 4, &nw1, 4U);
			if (memcmp(cur, key, 8U) == 0) {
				return rd32(db, eo + WUJI_CMD_DB_ENTRY_ADDR_OFF);
			}
		}
	}
	return 0U;
}

bool rscSendActive(volatile uint8_t *rsc, const uint32_t *addrs, const uint32_t *datas, uint32_t count) {
	if (!rsc || count == 0U || count > 4U) return false;
	uint32_t rscVer = rd32(rsc, 0x00U);
	uint32_t maj = (rscVer >> 16) & 0xFFU;
	bool isV3 = (maj == 0U || maj >= 3U);

	const uint32_t tcs        = kAppsRscTcsOff;
	const uint32_t offIrqClr  = 0x08U;
	const uint32_t offCtrl    = isV3 ? 0x24U : 0x14U;
	const uint32_t offStat    = isV3 ? 0x28U : 0x18U;
	const uint32_t offEnable  = isV3 ? 0x2CU : 0x1CU;
	const uint32_t offMsgId   = isV3 ? 0x34U : 0x30U;
	const uint32_t offAddr    = isV3 ? 0x38U : 0x34U;
	const uint32_t offData    = isV3 ? 0x3CU : 0x38U;
	const uint32_t cmdStride  = isV3 ? 0x18U : 0x14U;

	bool idle = false;
	for (unsigned i = 0; i < 4000U; ++i) {
		if (rd32(rsc, tcs + offStat) & 1U) { idle = true; break; }
		IODelay(2);
	}
	if (!idle) return false;

	wr32(rsc, tcs + offIrqClr, 1U);
	for (uint32_t i = 0; i < count; ++i) {
		wr32(rsc, tcs + offMsgId + i * cmdStride, 0x00010108U);
		wr32(rsc, tcs + offAddr  + i * cmdStride, addrs[i]);
		wr32(rsc, tcs + offData  + i * cmdStride, datas[i]);
	}
	wr32(rsc, tcs + offEnable, (1U << count) - 1U);

	uint32_t ctrl = rd32(rsc, tcs + offCtrl);
	wr32(rsc, tcs + offCtrl, ctrl & ~0x01000000U);
	wr32(rsc, tcs + offCtrl, ctrl & ~0x01010000U);
	wr32(rsc, tcs + offCtrl, 0x00010000U);
	wr32(rsc, tcs + offCtrl, 0x01010000U);

	for (unsigned i = 0; i < 8000U; ++i) {
		if (rd32(rsc, tcs + offStat) & 1U) return true;
		IODelay(2);
	}
	return false;
}

bool rscVoteVrm(volatile uint8_t *rsc, uint32_t addr, uint32_t mv, uint32_t enable, uint32_t mode) {
	const uint32_t addrs[3] = { addr + 8U, addr + 0U, addr + 4U };
	const uint32_t datas[3] = { mode, mv, enable };
	return rscSendActive(rsc, addrs, datas, 3U);
}

/* --- SPMI v8 helpers with strict read-only PERPH_TYPE==0x10 safety gate --- */
int spmiWait(volatile uint8_t *ch) {
	for (unsigned i = 0; i < 50000U; ++i) {
		uint32_t st = rd32(ch, 0x08U);
		if (st & 1U) return (st & 0xEU) ? -2 : 0;
	}
	return -1;
}

int spmiRead8(volatile uint8_t *base, uint32_t stride, uint32_t apid, uint8_t reg, uint8_t *out) {
	volatile uint8_t *ch = base + (size_t)stride * apid;
	wr32(ch, 0x00U, (1U << 27) | ((uint32_t)reg << 4));
	int rc = spmiWait(ch);
	if (rc == 0 && out) *out = (uint8_t)(rd32(ch, 0x18U) & 0xFFU);
	return rc;
}

int spmiWrite8(volatile uint8_t *base, uint32_t stride, uint32_t apid, uint8_t reg, uint8_t val) {
	volatile uint8_t *ch = base + (size_t)stride * apid;
	wr32(ch, 0x10U, val);
	wr32(ch, 0x00U, (0U << 27) | ((uint32_t)reg << 4));
	return spmiWait(ch);
}

int spmiConfigureGpio(uint32_t bus, uint32_t ppid, uint8_t vin, uint8_t outSrc, bool isAltFunc) {
	RegWin core = {}, cmap = {}, owner = {}, chnls = {}, obs = {};
	const uint64_t ownerPa = (bus == 0U) ? kSpmiOwner0Base : kSpmiOwner1Base;
	if (!mapWin(core, kSpmiCoreBase, 0x3000ULL) ||
	    !mapWin(cmap, kSpmiChnlMapBase, 0x8000ULL) ||
	    !mapWin(owner, ownerPa, 0x8000ULL)) {
		unmapWin(core); unmapWin(cmap); unmapWin(owner);
		return -12;
	}
	uint32_t ver   = rd32(core.va, 0x00U);
	uint32_t feat0 = rd32(core.va, 0x04U);
	uint32_t feat1 = rd32(core.va, 0x08U);
	bool isV8 = (ver >= 0x80000000U);
	uint32_t bus0Cnt = isV8 ? (feat0 & 0x1FFFU) : 512U;
	uint32_t bus1Cnt = isV8 ? (feat1 & 0x1FFFU) : 0U;
	uint32_t start   = (bus == 0U || !isV8) ? 0U : bus0Cnt;
	uint32_t end     = (bus == 0U || !isV8) ? bus0Cnt : (bus0Cnt + bus1Cnt);

	int apid = -1, owFound = -1;
	for (uint32_t i = start; i < end && i < 8192U; ++i) {
		uint32_t m = rd32(cmap.va, i * 4U);
		if (!m || (m & 0xFFFU) != ppid) continue;
		uint32_t owAbs = rd32(owner.va, i * 4U) & 7U;
		uint32_t owRel = rd32(owner.va, (i - start) * 4U) & 7U;
		int ow = (owAbs == 0U || owRel == 0U) ? 0 : (int)owAbs;
		if (apid < 0 || ow == 0) { apid = (int)i; owFound = ow; }
	}
	unmapWin(core); unmapWin(cmap); unmapWin(owner);

	if (apid < 0 || owFound != 0) {
		wlog("wuji: wifi: spmi bus%u ppid=0x%03x not EE0 (apid=%d ow=%d)\r\n", bus, ppid, apid, owFound);
		return -13;
	}
	if (!mapWin(chnls, kSpmiChnlsBase, 0x400000ULL) || !mapWin(obs, kSpmiObsrvrBase, 0x400000ULL)) {
		unmapWin(chnls); unmapWin(obs);
		return -12;
	}
	const uint32_t rwStride  = isV8 ? 0x200U : 0x1000U;
	const uint32_t obsStride = isV8 ? 0x20U  : 0x1000U;
	uint8_t oType = 0, oSub = 0, cType = 0, cSub = 0;
	int orc = spmiRead8(obs.va, obsStride, (uint32_t)apid, 0x04U, &oType);
	if (!orc) orc = spmiRead8(obs.va, obsStride, (uint32_t)apid, 0x05U, &oSub);
	int crc = spmiRead8(chnls.va, rwStride, (uint32_t)apid, 0x04U, &cType);
	if (!crc) crc = spmiRead8(chnls.va, rwStride, (uint32_t)apid, 0x05U, &cSub);
	if (orc != 0 || crc != 0 || oType != 0x10U || cType != 0x10U || oSub != cSub) {
		wlog("wuji: wifi: spmi ppid=0x%03x SAFETY ABORT obs(%d,%02x/%02x) chn(%d,%02x/%02x)\r\n",
		     ppid, orc, oType, oSub, crc, cType, cSub);
		unmapWin(obs); unmapWin(chnls);
		return -14;
	}
	int rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x42U, 5U);     /* no pull */
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x41U, vin);
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x45U, 3U); /* CMOS high drive */
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x40U, 1U); /* output */
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x44U, isAltFunc ? 2U : outSrc);
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x46U, 0x80U);
	unmapWin(obs); unmapWin(chnls);
	wlog("wuji: wifi: spmi bus%u ppid=0x%03x apid=%d rc=%d\r\n", bus, ppid, apid, rc);
	return rc;
}

/* --- TLMM pin accessors --- */
uint32_t gpioReadCfg(uint32_t pin) {
	if (pin >= WUJI_GPIO_WLAN_EN && pin < WUJI_GPIO_WLAN_EN + 4U)
		return rd32(gWifi.tlmmWlan.va, (pin - WUJI_GPIO_WLAN_EN) * 0x1000U);
	if (pin >= WUJI_GPIO_PCIE0_PERST && pin < WUJI_GPIO_PCIE0_PERST + 4U)
		return rd32(gWifi.tlmmPerst.va, (pin - WUJI_GPIO_PCIE0_PERST) * 0x1000U);
	if (pin >= WUJI_GPIO_WLAN_HOST_SOL && pin < WUJI_GPIO_WLAN_HOST_SOL + 2U)
		return rd32(gWifi.tlmmSol.va, (pin - WUJI_GPIO_WLAN_HOST_SOL) * 0x1000U);
	return 0U;
}

uint32_t gpioReadIo(uint32_t pin) {
	if (pin >= WUJI_GPIO_WLAN_EN && pin < WUJI_GPIO_WLAN_EN + 4U)
		return rd32(gWifi.tlmmWlan.va, (pin - WUJI_GPIO_WLAN_EN) * 0x1000U + 4U);
	if (pin >= WUJI_GPIO_PCIE0_PERST && pin < WUJI_GPIO_PCIE0_PERST + 4U)
		return rd32(gWifi.tlmmPerst.va, (pin - WUJI_GPIO_PCIE0_PERST) * 0x1000U + 4U);
	if (pin >= WUJI_GPIO_WLAN_HOST_SOL && pin < WUJI_GPIO_WLAN_HOST_SOL + 2U)
		return rd32(gWifi.tlmmSol.va, (pin - WUJI_GPIO_WLAN_HOST_SOL) * 0x1000U + 4U);
	return 0U;
}

void gpioWriteCfg(uint32_t pin, uint32_t val) {
	if (pin >= WUJI_GPIO_WLAN_EN && pin < WUJI_GPIO_WLAN_EN + 4U)
		wr32(gWifi.tlmmWlan.va, (pin - WUJI_GPIO_WLAN_EN) * 0x1000U, val);
	else if (pin >= WUJI_GPIO_PCIE0_PERST && pin < WUJI_GPIO_PCIE0_PERST + 4U)
		wr32(gWifi.tlmmPerst.va, (pin - WUJI_GPIO_PCIE0_PERST) * 0x1000U, val);
	else if (pin >= WUJI_GPIO_WLAN_HOST_SOL && pin < WUJI_GPIO_WLAN_HOST_SOL + 2U)
		wr32(gWifi.tlmmSol.va, (pin - WUJI_GPIO_WLAN_HOST_SOL) * 0x1000U, val);
}

void gpioWriteOut(uint32_t pin, bool high) {
	uint32_t v = high ? 2U : 0U;
	if (pin >= WUJI_GPIO_WLAN_EN && pin < WUJI_GPIO_WLAN_EN + 4U)
		wr32(gWifi.tlmmWlan.va, (pin - WUJI_GPIO_WLAN_EN) * 0x1000U + 4U, v);
	else if (pin >= WUJI_GPIO_PCIE0_PERST && pin < WUJI_GPIO_PCIE0_PERST + 4U)
		wr32(gWifi.tlmmPerst.va, (pin - WUJI_GPIO_PCIE0_PERST) * 0x1000U + 4U, v);
	else if (pin >= WUJI_GPIO_WLAN_HOST_SOL && pin < WUJI_GPIO_WLAN_HOST_SOL + 2U)
		wr32(gWifi.tlmmSol.va, (pin - WUJI_GPIO_WLAN_HOST_SOL) * 0x1000U + 4U, v);
}

bool voteWcnAndPhyRails(bool phyOnly) {
	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, kCmdDbBase, kCmdDbSize) || !mapWin(rscW, kAppsRscDrv2Base, kAppsRscDrv2Size)) {
		unmapWin(dbW); unmapWin(rscW);
		return false;
	}
	const struct wuji_wifi_rail_spec *specs = phyOnly ? kWujiPcie0PhyRails : kWujiWcnRails;
	const size_t n = phyOnly ? kWujiPcie0PhyRailCount : kWujiWcnRailCount;
	uint32_t mask = 0U, ackFail = 0U;

	for (size_t i = 0; i < n; ++i) {
		uint32_t addr = cmdDbFind(dbW.va, specs[i].name);
		if (!addr && specs[i].alt_name) addr = cmdDbFind(dbW.va, specs[i].alt_name);
		if (!addr) {
			wlog("wuji: wifi: cmd-db missing %s\r\n", specs[i].name);
			continue;
		}
		if (rscVoteVrm(rscW.va, addr, specs[i].mv, 1U, specs[i].mode)) {
			mask |= (1U << i);
		} else {
			ackFail++;
			wlog("wuji: wifi: RPMh timeout %s (0x%x)\r\n", specs[i].name, addr);
		}
		IOSleep(phyOnly ? 2 : 5);
	}

	if (!phyOnly) {
		/* Vote PCIe0 NoC BCM (QPC0), wcal-pbs (vrm.wcal), and RF clock (C1A_E0 / rfclka1) */
		uint32_t qpc = cmdDbFind(dbW.va, "QPC0");
		if (qpc) {
			uint32_t v = (1U << 30) | (1U << 29) | (0x400U << 14) | 0x400U;
			(void)rscSendActive(rscW.va, &qpc, &v, 1U);
		}
		uint32_t wcal = cmdDbFind(dbW.va, "vrm.wcal");
		if (wcal) {
			uint32_t a = wcal + 4U, v = 1U;
			(void)rscSendActive(rscW.va, &a, &v, 1U);
		}
		static const char *const kRfClks[] = { "C1A_E0", "rfclka1", "rfclkd1", "rfclk1" };
		uint32_t rfAddr = 0U;
		const char *rfHit = "none";
		for (size_t i = 0; i < sizeof(kRfClks) / sizeof(kRfClks[0]); ++i) {
			rfAddr = cmdDbFind(dbW.va, kRfClks[i]);
			if (rfAddr) {
				rfHit = kRfClks[i];
				uint32_t a = rfAddr + 4U, v = 1U;
				(void)rscSendActive(rscW.va, &a, &v, 1U);
				break;
			}
		}
		gWifi.railMask = mask;
		wlog("wuji: wifi: WCN RPMh mask=0x%02x/%02x fail=%u qpc0=0x%x wcal=0x%x rfclk=%s(0x%x)\r\n",
		     mask, (uint32_t)((1U << n) - 1U), ackFail, qpc, wcal, rfHit, rfAddr);
	} else {
		gWifi.phyRailMask = mask;
		wlog("wuji: wifi: PCIe0 PHY RPMh mask=0x%02x/%02x fail=%u\r\n",
		     mask, (uint32_t)((1U << n) - 1U), ackFail);
	}

	unmapWin(rscW);
	unmapWin(dbW);
	return (mask == ((1U << n) - 1U)) && (ackFail == 0U);
}

bool gdscEnable(uint32_t off) {
	const uint32_t regOff = off - kGccPcieWinBase;
	wr32(gWifi.gccPcie.va, regOff, rd32(gWifi.gccPcie.va, regOff) & ~1U);
	for (unsigned t = 0; t < 1000U; ++t) {
		if (rd32(gWifi.gccPcie.va, regOff) & (1U << 31)) return true;
		IODelay(100);
	}
	wlog("wuji: wifi: GDSC +0x%x timeout (0x%08x)\r\n", off, rd32(gWifi.gccPcie.va, regOff));
	return false;
}

bool pcieLinkIsUp() {
	if (!gWifi.dmCore.va) return false;
	if (gWifi.saved.rpXcap != 0U) {
		uint32_t lnk = rd32(gWifi.dmCore.va, gWifi.saved.rpXcap + 0x10U) >> 16;
		return (lnk & (1U << 13)) != 0U;
	}
	uint32_t d0 = rd32(gWifi.dmCore.va, kDbiDebug0);
	uint32_t d1 = rd32(gWifi.dmCore.va, kDbiDebug1);
	return (d1 & (1U << 4)) && !(d1 & (1U << 29)) && ((d0 & 0x3FU) == 0x11U);
}

bool ufsCensus(const char *tag, bool compare) {
	if (!gWifi.smmu.va) return false;
	uint32_t smr0  = rd32(gWifi.smmu.va, 0x800U);
	uint32_t s2cr0 = rd32(gWifi.smmu.va, 0xC00U);
	uint32_t cbSct = gWifi.ufsCbOff ? rd32(gWifi.smmu.va, gWifi.ufsCbOff + 0x00U) : 0U;
	uint32_t cbTtb = gWifi.ufsCbOff ? rd32(gWifi.smmu.va, gWifi.ufsCbOff + 0x20U) : 0U;
	uint32_t cur[4] = { smr0, s2cr0, cbSct, cbTtb };

	if (!compare) {
		if (smr0 == 0xFFFFFFFFU || s2cr0 == 0xFFFFFFFFU) return false;
		memcpy(gWifi.saved.ufsCensus, cur, sizeof(cur));
		gWifi.saved.ufsCensusValid = true;
		wlog("wuji: wifi: SMMU UFS census(%s) SMR0=%08x S2CR0=%08x CB0=(%08x,%08x)\r\n",
		     tag, smr0, s2cr0, cbSct, cbTtb);
		return true;
	}
	bool ok = gWifi.saved.ufsCensusValid && (memcmp(cur, gWifi.saved.ufsCensus, sizeof(cur)) == 0);
	wlog("wuji: wifi: SMMU UFS census(%s) SMR0=%08x S2CR0=%08x CB0=(%08x,%08x) (%s)\r\n",
	     tag, smr0, s2cr0, cbSct, cbTtb, ok ? "unchanged" : "CHANGED!");
	return ok;
}

bool smmuProgramBypass() {
	if (!mapWin(gWifi.smmu, kAppsSmmuBase, kAppsSmmuSize)) return false;
	uint32_t idr0 = rd32(gWifi.smmu.va, 0x20U);
	uint32_t idr1 = rd32(gWifi.smmu.va, 0x24U);
	uint32_t numSmrg = idr0 & 0xFFU;
	uint32_t ncb     = idr1 & 0xFFU;
	gWifi.smmuPages  = 1U << (((idr1 >> 28) & 7U) + 1U);
	if (numSmrg > 128U) numSmrg = 128U;
	if (ncb > 128U) ncb = 128U;

	uint32_t s2cr0 = rd32(gWifi.smmu.va, 0xC00U);
	if (((s2cr0 >> 16) & 3U) == 0U && (s2cr0 & 0xFFU) < ncb)
		gWifi.ufsCbOff = (gWifi.smmuPages + (s2cr0 & 0xFFU)) * 4096U;
	if (!ufsCensus("before", false)) return false;

	uint32_t smrTbl[128] = {}, s2crTbl[128] = {}, sctlrTbl[128] = {};
	for (uint32_t i = 0; i < numSmrg; ++i) {
		smrTbl[i]  = rd32(gWifi.smmu.va, 0x800U + 4U * i);
		s2crTbl[i] = rd32(gWifi.smmu.va, 0xC00U + 4U * i);
	}
	for (uint32_t b = 0; b < ncb; ++b)
		sctlrTbl[b] = rd32(gWifi.smmu.va, (gWifi.smmuPages + b) * 4096U);

	gWifi.smmuPlan = wuji_pcie_smmu_plan_masked(
	    numSmrg, ncb, smrTbl, s2crTbl, sctlrTbl,
	    WUJI_PCIE0_SMMU_SID_BASE, WUJI_PCIE0_SMMU_SID_MASK);
	if (!gWifi.smmuPlan.ok) {
		wlog("wuji: wifi: SMMU plan failed err=%u\r\n", gWifi.smmuPlan.err);
		return false;
	}

	gWifi.saved.smmuOldSmr  = smrTbl[gWifi.smmuPlan.slot];
	gWifi.saved.smmuOldS2cr = s2crTbl[gWifi.smmuPlan.slot];
	gWifi.done |= kDoneSmmu;

	if (!gWifi.smmuPlan.reuse) {
		const uint32_t b = gWifi.smmuPlan.bank;
		const uint32_t cbOff = (gWifi.smmuPages + b) * 4096U;
		wr32(gWifi.smmu.va, cbOff, 0U);                 /* SCTLR = 0 (S1 bypass) */
		wr32(gWifi.smmu.va, 0x1800U + 4U * b, 1U);      /* CBA2R = 64-bit */
		wr32(gWifi.smmu.va, 0x1000U + 4U * b, 0x10000U);/* CBAR  = S1 + S2 bypass */
		wr32(gWifi.smmu.va, 0xC00U + 4U * gWifi.smmuPlan.slot, gWifi.smmuPlan.s2cr_val);
		wr32(gWifi.smmu.va, 0x800U + 4U * gWifi.smmuPlan.slot, gWifi.smmuPlan.smr_val);
	}

	uint32_t gfsr = rd32(gWifi.smmu.va, 0x48U);
	uint32_t cbFsr = rd32(gWifi.smmu.va, (gWifi.smmuPages + gWifi.smmuPlan.bank) * 4096U + 0x58U);
	wlog("wuji: wifi: SMMU SID 0x1400/mask 0x1 -> SMR=%u CB=%u (reuse=%d GFSR=0x%x FSR=0x%x)\r\n",
	     gWifi.smmuPlan.slot, gWifi.smmuPlan.bank, gWifi.smmuPlan.reuse ? 1 : 0, gfsr, cbFsr);
	return ufsCensus("after-map", true);
}

int pcieEnableBusMaster(bool enable) {
	if (!gWifi.dmCore.va || !gWifi.epCfg.va) return -ENODEV;
	uint32_t rp = rd32(gWifi.dmCore.va, 0x0004U);
	uint32_t ep = rd32(gWifi.epCfg.va,  0x0004U);
	if (enable) {
		rp |= 0x0006U; /* MEM + Bus Master */
		ep |= 0x0006U;
	} else {
		rp &= ~0x0004U;
		ep &= ~0x0004U;
	}
	wr32(gWifi.dmCore.va, 0x0004U, rp);
	wr32(gWifi.epCfg.va,  0x0004U, ep);
	return 0;
}

void quiesceLocked(const char *reason) {
	wuji_wifi_stage2_stop(reason);
	uint32_t d = gWifi.done;
	if (d == 0U) return;
	wlog("wuji: wifi: quiesce(%s) done=0x%x\r\n", reason ? reason : "?", d);

	if ((d & kDoneSmmu) && gWifi.smmu.va && gWifi.smmuPlan.ok && !gWifi.smmuPlan.reuse) {
		wr32(gWifi.smmu.va, 0x800U + 4U * gWifi.smmuPlan.slot, gWifi.saved.smmuOldSmr);
		wr32(gWifi.smmu.va, 0xC00U + 4U * gWifi.smmuPlan.slot, gWifi.saved.smmuOldS2cr);
		(void)ufsCensus("after-quiesce", true);
	}
	if ((d & kDoneBar0) && gWifi.epCfg.va && gWifi.dmCore.va && gWifi.iatu.va) {
		wr32(gWifi.epCfg.va, 0x0004U, (rd32(gWifi.epCfg.va, 0x0004U) & 0xFFFF0000U) | gWifi.saved.epCmd);
		wr32(gWifi.iatu.va, 0x0204U, 0U);
		wr32(gWifi.dmCore.va, 0x0004U, gWifi.saved.rpCmd);
		wr32(gWifi.dmCore.va, 0x0020U, gWifi.saved.rpWin);
		wr32(gWifi.epCfg.va, 0x0010U, gWifi.saved.bar0);
		if (gWifi.saved.bar64) wr32(gWifi.epCfg.va, 0x0014U, gWifi.saved.bar1);
	}
	if ((d & kDoneAtu0) && gWifi.iatu.va) wr32(gWifi.iatu.va, 0x0004U, 0U);
	if ((d & kDoneSid) && gWifi.parf.va) {
		volatile uint8_t *tbl = gWifi.parf.va + 0x2000U;
		for (unsigned i = 0; i < 256U; ++i) wr32(tbl, 4U * i, gWifi.saved.sidTbl[i]);
		wr32(tbl, 0xC00U, gWifi.saved.sidCfg);
	}
	if ((d & kDoneLtssm) && gWifi.parf.va)
		wr32(gWifi.parf.va, kParfLtssm, rd32(gWifi.parf.va, kParfLtssm) & ~(1U << 8));
	if ((d & kDoneD2) && gWifi.tlmmPerst.va) {
		gpioWriteOut(WUJI_GPIO_PCIE0_PERST, false);
		gpioWriteCfg(WUJI_GPIO_PCIE0_PERST, gWifi.saved.c102);
		wr32(gWifi.tlmmPerst.va, 4U, gWifi.saved.i102);
	}
	if ((d & kDonePhy) && gWifi.phy.va && gWifi.gccPcie.va) {
		wr32(gWifi.phy.va, WUJI_PCIE0_PHY_PWRDN_OFF, gWifi.saved.pd);
		wr32(gWifi.gccPcie.va, kPcie0PipeMux - kGccPcieWinBase, gWifi.saved.mux);
	}
	if ((d & kDoneClk) && gWifi.gccVote.va && gWifi.tcsr.va) {
		wr32(gWifi.gccVote.va, kVotePhyAuxOff & 0xFFFU,
		     rd32(gWifi.gccVote.va, kVotePhyAuxOff & 0xFFFU) & ~(kVotePhyAuxBit & ~gWifi.saved.v18));
		wr32(gWifi.gccVote.va, kVoteAggreOff & 0xFFFU,
		     rd32(gWifi.gccVote.va, kVoteAggreOff & 0xFFFU) & ~(kVoteAggreBits & ~gWifi.saved.v0));
		uint32_t clearBits = (kVotePcie0Bits | kVotePcie0PipeBit) & ~gWifi.saved.v8;
		(void)wuji_gcc_52008_mmio_rmw(
		    reinterpret_cast<volatile uint32_t *>(gWifi.gccVote.va + (kVotePcie0Off & 0xFFFU)),
		    WUJI_GCC_OWNER_WIFI, 0U, clearBits, nullptr, nullptr);
		wr32(gWifi.tcsr.va, 0x44U, gWifi.saved.t0);
	}
	if ((d & kDoneGdsc) && gWifi.gccPcie.va) {
		wr32(gWifi.gccPcie.va, kPcie0PhyGdscOff - kGccPcieWinBase, gWifi.saved.g1);
		wr32(gWifi.gccPcie.va, kPcie0GdscOff - kGccPcieWinBase, gWifi.saved.g0);
	}
	if ((d & kDonePwr) && gWifi.tlmmWlan.va) {
		gpioWriteOut(WUJI_GPIO_WLAN_EN, false);
		gpioWriteCfg(WUJI_GPIO_WLAN_EN, gWifi.saved.c16);
		wr32(gWifi.tlmmWlan.va, 4U, gWifi.saved.i16);
	}

	unmapWin(gWifi.bar0); unmapWin(gWifi.epCfg); unmapWin(gWifi.smmu);
	unmapWin(gWifi.iatu); unmapWin(gWifi.dmCore); unmapWin(gWifi.phy); unmapWin(gWifi.parf);
	unmapWin(gWifi.tlmmSol); unmapWin(gWifi.tlmmPerst); unmapWin(gWifi.tlmmWlan);
	unmapWin(gWifi.tcsr); unmapWin(gWifi.gccPcie); unmapWin(gWifi.gccVote);
	gWifi.done = 0U;
	setStage("quiesced", 0);
}

int bringUpLocked() {
	if (gWifi.done & kDoneSmmu) return 0; /* Already active */
	setStage("map", -1);
	if (!mapWin(gWifi.gccVote, kGccBase + 0x52000ULL, 0x1000ULL) ||
	    !mapWin(gWifi.gccPcie, kGccBase + kGccPcieWinBase, 0x5000ULL) ||
	    !mapWin(gWifi.tcsr, kTcsrCcBase, 0x1000ULL) ||
	    !mapWin(gWifi.tlmmWlan, kTlmmBase + (uint64_t)WUJI_GPIO_WLAN_EN * 0x1000ULL, 0x4000ULL) ||
	    !mapWin(gWifi.tlmmPerst, kTlmmBase + (uint64_t)WUJI_GPIO_PCIE0_PERST * 0x1000ULL, 0x4000ULL) ||
	    !mapWin(gWifi.tlmmSol, kTlmmBase + (uint64_t)WUJI_GPIO_WLAN_HOST_SOL * 0x1000ULL, 0x2000ULL)) {
		quiesceLocked("map-fail");
		return -1;
	}

	/* 1. SPMI sleep_clk + BT_EN low + 7 Wuji WCN RPMh VRM rails (incl. L3K_E1) */
	setStage("wcn-pwr", -2);
	(void)spmiConfigureGpio(0U, WUJI_SPMI_SLEEP_CLK_PPID, 0U, 0U, true);
	(void)spmiConfigureGpio(1U, WUJI_SPMI_BT_EN_PPID, 1U, 0x00U, false);
	if (!voteWcnAndPhyRails(false)) {
		quiesceLocked("wcn-rail-fail");
		return -2;
	}
	gWifi.done |= kDoneRail;

	/* 2. TLMM WCN GPIOs + WLAN_EN pulse (16 mA pull-up, active-high) */
	gWifi.saved.c16 = gpioReadCfg(WUJI_GPIO_WLAN_EN);
	gWifi.saved.i16 = gpioReadIo(WUJI_GPIO_WLAN_EN);
	uint32_t g18 = gpioReadCfg(WUJI_GPIO_SW_CTRL);
	uint32_t g19 = gpioReadCfg(WUJI_GPIO_WLAN_SW_CTRL);
	gpioWriteCfg(WUJI_GPIO_PCIE0_CLKREQ, (1U << 2) | 3U);
	gpioWriteCfg(WUJI_GPIO_PCIE0_WAKE, 3U);
	gpioWriteCfg(WUJI_GPIO_WLAN_HOST_SOL, (1U << 6) | 1U);
	gpioWriteCfg(WUJI_GPIO_SW_CTRL, (g18 & ~0x3CU) | (1U << 2));
	gpioWriteCfg(WUJI_GPIO_WLAN_SW_CTRL, (g19 & ~0x3CU) | (1U << 2));
	gpioWriteCfg(WUJI_GPIO_WLAN_EN, (1U << 9) | (7U << 6) | 3U);
	gpioWriteOut(WUJI_GPIO_WLAN_EN, false);
	IOSleep(10);
	gWifi.done |= kDonePwr;
	gpioWriteOut(WUJI_GPIO_WLAN_EN, true);
	IOSleep(50);
	wlog("wuji: wifi: WLAN_EN up g16=%x/%x sw_ctrl=%x\r\n",
	     gpioReadCfg(WUJI_GPIO_WLAN_EN), gpioReadIo(WUJI_GPIO_WLAN_EN), gpioReadIo(WUJI_GPIO_SW_CTRL));

	/* 3. PCIe0 QMP PHY RPMh rails + GDSCs + GCC clocks + TCSR clkref */
	setStage("pcie-clk", -3);
	if (!voteWcnAndPhyRails(true)) {
		quiesceLocked("phy-rail-fail");
		return -3;
	}
	gWifi.saved.g0  = rd32(gWifi.gccPcie.va, kPcie0GdscOff - kGccPcieWinBase);
	gWifi.saved.g1  = rd32(gWifi.gccPcie.va, kPcie0PhyGdscOff - kGccPcieWinBase);
	gWifi.saved.v0  = rd32(gWifi.gccVote.va, kVoteAggreOff & 0xFFFU);
	gWifi.saved.v8  = rd32(gWifi.gccVote.va, kVotePcie0Off & 0xFFFU);
	gWifi.saved.v18 = rd32(gWifi.gccVote.va, kVotePhyAuxOff & 0xFFFU);
	gWifi.saved.t0  = rd32(gWifi.tcsr.va, 0x44U);

	gWifi.done |= kDoneGdsc;
	if (!gdscEnable(kPcie0GdscOff) || !gdscEnable(kPcie0PhyGdscOff)) {
		quiesceLocked("gdsc-fail");
		return -4;
	}
	gWifi.done |= kDoneClk;
	wr32(gWifi.tcsr.va, 0x44U, gWifi.saved.t0 | 1U);
	(void)wuji_gcc_52008_mmio_rmw(
	    reinterpret_cast<volatile uint32_t *>(gWifi.gccVote.va + (kVotePcie0Off & 0xFFFU)),
	    WUJI_GCC_OWNER_WIFI, kVotePcie0Bits, 0U, &gWifi.saved.v8, nullptr);
	wr32(gWifi.gccVote.va, kVoteAggreOff & 0xFFFU, gWifi.saved.v0 | kVoteAggreBits);
	wr32(gWifi.gccVote.va, kVotePhyAuxOff & 0xFFFU, gWifi.saved.v18 | kVotePhyAuxBit);
	IODelay(1000);

	bool clksOn = false;
	for (unsigned t = 0; t < 200U; ++t) {
		uint32_t halted =
		    rd32(gWifi.gccPcie.va, kPcie0CfgHalt - kGccPcieWinBase) |
		    rd32(gWifi.gccPcie.va, kPcie0AuxHalt - kGccPcieWinBase) |
		    rd32(gWifi.gccPcie.va, kPcie0PhyAuxHalt - kGccPcieWinBase) |
		    rd32(gWifi.gccPcie.va, kPcie0PhyRchngHalt - kGccPcieWinBase);
		if ((halted & (1U << 31)) == 0U) { clksOn = true; break; }
		IODelay(50);
	}
	if (!clksOn) {
		wlog("wuji: wifi: PCIe0 clks halted cfg=%x aux=%x paux=%x rchng=%x slv=%x mstr=%x\r\n",
		     rd32(gWifi.gccPcie.va, kPcie0CfgHalt - kGccPcieWinBase),
		     rd32(gWifi.gccPcie.va, kPcie0AuxHalt - kGccPcieWinBase),
		     rd32(gWifi.gccPcie.va, kPcie0PhyAuxHalt - kGccPcieWinBase),
		     rd32(gWifi.gccPcie.va, kPcie0PhyRchngHalt - kGccPcieWinBase),
		     rd32(gWifi.gccPcie.va, kPcie0SlvHalt - kGccPcieWinBase),
		     rd32(gWifi.gccPcie.va, kPcie0MstrHalt - kGccPcieWinBase));
		quiesceLocked("clk-halted");
		return -5;
	}

	/* 4. Map PARF/PHY/DBI/iATU, assert PERST#, program Wuji 0x4b0 QMP PHY */
	setStage("pcie-phy", -6);
	if (!mapWin(gWifi.parf, kParfBase, 0x3000ULL) ||
	    !mapWin(gWifi.phy, kPhyBase, 0x2000ULL) ||
	    !mapWin(gWifi.dmCore, kDmCoreBase, 0x2000ULL) ||
	    !mapWin(gWifi.iatu, kIatuBase, 0x1000ULL)) {
		quiesceLocked("pcie-map-fail");
		return -6;
	}
	gWifi.saved.c102 = gpioReadCfg(WUJI_GPIO_PCIE0_PERST);
	gWifi.saved.i102 = gpioReadIo(WUJI_GPIO_PCIE0_PERST);
	gWifi.saved.rcg  = rd32(gWifi.gccPcie.va, kPcie0PhyRchngCfg - kGccPcieWinBase);
	gWifi.saved.mux  = rd32(gWifi.gccPcie.va, kPcie0PipeMux - kGccPcieWinBase);
	gWifi.saved.pd   = rd32(gWifi.phy.va, WUJI_PCIE0_PHY_PWRDN_OFF);

	gWifi.done |= kDoneD2;
	gpioWriteOut(WUJI_GPIO_PCIE0_PERST, false);
	gpioWriteCfg(WUJI_GPIO_PCIE0_PERST, (1U << 9) | 1U);
	wr32(gWifi.gccPcie.va, kPcie0PhyRchngCfg - kGccPcieWinBase, (gWifi.saved.rcg & ~0x7FFU) | 0x605U);
	wr32(gWifi.gccPcie.va, kPcie0PhyRchngCmd - kGccPcieWinBase,
	     rd32(gWifi.gccPcie.va, kPcie0PhyRchngCmd - kGccPcieWinBase) | 1U);
	for (unsigned i = 0; i < 100U && (rd32(gWifi.gccPcie.va, kPcie0PhyRchngCmd - kGccPcieWinBase) & 1U); ++i)
		IODelay(100);

	gWifi.done |= kDonePhy;
	wr32(gWifi.gccPcie.va, kPcie0PipeMux - kGccPcieWinBase, (gWifi.saved.mux & ~3U) | 2U);
	wr32(gWifi.gccPcie.va, kPcie0PhyBcrOff - kGccPcieWinBase, 1U);
	wr32(gWifi.gccPcie.va, kPcie0PhyNocsrBcrOff - kGccPcieWinBase, 1U);
	IODelay(1000);
	wr32(gWifi.gccPcie.va, kPcie0PhyBcrOff - kGccPcieWinBase, 0U);
	wr32(gWifi.gccPcie.va, kPcie0BcrOff - kGccPcieWinBase, 1U);
	IODelay(1000);
	wr32(gWifi.gccPcie.va, kPcie0BcrOff - kGccPcieWinBase, 0U);
	IODelay(1000);

	/* PARF setup (incl. REQ_NOT_ENTR_L1 bit 5 to prevent Peach L1SS drop) */
	wr32(gWifi.parf.va, kParfDeviceType, 4U);
	wr32(gWifi.parf.va, kParfPhyCtrl, rd32(gWifi.parf.va, kParfPhyCtrl) & ~1U);
	wr32(gWifi.parf.va, kParfDbiBase, (uint32_t)kDmCoreBase);
	wr32(gWifi.parf.va, kParfDbiBaseHi, (uint32_t)(kDmCoreBase >> 32));
	wr32(gWifi.parf.va, kParfAtuBase, (uint32_t)kIatuBase);
	wr32(gWifi.parf.va, kParfAtuBaseHi, (uint32_t)(kIatuBase >> 32));
	wr32(gWifi.parf.va, kParfSlvSpace, 0U);
	wr32(gWifi.parf.va, kParfSlvSpaceHi, 0x80000000U);
	wr32(gWifi.parf.va, kParfSysCtrl, rd32(gWifi.parf.va, kParfSysCtrl) & ~(1U << 29));
	wr32(gWifi.parf.va, kParfMhiClkReset, rd32(gWifi.parf.va, kParfMhiClkReset) | (1U << 4));
	wr32(gWifi.parf.va, kParfPmCtrl, rd32(gWifi.parf.va, kParfPmCtrl) | (1U << 5));
	wr32(gWifi.parf.va, kParfAxiHalt, rd32(gWifi.parf.va, kParfAxiHalt) | (1U << 31));

	/* Wuji 0x4b0 QMP Gen3x2 PHY table (197 entries from canoe_v2.dts) */
	for (size_t i = 0; i < WUJI_PCIE0_PHY_SEQ_COUNT; ++i) {
		wr32(gWifi.phy.va, kWujiPcie0PhySeq[i].off, kWujiPcie0PhySeq[i].val);
		if (kWujiPcie0PhySeq[i].delay_us) IODelay(kWujiPcie0PhySeq[i].delay_us);
	}
	wr32(gWifi.gccPcie.va, kPcie0PipeMux - kGccPcieWinBase, 0U);
	(void)wuji_gcc_52008_mmio_rmw(
	    reinterpret_cast<volatile uint32_t *>(gWifi.gccVote.va + (kVotePcie0Off & 0xFFFU)),
	    WUJI_GCC_OWNER_WIFI, kVotePcie0PipeBit, 0U, nullptr, nullptr);
	wr32(gWifi.gccPcie.va, kPcie0PhyNocsrBcrOff - kGccPcieWinBase, 0U);
	wr32(gWifi.phy.va, WUJI_PCIE0_PHY_SW_RESET_OFF, rd32(gWifi.phy.va, WUJI_PCIE0_PHY_SW_RESET_OFF) & ~1U);
	wr32(gWifi.phy.va, WUJI_PCIE0_PHY_START_OFF, rd32(gWifi.phy.va, WUJI_PCIE0_PHY_START_OFF) | 3U);
	IODelay(1000);

	for (unsigned t = 0; t < 200U && (rd32(gWifi.phy.va, WUJI_PCIE0_PHY_STATUS_OFF) & WUJI_PCIE0_PHY_STATUS_BUSY); ++t)
		IODelay(100);
	uint32_t phySt = rd32(gWifi.phy.va, WUJI_PCIE0_PHY_STATUS_OFF);
	uint32_t pipeCbcr = rd32(gWifi.gccPcie.va, kPcie0PipeHalt - kGccPcieWinBase);
	if ((phySt & WUJI_PCIE0_PHY_STATUS_BUSY) || (pipeCbcr & (1U << 31))) {
		wlog("wuji: wifi: PHY not ready st=0x%08x pipe=0x%08x\r\n", phySt, pipeCbcr);
		quiesceLocked("phy-not-ready");
		return -7;
	}

	/* 5. Root Port setup, PERST# deassert, LTSSM L0 */
	setStage("ltssm", -8);
	wr32(gWifi.dmCore.va, kDbiBusNumbers, 0x00FF0100U);
	uint32_t cap = rd32(gWifi.dmCore.va, 0x34U) & 0xFCU;
	for (unsigned n = 0; cap != 0U && n < 16U && (rd32(gWifi.dmCore.va, cap) & 0xFFU) != 0x10U; ++n)
		cap = (rd32(gWifi.dmCore.va, cap) >> 8) & 0xFCU;
	gWifi.saved.rpXcap = cap;

	IOSleep(100);
	gpioWriteOut(WUJI_GPIO_PCIE0_PERST, true);
	IODelay(1000);
	gWifi.done |= kDoneLtssm;
	wr32(gWifi.parf.va, kParfLtssm, rd32(gWifi.parf.va, kParfLtssm) | (1U << 8));

	bool linkUp = false;
	uint32_t linkMs = 0U;
	for (uint32_t ms = 0; ms < 500U; ++ms) {
		if (pcieLinkIsUp()) { linkUp = true; linkMs = ms; break; }
		IOSleep(1);
	}
	gWifi.linkMs = linkMs;
	gWifi.lnkSta = cap ? (rd32(gWifi.dmCore.va, cap + 0x10U) >> 16) : 0U;
	uint32_t ltssm = rd32(gWifi.parf.va, kParfLtssm) & 0x3FU;
	wlog("wuji: wifi: PCIe0 link %s in %ums lnksta=0x%04x (Gen%u x%u) ltssm=0x%x rc=0x%08x\r\n",
	     linkUp ? "UP" : "TIMEOUT", linkMs, gWifi.lnkSta,
	     gWifi.lnkSta & 0xFU, (gWifi.lnkSta >> 4) & 0x3FU, ltssm, rd32(gWifi.dmCore.va, 0U));
	if (!linkUp) {
		quiesceLocked("ltssm-timeout");
		return -8;
	}

	/* 6. PARF BDF->SID table + iATU CFG0 -> read EP ID 17cb:110e + BAR0 @ 0x40400000 */
	setStage("enum", -9);
	volatile uint8_t *sidTblVa = gWifi.parf.va + 0x2000U;
	gWifi.saved.sidCfg = rd32(sidTblVa, 0xC00U);
	for (unsigned i = 0; i < 256U; ++i) gWifi.saved.sidTbl[i] = rd32(sidTblVa, 4U * i);
	uint32_t newSidTbl[256];
	const uint16_t rids[2] = { 0x0000U, 0x0100U };
	(void)wuji_pcie_build_sid_table(rids, 2U, newSidTbl);
	gWifi.done |= kDoneSid;
	wr32(sidTblVa, 0xC00U, gWifi.saved.sidCfg & ~1U);
	for (unsigned i = 0; i < 256U; ++i) wr32(sidTblVa, 4U * i, newSidTbl[i]);

	const uint64_t cfgCpu = kDmCoreBase + 0x100000ULL;
	gWifi.done |= kDoneAtu0;
	wr32(gWifi.iatu.va, 0x0008U, (uint32_t)cfgCpu);
	wr32(gWifi.iatu.va, 0x000CU, (uint32_t)(cfgCpu >> 32));
	wr32(gWifi.iatu.va, 0x0010U, (uint32_t)(cfgCpu + 0xFFFFFULL));
	wr32(gWifi.iatu.va, 0x0020U, (uint32_t)((cfgCpu + 0xFFFFFULL) >> 32));
	wr32(gWifi.iatu.va, 0x0014U, 0x01000000U);
	wr32(gWifi.iatu.va, 0x0018U, 0U);
	wr32(gWifi.iatu.va, 0x0000U, 4U);
	wr32(gWifi.iatu.va, 0x0004U, (1U << 31));
	for (unsigned i = 0; i < 10U && !(rd32(gWifi.iatu.va, 0x0004U) & (1U << 31)); ++i) IODelay(10);

	if (!mapWin(gWifi.epCfg, cfgCpu, 0x1000ULL)) {
		quiesceLocked("epcfg-map-fail");
		return -9;
	}
	gWifi.epId = rd32(gWifi.epCfg.va, 0U);
	if (gWifi.epId != WUJI_WCN7860_EP_ID) {
		wlog("wuji: wifi: unexpected EP ID 0x%08x (want 0x%08x)\r\n", gWifi.epId, WUJI_WCN7860_EP_ID);
		quiesceLocked("ep-id-mismatch");
		return -10;
	}
	gWifi.epPcieCap = 0U;
	gWifi.epMsiCap  = 0U;
	{
		uint8_t capPtr = static_cast<uint8_t>(rd32(gWifi.epCfg.va, 0x34U) & 0xFCU);
		for (unsigned hop = 0U; capPtr >= 0x40U && hop < 48U; ++hop) {
			uint32_t hdr = rd32(gWifi.epCfg.va, capPtr);
			uint8_t id = static_cast<uint8_t>(hdr & 0xFFU);
			if (id == 0x10U && gWifi.epPcieCap == 0U) gWifi.epPcieCap = capPtr;
			if (id == 0x05U && gWifi.epMsiCap  == 0U) gWifi.epMsiCap  = capPtr;
			capPtr = static_cast<uint8_t>((hdr >> 8) & 0xFCU);
		}
	}

	gWifi.saved.bar0  = rd32(gWifi.epCfg.va, 0x0010U);
	gWifi.saved.bar1  = rd32(gWifi.epCfg.va, 0x0014U);
	gWifi.saved.epCmd = rd32(gWifi.epCfg.va, 0x0004U) & 0xFFFFU;
	gWifi.saved.rpCmd = rd32(gWifi.dmCore.va, 0x0004U);
	gWifi.saved.rpWin = rd32(gWifi.dmCore.va, 0x0020U);

	gWifi.done |= kDoneBar0;
	wr32(gWifi.epCfg.va, 0x0010U, 0xFFFFFFFFU);
	uint32_t bar0Mask = rd32(gWifi.epCfg.va, 0x0010U);
	wr32(gWifi.epCfg.va, 0x0010U, gWifi.saved.bar0);
	uint32_t bar0Size = 0U;
	bool bar64 = false;
	if (!wuji_pcie_size_bar0(bar0Mask, (uint32_t)WUJI_PCIE0_MEM32_SIZE, &bar0Size, &bar64)) {
		wlog("wuji: wifi: invalid BAR0 mask=0x%08x\r\n", bar0Mask);
		quiesceLocked("bar0-invalid");
		return -11;
	}
	gWifi.saved.bar64 = bar64;
	gWifi.bar0Addr = (uint32_t)WUJI_PCIE0_MEM32_BASE;
	gWifi.bar0Size = bar0Size;

	wr32(gWifi.epCfg.va, 0x0010U, gWifi.bar0Addr | (gWifi.saved.bar0 & 0xFU));
	if (bar64) wr32(gWifi.epCfg.va, 0x0014U, 0U);
	wr32(gWifi.dmCore.va, 0x0020U, wuji_pcie_rp_mem_window(WUJI_PCIE0_MEM32_BASE, WUJI_PCIE0_MEM32_SIZE));
	wr32(gWifi.dmCore.va, 0x0004U, gWifi.saved.rpCmd | 0x2U);

	wr32(gWifi.iatu.va, 0x0208U, (uint32_t)WUJI_PCIE0_MEM32_BASE);
	wr32(gWifi.iatu.va, 0x020CU, 0U);
	wr32(gWifi.iatu.va, 0x0210U, (uint32_t)(WUJI_PCIE0_MEM32_BASE + WUJI_PCIE0_MEM32_SIZE - 1ULL));
	wr32(gWifi.iatu.va, 0x0220U, 0U);
	wr32(gWifi.iatu.va, 0x0214U, (uint32_t)WUJI_PCIE0_MEM32_BASE);
	wr32(gWifi.iatu.va, 0x0218U, 0U);
	wr32(gWifi.iatu.va, 0x0200U, 0U);
	wr32(gWifi.iatu.va, 0x0204U, (1U << 31));
	for (unsigned i = 0; i < 10U && !(rd32(gWifi.iatu.va, 0x0204U) & (1U << 31)); ++i) IODelay(10);

	wr32(gWifi.epCfg.va, 0x0004U, (rd32(gWifi.epCfg.va, 0x0004U) & 0xFFFF0000U) | gWifi.saved.epCmd | 0x2U);
	if (!mapWin(gWifi.bar0, gWifi.bar0Addr, gWifi.bar0Size)) {
		quiesceLocked("bar0-map-fail");
		return -12;
	}
	gWifi.bar0Word0 = rd32(gWifi.bar0.va, 0U);

	/* 7. Apps-SMMU masked bypass for SID 0x1400/mask 0x1 + UFS census verify */
	setStage("smmu", -13);
	if (!smmuProgramBypass()) {
		quiesceLocked("smmu-fail");
		return -13;
	}

	setStage("S1-OK", 0);
	wlog("wuji: wifi: STAGE1 OK EP=0x%08x (17cb:110e) Gen%ux%u(%ums) BAR0=0x%08x(0x%x,w0=0x%08x) SMR=%u/CB=%u\r\n",
	     gWifi.epId, gWifi.lnkSta & 0xFU, (gWifi.lnkSta >> 4) & 0x3FU, gWifi.linkMs,
	     gWifi.bar0Addr, gWifi.bar0Size, gWifi.bar0Word0,
	     gWifi.smmuPlan.slot, gWifi.smmuPlan.bank);
	return 0;
}

void wifiBootWork(thread_call_param_t, thread_call_param_t) {
	if (gWifi.bootMode == 1U) {
		(void)wuji_wifi_stage1_probe();
	} else if (gWifi.bootMode >= 2U) {
		(void)wuji_wifi_stage2_bringup(gWifi.bootMode);
	}
}

}  // namespace

extern "C" int wuji_wifi_stage1_probe(void) {
	IOLock *l = getLock();
	if (l) IOLockLock(l);
	int rc = bringUpLocked();
	if (l) IOLockUnlock(l);
	return rc;
}

extern "C" int wuji_wifi_stage2_bringup(unsigned mode) {
	if (mode < WUJI_WIFI_MODE_STAGE2) return -EINVAL;
	IOLock *l = getLock();
	if (l) IOLockLock(l);
	int rc = (gWifi.epId == WUJI_WCN7860_EP_ID && gWifi.bar0.va && gWifi.dmCore.va)
	             ? 0 : bringUpLocked();
	struct wuji_wifi_pcie_handoff ho{};
	if (rc == 0) {
		ho.dm_core_va        = gWifi.dmCore.va;
		ho.ep_cfg_va         = gWifi.epCfg.va;
		ho.bar0_va           = gWifi.bar0.va;
		ho.bar0_size         = gWifi.bar0Size;
		ho.device_id         = static_cast<uint16_t>(gWifi.epId >> 16);
		ho.ep_pcie_cap       = gWifi.epPcieCap;
		ho.ep_msi_cap        = gWifi.epMsiCap;
		ho.smmu_slot         = gWifi.smmuPlan.slot;
		ho.smmu_bank         = gWifi.smmuPlan.bank;
		ho.enable_bus_master = pcieEnableBusMaster;
	}
	if (l) IOLockUnlock(l);
	if (rc != 0) return rc;
	return wuji_wifi_stage2_start(mode, &ho);
}

extern "C" void wuji_wifi_stage1_quiesce(const char *reason) {
	IOLock *l = getLock();
	if (!l) return;
	IOLockLock(l);
	quiesceLocked(reason);
	IOLockUnlock(l);
}

extern "C" size_t wuji_wifi_format_status(char *buf, size_t len) {
	if (!buf || len == 0U) return 0U;
	const char *st = gWifi.lastStage[0] ? gWifi.lastStage : "idle";
	int r = snprintf(buf, len,
	    "\r\n[wuji-wifi] stage=%s err=%d done=0x%x rails=0x%02x/0x%02x link=Gen%ux%u(%ums) ep=0x%08x bar0=0x%08x(0x%x,w0=0x%08x) smmu=%u/%u\r\n",
	    st, (int)gWifi.lastErr, gWifi.done,
	    gWifi.railMask, gWifi.phyRailMask,
	    gWifi.lnkSta & 0xFU, (gWifi.lnkSta >> 4) & 0x3FU, gWifi.linkMs,
	    gWifi.epId, gWifi.bar0Addr, gWifi.bar0Size, gWifi.bar0Word0,
	    gWifi.smmuPlan.slot, gWifi.smmuPlan.bank);
	size_t used = (r > 0) ? ((size_t)r < len ? (size_t)r : len - 1U) : 0U;
	if (used + 16U < len) {
		used += wuji_wifi_stage2_format_status(buf + used, len - used);
	}
	if (used + 16U < len) {
		used += wuji_wifi_net_format_status(buf + used, len - used);
	}
	return used;
}

extern "C" void wuji_wifi_init(void) {
	unsigned mode = 0U;
	PE_parse_boot_argn("wuji-wifi", &mode, sizeof(mode));
	if (mode == 0U) return;
	if (mode >= WUJI_WIFI_MODE_STAGE3) {
		wuji_wifi_stage2_publish_mac_early();
	}
	if (__atomic_exchange_n(&gWifi.bootSched, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	gWifi.bootMode = mode;
	gWifi.bootCall = thread_call_allocate(wifiBootWork, nullptr);
	if (gWifi.bootCall) {
		uint64_t dl = 0;
		clock_interval_to_deadline(4000U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gWifi.bootCall, dl);
	}
}
