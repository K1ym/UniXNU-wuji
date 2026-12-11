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
constexpr uint64_t kWakeZeroGuardMs = 650ULL;              /* Ignore stale 0-nit right after wake */
constexpr uint64_t kSwapWakeDebMs   = 220ULL;              /* Debounce trailing fade-out swaps */

volatile int32_t  gStage = 0;         /* 0=off, 1=dsi-ok, 3=published, 4=impersonated, <0=fail */
volatile uint32_t gReqCount = 0;
volatile uint32_t gWriteOk = 0;
volatile uint32_t gWriteFail = 0;
volatile uint32_t gLastDbv = kInitLevel;
volatile uint32_t gSavedDbv = kInitLevel;
volatile uint32_t gLastKind = 0;      /* 1=brightness-nits, 2=brightness, 3=BrightnessMilliNits */
volatile int32_t  gLastRawReq = 0;
volatile uint64_t gPendingReq = 0;    /* bit 63 = valid, bit 62 = sync_props, bits 15..0 = target DBV */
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
	IOTimerEventSource *applyTimer = nullptr;
	IOTimerEventSource *wakeGuardTimer = nullptr;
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

	void publishParameters(uint32_t value) {
		if (value > kMaxLevel) value = kMaxLevel;
		const uint64_t nitsFixed =
		    ((uint64_t)value * ((uint64_t)kMaxNits << 16) + (kMaxLevel / 2U)) / kMaxLevel;
		setProperty("brightness-nits", nitsFixed, 32);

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
	static void applyFired(OSObject *owner, IOTimerEventSource *) {
		WujiBacklight *self = static_cast<WujiBacklight *>(owner);
		if (!self) return;
		const uint64_t req = __atomic_exchange_n(&gPendingReq, 0ULL, __ATOMIC_ACQ_REL);
		if (!(req >> 63)) return;
		const bool syncProps = ((req >> 62) & 1ULL) != 0ULL;
		const uint16_t goal = (uint16_t)(req & 0x0FFFU);
		if (wuji_dsi0_set_backlight_dbv(goal, nullptr, nullptr)) {
			self->curLevel = goal;
			__atomic_store_n(&gLastDbv, (uint32_t)goal, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gWriteOk, 1U, __ATOMIC_RELAXED);
			if (syncProps) {
				self->publishParameters(goal);
			}
		} else {
			__atomic_fetch_add(&gWriteFail, 1U, __ATOMIC_RELAXED);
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
			if (wuji_dsi0_set_backlight_dbv((uint16_t)restore, nullptr, nullptr)) {
				self->curLevel = restore;
				__atomic_store_n(&gLastDbv, restore, __ATOMIC_RELEASE);
				__atomic_fetch_add(&gWriteOk, 1U, __ATOMIC_RELAXED);
				__atomic_fetch_add(&gWakeFixCount, 1U, __ATOMIC_RELAXED);
				self->publishParameters(restore);
				wuji_boot_log("wuji: backlight: wakeGuard restored dbv=%u (stage=%u)\r\n",
				    (unsigned)restore, (unsigned)__atomic_load_n(&gWakeGuardStage, __ATOMIC_RELAXED));
			}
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
			__atomic_store_n(&gPendingReq, (1ULL << 63) | (1ULL << 62) | 0ULL, __ATOMIC_RELEASE);
			if (applyTimer) applyTimer->setTimeoutUS(1);
		} else {
			__atomic_store_n(&gPanelSleeping, 0U, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gPwrOnCount, 1U, __ATOMIC_RELAXED);
			__atomic_store_n(&gZeroAtMs, 0ULL, __ATOMIC_RELEASE);
			__atomic_store_n(&gLastWakeMs, bl_now_ms(), __ATOMIC_RELEASE);
			__atomic_store_n(&gExtraLogBudget, 16U, __ATOMIC_RELEASE);
			__atomic_store_n(&gWakeGuardSeq, __atomic_load_n(&gNonZeroReqSeq, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
			__atomic_store_n(&gWakeGuardStage, 0U, __ATOMIC_RELEASE);
			uint32_t restore = __atomic_load_n(&gSavedDbv, __ATOMIC_ACQUIRE);
			if (restore < kWakeMinLevel) restore = kInitLevel;
			if (restore > kMaxLevel) restore = kMaxLevel;
			__atomic_store_n(&gPendingReq, (1ULL << 63) | (1ULL << 62) | (uint64_t)restore, __ATOMIC_RELEASE);
			if (applyTimer) applyTimer->setTimeoutUS(1);
			if (wakeGuardTimer) wakeGuardTimer->setTimeoutMS(300);
		}
	}

	bool startBacklight() {
		loop = IOWorkLoop::workLoop();
		applyTimer = IOTimerEventSource::timerEventSource(this, &WujiBacklight::applyFired);
		wakeGuardTimer = IOTimerEventSource::timerEventSource(this, &WujiBacklight::wakeGuardFired);
		if (!loop || !applyTimer || !wakeGuardTimer ||
		    loop->addEventSource(applyTimer) != kIOReturnSuccess ||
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

		uint32_t goal = curLevel;
		uint32_t kind = 0U;
		int32_t raw_val = 0;
		const uint64_t nowMs0 = bl_now_ms();
		if (OSNumber *mn = OSDynamicCast(OSNumber, dict->getObject("BrightnessMilliNits"))) {
			kind = 3U;
			raw_val = (int32_t)mn->unsigned32BitValue();
			goal = (uint32_t)wuji_bl_millinits_to_dbv(raw_val, kMaxNits);
			if (raw_val > 0 && goal < kMinLitLevel) goal = kMinLitLevel;
			__atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
		} else if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
			kind = 1U;
			raw_val = (int32_t)nits->unsigned32BitValue();
			goal = (uint32_t)wuji_bl_nits_to_dbv(raw_val, kMaxNits);
			if (raw_val > 0 && goal < kMinLitLevel) goal = kMinLitLevel;
			__atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
		} else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
			kind = 2U;
			raw_val = (int32_t)brt->unsigned32BitValue();
			goal = (raw_val <= 0) ? 0U : ((uint32_t)raw_val > kMaxLevel ? kMaxLevel : (uint32_t)raw_val);
			__atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
		} else {
			/* fix17: Post-wake CoreBrightness continues sending DisplayBrightness (OSDictionary)
			 * and DisplayBrightnessSliderPosition (OSNumber) even when SyncDBV stalls bare brightness-nits.
			 * Log sub-keys under budget and drive OLED DBV directly whenever direct nits is quiet (>=250 ms). */
			const uint64_t lastDirect = __atomic_load_n(&gLastDirectNitsMs, __ATOMIC_ACQUIRE);
			const bool allowFallback = (lastDirect == 0ULL) || (nowMs0 >= lastDirect && (nowMs0 - lastDirect) >= 250ULL);
			bool handled = false;
			if (OSDictionary *dbDict = OSDynamicCast(OSDictionary, dict->getObject("DisplayBrightness"))) {
				OSNumber *dn = OSDynamicCast(OSNumber, dbDict->getObject("Nits"));
				if (!dn) dn = OSDynamicCast(OSNumber, dbDict->getObject("NitsPhysical"));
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
					if (dn) {
						int32_t nv = (int32_t)dn->unsigned32BitValue();
						if (nv > 0) {
							/* CoreBrightness NitsPhysical arrives as integer nits (1..500), not 16.16 fixed-point. */
							int32_t nvFixed = (nv <= (int32_t)kMaxNits) ? (nv << 16) : nv;
							kind = 4U;
							raw_val = nvFixed;
							goal = (uint32_t)wuji_bl_nits_to_dbv(nvFixed, kMaxNits);
							if (goal < kMinLitLevel) goal = kMinLitLevel;
							handled = true;
						}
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
				int32_t sv = (int32_t)sp->unsigned32BitValue();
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
		__atomic_store_n(&gPendingReq, (1ULL << 63) | (uint64_t)goal, __ATOMIC_RELEASE);
		if (applyTimer) applyTimer->setTimeoutUS(1);
		publishParameters(goal);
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
	int n = snprintf(buf, cap,
	    "HW BL_SVC: stage=%d req=%u ok=%u fail=%u dbv=%u saved=%u sleep=%u pwr=%u/%u fw=%u wfix=%u ig0=%u kind=%u raw=%d",
	    (int)__atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gReqCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteOk, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteFail, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastDbv, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gSavedDbv, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPanelSleeping, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPwrOffCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPwrOnCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gFrameWakeCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWakeFixCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gStaleZeroIgnored, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastKind, __ATOMIC_RELAXED),
	    (int)__atomic_load_n(&gLastRawReq, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
