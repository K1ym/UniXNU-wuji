// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI 21H461-qualified IOHIDDevice bridge for Goodix GT9976N 10-finger touch + physical buttons (r32).
// Overrides ONLY the 11 qualified IOHIDDevice vtable slots ([0,1,7,14,21,86,87,91,171,173,180])
// and dispatches input reports through qualified slot 181 (IOHIDDevice::handleReport).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#if defined(WUJI_HID_USE_PUBLIC_IOHID)
#include <IOKit/hid/IOHIDDevice.h>
#define WUJI_HID_RPT_INPUT kIOHIDReportTypeInput
#else
#include "OriginalHidDeviceABI.h"
#define WUJI_HID_RPT_INPUT 0
#endif
#include "wuji_goodix_proto.h"

class WujiHidInput : public IOHIDDevice {
	OSDeclareDefaultStructors(WujiHidInput)
public:
	bool init(OSDictionary *properties = nullptr) override;
	void free() override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;
	OSString *newTransportString() const override;
	OSString *newProductString() const override;
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;

	IOReturn publishTouchReport(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN]);
	IOReturn publishButtonReport(const uint8_t report[WUJI_HID_BUTTON_RPT_LEN]);
	void getDiagnostics(uint32_t *desc_cnt, uint32_t *open_cnt,
	                    uint32_t *rep_ok, int32_t *rep_err,
	                    char *drv_buf, size_t drv_len);

private:
	IOBufferMemoryDescriptor *touchBuf;
	IOBufferMemoryDescriptor *btnBuf;
	mutable volatile uint32_t descCount;
	volatile uint32_t openCount;
	volatile uint32_t repOkCount;
	volatile int32_t  lastRepErr;
	char openedBy[48];
};

#undef super
#define super IOHIDDevice
OSDefineMetaClassAndStructors(WujiHidInput, IOHIDDevice)

bool
WujiHidInput::init(OSDictionary *properties)
{
	touchBuf = nullptr;
	btnBuf = nullptr;
	descCount = 0;
	openCount = 0;
	repOkCount = 0;
	lastRepErr = 0;
	openedBy[0] = '\0';
	if (!super::init(properties)) {
		return false;
	}
	setProperty("Built-In", kOSBooleanTrue);
	setProperty("DisplayIntegrated", kOSBooleanTrue);
	setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
	setProperty("HIDDefaultBehavior", "");
	setProperty("PrimaryUsagePage", 13ULL, 32);
	setProperty("PrimaryUsage", 4ULL, 32);
	setProperty("VendorID", 0x27C6ULL, 32);   /* Goodix */
	setProperty("ProductID", 0x9976ULL, 32);  /* GT9976N */
	setProperty("LocationID", 0x1A80000ULL, 32);
	setProperty("ReportInterval", 8333ULL, 32);
	return true;
}

void
WujiHidInput::free()
{
	OSSafeReleaseNULL(touchBuf);
	OSSafeReleaseNULL(btnBuf);
	super::free();
}

bool
WujiHidInput::start(IOService *provider)
{
	touchBuf = IOBufferMemoryDescriptor::withCapacity(WUJI_HID_TOUCH_RPT_LEN, kIODirectionOutIn, false);
	btnBuf   = IOBufferMemoryDescriptor::withCapacity(WUJI_HID_BUTTON_RPT_LEN, kIODirectionOutIn, false);
	if (!touchBuf || !btnBuf) {
		OSSafeReleaseNULL(touchBuf);
		OSSafeReleaseNULL(btnBuf);
		return false;
	}
	if (!super::start(provider)) {
		OSSafeReleaseNULL(touchBuf);
		OSSafeReleaseNULL(btnBuf);
		return false;
	}
	return true;
}

void
WujiHidInput::stop(IOService *provider)
{
	super::stop(provider);
}

bool
WujiHidInput::handleOpen(IOService *forClient, IOOptionBits options, void *arg)
{
	bool ok = super::handleOpen(forClient, options, arg);
	if (ok) {
		__atomic_fetch_add(&openCount, 1U, __ATOMIC_RELAXED);
		const char *cname = (forClient && forClient->getMetaClass())
		    ? forClient->getMetaClass()->getClassName() : "?";
		size_t i = 0;
		for (; i + 1 < sizeof(openedBy) && cname[i] != '\0'; i++) {
			openedBy[i] = cname[i];
		}
		openedBy[i] = '\0';
		printf("wuji: hid: opened by %s (open=%u)\n", openedBy,
		    (unsigned)__atomic_load_n(&openCount, __ATOMIC_RELAXED));
	}
	return ok;
}

OSString *
WujiHidInput::newTransportString() const
{
	/* Matches prelinked 21H461 IOHIDEventDriver "Peppy Touch Display" (Transport=FIFO, non-deferred). */
	return OSString::withCString("FIFO");
}

OSString *
WujiHidInput::newProductString() const
{
	return OSString::withCString("Wuji GT9976N Touch & Buttons");
}

IOReturn
WujiHidInput::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	if (!descriptor) {
		return kIOReturnBadArgument;
	}
	__atomic_fetch_add(&descCount, 1U, __ATOMIC_RELAXED);
	size_t len = 0;
	const uint8_t *bytes = wuji_hid_get_report_descriptor(&len);
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(bytes, len, kIODirectionNone);
	if (!buf) {
		return kIOReturnNoMemory;
	}
	*descriptor = buf;
	return kIOReturnSuccess;
}

IOReturn
WujiHidInput::publishTouchReport(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN])
{
	if (!touchBuf) {
		return kIOReturnNotReady;
	}
	void *dst = touchBuf->getBytesNoCopy();
	if (!dst) {
		return kIOReturnNoMemory;
	}
	memcpy(dst, report, WUJI_HID_TOUCH_RPT_LEN);
	touchBuf->setLength(WUJI_HID_TOUCH_RPT_LEN);
	IOReturn rc = handleReport(touchBuf, WUJI_HID_RPT_INPUT, 0);
	if (rc == kIOReturnSuccess) {
		__atomic_fetch_add(&repOkCount, 1U, __ATOMIC_RELAXED);
	} else {
		__atomic_store_n(&lastRepErr, (int32_t)rc, __ATOMIC_RELAXED);
	}
	return rc;
}

IOReturn
WujiHidInput::publishButtonReport(const uint8_t report[WUJI_HID_BUTTON_RPT_LEN])
{
	if (!btnBuf) {
		return kIOReturnNotReady;
	}
	void *dst = btnBuf->getBytesNoCopy();
	if (!dst) {
		return kIOReturnNoMemory;
	}
	memcpy(dst, report, WUJI_HID_BUTTON_RPT_LEN);
	btnBuf->setLength(WUJI_HID_BUTTON_RPT_LEN);
	IOReturn rc = handleReport(btnBuf, WUJI_HID_RPT_INPUT, 0);
	if (rc == kIOReturnSuccess) {
		__atomic_fetch_add(&repOkCount, 1U, __ATOMIC_RELAXED);
	} else {
		__atomic_store_n(&lastRepErr, (int32_t)rc, __ATOMIC_RELAXED);
	}
	return rc;
}

void
WujiHidInput::getDiagnostics(uint32_t *desc_cnt, uint32_t *open_cnt,
                             uint32_t *rep_ok, int32_t *rep_err,
                             char *drv_buf, size_t drv_len)
{
	if (desc_cnt) *desc_cnt = __atomic_load_n(&descCount, __ATOMIC_RELAXED);
	if (open_cnt) *open_cnt = __atomic_load_n(&openCount, __ATOMIC_RELAXED);
	if (rep_ok)   *rep_ok   = __atomic_load_n(&repOkCount, __ATOMIC_RELAXED);
	if (rep_err)  *rep_err  = __atomic_load_n(&lastRepErr, __ATOMIC_RELAXED);
	if (!drv_buf || drv_len == 0) return;

	/* Inspect live IORegistry subtree: WujiHidInput -> child (IOHIDInterface) -> grandchild (IOHIDEventDriver) */
	const char *c1 = "none";
	const char *c2 = "none";
	OSIterator *it1 = getChildIterator(gIOServicePlane);
	if (it1) {
		IOService *ch1 = OSDynamicCast(IOService, it1->getNextObject());
		if (ch1) {
			c1 = ch1->getMetaClass() ? ch1->getMetaClass()->getClassName() : "?";
			OSIterator *it2 = ch1->getChildIterator(gIOServicePlane);
			if (it2) {
				IOService *ch2 = OSDynamicCast(IOService, it2->getNextObject());
				if (ch2) {
					c2 = ch2->getMetaClass() ? ch2->getMetaClass()->getClassName() : "?";
				}
				it2->release();
			}
		}
		it1->release();
	}
	snprintf(drv_buf, drv_len, "%s/%s/%s", c1, c2, openedBy[0] ? openedBy : "-");
}


/* --- r61: Native iPadOS kIOHIDDigitizerEventFromEdgeTip (0x800) hook ---
 * Called via 1-instruction BL patch at IOHIDEventDriver::handleDigitizerCollectionReport (0xfffffff004af9c24)
 * right before IOHIDEventService::dispatchEvent(collectionEvent, 0).
 * Verified 21H461 IOHIDEvent vtable slots:
 *   [23] (+184) getIntegerValue(uint32_t field, uint32_t options)
 *   [24] (+192) setIntegerValue(uint32_t field, int32_t value, uint32_t options)
 *   [25] (+200) getFixedValue(uint32_t field, uint32_t options)
 * Verified IOHIDEvent fields: +0x10 _data (size u32, type u32 == 11 Digitizer), +0x18 _children (OSArray *).
 * Verified IOHIDEventService vtable slot [198] (+1584): dispatchEvent(IOHIDEvent *, IOOptionBits). */
static uint32_t gWujiEdgeTipActiveMask = 0U;
static volatile uint32_t gWujiEdgeTipMarked = 0U;
static volatile uint32_t gWujiEdgeHookCalls = 0U;

extern "C" __attribute__((used, noinline)) void
wuji_hid_dispatch_edge_hook(void *driver, void *collectionEvent, uint32_t options)
{
	__atomic_fetch_add(&gWujiEdgeHookCalls, 1U, __ATOMIC_RELAXED);
	if (collectionEvent) {
		typedef int32_t (*GetIntFn)(void *, uint32_t, uint32_t);
		typedef void    (*SetIntFn)(void *, uint32_t, int32_t, uint32_t);
		typedef int32_t (*GetFixFn)(void *, uint32_t, uint32_t);

		uint32_t *pdata = *(uint32_t **)((uintptr_t)collectionEvent + 0x10U);
		if (pdata && pdata[1] == 11U /* kIOHIDEventTypeDigitizer */) {
			OSObject *rawKids = *(OSObject **)((uintptr_t)collectionEvent + 0x18U);
			OSArray *kids = rawKids ? OSDynamicCast(OSArray, rawKids) : nullptr;
			bool anyEdge = false;
			if (kids) {
				unsigned cnt = kids->getCount();
				for (unsigned i = 0; i < cnt; i++) {
					OSObject *obj = kids->getObject(i);
					if (!obj) continue;
					uint32_t *cdata = *(uint32_t **)((uintptr_t)obj + 0x10U);
					if (!cdata || cdata[1] != 11U) continue;
					void **cvtbl = *(void ***)obj;
					GetIntFn cGetInt = (GetIntFn)cvtbl[23];
					SetIntFn cSetInt = (SetIntFn)cvtbl[24];
					GetFixFn cGetFix = (GetFixFn)cvtbl[25];
					int32_t idx   = cGetInt(obj, 0x000b0005U /* Index */, 0U);
					int32_t mask  = cGetInt(obj, 0x000b0007U /* EventMask */, 0U);
					int32_t touch = cGetInt(obj, 0x000b0009U /* Touch */, 0U);
					int32_t x_fix = cGetFix(obj, 0x000b0000U /* X: 0..0x10000 */, 0U);
					int32_t y_fix = cGetFix(obj, 0x000b0001U /* Y: 0..0x10000 */, 0U);
					if (idx >= 0 && idx < 16) {
						uint32_t bit = 1U << (unsigned)idx;
						/* r63: Touch-Down transition (kIOHIDDigitizerEventTouch=0x2, touch=1):
						 * All 4 edges (Portrait + Landscape): bottom/right >= 0xEE00 (~6.9%), top/left <= 0x0E00 (~5.5%) */
						if ((mask & 0x2) && touch != 0) {
							if (y_fix >= 0xEE00 || y_fix <= 0x0E00 || x_fix <= 0x0E00 || x_fix >= 0xEE00) {
								gWujiEdgeTipActiveMask |= bit;
							} else {
								gWujiEdgeTipActiveMask &= ~bit;
							}
						}
						if (gWujiEdgeTipActiveMask & bit) {
							cSetInt(obj, 0x000b0007U, mask | 0x800 /* FromEdgeTip */, 0U);
							anyEdge = true;
						}
						if (touch == 0) {
							gWujiEdgeTipActiveMask &= ~bit;
						}
					}
				}
			}
			if (anyEdge) {
				void **pvtbl = *(void ***)collectionEvent;
				GetIntFn pGetInt = (GetIntFn)pvtbl[23];
				SetIntFn pSetInt = (SetIntFn)pvtbl[24];
				int32_t pmask = pGetInt(collectionEvent, 0x000b0007U, 0U);
				pSetInt(collectionEvent, 0x000b0007U, pmask | 0x800, 0U);
				__atomic_fetch_add(&gWujiEdgeTipMarked, 1U, __ATOMIC_RELAXED);
			}
		}
	}
	if (driver) {
		typedef void (*DispatchFn)(void *, void *, uint32_t);
		void **dvtbl = *(void ***)driver;
		DispatchFn origDispatch = (DispatchFn)dvtbl[198];
		origDispatch(driver, collectionEvent, options);
	}
}

extern "C" void
wuji_hid_get_edge_stats(uint32_t *calls, uint32_t *marked)
{
	if (calls)  *calls  = __atomic_load_n(&gWujiEdgeHookCalls, __ATOMIC_RELAXED);
	if (marked) *marked = __atomic_load_n(&gWujiEdgeTipMarked, __ATOMIC_RELAXED);
}

extern "C" {

IOService *
wuji_hid_input_allocate(void)
{
	return new WujiHidInput;
}

IOReturn
wuji_hid_input_send_touch(IOService *svc, const uint8_t report[WUJI_HID_TOUCH_RPT_LEN])
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	return hid ? hid->publishTouchReport(report) : kIOReturnNotReady;
}

IOReturn
wuji_hid_input_send_buttons(IOService *svc, const uint8_t report[WUJI_HID_BUTTON_RPT_LEN])
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	return hid ? hid->publishButtonReport(report) : kIOReturnNotReady;
}

void
wuji_hid_input_get_diag(IOService *svc, uint32_t *desc_cnt, uint32_t *open_cnt,
                        uint32_t *rep_ok, int32_t *rep_err,
                        char *drv_buf, size_t drv_len)
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	if (hid) {
		hid->getDiagnostics(desc_cnt, open_cnt, rep_ok, rep_err, drv_buf, drv_len);
	} else {
		if (desc_cnt) *desc_cnt = 0;
		if (open_cnt) *open_cnt = 0;
		if (rep_ok)   *rep_ok   = 0;
		if (rep_err)  *rep_err  = 0;
		if (drv_buf && drv_len) snprintf(drv_buf, drv_len, "no-svc");
	}
}

}
