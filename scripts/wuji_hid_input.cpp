// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI 24A446 arm64e / 21H461 IOHIDDevice bridge for Goodix GT9976N 10-finger touch + separate hardware buttons.
// Keeps ONE IOHIDDevice subclass (exact 207-slot 24A446 PAC vtable match) instantiated twice:
//   1) Touch-only IOHIDDevice (Report ID 1 Digitizer, Transport=FIFO, 24A446 PAC FromEdgeTip 0x800 wrapper)
//   2) Buttons-only IOHIDDevice (Report ID 3 Boot Keyboard + Report ID 2 Consumer buttons, Transport=Virtual)
// Splitting the collections completely eliminates IOHIDEventDriver 10x "null event" spam on button presses.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#if defined(WUJI_HID_USE_PUBLIC_IOHID)
#include <IOKit/hid/IOHIDDevice.h>
#define WUJI_HID_RPT_INPUT kIOHIDReportTypeInput
#else
#include "OriginalHidDeviceABI.h"
#define WUJI_HID_RPT_INPUT 0
#endif
#include "wuji_goodix_proto.h"

extern "C" uint64_t mach_absolute_time(void);

/* --- Native iPadOS 27 (24A446 arm64e PAC) kIOHIDDigitizerEventFromEdgeTip (0x800) Wrapper ---
 * Verified against 24A446 kernelcache IOHIDEventDriver (220 vtable slots, IOHIDFamily-2238.120.5).
 * Every single slot is PAC-verified against kSlotDiversity[] before switching the touch driver's
 * vptr; any mismatch cleanly aborts without modifying the driver so touch remains 100% safe. */
extern "C" int wuji_accel_get_orientation(void);

namespace wuji_edge {
enum {
	kSlots      = 256,
	kDispatch   = 198,
	kGetType    = 18,
	kGetInteger = 23,
	kSetInteger = 24,
	kGetFixed   = 25,
	kContacts   = 64
};
enum : uint32_t {
	kDigitizer   = 11,
	kX           = 0x000B0000U,
	kY           = 0x000B0001U,
	kIndex       = 0x000B0005U,
	kMask        = 0x000B0007U,
	kTouch       = 0x000B0009U,
	kMaskTouch   = 0x00000002U,
	kFromEdgeTip = 0x00000800U
};
/* Y700 Wuji 1600x2560 (~343 PPI, scale=2 -> 800x1280 pt):
 * - Left/Right: 24 px (12 pt) for edge back/app-switch swipes
 * - Top:        14 px (7 pt) strictly inside status bar for Control/Notification Center pull-down
 * - Bottom:     10 px (5 pt, y >= 2550) strictly below iPadOS Dock icons (y ~ 2380..2540)
 *               so Dock taps NEVER get swallowed by kIOHIDDigitizerEventFromEdgeTip! */
static constexpr int32_t kEdgeX       = (24 * 65536) / (int32_t)WUJI_DISP_WIDTH;
static constexpr int32_t kEdgeYTop    = (14 * 65536) / (int32_t)WUJI_DISP_HEIGHT;
static volatile int32_t  gEdgeYBottomPx = 10; /* tunable live via COM4 edge <0..100>; 0 disables bottom edge */

static bool gFromEdge[kContacts];
static volatile uint32_t gHookCalls = 0U;
static volatile uint32_t gEdgeMarked = 0U;
static volatile uint32_t gLastEdgePx = 0U; /* packed (x << 16) | y */
static volatile uint32_t gInstallState = 0U;   /* 0=not run, 1=wrong class, 2=slot mismatch, 3=installed */
static volatile uint32_t gInstallCopied = 0U;
static volatile uint32_t gInstallBadSlot = kSlots;

#if __has_feature(ptrauth_calls)
static void (*gOrigDispatch)(IOService *, OSObject *, IOOptionBits) = nullptr;
enum : uint16_t {
	kDivDispatch       = 0x1134,
	kDivGetType        = 0x8758,
	kDivGetInteger     = 0x02c5,
	kDivSetInteger     = 0x130e,
	kDivGetFixed       = 0xf637,
	kVptrDiscriminator = 0xcda1
};

static const uint16_t kSlotDiversity[] = {
	0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
	0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
	0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
	0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
	0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
	0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
	0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
	0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
	0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
	0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
	0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
	0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
	0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
	0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
	0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
	0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
	0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
	0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
	0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots = sizeof(kSlotDiversity) / sizeof(kSlotDiversity[0]);
static_assert(kDriverSlots > kDispatch && kDriverSlots <= kSlots, "dispatch slot within 220-slot table");
alignas(16) static void *gWrappedVtable[kDriverSlots];

static void **
vtableOf(void *object)
{
	return reinterpret_cast<void **>(ptrauth_auth_data(
	    *reinterpret_cast<void **>(object),
	    ptrauth_key_process_independent_data,
	    ptrauth_blend_discriminator(object, kVptrDiscriminator)));
}

template <typename R, typename... A>
static R
callSlot(void *object, unsigned slot, uint16_t diversity, A... args)
{
	void **entry = vtableOf(object) + slot;
	void *fn = ptrauth_auth_and_resign(
	    *entry,
	    ptrauth_key_function_pointer,
	    ptrauth_blend_discriminator(entry, diversity),
	    ptrauth_key_function_pointer,
	    0);
	return reinterpret_cast<R (*)(void *, A...)>(fn)(object, args...);
}
#else
static uintptr_t gOrigDispatch = 0;
enum : uint16_t { kDivDispatch = 0, kDivGetType = 0, kDivGetInteger = 0, kDivSetInteger = 0, kDivGetFixed = 0 };
alignas(16) static uintptr_t gWrappedVtable[kSlots];

template <typename R, typename... A>
static R
callSlot(void *object, unsigned slot, uint16_t, A... args)
{
	return reinterpret_cast<R (*)(void *, A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object, args...);
}
#endif

static bool
markFinger(void *child)
{
	if (callSlot<uint32_t, IOOptionBits>(child, kGetType, kDivGetType, 0) != kDigitizer) {
		return false;
	}
	const uint32_t index = (uint32_t)callSlot<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kDivGetInteger, kIndex, 0);
	if (index >= kContacts) {
		return false;
	}
	const uint32_t mask = (uint32_t)callSlot<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kDivGetInteger, kMask, 0);
	const bool touch = callSlot<int32_t, uint32_t, IOOptionBits>(child, kGetInteger, kDivGetInteger, kTouch, 0) != 0;
	if ((mask & kMaskTouch) && touch) {
		const int32_t x = callSlot<int32_t, uint32_t, IOOptionBits>(child, kGetFixed, kDivGetFixed, kX, 0);
		const int32_t y = callSlot<int32_t, uint32_t, IOOptionBits>(child, kGetFixed, kDivGetFixed, kY, 0);
		const int32_t bpx = __atomic_load_n(&gEdgeYBottomPx, __ATOMIC_RELAXED);
		const int ori = wuji_accel_get_orientation();
		const int32_t dockX = (bpx > 0) ? ((bpx * 65536) / (int32_t)WUJI_DISP_WIDTH) : -1;
		const int32_t dockY = (bpx > 0) ? ((bpx * 65536) / (int32_t)WUJI_DISP_HEIGHT) : -1;
		const bool left_e  = (ori == 3) ? (dockX >= 0 && x <= dockX)         : (x <= kEdgeX);
		const bool right_e = (ori == 1) ? (dockX >= 0 && x >= 65536 - dockX) : (x >= 65536 - kEdgeX);
		const bool top_e   = (ori == 2) ? (dockY >= 0 && y <= dockY)         : (y <= kEdgeYTop);
		const bool bot_e   = (ori == 0 || ori < 0) ? (dockY >= 0 && y >= 65536 - dockY) : (y >= 65536 - kEdgeYTop);
		const bool is_edge = (left_e || right_e || top_e || bot_e);
		gFromEdge[index] = is_edge;
		if (is_edge) {
			uint32_t px = (uint32_t)(((int64_t)(x < 0 ? 0 : x) * (int64_t)WUJI_DISP_WIDTH) >> 16);
			uint32_t py = (uint32_t)(((int64_t)(y < 0 ? 0 : y) * (int64_t)WUJI_DISP_HEIGHT) >> 16);
			__atomic_store_n(&gLastEdgePx, ((px & 0xFFFFU) << 16) | (py & 0xFFFFU), __ATOMIC_RELAXED);
		}
	}
	const bool edged = gFromEdge[index];
	if (edged) {
		callSlot<void, uint32_t, int32_t, IOOptionBits>(child, kSetInteger, kDivSetInteger, kMask, (int32_t)(mask | kFromEdgeTip), 0);
	}
	if (!touch) {
		gFromEdge[index] = false;
	}
	return edged;
}

static void
dispatchWrapped(IOService *self, OSObject *event, IOOptionBits options)
{
	__atomic_fetch_add(&gHookCalls, 1U, __ATOMIC_RELAXED);
	if (event && callSlot<uint32_t, IOOptionBits>(event, kGetType, kDivGetType, 0) == kDigitizer) {
		OSArray *children = *reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event) + 24);
		if (children && OSDynamicCast(OSArray, children) && children->getCount()) {
			bool any = false;
			const unsigned cnt = children->getCount();
			for (unsigned i = 0; i < cnt; ++i) {
				OSObject *child = children->getObject(i);
				if (child && child->metaCast("IOHIDEvent")) {
					any |= markFinger(child);
				}
			}
			if (any) {
				const uint32_t mask = (uint32_t)callSlot<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kDivGetInteger, kMask, 0);
				callSlot<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kMask, (int32_t)(mask | kFromEdgeTip), 0);
				__atomic_fetch_add(&gEdgeMarked, 1U, __ATOMIC_RELAXED);
			}
		} else if (!children) {
			if (markFinger(event)) {
				__atomic_fetch_add(&gEdgeMarked, 1U, __ATOMIC_RELAXED);
			}
		}
	}
#if __has_feature(ptrauth_calls)
	gOrigDispatch(self, event, options);
#else
	reinterpret_cast<void (*)(IOService *, OSObject *, IOOptionBits)>(gOrigDispatch)(self, event, options);
#endif
}

static void
install(IORegistryEntry *driver)
{
	if (gOrigDispatch || !driver) {
		return;
	}
#if __has_feature(ptrauth_calls)
	if (kSlotDiversity[kDispatch] != kDivDispatch) {
		return;
	}
	const OSMetaClass *meta = driver->getMetaClass();
	const char *name = meta ? meta->getClassName() : nullptr;
	if (!name || (strcmp(name, "IOHIDEventDriver") && strcmp(name, "AppleUserHIDEventService"))) {
		__atomic_store_n(&gInstallState, 1U, __ATOMIC_RELEASE);
		return;
	}
	void **table = vtableOf(driver);
	unsigned copied = 0U;
	__atomic_store_n(&gInstallBadSlot, (uint32_t)kSlots, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < kDriverSlots; ++i) {
		void *entry = table[i];
		void *fn = entry ? ptrauth_strip(entry, ptrauth_key_function_pointer) : nullptr;
		if (!entry || ptrauth_sign_unauthenticated(
		        fn, ptrauth_key_function_pointer,
		        ptrauth_blend_discriminator(&table[i], kSlotDiversity[i])) != entry) {
			__atomic_store_n(&gInstallBadSlot, i, __ATOMIC_RELAXED);
			copied = 0U;
			break;
		}
		if (i == kDispatch) {
			gOrigDispatch = reinterpret_cast<void (*)(IOService *, OSObject *, IOOptionBits)>(
			    ptrauth_sign_unauthenticated(fn, ptrauth_key_function_pointer, 0));
			fn = ptrauth_strip(reinterpret_cast<void *>(&dispatchWrapped), ptrauth_key_function_pointer);
		}
		gWrappedVtable[i] = ptrauth_sign_unauthenticated(
		    fn, ptrauth_key_function_pointer,
		    ptrauth_blend_discriminator(&gWrappedVtable[i], kSlotDiversity[i]));
		copied = i + 1U;
	}
	__atomic_store_n(&gInstallCopied, copied, __ATOMIC_RELAXED);
	if (copied != kDriverSlots || !gOrigDispatch) {
		gOrigDispatch = nullptr;
		__atomic_store_n(&gInstallState, 2U, __ATOMIC_RELEASE);
		return;
	}
	__asm__ volatile("dmb ish" ::: "memory");
	*reinterpret_cast<void **>(driver) = ptrauth_sign_unauthenticated(
	    static_cast<void *>(gWrappedVtable),
	    ptrauth_key_process_independent_data,
	    ptrauth_blend_discriminator(driver, kVptrDiscriminator));
	__atomic_store_n(&gInstallState, 3U, __ATOMIC_RELEASE);
	IOLog("wuji: hid: installed 24A446 PAC FromEdgeTip wrapper on %s (%u slots)\n", name, copied);
#else
	uintptr_t *table = *reinterpret_cast<uintptr_t **>(driver);
	memcpy(gWrappedVtable, table, kSlots * sizeof(uintptr_t));
	gOrigDispatch = gWrappedVtable[kDispatch];
	gWrappedVtable[kDispatch] = (uintptr_t)&dispatchWrapped;
	__asm__ volatile("dmb ish" ::: "memory");
	*reinterpret_cast<uintptr_t **>(driver) = gWrappedVtable;
	__atomic_store_n(&gInstallCopied, (uint32_t)kSlots, __ATOMIC_RELAXED);
	__atomic_store_n(&gInstallState, 3U, __ATOMIC_RELEASE);
#endif
}

static IORegistryEntry *
findEventDriver(IORegistryEntry *parent, unsigned depth)
{
	if (!parent || !depth) {
		return nullptr;
	}
	OSIterator *it = parent->getChildIterator(gIOServicePlane);
	if (!it) {
		return nullptr;
	}
	IORegistryEntry *found = nullptr;
	while (OSObject *child = it->getNextObject()) {
		IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
		if (!entry) {
			continue;
		}
		found = entry->metaCast("IOHIDEventDriver") ? entry : findEventDriver(entry, depth - 1U);
		if (found) {
			break;
		}
	}
	it->release();
	return found;
}
} /* namespace wuji_edge */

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

	/* Non-virtual helpers (preserves exact 207-slot 24A446 IOHIDDevice PAC vtable layout!) */
	void setButtonsOnly() { buttonsOnly = true; }
	void tryInstallEdge() { ensureEdgeInstalled(); }
	IOReturn publishTouchReport(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN]);
	IOReturn publishTouchReportWithTime(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN], uint64_t timeStamp);
	IOReturn publishButtonReport(const uint8_t report[WUJI_HID_BUTTON_RPT_LEN]);
	void getDiagnostics(uint32_t *desc_cnt, uint32_t *open_cnt,
	                    uint32_t *rep_ok, int32_t *rep_err,
	                    char *drv_buf, size_t drv_len);

private:
	void ensureEdgeInstalled();

	static constexpr unsigned kTouchBufRing = 8U;
	IOBufferMemoryDescriptor *touchBufs[kTouchBufRing];
	uint32_t touchBufIdx;
	IOBufferMemoryDescriptor *btnBuf;
	bool buttonsOnly;
	bool edgeChecked;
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
	for (unsigned i = 0; i < kTouchBufRing; i++) touchBufs[i] = nullptr;
	touchBufIdx = 0;
	btnBuf = nullptr;
	edgeChecked = false;
	descCount = 0;
	openCount = 0;
	repOkCount = 0;
	lastRepErr = 0;
	openedBy[0] = '\0';
	if (!super::init(properties)) {
		return false;
	}
	setProperty("Built-In", kOSBooleanTrue);
	setProperty("HIDDefaultBehavior", "");
	if (buttonsOnly) {
		setProperty("PrimaryUsagePage", 12ULL, 32);
		setProperty("PrimaryUsage", 1ULL, 32);
		setProperty("VendorID", 0x27C6ULL, 32);
		setProperty("ProductID", 0x9977ULL, 32);
		setProperty("LocationID", 0x1A80001ULL, 32);
	} else {
		setProperty("DisplayIntegrated", kOSBooleanTrue);
		setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
		setProperty("PrimaryUsagePage", 13ULL, 32);
		setProperty("PrimaryUsage", 4ULL, 32);
		setProperty("VendorID", 0x27C6ULL, 32);   /* Goodix */
		setProperty("ProductID", 0x9976ULL, 32);  /* GT9976N */
		setProperty("LocationID", 0x1A80000ULL, 32);
		setProperty("ReportInterval", 8333ULL, 32);
	}
	return true;
}

void
WujiHidInput::free()
{
	for (unsigned i = 0; i < kTouchBufRing; i++) OSSafeReleaseNULL(touchBufs[i]);
	OSSafeReleaseNULL(btnBuf);
	super::free();
}

bool
WujiHidInput::start(IOService *provider)
{
	if (buttonsOnly) {
		btnBuf = IOBufferMemoryDescriptor::withCapacity(WUJI_HID_BUTTON_RPT_LEN, kIODirectionOutIn, false);
		if (!btnBuf) {
			return false;
		}
	} else {
		for (unsigned i = 0; i < kTouchBufRing; i++) {
			touchBufs[i] = IOBufferMemoryDescriptor::withCapacity(WUJI_HID_TOUCH_RPT_LEN, kIODirectionOutIn, false);
			if (!touchBufs[i]) {
				for (unsigned j = 0; j < i; j++) OSSafeReleaseNULL(touchBufs[j]);
				return false;
			}
		}
	}
	if (!super::start(provider)) {
		for (unsigned i = 0; i < kTouchBufRing; i++) OSSafeReleaseNULL(touchBufs[i]);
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
		printf("wuji: hid(%s): opened by %s (open=%u)\n",
		    buttonsOnly ? "btn" : "touch", openedBy,
		    (unsigned)__atomic_load_n(&openCount, __ATOMIC_RELAXED));
	}
	return ok;
}

OSString *
WujiHidInput::newTransportString() const
{
	/* Matches 24A446 IOHIDEventDriver 'Peppy Touch Display' (Transport=FIFO, non-deferred). */
	return OSString::withCString("FIFO");
}

OSString *
WujiHidInput::newProductString() const
{
	return OSString::withCString(buttonsOnly ? "Wuji Hardware Buttons" : "Wuji GT9976N Touch Screen");
}

IOReturn
WujiHidInput::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	if (!descriptor) {
		return kIOReturnBadArgument;
	}
	__atomic_fetch_add(&descCount, 1U, __ATOMIC_RELAXED);
	size_t len = 0;
	const uint8_t *bytes = buttonsOnly
	    ? wuji_hid_get_button_report_descriptor(&len)
	    : wuji_hid_get_touch_report_descriptor(&len);
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::withBytes(bytes, len, kIODirectionNone);
	if (!buf) {
		return kIOReturnNoMemory;
	}
	*descriptor = buf;
	return kIOReturnSuccess;
}

void
WujiHidInput::ensureEdgeInstalled()
{
	if (buttonsOnly || edgeChecked) {
		return;
	}
	IORegistryEntry *driver = wuji_edge::findEventDriver(this, 4U);
	if (driver) {
		edgeChecked = true;
		wuji_edge::install(driver);
	}
}

IOReturn
WujiHidInput::publishTouchReportWithTime(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN], uint64_t timeStamp)
{
	uint32_t idx = __atomic_fetch_add(&touchBufIdx, 1U, __ATOMIC_RELAXED) & (kTouchBufRing - 1U);
	IOBufferMemoryDescriptor *buf = touchBufs[idx];
	if (!buf) {
		return kIOReturnNotReady;
	}
	ensureEdgeInstalled();
	void *dst = buf->getBytesNoCopy();
	if (!dst) {
		return kIOReturnNoMemory;
	}
	memcpy(dst, report, WUJI_HID_TOUCH_RPT_LEN);
	buf->setLength(WUJI_HID_TOUCH_RPT_LEN);
	uint64_t ts = (timeStamp != 0ULL) ? timeStamp : mach_absolute_time();
#if defined(WUJI_HID_USE_PUBLIC_IOHID)
	IOReturn rc = handleReportWithTimeAsync(ts, buf, WUJI_HID_RPT_INPUT, 0, 0, nullptr);
#else
	(void)ts;
	IOReturn rc = handleReport(buf, WUJI_HID_RPT_INPUT, 0);
#endif
	if (rc == kIOReturnSuccess) {
		__atomic_fetch_add(&repOkCount, 1U, __ATOMIC_RELAXED);
	} else {
		__atomic_store_n(&lastRepErr, (int32_t)rc, __ATOMIC_RELAXED);
	}
	return rc;
}

IOReturn
WujiHidInput::publishTouchReport(const uint8_t report[WUJI_HID_TOUCH_RPT_LEN])
{
	return publishTouchReportWithTime(report, 0ULL);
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

__attribute__((used, noinline)) void
wuji_hid_dispatch_edge_hook(void *, void *, uint32_t)
{
	/* Legacy arm64 21H461 BL-patch hook retained as no-op symbol; 24A446 uses wuji_edge::install(). */
}

void
wuji_hid_get_edge_stats(uint32_t *calls, uint32_t *marked)
{
	if (calls)  *calls  = __atomic_load_n(&wuji_edge::gHookCalls, __ATOMIC_RELAXED);
	if (marked) *marked = __atomic_load_n(&wuji_edge::gEdgeMarked, __ATOMIC_RELAXED);
}

uint32_t
wuji_hid_get_last_edge_px(void)
{
	return __atomic_load_n(&wuji_edge::gLastEdgePx, __ATOMIC_RELAXED);
}

int32_t
wuji_hid_set_edge_bottom_px(int32_t px)
{
	if (px < 0) px = 0;
	if (px > 100) px = 100;
	__atomic_store_n(&wuji_edge::gEdgeYBottomPx, px, __ATOMIC_RELAXED);
	return px;
}

void
wuji_hid_get_edge_install(uint32_t *outcome, uint32_t *copied, uint32_t *bad_slot)
{
	if (outcome)  *outcome  = __atomic_load_n(&wuji_edge::gInstallState, __ATOMIC_ACQUIRE);
	if (copied)   *copied   = __atomic_load_n(&wuji_edge::gInstallCopied, __ATOMIC_RELAXED);
	if (bad_slot) *bad_slot = __atomic_load_n(&wuji_edge::gInstallBadSlot, __ATOMIC_RELAXED);
}

IOService *
wuji_hid_input_allocate(void)
{
	return new WujiHidInput;
}

IOService *
wuji_hid_buttons_allocate(void)
{
	WujiHidInput *svc = new WujiHidInput;
	if (svc) {
		svc->setButtonsOnly();
	}
	return svc;
}

IOReturn
wuji_hid_input_send_touch_ts(IOService *svc, const uint8_t report[WUJI_HID_TOUCH_RPT_LEN], uint64_t timeStamp)
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	return hid ? hid->publishTouchReportWithTime(report, timeStamp) : kIOReturnNotReady;
}

IOReturn
wuji_hid_input_send_touch(IOService *svc, const uint8_t report[WUJI_HID_TOUCH_RPT_LEN])
{
	return wuji_hid_input_send_touch_ts(svc, report, 0ULL);
}

IOReturn
wuji_hid_input_send_buttons(IOService *svc, const uint8_t report[WUJI_HID_BUTTON_RPT_LEN])
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	return hid ? hid->publishButtonReport(report) : kIOReturnNotReady;
}

void
wuji_hid_input_try_edge_install(IOService *svc)
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	if (hid) {
		hid->tryInstallEdge();
	}
}

void
wuji_hid_input_get_diag(IOService *svc, uint32_t *desc_cnt, uint32_t *open_cnt,
                        uint32_t *rep_ok, int32_t *rep_err,
                        char *drv_buf, size_t drv_len)
{
	WujiHidInput *hid = OSDynamicCast(WujiHidInput, svc);
	if (hid) {
		hid->tryInstallEdge();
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
