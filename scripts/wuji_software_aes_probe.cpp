// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850) board entry for SoftwareAES (UniXNU drivers/SoftwareAES/NativeAES.cpp,
// an IOAESAccelerator subclass of original IOCryptoAcceleratorFamily on iPadOS 27.0.1 24A446).
// AppleImage4 starts on the device tree's "defaults" node and waits without a limit for an
// IOAESAccelerator service while holding its expert lock, causing a 12k/s spin storm on boards
// without an Apple AES engine. NativeAES runs its NIST known-answer tests in start() and
// registers itself only when they pass.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void native_aes_static_init(void) __asm__("__GLOBAL__sub_I_NativeAES.cpp");
// 0 not run, 1 started (NativeAES registered itself), negative: the step that failed.
volatile int wuji_software_aes_state = 0;
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
void wuji_software_aes_probe(void);
}

namespace {

static volatile uint32_t gAesProbeSched = 0U;

void
fail(int step, uint32_t detail)
{
	__atomic_store_n(&wuji_software_aes_state, -step, __ATOMIC_RELEASE);
	wuji_boot_log("wuji: SoftwareAES: not started (%d detail=0x%x)\r\n", -step, detail);
	IOLog("wuji: SoftwareAES: not started (%d detail=0x%x)\n", -step, detail);
	thread_terminate(current_thread());
}

void
worker(void *, wait_result_t)
{
	// The family has no personality on this board; loading it registers the parent class before NativeAES.
	const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOCryptoAcceleratorFamily");
	if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
		fail(1, (uint32_t)loaded);
		return;
	}

	void *handle = nullptr;
	for (unsigned attempt = 0U; attempt < 10U && !handle; ++attempt) {
		handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
		if (!handle) {
			IOSleep(20);
		}
	}
	if (!handle) {
		fail(2, 0U);
		return;
	}

	native_aes_static_init();
	const OSReturn post = OSMetaClass::postModLoad(handle);
	if (post != kOSReturnSuccess) {
		fail(3, (uint32_t)post);
		return;
	}

	OSObject *object = OSMetaClass::allocClassWithName("NativeAES");
	IOService *aes = OSDynamicCast(IOService, object);
	IOService *parent = IOService::getResourceService();
	if (!aes || !parent || !aes->init()) {
		OSSafeReleaseNULL(object);
		fail(4, 0U);
		return;
	}
	if (!aes->attach(parent)) {
		aes->release();
		fail(5, 0U);
		return;
	}
	// NativeAES::start runs the NIST known-answer tests and registers the service only when they pass.
	if (!aes->start(parent)) {
		aes->detach(parent);
		aes->release();
		fail(6, 0U);
		return;
	}
	aes->release();
	__atomic_store_n(&wuji_software_aes_state, 1, __ATOMIC_RELEASE);
	wuji_boot_log("wuji: SoftwareAES: IOAESAccelerator registered\r\n");
	IOLog("wuji: SoftwareAES: IOAESAccelerator registered\n");
	thread_terminate(current_thread());
}

} // namespace

extern "C" void
wuji_software_aes_probe(void)
{
	if (__atomic_exchange_n(&gAesProbeSched, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	thread_t thread = nullptr;
	if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		__atomic_store_n(&wuji_software_aes_state, -7, __ATOMIC_RELEASE);
		wuji_boot_log("wuji: SoftwareAES: kernel_thread_start failed (-7)\r\n");
		IOLog("wuji: SoftwareAES: kernel_thread_start failed (-7)\n");
	}
}
