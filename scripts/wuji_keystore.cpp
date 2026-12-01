// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI board glue for AppleKeyStoreState (aks=1 aks-sls=3, no SEP hardware).
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);

extern "C" {

volatile uint32_t native_keyevents_stage;
volatile uint32_t native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;
volatile uint32_t native_aks_opens;
volatile uint32_t native_aks_calls;
static volatile uint32_t wuji_aks_count[96];
static volatile int32_t wuji_aks_rc[96];

void
native_keyevents_open_refused(void)
{
	native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

bool
native_aks_state_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		unsigned value = 0;
		cached = (PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1) ? 1 : 0;
	}
	return cached == 1;
}

uint32_t
native_aks_lock_state(void)
{
	static int cached = -1;
	if (cached < 0) {
		unsigned value = 0;
		if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) {
			value = 0;
		}
		cached = (int)value;
	}
	return (uint32_t)cached;
}

size_t
native_aks_device_id(uint8_t *out, size_t capacity)
{
	if (!out || capacity < 8) {
		return 0;
	}
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
	size_t n = 0;
	if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
		const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
		bool nonzero = false;
		for (unsigned i = 0; i < id->getLength(); ++i) {
			out[i] = bytes[i];
			nonzero |= (bytes[i] != 0);
		}
		if (nonzero) {
			n = id->getLength();
		}
	}
	if (chosen) {
		chosen->release();
	}
	if (n == 0) {
		static const uint8_t fallback[8] = {
			0x76, 0xDC, 0x48, 0xCB, 0x57, 0x55, 0x4A, 0x49
		};
		memcpy(out, fallback, sizeof(fallback));
		n = sizeof(fallback);
	}
	return n;
}

void
native_aks_opened(void)
{
	uint32_t n = native_aks_opens + 1;
	native_aks_opens = n;
	if (n == 1) {
		IOLog("wuji: AppleKeyStore client opened (sls=%u)\n", native_aks_lock_state());
	}
}

void
native_aks_call(uint32_t selector, int32_t result)
{
	native_aks_calls = native_aks_calls + 1;
	if (selector < 96) {
		wuji_aks_count[selector] = wuji_aks_count[selector] + 1;
		wuji_aks_rc[selector] = result;
	}
}

void
native_keystore_probe(void)
{
	unsigned key_events = 0;
	PE_parse_boot_argn("offline-key-events", &key_events, sizeof(key_events));
	if ((!native_aks_state_enabled() && key_events != 1) || native_keyevents_stage) {
		return;
	}
	native_keyevents_stage = 1;
	native_keyevents_status = kIOReturnNotPermitted;

	const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
	bool absent = name && !OSMetaClass::getMetaClassWithName(name);
	OSSafeReleaseNULL(name);
	if (!absent) {
		IOLog("wuji: AppleKeyStore already registered\n");
		return;
	}

	IOService *provider = IOService::getResourceService();
	if (!provider) {
		native_keyevents_status = kIOReturnNoDevice;
		return;
	}

	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		native_keyevents_status = kIOReturnNoMemory;
		return;
	}
	native_keyevents_static_init();
	native_keyevents_status = OSMetaClass::postModLoad(handle);
	if (native_keyevents_status != kIOReturnSuccess) {
		IOLog("wuji: AppleKeyStore postModLoad failed: %#x\n", native_keyevents_status);
		return;
	}

	native_keyevents_stage = 2;
	IOService *service = native_keyevents_allocate();
	bool initialized = service && service->init();
	bool attached = initialized && service->attach(provider);
	bool started = attached && service->start(provider);
	if (!started) {
		if (attached) {
			service->detach(provider);
		}
		OSSafeReleaseNULL(service);
		native_keyevents_status = kIOReturnError;
		IOLog("wuji: AppleKeyStore start failed (init=%d attach=%d)\n",
		    initialized ? 1 : 0, attached ? 1 : 0);
		return;
	}

	uint8_t devid[16];
	size_t devid_len = native_aks_device_id(devid, sizeof(devid));
	native_keyevents_service = (uintptr_t)service;
	native_keyevents_status = kIOReturnSuccess;
	native_keyevents_stage = 3;
	IOLog("wuji: AppleKeyStore started (aks=1 sls=%u devid=%zuB)\n",
	    native_aks_lock_state(), devid_len);
}

}
