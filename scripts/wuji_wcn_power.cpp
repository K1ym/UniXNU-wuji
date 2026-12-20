/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) shared refcounted
 * WCN7860 (Peach Wi-Fi + Brahma Bluetooth) power manager, serialized SPMI v8
 * PMIC GPIO controller, APPS RSC drv-2 arbiter, and Apps-SMMU mutex.
 *
 * Zero large static __DATA: only small atomic/lock state lives in .bss.
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <sys/errno.h>

#include "wuji_goodix_proto.h"
#include "wuji_wifi_proto.h"
#include "wuji_wcn_power.h"

extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
/* Shared Apps RSC DRV2 lock owned jointly with adreno840 (Sm8750Rpmh.c) & ADSP (wuji_adsp_pas.cpp). */
extern "C" volatile uint32_t sm8750_rpmh_drv2_owner __attribute__((weak_import));

namespace {

constexpr uint32_t kWcnDrv2LockOwner = 0x57434E30U; /* 'WCN0' */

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

/* Verified SM8850 dtbo_a_35.dts WCN7860 shared & per-radio VRM rail specs */
static const struct wuji_wifi_rail_spec kSharedWcnRails[6] = {
	{ "L2G_E0", "ldog2", 1800U, 7U, true }, /* vdd-wlan-aon / bt-vdd18-aon */
	{ "L3G_E0", "ldog3", 1200U, 7U, true }, /* vdd-wlan-io12 / bt-vdd12-io */
	{ "S1J_E1", "smpj1", 1000U, 7U, true }, /* vdd-wlan-cx / bt-vdd-wlan-aon */
	{ "S2J_E1", "smpj2", 1000U, 7U, true }, /* vdd-wlan-dig / bt-vdd-dig */
	{ "S7F_E0", "smpf7", 1340U, 7U, true }, /* vdd-wlan-rfa2 / bt-vdd-rfa1p25 */
	{ "S8F_E0", "smpf8", 1960U, 7U, true }, /* vdd-wlan-rfa1 / bt-vdd-rfa1p8 */
};

static const struct wuji_wifi_rail_spec kWlanAntRail = {
	"L3K_E1", "ldok3", 1200U, 7U, true      /* vdd-wlan-ant-share (Wuji-specific) */
};

static const struct wuji_wifi_rail_spec kBtAntRail = {
	"L6K_E1", "ldok6", 1800U, 7U, true      /* qcom,bt-ant-ldo-supply (pmr735d_l6) */
};

/* Dual AW88480 SmartPA rails verified from stock dtbo_a_35.dts (fragment@228) & canoe_v2.dts */
static const struct wuji_wifi_rail_spec kAudioPaRails[2] = {
	{ "L1G_E0",  "ldog1",  1200U, 7U, true }, /* pa-vddio-supply (pmh0110_g_l1, OFF at boot!) */
	{ "L12B_E0", "ldob12", 1800U, 7U, true }, /* pa-dvdd-supply  (pmh0101_l12) */
};

struct RegWin {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

static IOLock *gWcnLock  = nullptr;
static IOLock *gSmmuLock = nullptr;
static struct wuji_wcn_pwr_state gPwr;
static uint32_t gRailMask = 0U;

void wlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void wlog(const char *fmt, ...) {
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	wuji_boot_log("%s", buf);
}

IOLock *getAtomicLock(IOLock **slot) {
	IOLock *l = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
	if (l) return l;
	IOLock *cand = IOLockAlloc();
	if (!cand) return nullptr;
	if (!__atomic_compare_exchange_n(slot, &l, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLockFree(cand);
		return l;
	}
	return cand;
}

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

/* --- cmd-db lookup (0x81C60000) & APPS RSC drv-2 active writes (0x18920000) --- */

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

bool acquireDrv2Lock(volatile uint32_t *word, uint32_t max_ms) {
	if (!word) return true;
	for (uint32_t n = 0U; n < 100U; ++n) {
		uint32_t expected = 0U;
		if (__atomic_compare_exchange_n(word, &expected, kWcnDrv2LockOwner, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return true;
		}
		IODelay(10);
	}
	for (uint32_t waited = 0U; waited < max_ms; ++waited) {
		uint32_t expected = 0U;
		if (__atomic_compare_exchange_n(word, &expected, kWcnDrv2LockOwner, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return true;
		}
		IOSleep(1);
	}
	return false;
}

void releaseDrv2Lock(volatile uint32_t *word) {
	if (!word) return;
	uint32_t expected = kWcnDrv2LockOwner;
	(void)__atomic_compare_exchange_n(word, &expected, 0U, false,
	                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

bool rscSendActive(volatile uint8_t *rsc, const uint32_t *addrs, const uint32_t *datas, uint32_t count) {
	if (!rsc || count == 0U || count > 4U) return false;
	volatile uint32_t *const lockWord = &sm8750_rpmh_drv2_owner;
	if (!acquireDrv2Lock(lockWord, 2000U)) {
		uint32_t curOwner = lockWord ? __atomic_load_n(lockWord, __ATOMIC_RELAXED) : 0U;
		wlog("wuji: wcn-pwr: DRV2 lock timeout (owner=0x%08x)\r\n", curOwner);
		return false;
	}

	uint32_t rscVer = rd32(rsc, 0x00U);
	uint32_t maj = (rscVer >> 16) & 0xFFU;
	bool isV3 = (maj == 0U || maj >= 3U);

	const uint32_t tcs        = kAppsRscTcsOff;
	const uint32_t offIrqEn   = 0x00U;
	const uint32_t offIrqClr  = 0x08U;
	const uint32_t offWait    = isV3 ? 0x20U : 0x10U;
	const uint32_t offCtrl    = isV3 ? 0x24U : 0x14U;
	const uint32_t offStat    = isV3 ? 0x28U : 0x18U;
	const uint32_t offEnable  = isV3 ? 0x2CU : 0x1CU;
	const uint32_t offMsgId   = isV3 ? 0x34U : 0x30U;
	const uint32_t offAddr    = isV3 ? 0x38U : 0x34U;
	const uint32_t offData    = isV3 ? 0x3CU : 0x38U;
	const uint32_t offCmdStat = isV3 ? 0x40U : 0x3CU;
	const uint32_t cmdStride  = isV3 ? 0x18U : 0x14U;
	const uint32_t cmdMask    = (1U << count) - 1U;

	bool idle = false;
	for (unsigned i = 0; i < 4000U; ++i) {
		if (rd32(rsc, tcs + offStat) == 1U) { idle = true; break; }
		IODelay(2);
	}
	if (!idle) {
		releaseDrv2Lock(lockWord);
		return false;
	}

	const uint32_t oldIrqEn = rd32(rsc, tcs + offIrqEn);
	wr32(rsc, tcs + offIrqEn, oldIrqEn & ~1U);
	wr32(rsc, tcs + offIrqClr, 1U);

	uint32_t ctrl = rd32(rsc, tcs + offCtrl);
	if (ctrl != 0U) {
		wr32(rsc, tcs + offCtrl, ctrl & ~0x01000000U);
		wr32(rsc, tcs + offCtrl, 0U);
	}
	for (uint32_t i = 0; i < count; ++i) {
		wr32(rsc, tcs + offMsgId + i * cmdStride, 0x00010108U);
		wr32(rsc, tcs + offAddr  + i * cmdStride, addrs[i]);
		wr32(rsc, tcs + offData  + i * cmdStride, datas[i]);
	}
	wr32(rsc, tcs + offWait, cmdMask);
	wr32(rsc, tcs + offEnable, cmdMask);
	wr32(rsc, tcs + offCtrl, 0x00010000U);
	wr32(rsc, tcs + offCtrl, 0x01010000U);

	bool done = false;
	for (unsigned i = 0; i < 10000U; ++i) {
		IODelay(5);
		bool ok = (rd32(rsc, tcs + offStat) == 1U);
		for (uint32_t c = 0; ok && c < count; ++c) {
			uint32_t v = rd32(rsc, tcs + offCmdStat + c * cmdStride);
			if (v == 0xFFFFFFFFU || (v & 0x00010100U) != 0x00010100U) {
				ok = false;
			}
		}
		if (ok) {
			done = true;
			break;
		}
	}

	if (done) {
		wr32(rsc, tcs + offCtrl, 0x00010000U);
		wr32(rsc, tcs + offCtrl, 0U);
		wr32(rsc, tcs + offEnable, 0U);
		wr32(rsc, tcs + offWait, 0U);
		wr32(rsc, tcs + offIrqClr, 1U);
		uint32_t curIrq = rd32(rsc, tcs + offIrqEn);
		wr32(rsc, tcs + offIrqEn, (curIrq & ~1U) | (oldIrqEn & 1U));
	}

	releaseDrv2Lock(lockWord);
	return done;
}

bool rscVoteVrmEnable(volatile uint8_t *rsc, uint32_t addr, uint32_t mv, uint32_t mode) {
	const uint32_t addrs[3] = { addr + 8U, addr + 0U, addr + 4U };
	const uint32_t datas[3] = { mode, mv, 1U };
	return rscSendActive(rsc, addrs, datas, 3U);
}

bool rscVoteVrmDisable(volatile uint8_t *rsc, uint32_t addr) {
	const uint32_t a = addr + 4U;
	const uint32_t v = 0U;
	return rscSendActive(rsc, &a, &v, 1U);
}

bool voteOneRail(volatile uint8_t *db, volatile uint8_t *rsc,
                 const struct wuji_wifi_rail_spec &spec, bool enable) {
	uint32_t addr = cmdDbFind(db, spec.name);
	if (!addr && spec.alt_name) addr = cmdDbFind(db, spec.alt_name);
	if (!addr) {
		wlog("wuji: wcn-pwr: cmd-db missing %s\r\n", spec.name);
		return false;
	}
	bool ok = enable ? rscVoteVrmEnable(rsc, addr, spec.mv, spec.mode)
	                 : rscVoteVrmDisable(rsc, addr);
	if (!ok) {
		wlog("wuji: wcn-pwr: RPMh %s timeout %s (0x%x)\r\n",
		     enable ? "on" : "off", spec.name, addr);
	}
	return ok;
}

/* --- SPMI v8 EE0 GPIO helper with mandatory PERPH_TYPE==0x10 safety gate --- */

int spmiWait(volatile uint8_t *ch) {
	for (unsigned i = 0; i < 50000U; ++i) {
		uint32_t st = rd32(ch, 0x08U);
		if (st & 1U) return (st & 0xEU) ? -EIO : 0;
	}
	return -ETIMEDOUT;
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

int spmiConfigureGpioLocked(uint32_t bus, uint32_t ppid, uint8_t vin, uint8_t outSrc, bool isAltFunc) {
	RegWin core = {}, cmap = {}, owner = {}, chnls = {}, obs = {};
	const uint64_t ownerPa = (bus == 0U) ? kSpmiOwner0Base : kSpmiOwner1Base;
	if (!mapWin(core, kSpmiCoreBase, 0x3000ULL) ||
	    !mapWin(cmap, kSpmiChnlMapBase, 0x8000ULL) ||
	    !mapWin(owner, ownerPa, 0x8000ULL)) {
		unmapWin(core); unmapWin(cmap); unmapWin(owner);
		return -ENOMEM;
	}
	uint32_t ver     = rd32(core.va, 0x00U);
	uint32_t feat0   = rd32(core.va, 0x04U);
	uint32_t feat1   = rd32(core.va, 0x08U);
	bool     isV8    = (ver >= 0x80000000U);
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
		wlog("wuji: wcn-pwr: spmi bus%u ppid=0x%03x not EE0 (apid=%d ow=%d)\r\n",
		     bus, ppid, apid, owFound);
		return -EACCES;
	}
	if (!mapWin(chnls, kSpmiChnlsBase, 0x400000ULL) ||
	    !mapWin(obs, kSpmiObsrvrBase, 0x400000ULL)) {
		unmapWin(obs); unmapWin(chnls);
		return -ENOMEM;
	}

	const uint32_t rwStride  = isV8 ? 0x200U : 0x1000U;
	const uint32_t obsStride = isV8 ? 0x20U  : 0x1000U;
	uint8_t oType = 0, oSub = 0, cType = 0, cSub = 0;
	int orc = spmiRead8(obs.va, obsStride, (uint32_t)apid, 0x04U, &oType);
	if (!orc) orc = spmiRead8(obs.va, obsStride, (uint32_t)apid, 0x05U, &oSub);
	int crc = spmiRead8(chnls.va, rwStride, (uint32_t)apid, 0x04U, &cType);
	if (!crc) crc = spmiRead8(chnls.va, rwStride, (uint32_t)apid, 0x05U, &cSub);
	if (orc != 0 || crc != 0 || oType != 0x10U || cType != 0x10U || oSub != cSub) {
		wlog("wuji: wcn-pwr: spmi ppid=0x%03x SAFETY ABORT obs(%d,%02x/%02x) chn(%d,%02x/%02x)\r\n",
		     ppid, orc, oType, oSub, crc, cType, cSub);
		unmapWin(obs); unmapWin(chnls);
		return -EIO;
	}

	int rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x42U, 5U);     /* no pull */
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x41U, vin);
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x45U, 3U); /* CMOS high drive */
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x40U, 1U); /* output */
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x44U, isAltFunc ? 2U : outSrc);
	if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x46U, 0x80U);
	unmapWin(obs); unmapWin(chnls);
	wlog("wuji: wcn-pwr: spmi bus%u ppid=0x%03x apid=%d out=0x%02x rc=%d\r\n",
	     bus, ppid, apid, isAltFunc ? 2U : outSrc, rc);
	return rc;
}

int executeOpsLocked(const struct wuji_wcn_pwr_ops &ops) {
	if (ops.noop) return 0;

	/* NOTE: Do NOT write pmk8850@0 gpio3 (SPMI bus 0, PPID 0x0BA): dtbo_35_wuji.dts
	 * shows pmk8850@0 gpio3 (0x0BA) is lcm_therm_default (display thermistor), whereas
	 * SM8850 WCN7860 32.768 kHz SLEEP_CLK is hardware-routed without SPMI GPIO muxing. */
	if (ops.hold_bt_en_low) {
		(void)spmiConfigureGpioLocked(1U, WUJI_SPMI_BT_EN_PPID, 1U, 0x00U, false);
	}

	bool needRpmh = ops.enable_shared || ops.disable_shared ||
	                ops.enable_wlan_ant || ops.disable_wlan_ant ||
	                ops.enable_bt_ant || ops.disable_bt_ant;
	if (!needRpmh) return 0;

	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, kCmdDbBase, kCmdDbSize) ||
	    !mapWin(rscW, kAppsRscDrv2Base, kAppsRscDrv2Size)) {
		unmapWin(rscW); unmapWin(dbW);
		return -ENOMEM;
	}

	int rc = 0;

	if (ops.enable_shared) {
		uint32_t mask = 0U;
		for (size_t i = 0; i < 6U; ++i) {
			if (voteOneRail(dbW.va, rscW.va, kSharedWcnRails[i], true)) {
				mask |= (1U << i);
			} else {
				rc = -EIO;
			}
			IOSleep(5);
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
		gRailMask = (gRailMask & ~0x3FU) | mask;
		wlog("wuji: wcn-pwr: shared ON mask=0x%02x/3f wcal=0x%x rfclk=%s(0x%x) rc=%d\r\n",
		     mask, wcal, rfHit, rfAddr, rc);
	}

	if (rc == 0 && ops.enable_wlan_ant) {
		if (voteOneRail(dbW.va, rscW.va, kWlanAntRail, true)) {
			gRailMask |= (1U << 6);
		} else {
			rc = -EIO;
		}
		IOSleep(5);
		uint32_t qpc = cmdDbFind(dbW.va, "QPC0");
		if (qpc) {
			uint32_t v = (1U << 30) | (1U << 29) | (0x400U << 14) | 0x400U;
			(void)rscSendActive(rscW.va, &qpc, &v, 1U);
		}
		wlog("wuji: wcn-pwr: WLAN L3K_E1+QPC0(0x%x) ON rc=%d\r\n", qpc, rc);
	}

	if (rc == 0 && ops.enable_bt_ant) {
		if (voteOneRail(dbW.va, rscW.va, kBtAntRail, true)) {
			gRailMask |= (1U << 7);
		} else {
			rc = -EIO;
		}
		IOSleep(5);
		wlog("wuji: wcn-pwr: BT L6K_E1(1800mV) ON rc=%d\r\n", rc);
	}

	if (ops.disable_wlan_ant) {
		(void)voteOneRail(dbW.va, rscW.va, kWlanAntRail, false);
		gRailMask &= ~(1U << 6);
	}

	if (ops.disable_bt_ant) {
		if ((gPwr.owners & WUJI_WCN_OWNER_WLAN) != 0U) {
			wlog("wuji: wcn-pwr: retaining BT L6K_E1 for WLAN coex (owners=0x%x)\r\n",
			     gPwr.owners);
		} else {
			(void)voteOneRail(dbW.va, rscW.va, kBtAntRail, false);
			gRailMask &= ~(1U << 7);
		}
	}

	if (ops.disable_shared) {
		if ((gRailMask & (1U << 7)) != 0U) {
			(void)voteOneRail(dbW.va, rscW.va, kBtAntRail, false);
			gRailMask &= ~(1U << 7);
			wlog("wuji: wcn-pwr: deferred BT L6K_E1 OFF (owners=0)\r\n");
		}
		static const char *const kRfClks[] = { "C1A_E0", "rfclka1", "rfclkd1", "rfclk1" };
		for (size_t i = 0; i < sizeof(kRfClks) / sizeof(kRfClks[0]); ++i) {
			uint32_t rfAddr = cmdDbFind(dbW.va, kRfClks[i]);
			if (rfAddr) {
				uint32_t a = rfAddr + 4U, v = 0U;
				(void)rscSendActive(rscW.va, &a, &v, 1U);
				break;
			}
		}
		uint32_t wcal = cmdDbFind(dbW.va, "vrm.wcal");
		if (wcal) {
			uint32_t a = wcal + 4U, v = 0U;
			(void)rscSendActive(rscW.va, &a, &v, 1U);
		}
		for (int i = 5; i >= 0; --i) {
			(void)voteOneRail(dbW.va, rscW.va, kSharedWcnRails[i], false);
			IOSleep(2);
		}
		gRailMask &= ~0x3FU;
		wlog("wuji: wcn-pwr: shared OFF (owners=0)\r\n");
	}

	unmapWin(rscW);
	unmapWin(dbW);
	return rc;
}

}  // namespace

extern "C" int wuji_wcn_power_get(unsigned radio) {
	if (radio > WUJI_WCN_BT) return -EINVAL;
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	struct wuji_wcn_pwr_ops ops;
	int rc = wuji_wcn_pwr_plan_get(&gPwr, radio, &ops);
	if (rc == 0 && !ops.noop) {
		rc = executeOpsLocked(ops);
		struct wuji_wcn_pwr_ops rb;
		wuji_wcn_pwr_finish_get(&gPwr, radio, &ops, rc == 0, &rb);
		if (rc != 0 && !rb.noop) {
			(void)executeOpsLocked(rb);
		}
	}

	IOLockUnlock(l);
	return rc;
}

extern "C" int wuji_wcn_power_put(unsigned radio) {
	if (radio > WUJI_WCN_BT) return -EINVAL;
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	struct wuji_wcn_pwr_ops ops;
	int rc = wuji_wcn_pwr_plan_put(&gPwr, radio, &ops);
	if (rc == 0 && !ops.noop) {
		rc = executeOpsLocked(ops);
		wuji_wcn_pwr_finish_put(&gPwr, radio, &ops, rc == 0);
	}

	IOLockUnlock(l);
	return rc;
}

extern "C" unsigned wuji_wcn_power_owners(void) {
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return 0U;
	IOLockLock(l);
	unsigned owners = gPwr.owners;
	IOLockUnlock(l);
	return owners;
}

extern "C" uint32_t wuji_wcn_power_rail_mask(void) {
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return 0U;
	IOLockLock(l);
	uint32_t mask = gRailMask;
	IOLockUnlock(l);
	return mask;
}

extern "C" int wuji_wcn_set_bt_en(bool high) {
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	int rc = spmiConfigureGpioLocked(1U, WUJI_SPMI_BT_EN_PPID, 1U, high ? 0x80U : 0x00U, false);
	IOLockUnlock(l);
	return rc;
}

extern "C" int wuji_wcn_vote_pcie0_phy_rails(uint32_t *mask_out) {
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, kCmdDbBase, kCmdDbSize) ||
	    !mapWin(rscW, kAppsRscDrv2Base, kAppsRscDrv2Size)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}

	uint32_t mask = 0U;
	uint32_t ackFail = 0U;
	for (size_t i = 0; i < kWujiPcie0PhyRailCount; ++i) {
		if (voteOneRail(dbW.va, rscW.va, kWujiPcie0PhyRails[i], true)) {
			mask |= (1U << i);
		} else {
			ackFail++;
		}
		IOSleep(2);
	}
	unmapWin(rscW);
	unmapWin(dbW);
	IOLockUnlock(l);

	if (mask_out) *mask_out = mask;
	wlog("wuji: wcn-pwr: PCIe0 PHY RPMh mask=0x%02x/%02x fail=%u\r\n",
	     mask, (uint32_t)((1U << kWujiPcie0PhyRailCount) - 1U), ackFail);
	return (mask == ((1U << kWujiPcie0PhyRailCount) - 1U)) && (ackFail == 0U) ? 0 : -EIO;
}

extern "C" int wuji_wcn_vote_audio_pa_rails(uint32_t *mask_out) {
	IOLock *l = getAtomicLock(&gWcnLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, kCmdDbBase, kCmdDbSize) ||
	    !mapWin(rscW, kAppsRscDrv2Base, kAppsRscDrv2Size)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}

	uint32_t mask = 0U;
	uint32_t ackFail = 0U;
	for (size_t i = 0; i < 2U; ++i) {
		if (voteOneRail(dbW.va, rscW.va, kAudioPaRails[i], true)) {
			mask |= (1U << i);
		} else {
			ackFail++;
		}
		IOSleep(3);
	}
	unmapWin(rscW);
	unmapWin(dbW);
	IOLockUnlock(l);

	if (mask_out) *mask_out = mask;
	wlog("wuji: wcn-pwr: Audio PA (L1G_E0/L12B_E0) RPMh mask=0x%02x/03 fail=%u\r\n",
	     mask, ackFail);
	return (mask == 0x3U) && (ackFail == 0U) ? 0 : -EIO;
}

extern "C" int wuji_apps_smmu_lock(void) {
	IOLock *l = getAtomicLock(&gSmmuLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	return 0;
}

extern "C" void wuji_apps_smmu_unlock(void) {
	IOLock *l = __atomic_load_n(&gSmmuLock, __ATOMIC_ACQUIRE);
	if (l) IOLockUnlock(l);
}
