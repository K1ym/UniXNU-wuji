// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI 21H461-qualified IOHIDDevice bridge for Goodix GT9976N 10-finger touch + physical buttons (r32).
// Overrides ONLY the 11 qualified IOHIDDevice vtable slots ([0,1,7,14,21,86,87,91,171,173,180])
// and dispatches input reports through qualified slot 181 (IOHIDDevice::handleReport).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include "OriginalHidDeviceABI.h"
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
	IOReturn rc = handleReport(touchBuf, 0 /* kIOHIDReportTypeInput */, 0);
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
	IOReturn rc = handleReport(btnBuf, 0 /* kIOHIDReportTypeInput */, 0);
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
