// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Native Accelerometer + Gyroscope
// IOHIDEventServices (24A446 arm64e PAC ABI, 219 verified PAC slots, sizeof=0xc8).
//
// Publishes:
//   - WujiAccelService       (0xFF00 / 0x0003, 'WUJA'): dispatches IOHIDEvent::accelerometerEvent()
//     from either live ADSP/SSC ST LSM6DSV samples (Q16.16 G or milli-G) or manual
//     orientation override (rot 0..3 / VolUp+VolDown), with 0xFF15/0x0002 timestamp child.
//   - WujiGyroService        (0xFF00 / 0x0009, 'WUJG'): dispatches IOHIDEvent::gyroEvent()
//     (binary-verified 24A446 binding 0xfffffe000a1e7054) with 0xFF15/0x0002 timestamp child.
//   - WujiOrientationService (0x0020 / 0x008A, 'WUJO'): dispatches IOHIDEvent::orientationEvent()
//     (type=1, field 0x000A0004) with 0xFF15/0x0002 timestamp child on orientation changes.
//
// Zero floating-point instructions anywhere.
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

/* Public IOHIDFamily-2238.120.5 omits private Apple header IOKit/hid/IOHIDEventTypes.h.
 * Declare binary-verified 24A446 IOHIDEvent methods from hid-event-service-24A446.json:
 *   - accelerometerEvent: __ZN10IOHIDEvent18accelerometerEventEyiiijjjj (0xfffffe000a1e6ff4, static)
 *   - gyroEvent:          __ZN10IOHIDEvent9gyroEventEyiiijjjj           (0xfffffe000a1e7054, static)
 *   - orientationEvent:   __ZN10IOHIDEvent16orientationEventEyjj        (0xfffffe000a1e8558, static)
 *   - vendorDefinedEvent: __ZN10IOHIDEvent18vendorDefinedEventEyjjjPhjj (0xfffffe000a1e7f18, static)
 *   - appendChild:        __ZN10IOHIDEvent11appendChildEPS_             (0xfffffe000a1e8900, virtual slot 15 div 0x2c9e)
 *   - setIntegerValue:    __ZN10IOHIDEvent15setIntegerValueEjij         (0xfffffe000a1ec9e8, virtual slot 24 div 0x130e)
 *
 * CRITICAL: appendChild & setIntegerValue are declared NON-VIRTUAL on this minimal stub so
 * Clang emits direct bl calls to the verified 24A446 implementations via hid-es-bindings.o
 * (avoiding any vtable slot mismatch on the stub). All four factories always instantiate
 * exact IOHIDEvent (never a subclass), setting __ZTV10IOHIDEvent + 0x10. */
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
	static IOHIDEvent *gyroEvent(UInt64 timeStamp,
	                             IOFixed x,
	                             IOFixed y,
	                             IOFixed z,
	                             UInt32 type = 0,
	                             UInt32 subType = 0,
	                             UInt32 sequence = 0,
	                             IOOptionBits options = 0);
	static IOHIDEvent *orientationEvent(UInt64 timeStamp,
	                                    UInt32 orientationType,
	                                    IOOptionBits options = 0);
	static IOHIDEvent *vendorDefinedEvent(UInt64 timeStamp,
	                                      UInt32 usagePage,
	                                      UInt32 usage,
	                                      UInt32 version,
	                                      UInt8 *data,
	                                      UInt32 length,
	                                      IOOptionBits options = 0);
	void appendChild(IOHIDEvent *child);
	void setIntegerValue(UInt32 field, SInt32 value, IOOptionBits options = 0);
};
#include <IOKit/hid/IOHIDEventService.h>

#include "wuji_accel_service.h"

static_assert(sizeof(IOHIDEventService) == 0xC8, "24A446 IOHIDEventService instance size must be 0xc8");

extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
extern "C" volatile uint32_t pagani_screen_state;

class WujiAccelService;
class WujiGyroService;
class WujiOrientationService;

namespace {

/* Accelerometer runtime state */
volatile int32_t  gStage            = 0; /* 0=off, 1=starting, 2=published, <0=fail */
volatile int32_t  gOrient           = WUJI_ORIENT_PORTRAIT;
volatile uint32_t gReportIntervalUs = WUJI_ACCEL_DEFAULT_INTERVAL_US;
volatile uint32_t gOkEvents         = 0U;
volatile uint32_t gFailedEvents     = 0U;
volatile uint32_t gSeq              = 0U;
volatile uint32_t gLiveActive       = 0U;
volatile uint32_t gManualOverride   = 0U;
volatile int32_t  gLiveFx           = 0;
volatile int32_t  gLiveFy           = -WUJI_ACCEL_ONE_G_FIXED16;
volatile int32_t  gLiveFz           = 0;
volatile uint32_t gStartOnce        = 0U;

WujiSensorRateCb  gAccelRateCb      = nullptr;
void             *gAccelRateCtx     = nullptr;
WujiAccelService *volatile gService = nullptr;

/* Gyroscope runtime state */
volatile int32_t  gGyroStage        = 0;
volatile uint32_t gGyroIntervalUs   = 0U; /* Paused at idle until CoreMotion requests rate */
volatile uint32_t gGyroOkEvents     = 0U;
volatile uint32_t gGyroFailedEvents = 0U;
volatile uint32_t gGyroSeq          = 0U;
volatile int32_t  gGyroLastX        = 0;
volatile int32_t  gGyroLastY        = 0;
volatile int32_t  gGyroLastZ        = 0;

WujiSensorRateCb  gGyroRateCb       = nullptr;
void             *gGyroRateCtx      = nullptr;
WujiGyroService  *volatile gGyroSvc = nullptr;

/* Orientation runtime state */
volatile int32_t  gOriStage         = 0;
volatile uint32_t gOriOkEvents      = 0U;
volatile uint32_t gOriFailedEvents  = 0U;
WujiOrientationService *volatile gOriSvc = nullptr;

/* Attach a 0xFF15/0x0002 mach_absolute_time vendor-defined child event.
 * appendChild() retains tsEv (OSArray::withObjects / setObject), so release()
 * drops our creation ref with zero leak. */
static void
attachTimestampChild(IOHIDEvent *parent, uint64_t ts)
{
	if (!parent) {
		return;
	}
	uint64_t tsVal = ts;
	IOHIDEvent *tsEv = IOHIDEvent::vendorDefinedEvent(
	    ts,
	    WUJI_HID_TS_USAGE_PAGE,
	    WUJI_HID_TS_USAGE,
	    /*version*/0U,
	    reinterpret_cast<UInt8 *>(&tsVal),
	    static_cast<UInt32>(sizeof(tsVal)),
	    /*options*/0U);
	if (tsEv) {
		parent->appendChild(tsEv);
		tsEv->release();
	}
}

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

		/* Screen-OFF power saving: skip synthetic IOHIDEvent dispatch to backboardd */
		if ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
			if (tickTimer) {
				tickTimer->setTimeoutMS(500);
			}
			return;
		}

		const uint32_t intervalUs = __atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE);
		const int orient = (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
		const bool live  = __atomic_load_n(&gLiveActive, __ATOMIC_ACQUIRE) != 0U;

		if (intervalUs == 0U || (!live && orient == WUJI_ORIENT_DISABLED)) {
			if (tickTimer) {
				tickTimer->setTimeoutMS(1000);
			}
			return;
		}

		int32_t fx = 0, fy = 0, fz = 0;
		bool valid = false;
		if (live) {
			fx = __atomic_load_n(&gLiveFx, __ATOMIC_RELAXED);
			fy = __atomic_load_n(&gLiveFy, __ATOMIC_RELAXED);
			fz = __atomic_load_n(&gLiveFz, __ATOMIC_RELAXED);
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
				attachTimestampChild(ev, ts);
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

		transportStr = OSString::withCString("SPI");
		productStr   = OSString::withCString("Wuji LSM6DSV Accelerometer");
		buildUsagePairs();

		myWorkLoop = IOWorkLoop::workLoop();
		tickTimer  = IOTimerEventSource::timerEventSource(this, &WujiAccelService::tickFired);
		if (!transportStr || !productStr || !usagePairs || !myWorkLoop || !tickTimer ||
		    myWorkLoop->addEventSource(tickTimer) != kIOReturnSuccess) {
			return false;
		}

		setProperty("PrimaryUsagePage", (unsigned long long)WUJI_ACCEL_USAGE_PAGE, 32U);
		setProperty("PrimaryUsage", (unsigned long long)WUJI_ACCEL_USAGE, 32U);
		setProperty("DeviceUsagePairs", usagePairs);
		setProperty("Built-In", kOSBooleanTrue);
		setProperty("HIDDefaultBehavior", kOSBooleanTrue);
		setProperty("SupportsAccelEvents", kOSBooleanTrue);
		setProperty("ReportInterval", (unsigned long long)__atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE), 32U);
		setProperty("BatchInterval", 0ULL, 32U);
		setProperty("SensorPropertySupported", 3ULL, 32U);
		setProperty("Transport", transportStr);
		setProperty("Product", productStr);
		setProperty("LocationID", (unsigned long long)WUJI_ACCEL_LOCATION_ID, 32U);

		tickTimer->setTimeoutMS(100);
		return true;
	}

	void handleStop(IOService *provider) override {
		if (tickTimer) {
			tickTimer->cancelTimeout();
		}
		super::handleStop(provider);
	}

	OSString *getTransport() override { return transportStr; }
	UInt32    getLocationID() override { return (UInt32)WUJI_ACCEL_LOCATION_ID; }
	OSString *getProduct() override { return productStr; }
	OSArray  *getReportElements() override { return nullptr; }
	UInt32    getPrimaryUsagePage() override { return (UInt32)WUJI_ACCEL_USAGE_PAGE; }
	UInt32    getPrimaryUsage() override { return (UInt32)WUJI_ACCEL_USAGE; }

public:
	IOWorkLoop *getWorkLoop() const override { return myWorkLoop; }

	IOReturn setProperties(OSObject *properties) override {
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (dict) {
			OSNumber *ri = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"));
			if (ri) {
				const bool screenOn = ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1U) == 0U);
				uint32_t clamped = wuji_accel_clamp_active_interval_us(ri->unsigned32BitValue(), screenOn);
				__atomic_store_n(&gReportIntervalUs, clamped, __ATOMIC_RELEASE);
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				setProperty("ReportInterval", (unsigned long long)clamped, 32U);
				if (tickTimer) {
					if (clamped == 0U) tickTimer->setTimeoutMS(1000);
					else tickTimer->setTimeoutUS(clamped);
				}
				WujiSensorRateCb cb = __atomic_load_n(&gAccelRateCb, __ATOMIC_ACQUIRE);
				if (cb) {
					cb(__atomic_load_n(&gAccelRateCtx, __ATOMIC_RELAXED), clamped);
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

class WujiGyroService : public IOHIDEventService {
	OSDeclareDefaultStructors(WujiGyroService)
	using super = IOHIDEventService;

	IOWorkLoop *myWorkLoop   = nullptr;
	OSString   *transportStr = nullptr;
	OSString   *productStr   = nullptr;
	OSArray    *usagePairs   = nullptr;

	void buildUsagePairs() {
		OSArray *arr = OSArray::withCapacity(1);
		OSDictionary *pair = OSDictionary::withCapacity(2);
		OSNumber *page = OSNumber::withNumber((unsigned long long)WUJI_GYRO_USAGE_PAGE, 32U);
		OSNumber *usage = OSNumber::withNumber((unsigned long long)WUJI_GYRO_USAGE, 32U);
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

protected:
	void free() override {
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
		transportStr = OSString::withCString("SPI");
		productStr   = OSString::withCString("Wuji LSM6DSV Gyroscope");
		buildUsagePairs();
		myWorkLoop = IOWorkLoop::workLoop();
		if (!transportStr || !productStr || !usagePairs || !myWorkLoop) {
			return false;
		}

		setProperty("PrimaryUsagePage", (unsigned long long)WUJI_GYRO_USAGE_PAGE, 32U);
		setProperty("PrimaryUsage", (unsigned long long)WUJI_GYRO_USAGE, 32U);
		setProperty("DeviceUsagePairs", usagePairs);
		setProperty("Built-In", kOSBooleanTrue);
		setProperty("HIDDefaultBehavior", kOSBooleanTrue);
		setProperty("SupportsGyroEvents", kOSBooleanTrue);
		setProperty("ReportInterval", 0ULL, 32U);
		setProperty("BatchInterval", 0ULL, 32U);
		setProperty("SensorPropertySupported", 3ULL, 32U);
		setProperty("Transport", transportStr);
		setProperty("Product", productStr);
		setProperty("LocationID", (unsigned long long)WUJI_GYRO_LOCATION_ID, 32U);
		return true;
	}

	OSString *getTransport() override { return transportStr; }
	UInt32    getLocationID() override { return (UInt32)WUJI_GYRO_LOCATION_ID; }
	OSString *getProduct() override { return productStr; }
	OSArray  *getReportElements() override { return nullptr; }
	UInt32    getPrimaryUsagePage() override { return (UInt32)WUJI_GYRO_USAGE_PAGE; }
	UInt32    getPrimaryUsage() override { return (UInt32)WUJI_GYRO_USAGE; }

public:
	IOWorkLoop *getWorkLoop() const override { return myWorkLoop; }

	IOReturn setProperties(OSObject *properties) override {
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (dict) {
			OSNumber *ri = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"));
			if (ri) {
				uint32_t clamped = wuji_accel_clamp_interval_us(ri->unsigned32BitValue());
				__atomic_store_n(&gGyroIntervalUs, clamped, __ATOMIC_RELEASE);
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				setProperty("ReportInterval", (unsigned long long)clamped, 32U);
				WujiSensorRateCb cb = __atomic_load_n(&gGyroRateCb, __ATOMIC_ACQUIRE);
				if (cb) {
					cb(__atomic_load_n(&gGyroRateCtx, __ATOMIC_RELAXED), clamped);
				}
			}
		}
		return super::setProperties(properties);
	}

	void emitGyro(int32_t gx, int32_t gy, int32_t gz, uint64_t ts) {
		if (__atomic_load_n(&gGyroStage, __ATOMIC_ACQUIRE) < 2) return;
		if (ts == 0ULL) ts = mach_absolute_time();
		const uint32_t seq = __atomic_fetch_add(&gGyroSeq, 1U, __ATOMIC_RELAXED) + 1U;
		IOHIDEvent *ev = IOHIDEvent::gyroEvent(
			ts, (IOFixed)gx, (IOFixed)gy, (IOFixed)gz,
			/*type*/0U, /*subType*/0U, seq, /*options*/0U);
		if (ev) {
			attachTimestampChild(ev, ts);
			dispatchEvent(ev, 0U);
			ev->release();
			__atomic_fetch_add(&gGyroOkEvents, 1U, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&gGyroFailedEvents, 1U, __ATOMIC_RELAXED);
		}
	}
};

OSDefineMetaClassAndStructors(WujiGyroService, IOHIDEventService)

class WujiOrientationService : public IOHIDEventService {
	OSDeclareDefaultStructors(WujiOrientationService)
	using super = IOHIDEventService;

	IOWorkLoop *myWorkLoop   = nullptr;
	OSString   *transportStr = nullptr;
	OSString   *productStr   = nullptr;
	OSArray    *usagePairs   = nullptr;

	void buildUsagePairs() {
		OSArray *arr = OSArray::withCapacity(1);
		OSDictionary *pair = OSDictionary::withCapacity(2);
		OSNumber *page = OSNumber::withNumber((unsigned long long)WUJI_ORI_USAGE_PAGE, 32U);
		OSNumber *usage = OSNumber::withNumber((unsigned long long)WUJI_ORI_USAGE, 32U);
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

protected:
	void free() override {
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
		transportStr = OSString::withCString("SPI");
		productStr   = OSString::withCString("Wuji LSM6DSV Device Orientation");
		buildUsagePairs();
		myWorkLoop = IOWorkLoop::workLoop();
		if (!transportStr || !productStr || !usagePairs || !myWorkLoop) {
			return false;
		}

		setProperty("PrimaryUsagePage", (unsigned long long)WUJI_ORI_USAGE_PAGE, 32U);
		setProperty("PrimaryUsage", (unsigned long long)WUJI_ORI_USAGE, 32U);
		setProperty("DeviceUsagePairs", usagePairs);
		setProperty("Built-In", kOSBooleanTrue);
		setProperty("HIDDefaultBehavior", kOSBooleanTrue);
		setProperty("Transport", transportStr);
		setProperty("Product", productStr);
		setProperty("LocationID", (unsigned long long)WUJI_ORI_LOCATION_ID, 32U);
		return true;
	}

	OSString *getTransport() override { return transportStr; }
	UInt32    getLocationID() override { return (UInt32)WUJI_ORI_LOCATION_ID; }
	OSString *getProduct() override { return productStr; }
	OSArray  *getReportElements() override { return nullptr; }
	UInt32    getPrimaryUsagePage() override { return (UInt32)WUJI_ORI_USAGE_PAGE; }
	UInt32    getPrimaryUsage() override { return (UInt32)WUJI_ORI_USAGE; }

public:
	IOWorkLoop *getWorkLoop() const override { return myWorkLoop; }

	void emitOrientation(int orient) {
		if (__atomic_load_n(&gOriStage, __ATOMIC_ACQUIRE) < 2) {
			return;
		}
		const uint64_t ts = mach_absolute_time();
		const uint32_t usage = wuji_accel_orient_to_cm_usage(orient);
		IOHIDEvent *ev = IOHIDEvent::orientationEvent(ts, WUJI_HID_ORIENT_TYPE_CM_USAGE, 0U);
		if (ev) {
			ev->setIntegerValue(WUJI_HID_ORIENT_FIELD_USAGE, (SInt32)usage, 0U);
			attachTimestampChild(ev, ts);
			dispatchEvent(ev, 0U);
			ev->release();
			__atomic_fetch_add(&gOriOkEvents, 1U, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&gOriFailedEvents, 1U, __ATOMIC_RELAXED);
		}
	}
};

OSDefineMetaClassAndStructors(WujiOrientationService, IOHIDEventService)

extern "C" void
wuji_accel_start(void)
{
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
			if (provider) svc->detach(provider);
			svc->release();
		}
		__atomic_store_n(&gStage, -1, __ATOMIC_RELEASE);
		wuji_boot_log("wuji: accel: failed to start WujiAccelService\r\n");
		return;
	}

	__atomic_store_n(&gService, svc, __ATOMIC_RELEASE);
	__atomic_store_n(&gStage, 2, __ATOMIC_RELEASE);
	svc->release();

	/* Publish companion WujiGyroService (0xFF00/0x0009, idle until CoreMotion requests rate) */
	__atomic_store_n(&gGyroStage, 1, __ATOMIC_RELEASE);
	WujiGyroService *gsvc = OSTypeAlloc(WujiGyroService);
	if (gsvc && gsvc->init() && gsvc->attach(provider) && gsvc->start(provider)) {
		__atomic_store_n(&gGyroSvc, gsvc, __ATOMIC_RELEASE);
		__atomic_store_n(&gGyroStage, 2, __ATOMIC_RELEASE);
		gsvc->release();
	} else {
		if (gsvc) {
			if (provider) gsvc->detach(provider);
			gsvc->release();
		}
		__atomic_store_n(&gGyroStage, -1, __ATOMIC_RELEASE);
	}

	/* Publish companion WujiOrientationService (0x0020/0x008A) and emit initial orientation */
	const int cur = (int)__atomic_load_n(&gOrient, __ATOMIC_ACQUIRE);
	__atomic_store_n(&gOriStage, 1, __ATOMIC_RELEASE);
	WujiOrientationService *osvc = OSTypeAlloc(WujiOrientationService);
	if (osvc && osvc->init() && osvc->attach(provider) && osvc->start(provider)) {
		__atomic_store_n(&gOriSvc, osvc, __ATOMIC_RELEASE);
		__atomic_store_n(&gOriStage, 2, __ATOMIC_RELEASE);
		osvc->emitOrientation(cur);
		osvc->release();
	} else {
		if (osvc) {
			if (provider) osvc->detach(provider);
			osvc->release();
		}
		__atomic_store_n(&gOriStage, -1, __ATOMIC_RELEASE);
	}

	wuji_boot_log("wuji: accel: registered WujiAccelService + WujiGyroService + WujiOrientationService (orient=%d:%s, gyro=%d, ori=%d)\r\n",
	              cur, wuji_accel_orient_name(cur),
	              (int)__atomic_load_n(&gGyroStage, __ATOMIC_ACQUIRE),
	              (int)__atomic_load_n(&gOriStage, __ATOMIC_ACQUIRE));
}

extern "C" int
wuji_accel_set_orientation(int orient)
{
	if (!wuji_accel_orient_valid(orient)) {
		return -22; /* -EINVAL */
	}
	__atomic_store_n(&gManualOverride, 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&gLiveActive, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gOrient, (int32_t)orient, __ATOMIC_RELEASE);
	if (orient != WUJI_ORIENT_DISABLED &&
	    __atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE) == 0U) {
		__atomic_store_n(&gReportIntervalUs, WUJI_ACCEL_DEFAULT_INTERVAL_US, __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		WujiSensorRateCb cb = __atomic_load_n(&gAccelRateCb, __ATOMIC_ACQUIRE);
		if (cb) {
			cb(__atomic_load_n(&gAccelRateCtx, __ATOMIC_RELAXED), WUJI_ACCEL_DEFAULT_INTERVAL_US);
		}
	}
	WujiAccelService *svc = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
	if (svc) {
		svc->kickNow();
	}
	if (orient != WUJI_ORIENT_DISABLED) {
		WujiOrientationService *osvc = __atomic_load_n(&gOriSvc, __ATOMIC_ACQUIRE);
		if (osvc) {
			osvc->emitOrientation(orient);
		}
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
wuji_accel_push_live_fixed16(int32_t fx, int32_t fy, int32_t fz, uint64_t ts)
{
	(void)ts;
	__atomic_store_n(&gLiveFx, fx, __ATOMIC_RELAXED);
	__atomic_store_n(&gLiveFy, fy, __ATOMIC_RELAXED);
	__atomic_store_n(&gLiveFz, fz, __ATOMIC_RELAXED);
	if (__atomic_load_n(&gManualOverride, __ATOMIC_ACQUIRE) == 0U) {
		__atomic_store_n(&gLiveActive, 1U, __ATOMIC_RELEASE);
	}
}

extern "C" void
wuji_accel_set_live_sample_mg(int32_t x_mg, int32_t y_mg, int32_t z_mg)
{
	wuji_accel_push_live_fixed16(wuji_accel_mg_to_fixed16(x_mg),
	                             wuji_accel_mg_to_fixed16(y_mg),
	                             wuji_accel_mg_to_fixed16(z_mg), 0ULL);
}

extern "C" void
wuji_accel_feed_live_mg(int32_t gx, int32_t gy, int32_t gz)
{
	wuji_accel_set_live_sample_mg(gx, gy, gz);
}

extern "C" void
wuji_accel_set_live_orient(int orient)
{
	if (orient < WUJI_ORIENT_PORTRAIT || orient > WUJI_ORIENT_LANDSCAPE_RIGHT) {
		return;
	}
	if (__atomic_load_n(&gManualOverride, __ATOMIC_ACQUIRE) == 0U) {
		__atomic_store_n(&gOrient, (int32_t)orient, __ATOMIC_RELEASE);
		WujiOrientationService *osvc = __atomic_load_n(&gOriSvc, __ATOMIC_ACQUIRE);
		if (osvc) {
			osvc->emitOrientation(orient);
		}
	}
}

extern "C" void
wuji_accel_set_live_mode(bool on)
{
	if (on) {
		__atomic_store_n(&gManualOverride, 0U, __ATOMIC_RELEASE);
		__atomic_store_n(&gLiveActive, 1U, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&gManualOverride, 1U, __ATOMIC_RELEASE);
		__atomic_store_n(&gLiveActive, 0U, __ATOMIC_RELEASE);
	}
	WujiAccelService *svc = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
	if (svc) {
		svc->kickNow();
	}
}

extern "C" bool
wuji_accel_is_live_mode(void)
{
	return __atomic_load_n(&gLiveActive, __ATOMIC_ACQUIRE) != 0U &&
	       __atomic_load_n(&gManualOverride, __ATOMIC_ACQUIRE) == 0U;
}

extern "C" void
wuji_accel_set_rate_cb(WujiSensorRateCb cb, void *ctx)
{
	__atomic_store_n(&gAccelRateCtx, ctx, __ATOMIC_RELAXED);
	__atomic_store_n(&gAccelRateCb, cb, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (cb != nullptr) {
		const uint32_t curInterval = __atomic_load_n(&gReportIntervalUs, __ATOMIC_ACQUIRE);
		if (curInterval > 0U) {
			cb(ctx, curInterval);
		}
	}
}

extern "C" void
wuji_gyro_push_live_fixed16(int32_t gx, int32_t gy, int32_t gz, uint64_t ts)
{
	__atomic_store_n(&gGyroLastX, gx, __ATOMIC_RELAXED);
	__atomic_store_n(&gGyroLastY, gy, __ATOMIC_RELAXED);
	__atomic_store_n(&gGyroLastZ, gz, __ATOMIC_RELAXED);
	if (__atomic_load_n(&gGyroIntervalUs, __ATOMIC_ACQUIRE) == 0U) {
		return;
	}
	WujiGyroService *gsvc = __atomic_load_n(&gGyroSvc, __ATOMIC_ACQUIRE);
	if (gsvc) {
		gsvc->emitGyro(gx, gy, gz, ts);
	}
}

extern "C" void
wuji_gyro_set_rate_cb(WujiSensorRateCb cb, void *ctx)
{
	__atomic_store_n(&gGyroRateCtx, ctx, __ATOMIC_RELAXED);
	__atomic_store_n(&gGyroRateCb, cb, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (cb != nullptr) {
		const uint32_t curInterval = __atomic_load_n(&gGyroIntervalUs, __ATOMIC_ACQUIRE);
		if (curInterval > 0U) {
			cb(ctx, curInterval);
		}
	}
}

extern "C" size_t
wuji_gyro_format_status(char *buf, size_t cap)
{
	if (!buf || cap == 0U) return 0U;
	int n = snprintf(buf, cap,
	    "GYRO: stage=%d iv_us=%u w=(%d,%d,%d) ok=%u fail=%u",
	    (int)__atomic_load_n(&gGyroStage, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gGyroIntervalUs, __ATOMIC_ACQUIRE),
	    (int)__atomic_load_n(&gGyroLastX, __ATOMIC_RELAXED),
	    (int)__atomic_load_n(&gGyroLastY, __ATOMIC_RELAXED),
	    (int)__atomic_load_n(&gGyroLastZ, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gGyroOkEvents, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gGyroFailedEvents, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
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
	const uint32_t ok      = __atomic_load_n(&gOkEvents, __ATOMIC_RELAXED);
	const uint32_t fail    = __atomic_load_n(&gFailedEvents, __ATOMIC_RELAXED);
	const uint32_t ori_ok  = __atomic_load_n(&gOriOkEvents, __ATOMIC_RELAXED);
	const bool     live    = __atomic_load_n(&gLiveActive, __ATOMIC_ACQUIRE) != 0U;
	const bool     man     = __atomic_load_n(&gManualOverride, __ATOMIC_ACQUIRE) != 0U;

	int32_t fx = 0, fy = 0, fz = 0;
	if (live) {
		fx = __atomic_load_n(&gLiveFx, __ATOMIC_RELAXED);
		fy = __atomic_load_n(&gLiveFy, __ATOMIC_RELAXED);
		fz = __atomic_load_n(&gLiveFz, __ATOMIC_RELAXED);
	} else {
		(void)wuji_accel_orient_to_fixed16(orient, &fx, &fy, &fz);
	}

	int n = snprintf(buf, cap,
	    "ROT: stage=%d orient=%d(%s) live=%u man=%u g=(%d,%d,%d) iv_us=%u ok=%u fail=%u ori_svc=%u",
	    (int)st, orient, wuji_accel_orient_name(orient), live ? 1U : 0U, man ? 1U : 0U,
	    (int)fx, (int)fy, (int)fz, (unsigned)iv_us, (unsigned)ok, (unsigned)fail, (unsigned)ori_ok);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
