/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) CoreAudio HAL Kernel Service.
 *
 * Publishes IOKit service "ShengAudio" + "ShengAudioUserClient" for iPadOS 27.0.1
 * CoreAudio AudioServerPlugIn (hal/ShengAudioPlugIn.c / ShengAudio.driver).
 *
 * Built with __mod_init_func stripped and __GLOBAL__sub_I_wuji_audio_service.cpp
 * globalized so OSMetaClass registration occurs safely during late init.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <sys/systm.h>

#include "wuji_audio_abi.h"

extern "C" IOBufferMemoryDescriptor *wuji_audio_service_memory(uint32_t type);
extern "C" int wuji_audio_service_request(uint32_t selector);

extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t    pmap_find_pa(void *pmap, uint64_t va);

extern "C" {
volatile int32_t  wuji_audio_service_stats[8];
volatile uint64_t wuji_audio_clock_diag[4];
}

/*
 * SM8850 ARM Generic Timer runs at 19.2 MHz; Apple iPadOS 27 CoreAudio hardcodes
 * 24.0 MHz (0x4176e36000000000ULL) in the dyld shared cache. Patch that single
 * constant in-place once to true clock_timebase_info frequency using pure integer
 * IEEE-754 double construction (-mgeneral-regs-only safe, zero FP).
 */
static IOReturn
setHostClock(task_t task, uint64_t address)
{
	constexpr uint64_t kApple24MHz = 0x4176e36000000000ULL;
	wuji_audio_clock_diag[1] = address;
	wuji_audio_clock_diag[2] = 0ULL;
	wuji_audio_clock_diag[3] = 0ULL;
	wuji_audio_clock_diag[0] = 1ULL;

	if ((address & 7ULL) != 0ULL || address < 0x180000000ULL || address >= 0x400000000ULL) {
		return kIOReturnBadArgument;
	}
	IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(
		address, 8U, kIODirectionOut, task);
	if (!memory) {
		return kIOReturnNoMemory;
	}
	wuji_audio_clock_diag[0] = 2ULL;
	IOReturn r = memory->prepare();
	if (r != kIOReturnSuccess) {
		memory->release();
		return r;
	}

	uint64_t seen = 0ULL;
	wuji_audio_clock_diag[0] = 3ULL;
	r = (copyin(address, &seen, 8U) != 0) ? kIOReturnNotReadable : kIOReturnNoResources;
	wuji_audio_clock_diag[3] = seen;
	const uint64_t pa = (r == kIOReturnNoResources) ? pmap_find_pa(get_task_pmap(task), address) : 0ULL;
	wuji_audio_clock_diag[2] = pa;

	if (pa != 0ULL) {
		wuji_audio_clock_diag[0] = 4ULL;
		volatile uint64_t *value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
		mach_timebase_info_data_t tb;
		clock_timebase_info(&tb);
		const uint64_t hz = (tb.numer != 0U) ? (1000000000ULL * (uint64_t)tb.denom / (uint64_t)tb.numer) : 0ULL;
		r = kIOReturnUnsupported;
		if (hz != 0ULL) {
			const unsigned top = 63U - (unsigned)__builtin_clzll(hz);
			const uint64_t mant = (top <= 52U) ? ((hz << (52U - top)) & ((1ULL << 52) - 1ULL))
			                                   : ((hz >> (top - 52U)) & ((1ULL << 52) - 1ULL));
			const uint64_t bits = ((uint64_t)(1023U + top) << 52) | mant;
			if (*value == seen && (seen == kApple24MHz || seen == bits)) {
				wuji_audio_clock_diag[0] = 5ULL;
				*value = bits;
#if defined(__aarch64__)
				__asm__ volatile("dsb sy" ::: "memory");
#else
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
				wuji_audio_clock_diag[0] = 0ULL;
				r = kIOReturnSuccess;
			}
		}
	}

	memory->complete();
	memory->release();
	return r;
}

class ShengAudio : public IOService {
	OSDeclareDefaultStructors(ShengAudio)
public:
	bool startAudio() {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
		setProperty("NativeSandboxGrantProcess",
		            "coreaudiod,com.apple.audio.Core-Audio-Driver-Service.helper");
#else
		setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd,coreaudiod");
#endif
		setProperty("IOUserClientClass", "ShengAudioUserClient");
		registerService();
		return true;
	}
};
OSDefineMetaClassAndStructors(ShengAudio, IOService)

class ShengAudioUserClient : public IOUserClient {
	OSDeclareDefaultStructors(ShengAudioUserClient)
	task_t owner = nullptr;
public:
	bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
		if (!IOUserClient::initWithTask(task, security, type, properties)) {
			return false;
		}
		owner = task;
		return true;
	}

	bool start(IOService *provider) override {
		if (!OSDynamicCast(ShengAudio, provider) || !IOUserClient::start(provider)) {
			return false;
		}
		wuji_audio_service_stats[1] = wuji_audio_service_stats[1] + 1;
		return true;
	}

	IOReturn clientClose() override {
		(void)wuji_audio_service_request(ShengAudioStopOutput);
		(void)wuji_audio_service_request(ShengAudioStopInput);
		wuji_audio_service_stats[2] = wuji_audio_service_stats[2] + 1;
		terminate();
		return kIOReturnSuccess;
	}

	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
		IOBufferMemoryDescriptor *m = wuji_audio_service_memory(type);
		if (!m) {
			return kIOReturnBadArgument;
		}
		*options = 0U;
		*memory  = m; /* Caller consumes reference */
		wuji_audio_service_stats[5] = wuji_audio_service_stats[5] + 1;
		return kIOReturnSuccess;
	}

	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	                        IOExternalMethodDispatch *dispatch, OSObject *target,
	                        void *reference) override {
		(void)dispatch;
		(void)target;
		(void)reference;
		if (!args) {
			return kIOReturnBadArgument;
		}
		if (selector == ShengAudioSetHostClock &&
		    args->scalarInputCount == 1U && args->structureInputSize == 0U) {
			return setHostClock(owner, args->scalarInput[0]);
		}
		if (selector > ShengAudioStopInput ||
		    args->scalarInputCount != 0U || args->structureInputSize != 0U) {
			return kIOReturnBadArgument;
		}
		wuji_audio_service_stats[3] = wuji_audio_service_stats[3] + 1;
		if (wuji_audio_service_request(selector) != 0) {
			wuji_audio_service_stats[4] = wuji_audio_service_stats[4] + 1;
			return kIOReturnNotReady;
		}
		return kIOReturnSuccess;
	}
};
OSDefineMetaClassAndStructors(ShengAudioUserClient, IOUserClient)

extern "C" void
wuji_audio_service_publish(void)
{
	ShengAudio *audio = OSTypeAlloc(ShengAudio);
	if (!audio || !audio->init() || !audio->attach(IOService::getPlatform())) {
		if (audio) {
			audio->release();
		}
		wuji_audio_service_stats[0] = -1;
		return;
	}
	if (!audio->start(IOService::getPlatform()) || !audio->startAudio()) {
		wuji_audio_service_stats[0] = -2;
		audio->detach(IOService::getPlatform());
		audio->release();
		return;
	}
	wuji_audio_service_stats[0] = 1;
	audio->release();
}
