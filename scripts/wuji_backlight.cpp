// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native iPadOS 27 CoreBrightness / AppleARMBacklight driver for Lenovo Legion Y700 Wuji (SM8850).
// Drives the RM693A0 Tianma AMOLED panel (12-bit inverted DBV, DCS 0x51) through SM8850 DSI0's
// internal hardware command FIFO (wuji_dsi0_set_backlight_dbv).
// Impersonates AppleARMBacklight via getMetaClass() on arm64e so CoreBrightness binds natively
// and zzwb-native-sandbox-grant-set-properties grants backboardd/WindowServer/corebrightnessd writes.
// Controlled by boot-arg backlight=1 (default on; backlight=0 disables completely).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include "wuji_hw_probes.h"

extern "C" bool wuji_dsi0_is_cmd_mode_active(uint32_t *ctrl_out, uint32_t *st_out);
extern "C" bool wuji_dsi0_set_backlight_dbv(uint16_t level_12bit, uint32_t *ctrl_out, uint32_t *st_out);

namespace {
constexpr uint32_t kMaxLevel = WUJI_BL_DBV_MAX;     /* 4095 (12-bit DBV) */
constexpr uint32_t kInitLevel = WUJI_BL_DBV_DEFAULT; /* 915 (0x393, UEFI default) */
constexpr uint32_t kMinNits = WUJI_BL_NITS_MIN;      /* 2 */
constexpr uint32_t kMidNits = WUJI_BL_NITS_MID;      /* 140 */
constexpr uint32_t kMaxNits = WUJI_BL_NITS_MAX;      /* 500 */

volatile int32_t  gStage = 0;         /* 0=off, 1=dsi-ok, 3=published, 4=impersonated, <0=fail */
volatile uint32_t gReqCount = 0;
volatile uint32_t gWriteOk = 0;
volatile uint32_t gWriteFail = 0;
volatile uint32_t gLastDbv = kInitLevel;
volatile uint32_t gLastKind = 0;      /* 1=brightness-nits, 2=brightness */
volatile int32_t  gLastRawReq = 0;
volatile uint64_t gPendingReq = 0;    /* bit 63 = valid, bits 15..0 = target DBV */
} /* namespace */

class WujiBacklight : public IOService {
	OSDeclareDefaultStructors(WujiBacklight)
	IOWorkLoop *loop = nullptr;
	IOTimerEventSource *applyTimer = nullptr;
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
		const int32_t table[3] = {
			(int32_t)(kMinNits << 16),
			(int32_t)(kMidNits << 16),
			(int32_t)(kMaxNits << 16),
		};
		if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
			setProperty("backlight-marketing-table", marketing);
			marketing->release();
		}
		if (OSData *lmax = OSData::withBytes(&table[2], sizeof(table[2]))) {
			setProperty("LmaxProduct", lmax);
			lmax->release();
		}
		const struct { const char *key; uint32_t nits; } products[2] = {
			{ "LminProduct", kMinNits },
			{ "LmidProduct", kMidNits },
		};
		for (unsigned i = 0; i < 2U; i++) {
			if (OSNumber *v = OSNumber::withNumber(products[i].nits, 32)) {
				setProperty(products[i].key, v);
				v->release();
			}
		}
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
		const uint16_t goal = (uint16_t)(req & 0x0FFFU);
		if (wuji_dsi0_set_backlight_dbv(goal, nullptr, nullptr)) {
			self->curLevel = goal;
			__atomic_store_n(&gLastDbv, (uint32_t)goal, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gWriteOk, 1U, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&gWriteFail, 1U, __ATOMIC_RELAXED);
		}
	}

public:
	bool startBacklight() {
		loop = IOWorkLoop::workLoop();
		applyTimer = IOTimerEventSource::timerEventSource(this, &WujiBacklight::applyFired);
		if (!loop || !applyTimer || loop->addEventSource(applyTimer) != kIOReturnSuccess) {
			return false;
		}
		uint32_t control = 1U;
		PE_parse_boot_argn("backlight-control", &control, sizeof(control));
		bool imp = false;
		if (control == 1U && impersonate()) {
			imp = true;
			setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
			setProperty("backlight-control", kOSBooleanTrue);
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
		IOLog("wuji: backlight: registered (impersonated=%d init_dbv=%u)\n", imp ? 1 : 0, (unsigned)curLevel);
		return true;
	}

	IOReturn setProperties(OSObject *properties) override {
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (!dict) return kIOReturnBadArgument;
		uint32_t goal = curLevel;
		uint32_t kind = 0U;
		int32_t raw_val = 0;
		if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
			kind = 1U;
			raw_val = (int32_t)nits->unsigned32BitValue();
			goal = (uint32_t)wuji_bl_nits_to_dbv(raw_val, kMaxNits);
			/* Keep visible lit floor >= 0x20 when nits > 0; true 0 when nits <= 0 (display off). */
			if (raw_val > 0 && goal < 0x20U) goal = 0x20U;
		} else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
			kind = 2U;
			raw_val = (int32_t)brt->unsigned32BitValue();
			goal = (raw_val <= 0) ? 0U : ((uint32_t)raw_val > kMaxLevel ? kMaxLevel : (uint32_t)raw_val);
		} else {
			return kIOReturnSuccess;
		}
		uint32_t seq = __atomic_fetch_add(&gReqCount, 1U, __ATOMIC_RELAXED) + 1U;
		__atomic_store_n(&gLastKind, kind, __ATOMIC_RELAXED);
		__atomic_store_n(&gLastRawReq, raw_val, __ATOMIC_RELAXED);
		if (seq <= 8U) {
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
	bl->release(); /* platform attachment retains it */
}

extern "C" size_t
wuji_backlight_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	int n = snprintf(buf, cap, "HW BL_SVC: stage=%d req=%u ok=%u fail=%u dbv=%u kind=%u raw=%d",
	    (int)__atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gReqCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteOk, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteFail, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastDbv, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastKind, __ATOMIC_RELAXED),
	    (int)__atomic_load_n(&gLastRawReq, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
