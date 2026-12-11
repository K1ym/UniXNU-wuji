// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native iPadOS 27 CoreBrightness / AppleARMBacklight driver for Lenovo Legion Y700 Wuji (SM8850).
// Drives the RM693A0 Tianma AMOLED panel (12-bit inverted DBV, DCS 0x51) through SM8850 DSI0's
// internal hardware command FIFO (wuji_dsi0_set_backlight_dbv).
// Impersonates AppleARMBacklight via getMetaClass() on arm64e so CoreBrightness binds natively
// and zzwb-native-sandbox-grant-set-properties grants backboardd/WindowServer/corebrightnessd writes.
// fix13:
//   - Publish LminProduct/LmidProduct as 16.16 fixed-point nits (BCAppleBacklightBrtControl converts
//     via scvtf s0, w0, #0x10 and rejects < 1.0 nits, which previously forced a 141.44-nit floor!).
//   - Publish 5-point marketing curve + brightness-nits readback + persist all setProperties() keys.
//   - Support BrightnessMilliNits alongside brightness-nits and raw brightness; lower lit floor to 0x10.
//   - Hook IOMobileFramebufferLegacy::requestPowerChange (slot 241) via wuji_backlight_display_power()
//     for instant lock-off (DBV=0) and guaranteed wake recovery (savedDbv + wakeGuardTimer + stale-0 guard).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include "wuji_hw_probes.h"

extern "C" bool wuji_dsi0_is_cmd_mode_active(uint32_t *ctrl_out, uint32_t *st_out);
extern "C" bool wuji_dsi0_set_backlight_dbv(uint16_t level_12bit, uint32_t *ctrl_out, uint32_t *st_out);
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
extern "C" void wuji_display_set_screen_off(bool off);

namespace {
constexpr uint32_t kMaxLevel        = WUJI_BL_DBV_MAX;     /* 4095 (12-bit DBV) */
constexpr uint32_t kInitLevel       = WUJI_BL_DBV_DEFAULT; /* 915 (0x393, UEFI default) */
constexpr uint32_t kMinLitLevel     = 0x10U;               /* 16/4095 visible dim OLED floor */
constexpr uint32_t kWakeMinLevel    = 0x40U;               /* Never wake completely invisible */
constexpr uint32_t kMinNits         = WUJI_BL_NITS_MIN;    /* 2 */
constexpr uint32_t kMidNits         = WUJI_BL_NITS_MID;    /* 140 */
constexpr uint32_t kMaxNits         = WUJI_BL_NITS_MAX;    /* 500 */
constexpr uint64_t kWakeZeroGuardMs   = 650ULL;            /* Ignore stale 0-nit right after wake */
constexpr uint64_t kSwapWakeDebMs     = 650ULL;            /* Clear ~230-350ms lock fade-out swaps (fix21) */
constexpr uint32_t kMaxApplyRetries   = 8U;                /* Bounded retry on DSI0 CMD_MODE_MDP_BUSY */
constexpr uint32_t kApplyRetryMs      = 5U;                /* Retry at shifted 120Hz TE phase (~5ms) */
constexpr uint64_t kCoalesceWindowMs  = 1000ULL;           /* Skip duplicate DBV writes within 1s */

volatile int32_t  gStage = 0;         /* 0=off, 1=dsi-ok, 3=published, 4=impersonated, <0=fail */
volatile uint32_t gReqCount = 0;
volatile uint32_t gWriteOk = 0;
volatile uint32_t gWriteFail = 0;
volatile uint32_t gRetryCount = 0;
volatile uint32_t gRetryStreak = 0;
volatile uint32_t gCoalescedCount = 0;
volatile uint32_t gApplyRunning = 0;
volatile uint32_t gHasApplied = 0;
volatile uint32_t gLastAppliedDbv = kInitLevel;
volatile uint64_t gLastWriteMs = 0;
volatile uint32_t gLastDbv = kInitLevel;
volatile uint32_t gSavedDbv = kInitLevel;
volatile uint32_t gLastKind = 0;      /* 1=brightness-nits, 2=brightness, 3=milliNits, 4=DB, 5=slider */
volatile int32_t  gLastRawReq = 0;
volatile uint64_t gPendingReq = 0;    /* bit 63=valid, bit 62=sync_props, bit 61=force_write, bits 11..0=DBV */
volatile uint32_t gPanelSleeping = 0;
volatile uint32_t gPwrOffCount = 0;
volatile uint32_t gPwrOnCount = 0;
volatile uint32_t gWakeFixCount = 0;
volatile uint32_t gStaleZeroIgnored = 0;
volatile uint32_t gNonZeroReqSeq = 0;
volatile uint32_t gWakeGuardSeq = 0;
volatile uint32_t gWakeGuardStage = 0;
volatile uint64_t gLastWakeMs = 0;
volatile uint64_t gZeroAtMs = 0;
volatile uint32_t gFrameWakeCount = 0;
volatile uint32_t gDbCount = 0;
volatile uint32_t gLastDbNits = 0;
volatile uint32_t gSliderCount = 0;
volatile uint32_t gLastSlider = 0;
volatile uint32_t gExtraCalls = 0;
volatile uint32_t gExtraLogBudget = 16;
volatile uint64_t gLastDirectNitsMs = 0;

static uint64_t
bl_now_ms(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}
} /* namespace */

class WujiBacklight : public IOService {
	OSDeclareDefaultStructors(WujiBacklight)
	IOWorkLoop *loop = nullptr;
	IOTimerEventSource *wakeGuardTimer = nullptr;
	thread_call_t applyCall = nullptr;
	uint32_t curLevel = kInitLevel;

	static inline const OSMetaClass *gAppleClass = nullptr;
	static inline bool gImpersonating = false;

	bool impersonate() {
		const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
		gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
		OSSafeReleaseNULL(name);
		if (!gAppleClass) {
			return false;
		}
		__atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
		return true;
	}

	void publishParameters(uint32_t value, bool writeNitsProp = true) {
		if (value > kMaxLevel) value = kMaxLevel;
		if (writeNitsProp) {
			const uint64_t nitsFixed =
			    ((uint64_t)value * ((uint64_t)kMaxNits << 16) + (kMaxLevel / 2U)) / kMaxLevel;
			setProperty("brightness-nits", nitsFixed, 32);
		}

		OSDictionary *brightness = OSDictionary::withCapacity(3);
		OSDictionary *milliNits  = OSDictionary::withCapacity(3);
		OSDictionary *parameters = OSDictionary::withCapacity(2);
		OSNumber *minN     = OSNumber::withNumber(0ULL, 32);
		OSNumber *maxN     = OSNumber::withNumber(kMaxLevel, 32);
		OSNumber *curN     = OSNumber::withNumber(value, 32);
		OSNumber *minMilli = OSNumber::withNumber((uint64_t)kMinNits * 1000ULL, 32);
		OSNumber *maxMilli = OSNumber::withNumber((uint64_t)kMaxNits * 1000ULL, 32);
		OSNumber *curMilli = OSNumber::withNumber(((uint64_t)value * kMaxNits * 1000ULL) / kMaxLevel, 32);
		if (brightness && milliNits && parameters && minN && maxN && curN && minMilli && maxMilli && curMilli) {
			brightness->setObject("min", minN);
			brightness->setObject("max", maxN);
			brightness->setObject("value", curN);
			milliNits->setObject("min", minMilli);
			milliNits->setObject("max", maxMilli);
			milliNits->setObject("value", curMilli);
			parameters->setObject("brightness", brightness);
			parameters->setObject("BrightnessMilliNits", milliNits);
			setProperty("IODisplayParameters", parameters);
		}
		OSSafeReleaseNULL(minN);
		OSSafeReleaseNULL(maxN);
		OSSafeReleaseNULL(curN);
		OSSafeReleaseNULL(minMilli);
		OSSafeReleaseNULL(maxMilli);
		OSSafeReleaseNULL(curMilli);
		OSSafeReleaseNULL(brightness);
		OSSafeReleaseNULL(milliNits);
		OSSafeReleaseNULL(parameters);
	}

	void publishCalibration() {
		/* 5-point perceptually smooth marketing curve (16.16 fixed-point nits) for 2..500 nit AMOLED. */
		const int32_t table[5] = {
			(int32_t)(kMinNits << 16),
			(int32_t)(35U << 16),
			(int32_t)(kMidNits << 16),
			(int32_t)(320U << 16),
			(int32_t)(kMaxNits << 16),
		};
		if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
			setProperty("backlight-marketing-table", marketing);
			marketing->release();
		}
		/* BCAppleBacklightBrtControl::initWithService: converts LminProduct / LmidProduct OSNumber
		 * via scvtf s0, w0, #0x10 (16.16 fixed-point nits) and rejects values < 1.0 nits! */
		const int32_t lmaxFixed = (int32_t)(kMaxNits << 16);
		if (OSData *lmax = OSData::withBytes(&lmaxFixed, sizeof(lmaxFixed))) {
			setProperty("LmaxProduct", lmax);
			lmax->release();
		}
		setProperty("LminProduct", (uint64_t)kMinNits << 16, 32);
		setProperty("LmidProduct", (uint64_t)kMidNits << 16, 32);

		OSDictionary *cal = OSDictionary::withCapacity(6);
		if (cal) {
			const struct { const char *key; uint32_t nits; } fields[6] = {
				{ "lMinProduct", kMinNits }, { "lMidProduct", kMidNits }, { "lMaxProduct", kMaxNits },
				{ "lMinPanel",   kMinNits }, { "lMidPanel",   kMidNits }, { "lMaxPanel",   kMaxNits },
			};
			for (unsigned i = 0; i < 6U; i++) {
				if (OSNumber *v = OSNumber::withNumber((uint64_t)fields[i].nits << 16, 32)) {
					cal->setObject(fields[i].key, v);
					v->release();
				}
			}
			setProperty("backlight-calibration-parameters", cal);
			cal->release();
		}
	}

	/* NOTE: Cast statically because after impersonate(), getMetaClass() answers AppleARMBacklight
	 * so OSDynamicCast(WujiBacklight, owner) would return nullptr! */
	void scheduleApply(uint32_t goal, bool syncProps, bool forceWrite) {
		if (goal > kMaxLevel) goal = kMaxLevel;
		const uint64_t packed = (1ULL << 63) |
		    (syncProps  ? (1ULL << 62) : 0ULL) |
		    (forceWrite ? (1ULL << 61) : 0ULL) |
		    (uint64_t)(goal & 0x0FFFU);
		__atomic_store_n(&gPendingReq, packed, __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (applyCall) {
			thread_call_enter(applyCall);
		}
	}

	/* Dedicated lock-free DSI0 backlight apply worker (fix21):
	 * Runs off IOWorkLoop so backboardd/CoreBrightness setProperties() NEVER stalls waiting
	 * for DSI0 CMD_MODE_MDP_BUSY (up to 12-17 ms during 120 Hz Control Center blur), coalesces
	 * rapid duplicate writes, and retries boundedly on DSI0 busy failure instead of dropping DBV. */
	static void applyWorker(thread_call_param_t p0, thread_call_param_t) {
		WujiBacklight *self = static_cast<WujiBacklight *>(p0);
		if (!self) return;
		if (__atomic_exchange_n(&gApplyRunning, 1U, __ATOMIC_ACQ_REL) != 0U) return;

		bool needDelayedRetry = false;
		for (unsigned iter = 0U; iter < 16U; ++iter) {
			const uint64_t req = __atomic_exchange_n(&gPendingReq, 0ULL, __ATOMIC_ACQ_REL);
			if (!(req >> 63)) break;
			const bool syncProps  = ((req >> 62) & 1ULL) != 0ULL;
			const bool forceWrite = ((req >> 61) & 1ULL) != 0ULL;
			const uint16_t goal   = (uint16_t)(req & 0x0FFFU);
			const uint64_t nowMs  = bl_now_ms();
			const uint64_t lastWr = __atomic_load_n(&gLastWriteMs, __ATOMIC_ACQUIRE);

			if (!forceWrite &&
			    __atomic_load_n(&gHasApplied, __ATOMIC_ACQUIRE) != 0U &&
			    (uint32_t)goal == __atomic_load_n(&gLastAppliedDbv, __ATOMIC_ACQUIRE) &&
			    (uint32_t)goal == __atomic_load_n(&gLastDbv, __ATOMIC_ACQUIRE) &&
			    nowMs >= lastWr && (nowMs - lastWr) < kCoalesceWindowMs) {
				__atomic_fetch_add(&gCoalescedCount, 1U, __ATOMIC_RELAXED);
				__atomic_store_n(&self->curLevel, (uint32_t)goal, __ATOMIC_RELEASE);
				if (syncProps) {
					self->publishParameters(goal, true);
				}
				continue;
			}

			if (wuji_dsi0_set_backlight_dbv(goal, nullptr, nullptr)) {
				__atomic_store_n(&self->curLevel, (uint32_t)goal, __ATOMIC_RELEASE);
				__atomic_store_n(&gLastDbv, (uint32_t)goal, __ATOMIC_RELEASE);
				__atomic_store_n(&gLastAppliedDbv, (uint32_t)goal, __ATOMIC_RELEASE);
				__atomic_store_n(&gHasApplied, 1U, __ATOMIC_RELEASE);
				__atomic_store_n(&gLastWriteMs, bl_now_ms(), __ATOMIC_RELEASE);
				__atomic_store_n(&gRetryStreak, 0U, __ATOMIC_RELEASE);
				__atomic_fetch_add(&gWriteOk, 1U, __ATOMIC_RELAXED);
				if (syncProps) {
					self->publishParameters(goal, true);
				}
			} else {
				__atomic_fetch_add(&gWriteFail, 1U, __ATOMIC_RELAXED);
				const uint32_t streak = __atomic_fetch_add(&gRetryStreak, 1U, __ATOMIC_ACQ_REL) + 1U;
				if (streak <= kMaxApplyRetries) {
					uint64_t expected = 0ULL;
					/* Re-queue failed goal only if no newer slider update superseded it. */
					if (__atomic_compare_exchange_n(&gPendingReq, &expected, req, false,
					                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
						__atomic_fetch_add(&gRetryCount, 1U, __ATOMIC_RELAXED);
						needDelayedRetry = true;
						break;
					}
					/* Newer update already arrived: reset streak and service it immediately. */
					__atomic_store_n(&gRetryStreak, 0U, __ATOMIC_RELEASE);
				} else {
					__atomic_store_n(&gRetryStreak, 0U, __ATOMIC_RELEASE);
				}
			}
		}

		__atomic_store_n(&gApplyRunning, 0U, __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);

		if (needDelayedRetry && self->applyCall) {
			uint64_t dl = 0ULL;
			clock_interval_to_deadline(kApplyRetryMs, NSEC_PER_MSEC, &dl);
			thread_call_enter_delayed(self->applyCall, dl);
		} else if ((__atomic_load_n(&gPendingReq, __ATOMIC_ACQUIRE) >> 63) != 0ULL && self->applyCall) {
			thread_call_enter(self->applyCall);
		}
	}

	static void wakeGuardFired(OSObject *owner, IOTimerEventSource *) {
		WujiBacklight *self = static_cast<WujiBacklight *>(owner);
		if (!self) return;
		if (__atomic_load_n(&gPanelSleeping, __ATOMIC_ACQUIRE) != 0U) return;
		const uint32_t cur = __atomic_load_n(&gLastDbv, __ATOMIC_ACQUIRE);
		const uint32_t nzSeq = __atomic_load_n(&gNonZeroReqSeq, __ATOMIC_ACQUIRE);
		const uint32_t wSeq  = __atomic_load_n(&gWakeGuardSeq, __ATOMIC_ACQUIRE);
		if (cur == 0U || (nzSeq == wSeq && cur < kMinLitLevel)) {
			uint32_t restore = __atomic_load_n(&gSavedDbv, __ATOMIC_ACQUIRE);
			if (restore < kWakeMinLevel) restore = kInitLevel;
			if (restore > kMaxLevel) restore = kMaxLevel;
			__atomic_fetch_add(&gWakeFixCount, 1U, __ATOMIC_RELAXED);
			self->scheduleApply(restore, true, true);
			wuji_boot_log("wuji: backlight: wakeGuard queued dbv=%u (stage=%u)\r\n",
			    (unsigned)restore, (unsigned)__atomic_load_n(&gWakeGuardStage, __ATOMIC_RELAXED));
		}
		uint32_t st = __atomic_fetch_add(&gWakeGuardStage, 1U, __ATOMIC_ACQ_REL);
		if (st == 0U && self->wakeGuardTimer) {
			/* Second guard pass at +800 ms in case CoreBrightness stalls after Framelink init. */
			self->wakeGuardTimer->setTimeoutMS(500);
		}
	}

public:
	void handleDisplayPower(bool on) {
		if (!on) {
			__atomic_store_n(&gPanelSleeping, 1U, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gPwrOffCount, 1U, __ATOMIC_RELAXED);
			uint32_t cur = __atomic_load_n(&gLastDbv, __ATOMIC_ACQUIRE);
			if (cur >= kMinLitLevel) {
				__atomic_store_n(&gSavedDbv, cur, __ATOMIC_RELEASE);
			}
			__atomic_store_n(&gZeroAtMs, bl_now_ms(), __ATOMIC_RELEASE);
			if (wakeGuardTimer) wakeGuardTimer->cancelTimeout();
			scheduleApply(0U, true, true);
		} else {
			__atomic_store_n(&gPanelSleeping, 0U, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gPwrOnCount, 1U, __ATOMIC_RELAXED);
			__atomic_store_n(&gZeroAtMs, 0ULL, __ATOMIC_RELEASE);
			__atomic_store_n(&gLastDirectNitsMs, 0ULL, __ATOMIC_RELEASE);
			__atomic_store_n(&gLastWakeMs, bl_now_ms(), __ATOMIC_RELEASE);
			__atomic_store_n(&gExtraLogBudget, 16U, __ATOMIC_RELEASE);
			__atomic_store_n(&gWakeGuardSeq, __atomic_load_n(&gNonZeroReqSeq, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
			__atomic_store_n(&gWakeGuardStage, 0U, __ATOMIC_RELEASE);
			uint32_t restore = __atomic_load_n(&gSavedDbv, __ATOMIC_ACQUIRE);
			if (restore < kWakeMinLevel) restore = kInitLevel;
			if (restore > kMaxLevel) restore = kMaxLevel;
			scheduleApply(restore, true, true);
			if (wakeGuardTimer) wakeGuardTimer->setTimeoutMS(300);
		}
	}

	bool startBacklight() {
		loop = IOWorkLoop::workLoop();
		wakeGuardTimer = IOTimerEventSource::timerEventSource(this, &WujiBacklight::wakeGuardFired);
		applyCall = thread_call_allocate(&WujiBacklight::applyWorker, this);
		if (!loop || !wakeGuardTimer || !applyCall ||
		    loop->addEventSource(wakeGuardTimer) != kIOReturnSuccess) {
			return false;
		}
		uint32_t control = 1U;
		PE_parse_boot_argn("backlight-control", &control, sizeof(control));
		bool imp = false;
		if (control == 1U && impersonate()) {
			imp = true;
			setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
			setProperty("backlight-control", kOSBooleanTrue);
			setProperty("SyncDBV", kOSBooleanFalse);
			const uint8_t force = 1U;
			if (OSData *data = OSData::withBytes(&force, sizeof(force))) {
				setProperty("force-brightness-control", data);
				data->release();
			}
		}
		publishCalibration();
		publishParameters(curLevel);
		registerService();
		__atomic_store_n(&gStage, imp ? 4 : 3, __ATOMIC_RELEASE);
		IOLog("wuji: backlight: registered (impersonated=%d init_dbv=%u nits=%u..%u)\n",
		    imp ? 1 : 0, (unsigned)curLevel, (unsigned)kMinNits, (unsigned)kMaxNits);
		wuji_boot_log("wuji: backlight: registered imp=%d init_dbv=%u nits=%u/%u/%u (16.16 fixed)\r\n",
		    imp ? 1 : 0, (unsigned)curLevel, (unsigned)kMinNits, (unsigned)kMidNits, (unsigned)kMaxNits);
		return true;
	}

	IOReturn setProperties(OSObject *properties) override {
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (!dict) return kIOReturnBadArgument;

		/* Persist all incoming properties (DisplayBrightness, DisplayBrightnessSliderPosition,
		 * brightness-nits-cap, etc.) so BCAppleBacklightBrtControl::copyProperty:error: reads back
		 * real values instead of nil -> 0.0. */
		if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
			while (const OSSymbol *sym = OSDynamicCast(OSSymbol, it->getNextObject())) {
				if (OSObject *val = dict->getObject(sym)) {
					setProperty(sym, val);
				}
			}
			it->release();
		}

		uint32_t goal = __atomic_load_n(&curLevel, __ATOMIC_ACQUIRE);
		uint32_t kind = 0U;
		int32_t raw_val = 0;
		const uint64_t nowMs0 = bl_now_ms();
		if (OSNumber *mn = OSDynamicCast(OSNumber, dict->getObject("BrightnessMilliNits"))) {
			kind = 3U;
			raw_val = (int32_t)mn->unsigned32BitValue();
			goal = (uint32_t)wuji_bl_millinits_to_dbv(raw_val, kMaxNits);
			if (raw_val > 0 && goal < kMinLitLevel) goal = kMinLitLevel;
			if (raw_val > 0) __atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
		} else if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
			kind = 1U;
			raw_val = (int32_t)nits->unsigned32BitValue();
			goal = (uint32_t)wuji_bl_nits_to_dbv(raw_val, kMaxNits);
			if (raw_val > 0 && goal < kMinLitLevel) goal = kMinLitLevel;
			if (raw_val > 0) __atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
		} else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
			kind = 2U;
			raw_val = (int32_t)brt->unsigned32BitValue();
			goal = (raw_val <= 0) ? 0U : ((uint32_t)raw_val > kMaxLevel ? kMaxLevel : (uint32_t)raw_val);
			if (raw_val > 0) __atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
		} else {
			/* fix17: Post-wake CoreBrightness continues sending DisplayBrightness (OSDictionary)
			 * and DisplayBrightnessSliderPosition (OSNumber) even when SyncDBV stalls bare brightness-nits.
			 * Log sub-keys under budget and drive OLED DBV directly whenever direct nits is quiet (>=250 ms). */
			const uint64_t lastDirect = __atomic_load_n(&gLastDirectNitsMs, __ATOMIC_ACQUIRE);
			const bool allowFallback = (lastDirect == 0ULL) || (nowMs0 >= lastDirect && (nowMs0 - lastDirect) >= 250ULL);
			bool handled = false;
			if (OSDictionary *dbDict = OSDynamicCast(OSDictionary, dict->getObject("DisplayBrightness"))) {
				__atomic_fetch_add(&gDbCount, 1U, __ATOMIC_RELAXED);
				int32_t nv = 0;
				static const char * const kNitsKeys[3] = { "Nits", "NitsPhysical", "NitsSDR" };
				for (unsigned ki = 0U; ki < 3U && nv <= 0; ++ki) {
					if (OSNumber *cand = OSDynamicCast(OSNumber, dbDict->getObject(kNitsKeys[ki]))) {
						int32_t v = (int32_t)cand->unsigned32BitValue();
						if (v > 0) nv = v;
					}
				}
				__atomic_store_n(&gLastDbNits, (nv > 0) ? (uint32_t)nv : 0U, __ATOMIC_RELAXED);
				OSNumber *db = OSDynamicCast(OSNumber, dbDict->getObject("Brightness"));
				uint32_t b = __atomic_load_n(&gExtraLogBudget, __ATOMIC_RELAXED);
				while (b > 0U && !__atomic_compare_exchange_n(&gExtraLogBudget, &b, b - 1U, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
				if (b > 0U) {
					char summary[160];
					size_t pos = 0U;
					summary[0] = 0;
					if (OSCollectionIterator *sit = OSCollectionIterator::withCollection(dbDict)) {
						while (const OSSymbol *sk = OSDynamicCast(OSSymbol, sit->getNextObject())) {
							OSObject *sv = dbDict->getObject(sk);
							OSNumber *sn = OSDynamicCast(OSNumber, sv);
							int wr = sn
							    ? snprintf(summary + pos, sizeof(summary) - pos, "%s%s=0x%llx",
							               pos ? "," : "", sk->getCStringNoCopy(),
							               (unsigned long long)sn->unsigned64BitValue())
							    : snprintf(summary + pos, sizeof(summary) - pos, "%s%s(%s)",
							               pos ? "," : "", sk->getCStringNoCopy(),
							               sv ? sv->getMetaClass()->getClassName() : "null");
							if (wr <= 0 || (size_t)wr >= sizeof(summary) - pos) break;
							pos += (size_t)wr;
						}
						sit->release();
					}
					wuji_boot_log("wuji: backlight: DB sub=%u [%s] fb=%d\r\n",
					    (unsigned)dbDict->getCount(), summary, allowFallback ? 1 : 0);
				}
				if (allowFallback) {
					if (nv > 0) {
						/* CoreBrightness Nits/NitsPhysical arrives as integer nits (1..500), not 16.16 fixed-point. */
						int32_t nvFixed = (nv <= (int32_t)kMaxNits) ? (nv << 16) : nv;
						kind = 4U;
						raw_val = nvFixed;
						goal = (uint32_t)wuji_bl_nits_to_dbv(nvFixed, kMaxNits);
						if (goal < kMinLitLevel) goal = kMinLitLevel;
						handled = true;
					}
					if (!handled && db) {
						int32_t bv = (int32_t)db->unsigned32BitValue();
						if (bv > 0 && bv <= 0x10000) {
							kind = 4U;
							raw_val = bv;
							goal = (uint32_t)wuji_bl_slider_to_dbv(bv, kMaxNits);
							if (goal < kMinLitLevel) goal = kMinLitLevel;
							handled = true;
						}
					}
				}
			} else if (OSNumber *sp = OSDynamicCast(OSNumber, dict->getObject("DisplayBrightnessSliderPosition"))) {
				__atomic_fetch_add(&gSliderCount, 1U, __ATOMIC_RELAXED);
				int32_t sv = (int32_t)sp->unsigned32BitValue();
				__atomic_store_n(&gLastSlider, (uint32_t)sv, __ATOMIC_RELAXED);
				uint32_t b = __atomic_load_n(&gExtraLogBudget, __ATOMIC_RELAXED);
				while (b > 0U && !__atomic_compare_exchange_n(&gExtraLogBudget, &b, b - 1U, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
				if (b > 0U) {
					wuji_boot_log("wuji: backlight: SLIDER v=0x%x fb=%d\r\n", (unsigned)sv, allowFallback ? 1 : 0);
				}
				/* Never turn off panel on slider=0 (CoreBrightness emits 0 during sleep transitions). */
				if (allowFallback && sv > 0 && sv <= 0x10000) {
					kind = 5U;
					raw_val = sv;
					goal = (uint32_t)wuji_bl_slider_to_dbv(sv, kMaxNits);
					if (goal < kMinLitLevel) goal = kMinLitLevel;
					handled = true;
				}
			} else {
				const uint32_t ex = __atomic_fetch_add(&gExtraCalls, 1U, __ATOMIC_RELAXED) + 1U;
				uint32_t b = __atomic_load_n(&gExtraLogBudget, __ATOMIC_RELAXED);
				while (b > 0U && !__atomic_compare_exchange_n(&gExtraLogBudget, &b, b - 1U, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
				if (b > 0U) {
					const OSSymbol *k0 = nullptr;
					if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
						k0 = OSDynamicCast(OSSymbol, it->getNextObject());
						it->release();
					}
					OSObject *v0 = k0 ? dict->getObject(k0) : nullptr;
					const char *vt = v0 ? v0->getMetaClass()->getClassName() : "null";
					uint64_t numv = 0ULL;
					if (OSNumber *nv = OSDynamicCast(OSNumber, v0)) numv = nv->unsigned64BitValue();
					wuji_boot_log("wuji: backlight: extra #%u n=%u k0=%s (%s) v=0x%llx\r\n",
					    (unsigned)ex, (unsigned)dict->getCount(),
					    k0 ? k0->getCStringNoCopy() : "?", vt, (unsigned long long)numv);
				}
			}
			if (!handled) {
				return kIOReturnSuccess;
			}
		}

		/* Stale-zero guard: CoreBrightness can flush a trailing 0-nit update right after display wake.
		 * If the panel is awake and within kWakeZeroGuardMs of wake, suppress zero so wake never blanks. */
		if (goal == 0U && __atomic_load_n(&gPanelSleeping, __ATOMIC_ACQUIRE) == 0U) {
			uint64_t wakeMs = __atomic_load_n(&gLastWakeMs, __ATOMIC_ACQUIRE);
			uint64_t nowMs  = bl_now_ms();
			if (wakeMs != 0ULL && nowMs >= wakeMs && (nowMs - wakeMs) < kWakeZeroGuardMs) {
				uint32_t ig = __atomic_fetch_add(&gStaleZeroIgnored, 1U, __ATOMIC_RELAXED) + 1U;
				if (ig <= 8U) {
					wuji_boot_log("wuji: backlight: ignored stale 0-nit +%llums after wake (kind=%u)\r\n",
					    (unsigned long long)(nowMs - wakeMs), (unsigned)kind);
				}
				return kIOReturnSuccess;
			}
		}

		uint32_t seq = __atomic_fetch_add(&gReqCount, 1U, __ATOMIC_RELAXED) + 1U;
		__atomic_store_n(&gLastKind, kind, __ATOMIC_RELAXED);
		__atomic_store_n(&gLastRawReq, raw_val, __ATOMIC_RELAXED);
		if (goal >= kMinLitLevel) {
			__atomic_store_n(&gSavedDbv, goal, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gNonZeroReqSeq, 1U, __ATOMIC_RELEASE);
			__atomic_store_n(&gZeroAtMs, 0ULL, __ATOMIC_RELEASE);
			if (__atomic_exchange_n(&gPanelSleeping, 0U, __ATOMIC_ACQ_REL) != 0U) {
				__atomic_store_n(&gLastWakeMs, bl_now_ms(), __ATOMIC_RELEASE);
				wuji_display_set_screen_off(false);
			}
		} else if (goal == 0U) {
			uint32_t cur = __atomic_load_n(&gLastDbv, __ATOMIC_ACQUIRE);
			if (cur >= kMinLitLevel) {
				__atomic_store_n(&gSavedDbv, cur, __ATOMIC_RELEASE);
			}
			__atomic_store_n(&gZeroAtMs, bl_now_ms(), __ATOMIC_RELEASE);
			if (__atomic_exchange_n(&gPanelSleeping, 1U, __ATOMIC_ACQ_REL) == 0U) {
				__atomic_fetch_add(&gPwrOffCount, 1U, __ATOMIC_RELAXED);
				wuji_display_set_screen_off(true);
			}
		}
		if (seq <= 12U || goal == 0U) {
			IOLog("wuji: backlight: req #%u kind=%u raw=%d -> dbv=%u\n",
			    (unsigned)seq, (unsigned)kind, (int)raw_val, (unsigned)goal);
		}
		scheduleApply(goal, false, (goal == 0U));
		publishParameters(goal, kind != 1U);
		return kIOReturnSuccess;
	}
};

/* Custom OSDefineMetaClassAndStructors so getMetaClass() returns AppleARMBacklight once impersonated. */
WujiBacklight::MetaClass WujiBacklight::gMetaClass;
const OSMetaClass * const WujiBacklight::metaClass = &WujiBacklight::gMetaClass;
const OSMetaClass * const WujiBacklight::superClass = &IOService::gMetaClass;
WujiBacklight::WujiBacklight(const OSMetaClass *meta) : IOService(meta) {}
WujiBacklight::~WujiBacklight() {}
const OSMetaClass *
WujiBacklight::getMetaClass() const
{
	return (__atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass) ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(WujiBacklight, IOService, )
OSDefineDefaultStructors(WujiBacklight, IOService)

static WujiBacklight *gBacklightInst = nullptr;

extern "C" void
wuji_backlight_start(void)
{
	uint32_t ctrl = 0U, st = 0U;
	if (!wuji_dsi0_is_cmd_mode_active(&ctrl, &st)) {
		__atomic_store_n(&gStage, -1, __ATOMIC_RELEASE);
		IOLog("wuji: backlight: DSI0 not in active cmd mode (ctrl=0x%08x st=0x%08x)\n", ctrl, st);
		return;
	}
	__atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);
	WujiBacklight *bl = OSTypeAlloc(WujiBacklight);
	IOService *platform = IOService::getPlatform();
	if (!bl || !platform || !bl->init() || !bl->attach(platform) || !bl->startBacklight()) {
		if (bl) {
			if (platform) bl->detach(platform);
			bl->release();
		}
		__atomic_store_n(&gStage, -2, __ATOMIC_RELEASE);
		return;
	}
	__atomic_store_n(&gBacklightInst, bl, __ATOMIC_RELEASE);
	bl->release(); /* platform attachment retains it */
}

extern "C" void
wuji_backlight_display_power(bool on)
{
	WujiBacklight *bl = __atomic_load_n(&gBacklightInst, __ATOMIC_ACQUIRE);
	if (!bl) {
		/* Fallback before late-init finishes: drive DSI0 directly on wake/sleep. */
		__atomic_store_n(&gPanelSleeping, on ? 0U : 1U, __ATOMIC_RELEASE);
		if (on) {
			__atomic_fetch_add(&gPwrOnCount, 1U, __ATOMIC_RELAXED);
			uint32_t restore = __atomic_load_n(&gSavedDbv, __ATOMIC_ACQUIRE);
			if (restore < kWakeMinLevel) restore = kInitLevel;
			(void)wuji_dsi0_set_backlight_dbv((uint16_t)restore, nullptr, nullptr);
			__atomic_store_n(&gLastDbv, restore, __ATOMIC_RELEASE);
		} else {
			__atomic_fetch_add(&gPwrOffCount, 1U, __ATOMIC_RELAXED);
			(void)wuji_dsi0_set_backlight_dbv(0U, nullptr, nullptr);
			__atomic_store_n(&gLastDbv, 0U, __ATOMIC_RELEASE);
		}
		return;
	}
	bl->handleDisplayPower(on);
}

extern "C" void
wuji_backlight_note_frame(void)
{
	const uint32_t sleeping = __atomic_load_n(&gPanelSleeping, __ATOMIC_RELAXED);
	const uint32_t lastDbv  = __atomic_load_n(&gLastDbv, __ATOMIC_RELAXED);
	if (sleeping == 0U && lastDbv != 0U) return;
	uint64_t zeroMs = __atomic_load_n(&gZeroAtMs, __ATOMIC_ACQUIRE);
	const uint64_t nowMs = bl_now_ms();
	if (!wuji_bl_should_wake_on_frame(lastDbv, sleeping, zeroMs, nowMs, kSwapWakeDebMs)) return;
	if (!__atomic_compare_exchange_n(&gZeroAtMs, &zeroMs, 0ULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
	__atomic_fetch_add(&gFrameWakeCount, 1U, __ATOMIC_RELAXED);
	wuji_display_set_screen_off(false);
	wuji_backlight_display_power(true);
	wuji_boot_log("wuji: backlight: swap-wake restored dbv=%u (+%llums after dark)\r\n",
	    (unsigned)__atomic_load_n(&gSavedDbv, __ATOMIC_RELAXED),
	    (unsigned long long)(nowMs - zeroMs));
}

extern "C" size_t
wuji_backlight_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	const uint64_t nowMs = bl_now_ms();
	const uint64_t lastDir = __atomic_load_n(&gLastDirectNitsMs, __ATOMIC_ACQUIRE);
	const uint64_t dirAgeMs = (lastDir != 0ULL && nowMs >= lastDir) ? (nowMs - lastDir) : 0ULL;
	int n = snprintf(buf, cap,
	    "HW BL_SVC: st=%d dbv=%u sav=%u req=%u ok=%u fl=%u rty=%u skp=%u k=%u raw=%d ld=%llu(age=%llu) db=%u(%u) sl=%u(0x%x) ex=%u slp=%u pwr=%u/%u fw=%u wf=%u ig0=%u",
	    (int)__atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gLastDbv, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gSavedDbv, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gReqCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteOk, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteFail, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gRetryCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gCoalescedCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastKind, __ATOMIC_RELAXED),
	    (int)__atomic_load_n(&gLastRawReq, __ATOMIC_RELAXED),
	    (unsigned long long)lastDir,
	    (unsigned long long)dirAgeMs,
	    (unsigned)__atomic_load_n(&gDbCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastDbNits, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gSliderCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastSlider, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gExtraCalls, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPanelSleeping, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPwrOffCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPwrOnCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gFrameWakeCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWakeFixCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gStaleZeroIgnored, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
