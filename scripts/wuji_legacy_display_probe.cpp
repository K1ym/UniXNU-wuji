// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI board glue for NativeLegacyDisplay (GopFramebuffer CPU presenter) & NativeGOPPresenter.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
extern "C" bool native_gop_gpu_offer(IOService *, void *display, IOMemoryDescriptor *,
    uint64_t stride, uint32_t width, uint32_t height, uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter, IOService *nub);
extern "C" void native_keystore_probe(void);
extern "C" void wuji_input_schedule_probe(void);
extern "C" void wuji_usb_cdc_schedule_probe(void);
extern "C" void wuji_gpu_boot_autostart(void);
extern "C" volatile uint32_t native_keyevents_stage;
extern "C" volatile int native_keyevents_status;
extern "C" volatile uint32_t native_aks_opens;
extern "C" volatile uint32_t native_aks_calls;
extern "C" volatile int wuji_r11_union_rc;
extern "C" volatile int wuji_r11_libobjc_rc;
extern "C" volatile int wuji_r11_dyld_rc;
extern "C" volatile int wuji_r11_webext_rc;
extern "C" volatile uint32_t wuji_var_copy_dirs;
extern "C" volatile uint32_t wuji_var_copy_files;
extern "C" volatile uint32_t wuji_var_copy_links;
extern "C" void wuji_print_proc_snapshot(void);
extern "C" void wuji_hb_arm(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);

static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter;
static IOService *activeGOPNub;
static IOService *gpuHandoffPresenter;
static IOService *activeLegacyDisplay;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded;
static bool unitRotationAdded;

static void
finishUnitScalePolicy(bool keep)
{
	if (unitScaleChosen && !keep) {
		if (unitScaleAdded) {
			unitScaleChosen->removeProperty("display-scale");
		}
		if (unitRotationAdded) {
			unitScaleChosen->removeProperty("display-rotation");
		}
	}
	OSSafeReleaseNULL(unitScaleChosen);
	unitScaleAdded = false;
	unitRotationAdded = false;
}

static bool
publishOrMatchWord(IORegistryEntry *entry, const char *key, uint32_t value, bool &added)
{
	OSObject *previous = entry->getProperty(key);
	if (previous) {
		OSData *data = OSDynamicCast(OSData, previous);
		uint32_t word = 0;
		if (!data || data->getLength() != sizeof(word)) {
			return false;
		}
		memcpy(&word, data->getBytesNoCopy(), sizeof(word));
		return word == value;
	}
	OSData *data = OSData::withBytes(&value, sizeof(value));
	bool result = data && entry->setProperty(key, data);
	OSSafeReleaseNULL(data);
	added = result;
	return result;
}

extern "C" {

volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status = -1;
volatile uint32_t native_legacy_init_result, native_legacy_start_result, native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match, native_legacy_object_size, native_legacy_released;
volatile uint64_t native_legacy_object, native_legacy_nub;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object, native_legacy_guard_caller;
volatile int native_legacy_surface_status = -1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base, native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map, native_legacy_gop_virtual, native_legacy_gop_physical, native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width, native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status = -1;
volatile uint32_t native_legacy_unit_scale_calls, native_legacy_chosen_scale, native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage, native_legacy_pm_calls, native_legacy_pm_callbacks, native_legacy_pm_ordinal;
volatile int native_legacy_pm_status = -1;
volatile uint32_t native_legacy_swap_validation_calls, native_legacy_swap_validation_result, native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request, native_legacy_swap_surface;
volatile uint32_t native_legacy_swap_accepted_count, native_legacy_swap_rejected_count;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status = -1;
volatile uint64_t native_legacy_transfer_bytes, native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls, native_legacy_retired_generation, native_legacy_presented_generation, native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current, native_legacy_retired_pending;
volatile uint32_t native_legacy_client_calls, native_legacy_client_type;
volatile int native_legacy_client_pid, native_legacy_client_status = -1;
volatile uint64_t native_legacy_client_task, native_legacy_client_object;
char native_legacy_client_class[64];
volatile uint32_t native_legacy_prepare_calls, native_legacy_prepare_reason, native_legacy_prepare_attempts;
volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
volatile uint64_t native_legacy_copy_n, native_legacy_copy_last, native_legacy_copy_max, native_legacy_copy_sum;
volatile uint64_t native_legacy_copy_bytes_last, native_legacy_copy_bytes_sum;
static volatile uint64_t wuji_vsync_events[6];
static volatile unsigned wuji_vsync_hz;

__attribute__((noinline)) void
native_legacy_display_checkpoint(void)
{
	__asm__ volatile("" ::: "memory");
	if (native_legacy_stage == 10) {
		return;
	}
	IOLog("NativeLegacyDisplay: not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u scale %d\n",
	    native_legacy_stage, native_legacy_meta_status, native_legacy_init_result,
	    native_legacy_surface_status, native_legacy_surface_found, native_legacy_probe_match,
	    native_legacy_start_result, native_legacy_dt_attached, native_legacy_unit_scale_status);
}

bool
native_legacy_prepare_scanout(void)
{
	native_legacy_prepare_calls = native_legacy_prepare_calls + 1;
	native_legacy_prepare_reason = 0;
	native_legacy_prepare_attempts = 0;
	return true;
}

void
native_legacy_pm_observed(unsigned stage, IOReturn status, unsigned long ordinal)
{
	native_legacy_pm_stage = stage;
	native_legacy_pm_status = status;
	native_legacy_pm_ordinal = (uint32_t)ordinal;
	native_legacy_pm_calls = native_legacy_pm_calls + 1;
	if (stage == 3) {
		native_legacy_pm_callbacks = native_legacy_pm_callbacks + 1;
	}
}

void
native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format,
    uint32_t planes, uint64_t stride, uint64_t allocation, uint64_t descriptor)
{
	static uint32_t logged = 0;
	if (logged < 4) {
		logged++;
		IOLog("wuji-fb: surface rejected %llux%llu fmt=%08x planes=%u stride=%llu alloc=%llu desc=%llu\n",
		    (unsigned long long)width, (unsigned long long)height, format, planes,
		    (unsigned long long)stride, (unsigned long long)allocation, (unsigned long long)descriptor);
	}
}

void
native_legacy_swap_stage(unsigned stage)
{
	(void)stage;
}

void
native_legacy_frame_observed(uint64_t digest, uint32_t distinct, bool varied, bool nonblack)
{
	(void)digest; (void)distinct; (void)varied; (void)nonblack;
}

void
native_legacy_frame_colors_observed(uint32_t color0, uint32_t color1, uint32_t color2,
    uint32_t color3, uint32_t count)
{
	(void)color0; (void)color1; (void)color2; (void)color3; (void)count;
}

void
native_legacy_vsync_observed(unsigned event, unsigned hz)
{
	static int vsync_logged = 0;
	if (event < 6) {
		__atomic_add_fetch(&wuji_vsync_events[event], 1ULL, __ATOMIC_RELAXED);
	}
	wuji_vsync_hz = hz;
	if (!vsync_logged && (event == 1 || event == 4)) {
		vsync_logged = 1;
		printf("wuji: fb: vsync active hz=%u event=%u\n", hz, event);
	}
}

void
native_legacy_swap_validation_observed(bool accepted, unsigned reason, const void *request, const void *surface)
{
	if (accepted) {
		native_legacy_swap_accepted_count = native_legacy_swap_accepted_count + 1;
	} else {
		native_legacy_swap_rejected_count = native_legacy_swap_rejected_count + 1;
	}
	native_legacy_swap_validation_calls = native_legacy_swap_validation_calls + 1;
	native_legacy_swap_validation_result = accepted ? 1 : 0;
	native_legacy_swap_validation_reason = reason;
	native_legacy_swap_request = (uintptr_t)request;
	native_legacy_swap_surface = (uintptr_t)surface;
}

void
native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes)
{
	native_legacy_copy_bytes_last = bytes;
	native_legacy_copy_bytes_sum = native_legacy_copy_bytes_sum + bytes;
	uint64_t n = native_legacy_copy_n + 1;
	native_legacy_copy_n = n;
	native_legacy_copy_last = ticks;
	native_legacy_copy_sum = native_legacy_copy_sum + ticks;
	if (ticks > native_legacy_copy_max) {
		native_legacy_copy_max = ticks;
	}
	if (n == 1) {
		uint64_t frequency = 0;
		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
		printf("wuji-fb: first frame copied (%llu bytes in %llu us)\n",
		    (unsigned long long)bytes,
		    (unsigned long long)(frequency ? (ticks * 1000000ULL) / frequency : 0));
	}
}

void
wuji_display_get_stats(uint32_t *frames, uint32_t *vsync_arm, uint32_t *vsync_sent)
{
	if (frames != nullptr) {
		*frames = __atomic_load_n(&native_legacy_transfer_calls, __ATOMIC_RELAXED);
	}
	if (vsync_arm != nullptr) {
		*vsync_arm = (uint32_t)__atomic_load_n(&wuji_vsync_events[0], __ATOMIC_RELAXED);
	}
	if (vsync_sent != nullptr) {
		*vsync_sent = (uint32_t)__atomic_load_n(&wuji_vsync_events[1], __ATOMIC_RELAXED);
	}
}

__attribute__((noinline)) void
native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes)
{
	uint32_t n = __atomic_add_fetch(&native_legacy_transfer_calls, 1U, __ATOMIC_RELAXED);
	native_legacy_transfer_status = status;
	native_legacy_transfer_request = (uintptr_t)request;
	native_legacy_transfer_bytes = bytes;
	if (n == 1 || n == 2 || n == 3 || n == 5 || n == 10 || n == 20 || n == 50) {
		printf("wuji: fb: frame #%u status=0x%x bytes=%llu\n",
		    n, (unsigned)status, (unsigned long long)bytes);
		if (n == 1 || n == 5 || n == 10 || n == 20) {
			printf("wuji: status aks_stage=%u aks_rc=%d aks_opens=%u aks_calls=%u vsync_hz=%u vsync_start=%llu vsync_arm=%llu vsync_sent=%llu\n",
			    native_keyevents_stage, native_keyevents_status,
			    native_aks_opens, native_aks_calls, wuji_vsync_hz,
			    (unsigned long long)wuji_vsync_events[4],
			    (unsigned long long)wuji_vsync_events[0],
			    (unsigned long long)wuji_vsync_events[1]);
			if (n == 5) {
				printf("wuji: r11-summary union_rc=%d libobjc=%d dyld=%d webext=%d var=%u/%u/%u\n",
				    wuji_r11_union_rc, wuji_r11_libobjc_rc,
				    wuji_r11_dyld_rc, wuji_r11_webext_rc,
				    wuji_var_copy_dirs, wuji_var_copy_files, wuji_var_copy_links);
			}
			if (n == 5 || n == 10 || n == 20) {
				wuji_print_proc_snapshot();
			}
			if (n == 5) {
				wuji_hb_arm();
			}
		}
	} else if (status != kIOReturnSuccess && n <= 8) {
		printf("wuji: fb: transfer #%u status=0x%x bytes=%llu\n",
		    n, (unsigned)status, (unsigned long long)bytes);
	}
}

bool
native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride,
    uint32_t width, uint32_t height, uint32_t format)
{
	return gpuHandoffPresenter &&
	    native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
}

void
native_legacy_gpu_fallback_observed(int status)
{
	native_legacy_gpu_last_status = (uint32_t)status;
	native_legacy_gpu_fallbacks = native_legacy_gpu_fallbacks + 1;
}

__attribute__((noinline)) void
native_legacy_retirement_observed(IOService *display)
{
	const unsigned char *bytes = reinterpret_cast<const unsigned char *>(display);
	uint64_t current = 0, pending = 0;
	uint32_t completed = 0, presented = 0, frames = 0;
	memcpy(&current, bytes + 5472, 8);
	memcpy(&pending, bytes + 5480, 8);
	memcpy(&completed, bytes + 5820, 4);
	memcpy(&presented, bytes + 5824, 4);
	memcpy(&frames, bytes + 252, 4);
	native_legacy_retired_current = current;
	native_legacy_retired_pending = pending;
	native_legacy_retired_generation = completed;
	native_legacy_presented_generation = presented;
	native_legacy_retired_frames = frames;
	native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
}

void
native_legacy_registration_observed(IOService *display)
{
	native_legacy_registration_calls = native_legacy_registration_calls + 1;
	(void)display;
}

void
native_legacy_client_enter(task_t task, uint32_t type)
{
	native_legacy_client_calls = native_legacy_client_calls + 1;
	native_legacy_client_task = (uintptr_t)task;
	native_legacy_client_type = type;
	native_legacy_client_pid = task ? proc_pid((proc_t)get_bsdtask_info(task)) : 0;
}

void
native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
	native_legacy_client_status = status;
	native_legacy_client_object = (uintptr_t)client;
	if (client) {
		strlcpy(native_legacy_client_class, client->getMetaClass()->getClassName(),
		    sizeof(native_legacy_client_class));
	}
	if (native_legacy_client_calls <= 4) {
		IOLog("wuji-fb: client #%u pid=%d status=%#x class=%s\n",
		    native_legacy_client_calls, native_legacy_client_pid,
		    (unsigned)status, client ? native_legacy_client_class : "<null>");
	}
}

__attribute__((noinline)) bool
native_legacy_gop_mapping_observed(IOService *object, IOMemoryMap *mapping,
    uint32_t width, uint32_t height)
{
	if ((uintptr_t)object != native_legacy_object) {
		panic("NativeLegacyDisplay: wrong mapping owner");
	}
	native_legacy_gop_map = (uintptr_t)mapping;
	native_legacy_gop_virtual = mapping->getVirtualAddress();
	native_legacy_gop_physical = mapping->getPhysicalAddress();
	native_legacy_gop_bytes = mapping->getLength();
	native_legacy_gop_width = width;
	native_legacy_gop_height = height;

	unsigned enabled = 0;
	PE_parse_boot_argn("offline-legacy-unit-scale", &enabled, sizeof(enabled));
	if (!enabled) {
		return true;
	}
	native_legacy_unit_scale_calls = native_legacy_unit_scale_calls + 1;
	native_legacy_unit_scale_status = 1;
	unsigned phase = 0;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
	PE_Video video = {};
	if (enabled < 1 || enabled > 3 || phase != 4 || unitScaleChosen ||
	    PE_current_console(&video) ||
	    video.v_width != width || video.v_height != height || video.v_rotate ||
	    mapping->getPhysicalAddress() != video.v_baseAddr) {
		return false;
	}
	unitScaleChosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (!unitScaleChosen ||
	    !publishOrMatchWord(unitScaleChosen, "display-scale", enabled, unitScaleAdded) ||
	    !publishOrMatchWord(unitScaleChosen, "display-rotation", (uint32_t)video.v_rotate, unitRotationAdded)) {
		finishUnitScalePolicy(false);
		return false;
	}
	OSData *scale = OSDynamicCast(OSData, unitScaleChosen->getProperty("display-scale"));
	OSData *rotation = OSDynamicCast(OSData, unitScaleChosen->getProperty("display-rotation"));
	uint32_t actualScale = 0, actualRotation = 0;
	if (!scale || !rotation || scale->getLength() != 4 || rotation->getLength() != 4) {
		finishUnitScalePolicy(false);
		return false;
	}
	memcpy(&actualScale, scale->getBytesNoCopy(), 4);
	memcpy(&actualRotation, rotation->getBytesNoCopy(), 4);
	native_legacy_chosen_scale = actualScale;
	native_legacy_chosen_rotation = actualRotation;
	native_legacy_unit_scale_status =
	    (actualScale == enabled && actualRotation == (uint32_t)video.v_rotate) ? 0 : 2;
	if (native_legacy_unit_scale_status) {
		finishUnitScalePolicy(false);
		return false;
	}
	return true;
}

__attribute__((noreturn, noinline)) void
native_legacy_backend_guard(unsigned slot, void *object, void *caller)
{
	native_legacy_guard_slot = slot;
	native_legacy_guard_object = (uintptr_t)object;
	native_legacy_guard_caller = (uintptr_t)caller;
	panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u",
	    slot, (unsigned long long)(uintptr_t)caller, native_legacy_stage, native_legacy_pm_stage,
	    native_legacy_swap_validation_result, native_legacy_swap_validation_reason,
	    (unsigned)native_legacy_transfer_status, (unsigned long long)native_legacy_transfer_bytes,
	    native_legacy_retirement_calls);
}

void native_legacy_display_probe(void);
void
native_legacy_display_probe(void)
{
	if (native_legacy_stage) {
		return;
	}
	native_legacy_stage = 1;
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		native_legacy_display_checkpoint();
		return;
	}
	native_legacy_display_static_init();
	native_gop_presenter_static_init();
	native_legacy_meta_status = OSMetaClass::postModLoad(handle);
	if (native_legacy_meta_status) {
		native_legacy_display_checkpoint();
		return;
	}

	PE_Video video = {};
	native_legacy_stage = 2;
	if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height ||
	    video.v_depth != 32 || video.v_rotate ||
	    video.v_width > 16384 || video.v_height > 16384 ||
	    video.v_rowBytes < video.v_width * 4 ||
	    video.v_rowBytes > UINT64_MAX / video.v_height) {
		native_legacy_display_checkpoint();
		return;
	}

	IOService *display = native_legacy_display_allocate();
	native_legacy_object = (uintptr_t)display;
	if (!display) {
		native_legacy_display_checkpoint();
		return;
	}
	native_legacy_object_size = display->getMetaClass()->getClassSize();
	native_legacy_parent_match =
	    (display->metaCast("IOMobileFramebufferLegacy") &&
	     display->metaCast("IOMobileFramebuffer") &&
	     display->metaCast("IOService")) ? 1 : 0;
	native_legacy_stage = 3;
	native_legacy_init_result = display->init() ? 1 : 0;

	unsigned phase = 1;
	PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
	if (native_legacy_init_result && (phase == 2 || phase == 3 || phase == 4)) {
		pendingLegacyDisplay = display;
		return;
	}
	native_legacy_stage = 7;
	display->release();
	native_legacy_released = 1;
	native_legacy_stage = 8;
	native_legacy_display_checkpoint();
}

void native_legacy_display_late_probe(void);
void
native_legacy_display_late_probe(void)
{
	native_keystore_probe();
	wuji_input_schedule_probe();
	wuji_usb_cdc_schedule_probe();
	wuji_gpu_boot_autostart();

	IOService *display = pendingLegacyDisplay;
	if (!display) {
		native_legacy_display_checkpoint();
		return;
	}
	pendingLegacyDisplay = nullptr;

	native_legacy_surface_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
	OSDictionary *matching = OSDictionary::withCapacity(1);
	{
		const OSObject *names[] = {
			OSString::withCString("IOCoreSurfaceRoot"),
			OSString::withCString("IOSurfaceRoot")
		};
		OSArray *list = (names[0] && names[1]) ? OSArray::withObjects(names, 2) : nullptr;
		if (!matching || !list || !matching->setObject(gIONameMatchKey, list)) {
			OSSafeReleaseNULL(matching);
		}
		OSSafeReleaseNULL(list);
		for (const OSObject *name : names) {
			if (name) {
				name->release();
			}
		}
	}
	IOService *surface = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
	native_legacy_surface_found = (surface != nullptr) ? 1 : 0;
	OSSafeReleaseNULL(surface);
	OSSafeReleaseNULL(matching);

	PE_Video video = {};
	if (!native_legacy_surface_status && native_legacy_surface_found &&
	    !PE_current_console(&video) &&
	    video.v_baseAddr && video.v_width && video.v_height && video.v_depth == 32 &&
	    !video.v_rotate && video.v_width <= 16384 && video.v_height <= 16384 &&
	    video.v_rowBytes >= video.v_width * 4 &&
	    video.v_rowBytes <= UINT64_MAX / video.v_height) {
		native_legacy_video_base = video.v_baseAddr;
		native_legacy_video_bytes = video.v_rowBytes * video.v_height;
		native_legacy_stage = 4;

		IOService *nub = new IOService;
		native_legacy_nub = (uintptr_t)nub;
		bool nubAttached = false, nubStarted = false, attached = false, started = false;
		IORegistryEntry *displayTreeParent = nullptr;
		bool dtAttached = false;
		IOService *parent = IOService::getResourceService();
		IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr,
		    video.v_rowBytes * video.v_height);
		OSArray *ranges = OSArray::withCapacity(1);
		if (nub && memory && ranges && parent && nub->init()) {
			ranges->setObject(memory);
			nub->setDeviceMemory(ranges);
			nub->setName("NativeGOPFramebuffer");
			nubAttached = nub->attach(parent);
			if (nubAttached) {
				nubStarted = nub->start(parent);
			}
			if (nubStarted) {
				unsigned phase = 0;
				PE_parse_boot_argn("offline-legacy-phase", &phase, sizeof(phase));
				if (phase == 4) {
					displayTreeParent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
					const char type[] = "display-subsystem";
					OSData *data = OSData::withBytes(type, sizeof(type));
					if (displayTreeParent && data && nub->setProperty("device_type", data)) {
						nub->setName("gop-display", gIODTPlane);
						dtAttached = nub->attachToParent(displayTreeParent, gIODTPlane);
					}
					OSSafeReleaseNULL(data);
					native_legacy_dt_attached = dtAttached ? 1 : 0;
				}
				if (phase == 3) {
					IOService *presenter = native_gop_presenter_create();
					bool presenterAttached = false;
					if (presenter && presenter->init() &&
					    (presenterAttached = presenter->attach(nub)) &&
					    presenter->start(nub)) {
						activeGOPPresenter = presenter;
						activeGOPNub = nub;
						nub = nullptr;
						nubAttached = false;
						nubStarted = false;
					} else {
						if (presenterAttached) {
							presenter->detach(nub);
						}
						OSSafeReleaseNULL(presenter);
					}
				} else {
					SInt32 score = 0;
					native_legacy_probe_match =
					    ((phase != 4 || dtAttached) && display->probe(nub, &score) == display) ? 1 : 0;
					if (native_legacy_probe_match) {
						attached = display->attach(nub);
					}
					if (attached) {
						native_legacy_stage = 5;
						started = display->start(nub);
						native_legacy_start_result = started ? 1 : 0;
					}
					if (started && phase == 4) {
						activeLegacyDisplay = display;
						activeGOPNub = nub;
						native_legacy_stage = 10;
						unsigned gpu = 0;
						PE_parse_boot_argn("fb-gpu", &gpu, sizeof(gpu));
						if (gpu == 1) {
							IOService *handoff = native_gop_presenter_create();
							IOService *home = IOService::getResourceService();
							bool handoffAttached = false;
							if (handoff && home) {
								native_gop_presenter_set_source(handoff, nub);
							}
							if (handoff && home && handoff->init() &&
							    (handoffAttached = handoff->attach(home)) &&
							    handoff->start(home)) {
								gpuHandoffPresenter = handoff;
							} else {
								if (handoffAttached) {
									handoff->detach(home);
								}
								OSSafeReleaseNULL(handoff);
							}
						}
						finishUnitScalePolicy(true);
						OSSafeReleaseNULL(displayTreeParent);
						IOLog("wuji: NativeLegacyDisplay published (%ux%u @ %#llx scale=%u)\n",
						    native_legacy_gop_width, native_legacy_gop_height,
						    (unsigned long long)native_legacy_gop_physical,
						    native_legacy_chosen_scale);
						native_legacy_display_checkpoint();
						return;
					}
				}
			}
		}
		native_legacy_stage = 6;
		finishUnitScalePolicy(false);
		if (started) display->stop(nub);
		if (attached) display->detach(nub);
		if (dtAttached) nub->detachFromParent(displayTreeParent, gIODTPlane);
		if (nubStarted) nub->stop(parent);
		if (nubAttached) nub->detach(parent);
		OSSafeReleaseNULL(ranges);
		OSSafeReleaseNULL(memory);
		OSSafeReleaseNULL(nub);
		OSSafeReleaseNULL(displayTreeParent);
	}
	native_legacy_stage = 7;
	display->release();
	native_legacy_released = 1;
	native_legacy_stage = 8;
	native_legacy_display_checkpoint();
}

}
