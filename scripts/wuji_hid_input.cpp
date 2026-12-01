// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI 21H461-qualified IOHIDDevice bridge for Goodix GT9976N 10-finger touch + physical buttons.
// Overrides ONLY the 10 qualified IOHIDDevice vtable slots ([0,1,7,14,86,87,111,171,173,180])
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
	OSString *newTransportString() const override;
	OSString *newProductString() const override;
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;

	IOReturn publishTouchReport(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN]);
	IOReturn publishButtonReport(const uint8_t report[WUJI_HID_BUTTON_RPT_LEN]);

private:
	IOBufferMemoryDescriptor *touchBuf;
	IOBufferMemoryDescriptor *btnBuf;
};

#undef super
#define super IOHIDDevice
OSDefineMetaClassAndStructors(WujiHidInput, IOHIDDevice)

bool
WujiHidInput::init(OSDictionary *properties)
{
	touchBuf = nullptr;
	btnBuf = nullptr;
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
	return handleReport(touchBuf, 0 /* kIOHIDReportTypeInput */, 0);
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
	return handleReport(btnBuf, 0 /* kIOHIDReportTypeInput */, 0);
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

}
