// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <mach/kmod.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern "C" void io_block_storage_device_static_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void native_ram_block_static_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
extern "C" void wuji_ufs_block_static_init(void) __asm__("__GLOBAL__sub_I_wuji_ufs_block.cpp");
extern "C" int  wuji_ufs_block_create_devices(void);

/* Strong definition so ld64 never emits a chained-fixups weak import. */
extern "C" bool
ml_static_mfree_prepare(vm_offset_t addr __unused, vm_size_t bytes __unused)
{
	return false;
}

extern "C" const OSMetaClass *
native_source_storage_parent(void)
{
	const OSSymbol *sym = OSSymbol::withCStringNoCopy("IOBlockStorageDevice");
	const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
	if (sym) {
		sym->release();
	}
	return mc ? mc : IOService::metaClass;
}

static bool
wuji_run_late_metaclass_init(void (*fn)(void), const char *tag)
{
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		IOLog("wuji: %s preModLoad failed\n", tag);
		return false;
	}
	fn();
	OSReturn st = OSMetaClass::postModLoad(handle);
	if (st != kIOReturnSuccess) {
		IOLog("wuji: %s postModLoad failed: %#x\n", tag, st);
		return false;
	}
	return true;
}

extern "C" void
wuji_storage_base_static_init_once(void)
{
	static uint32_t done;
	if (__atomic_exchange_n(&done, 1U, __ATOMIC_ACQ_REL) == 0U) {
		(void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
		(void)OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
		(void)wuji_run_late_metaclass_init(io_block_storage_device_static_init, "IOBlockStorageDevice");
	}
}

extern "C" int
native_ram_block_init(void)
{
	static bool initialized;
	static IOService *active_ram_block;

	if (initialized) {
		return active_ram_block ? 0 : ENODEV;
	}
	initialized = true;

	wuji_storage_base_static_init_once();
	if (!wuji_run_late_metaclass_init(native_ram_block_static_init, "NativeRamBlock")) {
		return ENXIO;
	}

	IOService *platform = IOService::getPlatform();
	if (!platform) {
		IOLog("wuji: NativeRamBlock missing IOPlatformExpert\n");
		return ENXIO;
	}
	OSObject *obj = OSMetaClass::allocClassWithName("NativeRamBlock");
	IOService *dev = OSDynamicCast(IOService, obj);
	if (!dev) {
		if (obj) {
			obj->release();
		}
		IOLog("wuji: NativeRamBlock allocation failed\n");
		return ENXIO;
	}
	bool attached = dev->init(nullptr) && dev->attach(platform);
	bool started = attached && dev->start(platform);
	IOLog("wuji: NativeRamBlock attach=%d start=%d\n", attached ? 1 : 0, started ? 1 : 0);
	if (!started) {
		if (attached) {
			dev->detach(platform);
		}
		dev->release();
		return ENXIO;
	}
	active_ram_block = dev;
	return 0;
}

extern "C" int
wuji_ufs_block_init(void)
{
	static uint32_t meta_done;
	wuji_storage_base_static_init_once();
	if (__atomic_exchange_n(&meta_done, 1U, __ATOMIC_ACQ_REL) == 0U) {
		if (!wuji_run_late_metaclass_init(wuji_ufs_block_static_init, "WujiUfsBlockDevice")) {
			return ENXIO;
		}
	}
	return wuji_ufs_block_create_devices();
}
