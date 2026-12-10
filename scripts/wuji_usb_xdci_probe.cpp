// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850) board entry for native AppleUSBXDCI bring-up (fix11).
// Deferred kext load + late OSMetaClass registration (matching UniXNU-sheng/package/UsbProbe.cpp).
// Active only when boot-arg `usb>=1`; `usb=0` leaves DWC3 to wuji_usb_cdc.cpp (COM4 console).
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
bool wuji_usb_xdci_bring_up(void);
void wuji_usb_xdci_publish(void);
void wuji_usb_xdci_diag(void);
void wuji_usb_xdci_static_init(void) __asm__("__GLOBAL__sub_I_wuji_usb_xdci.cpp");
extern volatile uint32_t native_usb_stats[54];
}

static volatile uint32_t gXdciProbeSched = 0U;

static void
wuji_usb_xdci_worker(void *, wait_result_t)
{
	unsigned delay_ms = 8000U; /* 8s: after UFS/APFS root mount, 7s before SPI touch SMMU probe */
	(void)PE_parse_boot_argn("usb-delay", &delay_ms, sizeof(delay_ms));
	IOSleep(delay_ms);

	if (wuji_usb_xdci_bring_up()) {
		/* AppleUSBXDCI has no IOKitPersonalities of its own, so load it explicitly first
		 * so its constructors, metaclasses, and IOUSBDeviceFamily are ready before ours. */
		const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
		native_usb_stats[21] = (uint32_t)loaded;
		printf("wuji: xdci: kext load AppleUSBXDCI -> 0x%x\n", (unsigned)loaded);
		if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
			native_usb_stats[0] = (uint32_t)-9;
			thread_terminate(current_thread());
		}

		void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
		if (!handle) {
			native_usb_stats[0] = (uint32_t)-10;
			printf("wuji: xdci: preModLoad failed\n");
		} else {
			wuji_usb_xdci_static_init();
			if (OSMetaClass::postModLoad(handle)) {
				native_usb_stats[0] = (uint32_t)-11;
				printf("wuji: xdci: postModLoad failed\n");
			} else {
				wuji_usb_xdci_publish();
				unsigned mode = 0U;
				(void)PE_parse_boot_argn("usb", &mode, sizeof(mode));
				if (mode >= 2U) {
					wuji_usb_xdci_diag();
				}
			}
		}
	} else {
		printf("wuji: xdci: bring_up failed st=%d\n", (int)native_usb_stats[0]);
	}

	thread_terminate(current_thread());
}

extern "C" void
wuji_usb_xdci_schedule_probe(void)
{
	unsigned enabled = 0U;
	if (!PE_parse_boot_argn("usb", &enabled, sizeof(enabled)) || enabled == 0U) {
		return;
	}
	if (__atomic_exchange_n(&gXdciProbeSched, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	thread_t thread = nullptr;
	if (kernel_thread_start(wuji_usb_xdci_worker, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
