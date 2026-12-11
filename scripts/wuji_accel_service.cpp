// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Native Immediate Landscape Rotation Driver.
// Subclasses 24A446 arm64e IOHIDEventService (219 verified PAC slots, sizeof=0xc8),
// publishing PrimaryUsagePage=0xFF00 / PrimaryUsage=0x0003 / SupportsAccelEvents=true,
// and dispatches IOHIDEvent::accelerometerEvent() at 25 Hz via an IOTimerEventSource
// on its own IOWorkLoop. Zero floating-point instructions anywhere.
#include <stddef.h>
#include <stdint.h>

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOTypes.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

/* Public IOHIDFamily-2238.120.5 omits private Apple header IOKit/hid/IOHIDEventTypes.h
 * (included by IOHIDEvent.h). Guard _IOKIT_IOHIDEVENT_H and declare the binary-verified
 * 24A446 IOHIDEvent::accelerometerEvent factory (__ZN10IOHIDEvent18accelerometerEventEyiiijjjj)
 * so IOHIDEventService.h compiles cleanly against standard macOS SDK + refer/IOHIDFamily. */
#define _IOKIT_IOHIDEVENT_H
class IOHIDEvent : public OSObject {
public:
	static IOHIDEvent *accelerometerEvent(UInt64 timeStamp,
	                                      IOFixed x,
	                                      IOFixed y,
	                                      IOFixed z,
	                                      UInt32 type = 0,
	                                      UInt32 subType = 0,
	                                      UInt32 sequence = 0,
	                                      IOOptionBits options = 0);
};
#include <IOKit/hid/IOHIDEventService.h>

#include "wuji_accel_service.h"

static_assert(sizeof(IOHIDEventService) == 0xC8, "24A446 IOHIDEventService instance size must be 0xc8");

extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);

class WujiAccelService;

namespace {

volatile int32_t  gStage            = 0; /* 0=off, 1=starting, 2=published, <0=fail */
volatile int32_t  gOrient           = WUJI_ORIENT_PORTRAIT;
volatile uint32_t gReportIntervalUs = WUJI_ACCEL_DEFAULT_INTERVAL_US;
volatile uint32_t gOkEvents         = 0U;
volatile uint32_t gFailedEvents     = 0U;
volatile uint32_t gSeq              = 0U;
volatile uint32_t gLiveActive       = 0U;
volatile int32_t  gLiveXMg          = 0;
volatile int32_t  gLiveYMg          = -WUJI_ACCEL_ONE_G_MG;
volatile int32_t  gLiveZMg          = 0;
volatile uint32_t gStartOnce        = 0U;

WujiAccelService *volatile gService = nullptr;

} /* namespace */

class WujiAccelService : public IOHIDEventService {
	OSDeclareDefaultStructors(WujiAccelService)
	using super = IOHIDEventService;

	IOWorkLoop         *myWorkLoop   = nullptr;
	IOTimerEventSource *tickTimer    = nullptr;
	OSString           *transportStr = nullptr;
	OSString           *productStr   = nullptr;
	OSArray            *usagePairs   = nullptr;

	void buildUsagePairs() {
		OSArray *arr = OSArray::withCapacity(1);
		OSDictionary *pair = OSDictionary::withCapacity(2);
		OSNumber *page = OSNumber::withNumber((unsigned long long)WUJI_ACCEL_USAGE_PAGE, 32U);
		OSNumber *usage = OSNumber::withNumber((unsigned long long)WUJI_ACCEL_USAGE, 32U);
		if (arr && pair && page && usage) {
			pair->setObject("DeviceUsagePage", page);
			pair->setObject("DeviceUsage", usage);
			arr->setObject(pair);
			usagePairs = arr;
			arr = nullptr;
		}
		OSSafeReleaseNULL(usage);
		OSSafeReleaseNULL(page);
		OSSafeReleaseNULL(pair);
		OSSafeReleaseNULL(arr);
	}

	void emitCurrentSample() {
		if (__atomic_load_n(&gStage, __ATOMIC_ACQUIRE) < 2) {
			if (tickTimer) {
				tickTimer->setTimeoutMS(100);
			}
			return;
		}

		const uint32_t intervalUs = __atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE);
		const int orient = (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
		const bool live  = __atomic_load_n(&gLiveActive, __ATOMIC_ACQUIRE) != 0U;

		if (intervalUs == 0U || (!live && orient == WUJI_ORIENT_DISABLED)) {
			/* Paused: low-frequency wake check until re-enabled or kicked by kickNow() */
			if (tickTimer) {
				tickTimer->setTimeoutMS(1000);
			}
			return;
		}

		int32_t fx = 0, fy = 0, fz = 0;
		bool valid = false;
		if (live) {
			fx = wuji_accel_mg_to_fixed16(__atomic_load_n(&gLiveXMg, __ATOMIC_RELAXED));
			fy = wuji_accel_mg_to_fixed16(__atomic_load_n(&gLiveYMg, __ATOMIC_RELAXED));
			fz = wuji_accel_mg_to_fixed16(__atomic_load_n(&gLiveZMg, __ATOMIC_RELAXED));
			valid = true;
		} else {
			valid = wuji_accel_orient_to_fixed16(orient, &fx, &fy, &fz);
		}

		if (valid) {
			const uint64_t ts  = mach_absolute_time();
			const uint32_t seq = __atomic_fetch_add(&gSeq, 1U, __ATOMIC_RELAXED) + 1U;
			IOHIDEvent *ev = IOHIDEvent::accelerometerEvent(
				ts, (IOFixed)fx, (IOFixed)fy, (IOFixed)fz,
				/*type*/0U, /*subType*/0U, seq, /*options*/0U);
			if (ev) {
				dispatchEvent(ev, 0U);
				ev->release();
				__atomic_fetch_add(&gOkEvents, 1U, __ATOMIC_RELAXED);
			} else {
				__atomic_fetch_add(&gFailedEvents, 1U, __ATOMIC_RELAXED);
			}
		}

		if (tickTimer) {
			tickTimer->setTimeoutUS(intervalUs);
		}
	}

	static void tickFired(OSObject *owner, IOTimerEventSource *sender) {
		(void)sender;
		WujiAccelService *self = OSDynamicCast(WujiAccelService, owner);
		if (!self) {
			return;
		}
		self->emitCurrentSample();
	}

protected:
	void free() override {
		if (tickTimer) {
			tickTimer->cancelTimeout();
			if (myWorkLoop) {
				myWorkLoop->removeEventSource(tickTimer);
			}
			OSSafeReleaseNULL(tickTimer);
		}
		OSSafeReleaseNULL(myWorkLoop);
		OSSafeReleaseNULL(usagePairs);
		OSSafeReleaseNULL(productStr);
		OSSafeReleaseNULL(transportStr);
		super::free();
	}

	bool handleStart(IOService *provider) override {
		if (!super::handleStart(provider)) {
			return false;
		}

		transportStr = OSString::withCString("Virtual");
		productStr   = OSString::withCString("Wuji Accelerometer");
		buildUsagePairs();

		myWorkLoop = IOWorkLoop::workLoop();
		tickTimer  = IOTimerEventSource::timerEventSource(this, &WujiAccelService::tickFired);
		if (!transportStr || !productStr || !usagePairs || !myWorkLoop || !tickTimer ||
		    myWorkLoop->addEventSource(tickTimer) != kIOReturnSuccess) {
			return false;
		}

		/* Publish exact AppleVendor Accelerometer properties BEFORE returning from handleStart(),
		 * so IOHIDEventService::start() sees Built-In=true (HIDRM="Allowed") and matches backboardd. */
		setProperty("PrimaryUsagePage", (unsigned long long)WUJI_ACCEL_USAGE_PAGE, 32U);
		setProperty("PrimaryUsage", (unsigned long long)WUJI_ACCEL_USAGE, 32U);
		setProperty("HIDDeviceUsagePairs", usagePairs);
		setProperty("Built-In", kOSBooleanTrue);
		setProperty("HIDDefaultBehavior", kOSBooleanTrue);
		setProperty("SupportsAccelEvents", kOSBooleanTrue);
		setProperty("ReportInterval", (unsigned long long)__atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE), 32U);
		setProperty("BatchInterval", 0ULL, 32U);
		setProperty("SensorPropertySupported", 3ULL, 32U);
		setProperty("Transport", transportStr);
		setProperty("Product", productStr);
		setProperty("LocationID", (unsigned long long)WUJI_ACCEL_LOCATION_ID, 32U);

		/* Delay first tick slightly so IOHIDEventService::start() finishes setting _readyForInputReports. */
		tickTimer->setTimeoutMS(100);
		return true;
	}

	void handleStop(IOService *provider) override {
		if (tickTimer) {
			tickTimer->cancelTimeout();
		}
		super::handleStop(provider);
	}

	OSString *getTransport() override {
		return transportStr;
	}

	UInt32 getLocationID() override {
		return (UInt32)WUJI_ACCEL_LOCATION_ID;
	}

	OSString *getProduct() override {
		return productStr;
	}

	OSArray *getReportElements() override {
		return nullptr;
	}

	OSArray *getDeviceUsagePairs() override {
		return usagePairs;
	}

	UInt32 getReportInterval() override {
		return (UInt32)__atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE);
	}

	UInt32 getPrimaryUsagePage() override {
		return (UInt32)WUJI_ACCEL_USAGE_PAGE;
	}

	UInt32 getPrimaryUsage() override {
		return (UInt32)WUJI_ACCEL_USAGE;
	}

public:
	IOWorkLoop *getWorkLoop() const override {
		return myWorkLoop;
	}

	IOReturn setProperties(OSObject *properties) override {
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (dict) {
			OSNumber *ri = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"));
			if (ri) {
				uint32_t clamped = wuji_accel_clamp_interval_us(ri->unsigned32BitValue());
				__atomic_store_n(&gReportIntervalUs, clamped, __ATOMIC_RELEASE);
				setProperty("ReportInterval", (unsigned long long)clamped, 32U);
				if (tickTimer) {
					if (clamped == 0U) {
						tickTimer->setTimeoutMS(1000);
					} else {
						tickTimer->setTimeoutUS(clamped);
					}
				}
			}
		}
		return super::setProperties(properties);
	}

	void kickNow() {
		if (tickTimer) {
			tickTimer->setTimeoutUS(1);
		}
	}
};

OSDefineMetaClassAndStructors(WujiAccelService, IOHIDEventService)

extern "C" void
wuji_accel_start(void)
{
	/* Gated by boot-arg wuji-rot=1 (default enabled=1 for instant out-of-the-box rotation).
	 * Passing wuji-rot=0 (or wuji-accel=0) keeps the driver 100% inert. */
	uint32_t rot_en = 1U;
	PE_parse_boot_argn("wuji-rot", &rot_en, sizeof(rot_en));
	uint32_t accel_en = 1U;
	PE_parse_boot_argn("wuji-accel", &accel_en, sizeof(accel_en));
	if (rot_en == 0U || accel_en == 0U) {
		return;
	}

	if (__atomic_exchange_n(&gStartOnce, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}

	uint32_t init_orient = (uint32_t)WUJI_ORIENT_PORTRAIT;
	if (PE_parse_boot_argn("wuji-rot-init", &init_orient, sizeof(init_orient))) {
		if (init_orient <= (uint32_t)WUJI_ORIENT_LANDSCAPE_RIGHT) {
			__atomic_store_n(&gOrient, (int32_t)init_orient, __ATOMIC_RELEASE);
		}
	}

	__atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);

	IOService *provider = IOService::getPlatform();
	if (!provider) {
		provider = IOService::getResourceService();
	}
	WujiAccelService *svc = OSTypeAlloc(WujiAccelService);
	if (!svc || !provider || !svc->init() || !svc->attach(provider) || !svc->start(provider)) {
		if (svc) {
			if (provider) {
				svc->detach(provider);
			}
			svc->release();
		}
		__atomic_store_n(&gStage, -1, __ATOMIC_RELEASE);
		wuji_boot_log("wuji: accel: failed to start WujiAccelService\r\n");
		return;
	}

	__atomic_store_n(&gService, svc, __ATOMIC_RELEASE);
	__atomic_store_n(&gStage, 2, __ATOMIC_RELEASE);
	svc->release(); /* provider attachment retains the service */

	const int cur = (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
	wuji_boot_log("wuji: accel: registered WujiAccelService (0xFF00/0x0003, orient=%d:%s, 25Hz)\r\n",
	              cur, wuji_accel_orient_name(cur));
}

extern "C" int
wuji_accel_set_orientation(int orient)
{
	if (!wuji_accel_orient_valid(orient)) {
		return -22; /* -EINVAL */
	}
	__atomic_store_n(&gLiveActive, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gOrient, (int32_t)orient, __ATOMIC_RELEASE);
	WujiAccelService *svc = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
	if (svc) {
		svc->kickNow();
	}
	return 0;
}

extern "C" int
wuji_accel_cycle_orientation(void)
{
	const int cur  = (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
	const int next = wuji_accel_next_orient(cur);
	(void)wuji_accel_set_orientation(next);
	return next;
}

extern "C" int
wuji_accel_get_orientation(void)
{
	return (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
}

extern "C" void
wuji_accel_set_live_sample_mg(int32_t x_mg, int32_t y_mg, int32_t z_mg)
{
	__atomic_store_n(&gLiveXMg, x_mg, __ATOMIC_RELAXED);
	__atomic_store_n(&gLiveYMg, y_mg, __ATOMIC_RELAXED);
	__atomic_store_n(&gLiveZMg, z_mg, __ATOMIC_RELAXED);
	__atomic_store_n(&gLiveActive, 1U, __ATOMIC_RELEASE);
}

extern "C" size_t
wuji_accel_format_status(char *buf, size_t cap)
{
	if (!buf || cap == 0U) {
		return 0U;
	}
	const int32_t  st     = __atomic_load_n(&gStage, __ATOMIC_ACQUIRE);
	const int      orient = (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
	const uint32_t iv_us  = __atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE);
	const uint32_t ok     = __atomic_load_n(&gOkEvents, __ATOMIC_RELAXED);
	const uint32_t fail   = __atomic_load_n(&gFailedEvents, __ATOMIC_RELAXED);
	const bool     live   = __atomic_load_n(&gLiveActive, __ATOMIC_ACQUIRE) != 0U;

	int32_t fx = 0, fy = 0, fz = 0;
	if (live) {
		fx = wuji_accel_mg_to_fixed16(__atomic_load_n(&gLiveXMg, __ATOMIC_RELAXED));
		fy = wuji_accel_mg_to_fixed16(__atomic_load_n(&gLiveYMg, __ATOMIC_RELAXED));
		fz = wuji_accel_mg_to_fixed16(__atomic_load_n(&gLiveZMg, __ATOMIC_RELAXED));
	} else {
		(void)wuji_accel_orient_to_fixed16(orient, &fx, &fy, &fz);
	}

	int n = snprintf(buf, cap,
	    "ROT: stage=%d orient=%d(%s) live=%u g=(%d,%d,%d) iv_us=%u ok=%u fail=%u",
	    (int)st, orient, wuji_accel_orient_name(orient), live ? 1U : 0U,
	    (int)fx, (int)fy, (int)fz, (unsigned)iv_us, (unsigned)ok, (unsigned)fail);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
