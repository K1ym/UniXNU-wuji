// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI board glue for NativeLegacyDisplay (GopFramebuffer CPU presenter) & NativeGOPPresenter.
#include <stdarg.h>
#include <libkern/libkern.h>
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
#include <kern/thread_call.h>
#include <kern/clock.h>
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
extern "C" void native_legacy_gpu_complete(void *display, int status);
extern "C" uint32_t wuji_te_delay_us_for_phase(uint32_t phase_us, uint32_t window_us);
extern "C" void wuji_te_get_diag(uint32_t *hz, uint32_t *period_us, uint32_t *locks);
extern "C" void native_keystore_probe(void);
extern "C" void wuji_software_aes_probe(void);
extern "C" void wuji_input_schedule_probe(void);
extern "C" void wuji_usb_cdc_schedule_probe(void);
extern "C" void wuji_usb_xdci_schedule_probe(void);
extern "C" void wuji_gpu_boot_autostart(void);
extern "C" void wuji_cpufreq_schedule_start(void);
extern "C" void wuji_cpufreq_wake_now(void);
extern "C" void wuji_backlight_schedule_start(void);
extern "C" void wuji_battery_schedule_start(void);
extern "C" void adreno830_dcvs_vsync(void);
extern "C" void wuji_backlight_display_power(bool on);
extern "C" size_t wuji_dpu_format_diag(char *buf, size_t cap);
extern "C" volatile uint32_t pagani_screen_state;
extern "C" volatile uint32_t native_legacy_direct[14];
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
volatile uint32_t wuji_display_hw_vsync_diag[4]; /* [0]=hwLatchHits [1]=hwLatchPend [2]=notifyQMask [3]=hwVsyncWant */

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

/* --- r62/r69: Zero-blocking 120 Hz Hardware TE-aligned GPU present pacing ---
 * RM693A0 120 Hz command-mode OLED (period=8333us): DPU transfers 0xFC800000 to panel GRAM right after
 * TE rising edge (t=0..~6500us), leaving t=7000..8200us idle before next TE. Blitting (0.25 ms) inside
 * [7000..8200us] eliminates horizontal tearing while preserving full 120 Hz; tune live via COM4 p <us>. */
static volatile uint32_t gTePhaseUs = 7000U;
static volatile uint32_t gTeWindowUs = 1200U;
static volatile uint32_t gTeImmCount = 0U;
static volatile uint32_t gTeDefCount = 0U;
static volatile uint32_t gTePendFlag = 0U;
static thread_call_t gTeOfferCall = nullptr;
static struct {
	void *display;
	IOMemoryDescriptor *memory;
	uint64_t stride;
	uint32_t width;
	uint32_t height;
	uint32_t format;
} gTeOfferSlot = {};

static volatile uint64_t gOfferStartAbs = 0ULL;
static volatile uint32_t gLastOfferFmt  = 0U;
static volatile uint32_t gLastOfferStr  = 0U;

static void
wuji_te_deferred_offer_cb(thread_call_param_t, thread_call_param_t)
{
	void *display = gTeOfferSlot.display;
	IOMemoryDescriptor *memory = gTeOfferSlot.memory;
	uint64_t stride = gTeOfferSlot.stride;
	uint32_t width = gTeOfferSlot.width;
	uint32_t height = gTeOfferSlot.height;
	uint32_t format = gTeOfferSlot.format;
	gTeOfferSlot.memory = nullptr;
	gTeOfferSlot.display = nullptr;
	__atomic_store_n(&gTePendFlag, 0U, __ATOMIC_RELEASE);
	if (!memory || !display) {
		if (memory) memory->release();
		return;
	}
	adreno830_dcvs_vsync();
	__atomic_store_n(&gOfferStartAbs, mach_absolute_time(), __ATOMIC_RELEASE);
	bool ok = gpuHandoffPresenter &&
	    native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
	memory->release();
	if (!ok) {
		native_legacy_gpu_complete(display, kIOReturnBusy);
	}
}

extern "C" void
wuji_te_set_phase_us(uint32_t phase_us)
{
	__atomic_store_n(&gTePhaseUs, phase_us, __ATOMIC_RELEASE);
}


/* --- r64/r69: Live 120Hz FPS, GPU handoff latency, CPU MHz + core, and read-only MDSS DPU 13.0 snapshot --- */
static volatile uint32_t gHandoffCount  = 0U;
static volatile uint32_t gHandoffLastUs = 0U;
static volatile uint32_t gHandoffMaxUs  = 0U;
static volatile uint64_t gHandoffSumUs  = 0ULL;
static volatile uint64_t gFpsWinStartNs = 0ULL;
static volatile uint32_t gFpsWinFrames  = 0U;
static volatile uint32_t gFpsLive       = 0U;
static volatile uint32_t gFpsPeak       = 0U;
static volatile uint32_t gCpuMhzSample  = 0U;
static volatile uint32_t gCpuCoreSample = 0U;
static char gDpuSnap[192] = "unprobed";
static volatile uint32_t gDpuProbed = 0U;

extern "C" uint32_t
wuji_measure_cpu_mhz_core(uint32_t *core_out)
{
	uint64_t mpidr = 0ULL;
	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
	if (core_out) {
		*core_out = (uint32_t)((mpidr >> 8) & 0xFU);
	}
	uint64_t best_ns = ~0ULL;
	const uint64_t kIters = 1000000ULL;
	for (int s = 0; s < 3; s++) {
		uint64_t acc = 0;
		uint64_t t0 = mach_absolute_time();
		__asm__ volatile(
			"mov x9, %1\n"
			"1: add %0, %0, #1\n"
			"   subs x9, x9, #1\n"
			"   b.ne 1b\n"
			: "+r"(acc) : "r"(kIters) : "x9", "cc"
		);
		uint64_t t1 = mach_absolute_time();
		if (t1 > t0) {
			uint64_t ns = 0ULL;
			absolutetime_to_nanoseconds(t1 - t0, &ns);
			if (ns > 0ULL && ns < best_ns) best_ns = ns;
		}
	}
	if (!best_ns || best_ns == ~0ULL) return 0U;
	return (uint32_t)((kIters * 1000ULL) / best_ns);
}

extern "C" volatile uint32_t native_legacy_formats[10];
extern "C" volatile uint64_t native_legacy_early_retires;
extern "C" volatile uint64_t native_legacy_early_failures;
extern "C" volatile uint64_t native_legacy_swap_timeouts;

/* --- r70: Sticky 16 KiB early-boot & wuji: driver log (NEVER overwritten by userspace spam!) --- */
static char              gBootLogBuf[8192];
static volatile uint32_t gBootLogLen  = 0U;
static volatile uint32_t gBootLogLock = 0U;

extern "C" __attribute__((format(printf, 1, 2))) void
wuji_boot_log(const char *fmt, ...)
{
	if (!fmt) return;
	char line[384];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	size_t len = ((size_t)n < sizeof(line)) ? (size_t)n : (sizeof(line) - 1U);
	while (__atomic_exchange_n(&gBootLogLock, 1U, __ATOMIC_ACQUIRE) != 0U) {
		__asm__ volatile("yield" ::: "memory");
	}
	uint32_t pos = gBootLogLen;
	if (pos < sizeof(gBootLogBuf) - 1U) {
		size_t avail = (sizeof(gBootLogBuf) - 1U) - (size_t)pos;
		size_t copy = (len < avail) ? len : avail;
		if (copy > 0U) {
			memcpy(gBootLogBuf + pos, line, copy);
			gBootLogLen = pos + (uint32_t)copy;
			gBootLogBuf[gBootLogLen] = '\0';
		}
	}
	__atomic_store_n(&gBootLogLock, 0U, __ATOMIC_RELEASE);
}

extern "C" size_t
wuji_boot_log_copy(char *dst, size_t cap)
{
	if (!dst || cap == 0U) return 0U;
	uint32_t len = __atomic_load_n(&gBootLogLen, __ATOMIC_ACQUIRE);
	if (len >= sizeof(gBootLogBuf)) len = sizeof(gBootLogBuf) - 1U;
	size_t n = ((size_t)len < cap) ? (size_t)len : cap;
	if (n > 0U) memcpy(dst, gBootLogBuf, n);
	return n;
}

static void
wuji_probe_mdss_dpu_readonly(void)
{
	if (__atomic_exchange_n(&gDpuProbed, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	uint32_t core = 0U;
	gCpuMhzSample  = wuji_measure_cpu_mhz_core(&core);
	gCpuCoreSample = core;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)0x09800000ULL, 0x100000U, kIODirectionInOut);
	if (!md) { snprintf(gDpuSnap, sizeof(gDpuSnap), "md_fail"); return; }
	IOMemoryMap *mm = md->map(kIOMapInhibitCache);
	if (!mm) { md->release(); snprintf(gDpuSnap, sizeof(gDpuSnap), "map_fail"); return; }
	volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
	uint32_t mdss_ver = base[0];
	uint32_t mdp_ver  = base[0x1000U / 4U];
	size_t pos = 0;
	int w = snprintf(gDpuSnap, sizeof(gDpuSnap), "mdss=0x%x mdp=0x%x", mdss_ver, mdp_ver);
	if (w > 0) pos = (size_t)w;
	if (mdss_ver != 0U && mdss_ver != 0xFFFFFFFFU) {
		/* Verified SM8850 DPU 13.0 VIG0/1 REC0 (0x2d000, 0x36000) & CTL0..3 (0x20000..0x23000). */
		static const uint32_t vig_rec0[2] = { 0x2d000U, 0x36000U };
		for (unsigned i = 0U; i < 2U && pos + 44U < sizeof(gDpuSnap); i++) {
			uint32_t r    = vig_rec0[i];
			uint32_t addr = base[(r + 0x4cU) / 4U];
			uint32_t str  = base[(r + 0x5cU) / 4U] & 0xFFFFU;
			uint32_t sz   = base[(r + 0x14U) / 4U];
			w = snprintf(gDpuSnap + pos, sizeof(gDpuSnap) - pos,
			    " V%u=%x/s%u/sz%x", i, addr, str, sz);
			if (w > 0) pos += (size_t)w;
		}
		for (unsigned c = 0U; c < 4U && pos + 32U < sizeof(gDpuSnap); c++) {
			uint32_t co  = 0x20000U + c * 0x1000U;
			uint32_t top = base[(co + 0x14U) / 4U];
			uint32_t fl  = base[(co + 0x18U) / 4U];
			uint32_t ia  = base[(co + 0xF4U) / 4U];
			uint32_t fa  = base[(co + 0xFCU) / 4U];
			if (top || fl || ia || fa) {
				w = snprintf(gDpuSnap + pos, sizeof(gDpuSnap) - pos,
				    " C%u=%x/%x/%x/%x", c, top, fl, ia, fa);
				if (w > 0) pos += (size_t)w;
			}
		}
	}
	mm->release();
	md->release();
}

static volatile uint32_t gDispPwrOffs = 0U;
static volatile uint32_t gDispPwrOns  = 0U;
static volatile uint32_t gDispPwrLast = 1U;

extern "C" void
wuji_display_set_screen_off(bool off)
{
	__atomic_store_n(&gDispPwrLast, off ? 0U : 1U, __ATOMIC_RELEASE);
	if (off) {
		__atomic_fetch_add(&gDispPwrOffs, 1U, __ATOMIC_RELAXED);
		__atomic_or_fetch(&pagani_screen_state, 1U, __ATOMIC_RELEASE);
	} else {
		__atomic_fetch_add(&gDispPwrOns, 1U, __ATOMIC_RELAXED);
		__atomic_and_fetch(&pagani_screen_state, ~1U, __ATOMIC_RELEASE);
		wuji_cpufreq_wake_now();
	}
}

extern "C" void
wuji_display_power_changed(uint32_t state, int32_t status)
{
	const bool on = (state != 0U);
	wuji_display_set_screen_off(!on);
	wuji_backlight_display_power(on);
	wuji_boot_log("wuji-disp: requestPowerChange state=%u status=0x%x screen=%u\r\n",
	    (unsigned)state, (unsigned)status,
	    (unsigned)__atomic_load_n(&pagani_screen_state, __ATOMIC_RELAXED));
}

extern "C" size_t
wuji_disp_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0U;
	uint32_t cnt = __atomic_load_n(&gHandoffCount, __ATOMIC_RELAXED);
	uint32_t avg = cnt ? (uint32_t)(__atomic_load_n(&gHandoffSumUs, __ATOMIC_RELAXED) / cnt) : 0U;
	uint32_t hz = 0U, pus = 0U, lck = 0U;
	wuji_te_get_diag(&hz, &pus, &lck);
	int r = snprintf(buf, cap,
	    "\r\n[wuji-disp] VSYNC hz=%u start=%llu arm=%llu sent=%llu late=%llu attr=%llu hw_latch=%u(pend=%u) qmask=0x%x vwant=%u\r\n"
	    "  TE hz=%u period=%uus locks=%u phase=%uus imm=%u def=%u\r\n"
	    "  PERF fps=%u/%u handoff=%u/%u/%uus(n=%u) fmt=0x%x/s%u\r\n"
	    "  FORMATS direct=%u gpu_8b=%u gpu_half=%u cpu_8b=%u cpu_half=%u | early=%llu/%llu tout=%llu fb=%u copy=%llu\r\n",
	    wuji_vsync_hz,
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[4], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[0], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[1], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[3], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[5], __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&wuji_display_hw_vsync_diag[0], __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&wuji_display_hw_vsync_diag[1], __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&wuji_display_hw_vsync_diag[2], __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&wuji_display_hw_vsync_diag[3], __ATOMIC_RELAXED),
	    (unsigned)hz, (unsigned)pus, (unsigned)lck,
	    (unsigned)__atomic_load_n(&gTePhaseUs, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gTeImmCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gTeDefCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gFpsLive, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gFpsPeak, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gHandoffLastUs, __ATOMIC_RELAXED),
	    (unsigned)avg,
	    (unsigned)__atomic_load_n(&gHandoffMaxUs, __ATOMIC_RELAXED),
	    (unsigned)cnt,
	    (unsigned)__atomic_load_n(&gLastOfferFmt, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastOfferStr, __ATOMIC_RELAXED),
	    (unsigned)native_legacy_formats[5],
	    (unsigned)native_legacy_formats[6],
	    (unsigned)native_legacy_formats[7],
	    (unsigned)native_legacy_formats[8],
	    (unsigned)native_legacy_formats[9],
	    (unsigned long long)native_legacy_early_retires,
	    (unsigned long long)native_legacy_early_failures,
	    (unsigned long long)native_legacy_swap_timeouts,
	    (unsigned)native_legacy_gpu_fallbacks,
	    (unsigned long long)native_legacy_copy_n);
	size_t used = (r > 0) ? ((size_t)r < cap ? (size_t)r : cap - 1U) : 0U;
	if (used + 160U < cap) {
		uint32_t flips = native_legacy_direct[0];
		uint32_t lmean = flips ? (native_legacy_direct[5] / flips) : 0U;
		uint32_t fwaits = native_legacy_direct[9];
		uint32_t fmean = fwaits ? (native_legacy_direct[10] / fwaits) : 0U;
		int r2 = snprintf(buf + used, cap - used,
		    "  DIRECT flips=%u map=%u fail=%u late=%u latch=%u/%uus fb=%u boot=%u fwait=%u(%u/%uus) pwr=%u/%u(st=%u)\r\n",
		    flips, native_legacy_direct[1], native_legacy_direct[2], native_legacy_direct[3],
		    lmean, native_legacy_direct[4], native_legacy_direct[7], native_legacy_direct[8],
		    fwaits, fmean, native_legacy_direct[11],
		    (unsigned)__atomic_load_n(&gDispPwrOffs, __ATOMIC_RELAXED),
		    (unsigned)__atomic_load_n(&gDispPwrOns, __ATOMIC_RELAXED),
		    (unsigned)__atomic_load_n(&gDispPwrLast, __ATOMIC_RELAXED));
		if (r2 > 0) used += ((size_t)r2 < cap - used) ? (size_t)r2 : (cap - used - 1U);
	}
	if (used + 64U < cap) {
		used += wuji_dpu_format_diag(buf + used, cap - used);
	}
	return used;
}

extern "C" size_t
wuji_perf_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0;
	if (__atomic_load_n(&gDpuProbed, __ATOMIC_ACQUIRE) == 0U) {
		wuji_probe_mdss_dpu_readonly();
	}
	uint32_t live_core = 0U;
	uint32_t live_mhz  = wuji_measure_cpu_mhz_core(&live_core);
	if (live_mhz > 0U) {
		__atomic_store_n(&gCpuMhzSample, live_mhz, __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuCoreSample, live_core, __ATOMIC_RELEASE);
	}
	uint32_t cnt = __atomic_load_n(&gHandoffCount, __ATOMIC_RELAXED);
	uint32_t avg = cnt ? (uint32_t)(__atomic_load_n(&gHandoffSumUs, __ATOMIC_RELAXED) / cnt) : 0U;
	int r = snprintf(buf, cap,
	    "  VSYNC hz=%u start=%llu arm=%llu sent=%llu late=%llu attr=%llu\r\n"
	    "  PERF fps=%u/%u handoff=%u/%u/%uus(n=%u) cpu=%uMHz(c%u) fmt=0x%x/s%u\r\n"
	    "  DPU %s\r\n",
	    wuji_vsync_hz,
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[4], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[0], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[1], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[3], __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&wuji_vsync_events[5], __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gFpsLive, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gFpsPeak, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gHandoffLastUs, __ATOMIC_RELAXED),
	    (unsigned)avg,
	    (unsigned)__atomic_load_n(&gHandoffMaxUs, __ATOMIC_RELAXED),
	    (unsigned)cnt,
	    (unsigned)__atomic_load_n(&gCpuMhzSample, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gCpuCoreSample, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastOfferFmt, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastOfferStr, __ATOMIC_RELAXED),
	    gDpuSnap);
	return (r > 0) ? ((size_t)r < cap ? (size_t)r : cap - 1U) : 0U;
}

extern "C" void
wuji_te_present_stats(uint32_t *imm, uint32_t *def, uint32_t *phase_us)
{
	if (imm)      *imm      = __atomic_load_n(&gTeImmCount, __ATOMIC_RELAXED);
	if (def)      *def      = __atomic_load_n(&gTeDefCount, __ATOMIC_RELAXED);
	if (phase_us) *phase_us = __atomic_load_n(&gTePhaseUs, __ATOMIC_RELAXED);
}

bool
native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride,
    uint32_t width, uint32_t height, uint32_t format)
{
	if (!gpuHandoffPresenter || !memory || !display) {
		return false;
	}
	__atomic_store_n(&gLastOfferFmt, format, __ATOMIC_RELAXED);
	__atomic_store_n(&gLastOfferStr, (uint32_t)stride, __ATOMIC_RELAXED);
	static bool phase_parsed = false;
	if (!phase_parsed) {
		phase_parsed = true;
		uint32_t arg = 0;
		if (PE_parse_boot_argn("wuji-te-phase-us", &arg, sizeof(arg))) {
			__atomic_store_n(&gTePhaseUs, arg, __ATOMIC_RELEASE);
		}
		if (!gTeOfferCall) {
			gTeOfferCall = thread_call_allocate(wuji_te_deferred_offer_cb, nullptr);
		}
	}
	uint32_t phase = __atomic_load_n(&gTePhaseUs, __ATOMIC_ACQUIRE);
	uint32_t delay_us = (phase < 20000U && gTeOfferCall)
	    ? wuji_te_delay_us_for_phase(phase, gTeWindowUs) : 0U;
	if (delay_us >= 150U && delay_us <= 8500U) {
		uint32_t expected = 0U;
		if (__atomic_compare_exchange_n(&gTePendFlag, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			memory->retain();
			gTeOfferSlot.display = display;
			gTeOfferSlot.memory  = memory;
			gTeOfferSlot.stride  = stride;
			gTeOfferSlot.width   = width;
			gTeOfferSlot.height  = height;
			gTeOfferSlot.format  = format;
			uint64_t dl = 0;
			clock_interval_to_deadline(delay_us, NSEC_PER_USEC, &dl);
			thread_call_enter_delayed(gTeOfferCall, dl);
			__atomic_fetch_add(&gTeDefCount, 1U, __ATOMIC_RELAXED);
			return true;
		}
	}
	adreno830_dcvs_vsync();
	__atomic_store_n(&gOfferStartAbs, mach_absolute_time(), __ATOMIC_RELEASE);
	__atomic_fetch_add(&gTeImmCount, 1U, __ATOMIC_RELAXED);
	return native_gop_gpu_offer(gpuHandoffPresenter, display, memory, stride, width, height, format);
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
	uint64_t now_abs = mach_absolute_time();
	uint64_t offer_abs = __atomic_exchange_n(&gOfferStartAbs, 0ULL, __ATOMIC_ACQ_REL);
	if (offer_abs && now_abs > offer_abs) {
		uint64_t dt_ns = 0;
		absolutetime_to_nanoseconds(now_abs - offer_abs, &dt_ns);
		uint32_t dt_us = (uint32_t)(dt_ns / 1000ULL);
		__atomic_store_n(&gHandoffLastUs, dt_us, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gHandoffSumUs, (uint64_t)dt_us, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gHandoffCount, 1U, __ATOMIC_RELAXED);
		uint32_t mx = __atomic_load_n(&gHandoffMaxUs, __ATOMIC_RELAXED);
		if (dt_us > mx) __atomic_store_n(&gHandoffMaxUs, dt_us, __ATOMIC_RELAXED);
	}
	uint64_t now_ns = 0;
	absolutetime_to_nanoseconds(now_abs, &now_ns);
	uint64_t w0 = gFpsWinStartNs;
	if (!w0) {
		gFpsWinStartNs = now_ns;
		gFpsWinFrames = 1U;
	} else {
		uint32_t wf = __atomic_add_fetch(&gFpsWinFrames, 1U, __ATOMIC_RELAXED);
		if (now_ns - w0 >= 1000000000ULL) {
			uint32_t fps = (uint32_t)(((uint64_t)wf * 1000000000ULL) / (now_ns - w0));
			__atomic_store_n(&gFpsLive, fps, __ATOMIC_RELAXED);
			if (fps > __atomic_load_n(&gFpsPeak, __ATOMIC_RELAXED)) {
				__atomic_store_n(&gFpsPeak, fps, __ATOMIC_RELAXED);
			}
			gFpsWinStartNs = now_ns;
			gFpsWinFrames = 0U;
		}
	}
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
	wuji_software_aes_probe();
	wuji_input_schedule_probe();
	wuji_usb_xdci_schedule_probe();
	wuji_usb_cdc_schedule_probe();
	wuji_gpu_boot_autostart();
	wuji_cpufreq_schedule_start();
	wuji_backlight_schedule_start();
	wuji_battery_schedule_start();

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
