/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Dual Awinic AW8693x Kernel Driver.
 *
 * ZERO static C++ constructors (__DATA,__mod_init_func absent):
 *   - Publishes base IOService nub named "WujiHaptics" under IOService::getPlatform().
 *   - Heap-allocates all runtime state via IOMallocZeroData.
 *   - Exports SYSCTL_PROC kern.wuji_haptics (read status; root or entitled write).
 *   - Drives I2C6 + dual AW8693x on a dedicated kernel worker thread (never stalls sysctl/USB).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>

#include "wuji_haptics.h"
#include "wuji_haptics_hw.h"

extern "C" void wuji_usb_log(const char *fmt, ...);
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);

namespace {

constexpr uint32_t kStartDelayMs = 3000U;

struct MmioWin {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

struct WujiHapticsState {
	IOLock                     *lock;
	thread_t                    worker;
	IOService                  *nub;

	MmioWin                     gccWin;
	MmioWin                     se6Win;
	MmioWin                     sdaWin;
	MmioWin                     sclWin;
	MmioWin                     rstLWin;
	MmioWin                     rstRWin;

	struct wuji_haptics_hw      hw;
	struct wuji_haptics_budget  budget;

	uint32_t                    bootMode;   /* 0=off, 1=probe/ro, 2=active */
	enum wuji_haptics_play_mode playMode;
	int8_t                      balance;
	bool                        hwReady;
	bool                        workerRunning;

	/* Pending command slot guarded by `lock` */
	bool                        hasPendingSeq;
	bool                        hasPendingSelftest;
	bool                        hasPendingStop;
	struct wuji_haptics_seq     pendingSeq;
	int8_t                      pendingBalance;
	volatile uint32_t           abortFlag;

	/* Counters */
	uint32_t                    playedCount;
	uint32_t                    errCount;
	int                         lastExecErr;
};

static WujiHapticsState *volatile gState   = nullptr;
static volatile uint32_t          gStarted = 0U;
static volatile uint32_t          gSched   = 0U;
static thread_call_t              gStartCall = nullptr;
static volatile uint32_t          gWakeTok = 0U;

static uint64_t
now_ms(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static uint32_t
mmio_rd32_cb(void *ctx, uint32_t off)
{
	volatile uint8_t *base = static_cast<volatile uint8_t *>(ctx);
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(base + off);
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

static void
mmio_wr32_cb(void *ctx, uint32_t off, uint32_t val)
{
	volatile uint8_t *base = static_cast<volatile uint8_t *>(ctx);
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static void
kernel_delay_us_cb(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us >= 2000U) {
		IOSleep(us / 1000U);
		uint32_t rem = us % 1000U;
		if (rem > 0U) {
			IODelay(rem);
		}
	} else if (us > 0U) {
		IODelay(us);
	}
}

static bool
map_mmio(MmioWin *w, uint64_t pa, uint64_t len)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
		(IOPhysicalAddress)pa, (IOByteCount)len, kIODirectionInOut);
	if (!md) {
		return false;
	}
	IOMemoryMap *m = md->map(kIOMapAnywhere | kIOMapInhibitCache);
	md->release();
	if (!m) {
		return false;
	}
	w->map = m;
	w->va  = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
	return w->va != nullptr;
}

static void
unmap_mmio(MmioWin *w)
{
	if (w->map) {
		w->map->release();
		w->map = nullptr;
	}
	w->va = nullptr;
}

static void
unmap_all(WujiHapticsState *st)
{
	unmap_mmio(&st->rstRWin);
	unmap_mmio(&st->rstLWin);
	unmap_mmio(&st->sclWin);
	unmap_mmio(&st->sdaWin);
	unmap_mmio(&st->se6Win);
	unmap_mmio(&st->gccWin);
}

static bool
sleep_interruptible_ms(WujiHapticsState *st, uint32_t ms)
{
	uint32_t elapsed = 0U;
	while (elapsed < ms) {
		if (__atomic_load_n(&st->abortFlag, __ATOMIC_ACQUIRE) != 0U) {
			return false;
		}
		uint32_t chunk = (ms - elapsed > 10U) ? 10U : (ms - elapsed);
		IOSleep(chunk);
		elapsed += chunk;
	}
	return __atomic_load_n(&st->abortFlag, __ATOMIC_ACQUIRE) == 0U;
}

static int
exec_step(WujiHapticsState *st, const struct wuji_haptics_step *step, int8_t bal)
{
	uint8_t ch = (uint8_t)(step->ch_mask & st->hw.ready_mask);
	if (ch == 0U) {
		return -ENODEV;
	}

	bool want_ram = (st->playMode == WUJI_HAPT_PLAY_PREFER_RAM);
	if (want_ram) {
		bool l_ok = ((ch & WUJI_HAPT_CH_LEFT) == 0U) || st->hw.left.ram_loaded;
		bool r_ok = ((ch & WUJI_HAPT_CH_RIGHT) == 0U) || st->hw.right.ram_loaded;
		if (l_ok && r_ok) {
			uint8_t l_gain = 0U, r_gain = 0U;
			wuji_haptics_apply_balance(step->ram_gain, bal, ch, &l_gain, &r_gain);
			uint32_t wait_ms = (uint32_t)step->ram_loops * 6U + 4U;
			return wuji_haptics_hw_play_ram(&st->hw, ch, l_gain, r_gain,
			                                step->ram_loops, wait_ms);
		}
	}

	uint8_t l_drv = 0U, r_drv = 0U;
	wuji_haptics_apply_balance(step->drv1_lvl, bal, ch, &l_drv, &r_drv);
	return wuji_haptics_hw_play_cont(&st->hw, ch, l_drv, r_drv, step->duration_ms);
}

static int
exec_sequence(WujiHapticsState *st, const struct wuji_haptics_seq *seq, int8_t bal)
{
	if (!st->hwReady || st->bootMode < 2U) {
		return -EPERM;
	}
	int rc = 0;
	for (uint8_t i = 0U; i < seq->step_count; ++i) {
		if (__atomic_load_n(&st->abortFlag, __ATOMIC_ACQUIRE) != 0U) {
			(void)wuji_haptics_hw_stop_all(&st->hw);
			return 0;
		}
		rc = exec_step(st, &seq->steps[i], bal);
		if (rc != 0) {
			(void)wuji_haptics_hw_stop_all(&st->hw);
			return rc;
		}
		if (seq->steps[i].gap_after_ms > 0U && i + 1U < seq->step_count) {
			if (!sleep_interruptible_ms(st, seq->steps[i].gap_after_ms)) {
				(void)wuji_haptics_hw_stop_all(&st->hw);
				return 0;
			}
		}
	}
	return 0;
}

static void
exec_selftest(WujiHapticsState *st)
{
	/* Self-test sequence: Left 2x -> 300 ms -> Right 2x -> 300 ms -> Dual L+R */
	struct wuji_haptics_seq seq;
	if ((st->hw.ready_mask & WUJI_HAPT_CH_LEFT) != 0U &&
	    wuji_haptics_build_pattern(WUJI_HAPTIC_LEFT, &seq)) {
		(void)exec_sequence(st, &seq, 0);
		if (!sleep_interruptible_ms(st, 90U)) return;
		(void)exec_sequence(st, &seq, 0);
		if (!sleep_interruptible_ms(st, 300U)) return;
	}
	if ((st->hw.ready_mask & WUJI_HAPT_CH_RIGHT) != 0U &&
	    wuji_haptics_build_pattern(WUJI_HAPTIC_RIGHT, &seq)) {
		(void)exec_sequence(st, &seq, 0);
		if (!sleep_interruptible_ms(st, 90U)) return;
		(void)exec_sequence(st, &seq, 0);
		if (!sleep_interruptible_ms(st, 300U)) return;
	}
	if (wuji_haptics_build_pattern(WUJI_HAPTIC_IMPACT_HEAVY, &seq)) {
		(void)exec_sequence(st, &seq, 0);
	}
}

static void
haptics_worker_entry(void *param, wait_result_t)
{
	WujiHapticsState *st = static_cast<WujiHapticsState *>(param);
	for (;;) {
		IOLockLock(st->lock);
		while (!st->hasPendingStop && !st->hasPendingSelftest && !st->hasPendingSeq) {
			assert_wait((event_t)&gWakeTok, THREAD_UNINT);
			IOLockUnlock(st->lock);
			thread_block(THREAD_CONTINUE_NULL);
			IOLockLock(st->lock);
		}
		bool do_stop = st->hasPendingStop;
		bool do_test = st->hasPendingSelftest;
		bool do_seq  = st->hasPendingSeq;
		struct wuji_haptics_seq seq = st->pendingSeq;
		int8_t bal = st->pendingBalance;
		st->hasPendingStop     = false;
		st->hasPendingSelftest = false;
		st->hasPendingSeq      = false;
		if (!do_stop) {
			__atomic_store_n(&st->abortFlag, 0U, __ATOMIC_RELEASE);
		}
		IOLockUnlock(st->lock);

		if (do_stop) {
			(void)wuji_haptics_hw_stop_all(&st->hw);
			__atomic_store_n(&st->abortFlag, 0U, __ATOMIC_RELEASE);
			continue;
		}
		if (do_test) {
			exec_selftest(st);
			IOLockLock(st->lock);
			st->playedCount++;
			IOLockUnlock(st->lock);
			continue;
		}
		if (do_seq) {
			int rc = exec_sequence(st, &seq, bal);
			IOLockLock(st->lock);
			if (rc == 0) {
				st->playedCount++;
				st->lastExecErr = 0;
			} else {
				st->errCount++;
				st->lastExecErr = rc;
			}
			IOLockUnlock(st->lock);
		}
	}
}

static void
publish_ioservice_nub(WujiHapticsState *st)
{
	IOService *platform = IOService::getPlatform();
	if (!platform) {
		return;
	}
	IOService *svc = OSTypeAlloc(IOService);
	if (!svc || !svc->init()) {
		OSSafeReleaseNULL(svc);
		return;
	}
	svc->setName("WujiHaptics");
	svc->setProperty("device_type", "haptics");
	svc->setProperty("wuji-haptics-sysctl", "kern.wuji_haptics");
	svc->setProperty("wuji-haptics-mode", (unsigned long long)st->bootMode, 32U);
	svc->setProperty("wuji-haptics-channels", (unsigned long long)st->hw.ready_mask, 32U);
	svc->setProperty("left-chip-id", (unsigned long long)st->hw.left.chip_id, 32U);
	svc->setProperty("right-chip-id", (unsigned long long)st->hw.right.chip_id, 32U);
	svc->setProperty("wuji-haptics-max-boost-mv", (unsigned long long)WUJI_AW_BST_VOL_MAX_MV, 32U);

	if (svc->attach(platform)) {
		svc->registerService();
		st->nub = svc; /* retains ownership reference alongside platform */
	} else {
		svc->release();
	}
}

static void
start_cb(thread_call_param_t, thread_call_param_t)
{
	wuji_haptics_start();
}

static bool
caller_can_write_sysctl(void)
{
	kauth_cred_t cred = kauth_cred_get();
	if (cred && kauth_cred_issuser(cred) != 0) {
		return true;
	}
	if (IOCurrentTaskHasEntitlement("com.wuji.haptics.control") ||
	    IOCurrentTaskHasEntitlement("com.apple.private.audio.driver-host")) {
		return true;
	}
	return false;
}

static int
sysctl_wuji_haptics SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;

	if (req->newptr != USER_ADDR_NULL) {
		if (!caller_can_write_sysctl()) {
			return EPERM;
		}
		if (req->newlen == 0 || req->newlen >= 64) {
			return EINVAL;
		}
		char cmd[64];
		memset(cmd, 0, sizeof(cmd));
		int err = SYSCTL_IN(req, cmd, req->newlen);
		if (err != 0) {
			return err;
		}
		cmd[sizeof(cmd) - 1U] = '\0';
		char reply[192];
		int rc = wuji_haptics_cmd_fmt(cmd, reply, sizeof(reply));
		if (rc == -EPERM) {
			return EPERM;
		}
		if (rc == -EINVAL) {
			return EINVAL;
		}
		if (rc == -EBUSY) {
			return EBUSY;
		}
		if (rc == -ENODEV) {
			return ENODEV;
		}
		return (rc < 0) ? EIO : 0;
	}

	char status[256];
	size_t n = wuji_haptics_format_status(status, sizeof(status));
	return SYSCTL_OUT(req, status, n + 1U);
}

SYSCTL_PROC(_kern, OID_AUTO, wuji_haptics,
            CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            NULL, 0, sysctl_wuji_haptics, "A",
            "Wuji dual AW8693x haptics status and control");

} /* namespace */

extern "C" void
wuji_haptics_schedule_start(void)
{
	uint32_t mode = 0U;
	PE_parse_boot_argn("wuji-haptics", &mode, sizeof(mode));
	if (mode == 0U) {
		return; /* 100% inert: zero MMIO, zero threads, zero timers */
	}
	if (__atomic_exchange_n(&gSched, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	gStartCall = thread_call_allocate(start_cb, nullptr);
	if (gStartCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(kStartDelayMs, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gStartCall, dl);
	}
}

extern "C" void
wuji_haptics_start(void)
{
	uint32_t mode = 0U;
	PE_parse_boot_argn("wuji-haptics", &mode, sizeof(mode));
	if (mode == 0U) {
		return; /* Strictly inert when wuji-haptics=0/unset */
	}
	if (mode > 2U) {
		mode = 2U;
	}
	if (__atomic_exchange_n(&gStarted, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}

	WujiHapticsState *st = static_cast<WujiHapticsState *>(IOMallocZeroData(sizeof(WujiHapticsState)));
	if (!st) {
		return;
	}
	st->lock     = IOLockAlloc();
	st->bootMode = mode;
	wuji_haptics_budget_init(&st->budget);

	uint32_t play_arg = 0U;
	PE_parse_boot_argn("wuji-haptics-play", &play_arg, sizeof(play_arg));
	if (play_arg <= (uint32_t)WUJI_HAPT_PLAY_FORCE_CONT) {
		st->playMode = (enum wuji_haptics_play_mode)play_arg;
	} else {
		st->playMode = WUJI_HAPT_PLAY_AUTO_CONT;
	}

	if (!st->lock ||
	    !map_mmio(&st->gccWin,  WUJI_HAPT_GCC_PA, WUJI_HAPT_GCC_SIZE) ||
	    !map_mmio(&st->se6Win,  WUJI_HAPT_SE_PA,  WUJI_HAPT_SE_SIZE) ||
	    !map_mmio(&st->sdaWin,  WUJI_HAPT_TLMM_PA + (uint64_t)WUJI_HAPT_GPIO_SDA   * WUJI_HAPT_TLMM_PIN_STRIDE, WUJI_HAPT_TLMM_PIN_STRIDE) ||
	    !map_mmio(&st->sclWin,  WUJI_HAPT_TLMM_PA + (uint64_t)WUJI_HAPT_GPIO_SCL   * WUJI_HAPT_TLMM_PIN_STRIDE, WUJI_HAPT_TLMM_PIN_STRIDE) ||
	    !map_mmio(&st->rstLWin, WUJI_HAPT_TLMM_PA + (uint64_t)WUJI_HAPT_GPIO_RST_L * WUJI_HAPT_TLMM_PIN_STRIDE, WUJI_HAPT_TLMM_PIN_STRIDE) ||
	    !map_mmio(&st->rstRWin, WUJI_HAPT_TLMM_PA + (uint64_t)WUJI_HAPT_GPIO_RST_R * WUJI_HAPT_TLMM_PIN_STRIDE, WUJI_HAPT_TLMM_PIN_STRIDE)) {
		wuji_boot_log("wuji: haptics: MMIO map failed\r\n");
		unmap_all(st);
		if (st->lock) IOLockFree(st->lock);
		IOFreeData(st, sizeof(WujiHapticsState));
		return;
	}

	struct wuji_haptics_hw_ops hw_ops = {};
	hw_ops.gcc        = { (void *)(uintptr_t)st->gccWin.va,  mmio_rd32_cb, mmio_wr32_cb };
	hw_ops.se6        = { (void *)(uintptr_t)st->se6Win.va,  mmio_rd32_cb, mmio_wr32_cb };
	hw_ops.tlmm_sda   = { (void *)(uintptr_t)st->sdaWin.va,  mmio_rd32_cb, mmio_wr32_cb };
	hw_ops.tlmm_scl   = { (void *)(uintptr_t)st->sclWin.va,  mmio_rd32_cb, mmio_wr32_cb };
	hw_ops.tlmm_rst_l = { (void *)(uintptr_t)st->rstLWin.va, mmio_rd32_cb, mmio_wr32_cb };
	hw_ops.tlmm_rst_r = { (void *)(uintptr_t)st->rstRWin.va, mmio_rd32_cb, mmio_wr32_cb };
	hw_ops.delay_us   = kernel_delay_us_cb;
	hw_ops.delay_ctx  = nullptr;
	hw_ops.gcc_owner_word = nullptr; /* Use shared global wuji_gcc_52008_owner */

	wuji_haptics_hw_init_struct(&st->hw, &hw_ops);

	const bool read_only = (mode == 1U);
	int rc = wuji_haptics_hw_bringup(&st->hw, read_only);
	if (rc != 0) {
		wuji_boot_log("wuji: haptics: bringup(mode=%u) failed rc=%d (L=0x%04x R=0x%04x)\r\n",
		              (unsigned)mode, rc, (unsigned)st->hw.left.chip_id, (unsigned)st->hw.right.chip_id);
		unmap_all(st);
		IOLockFree(st->lock);
		IOFreeData(st, sizeof(WujiHapticsState));
		return;
	}

	st->hwReady = true;
	if (!read_only) {
		if (kernel_thread_start(haptics_worker_entry, st, &st->worker) == KERN_SUCCESS) {
			st->workerRunning = true;
			thread_deallocate(st->worker);
		}
	}

	publish_ioservice_nub(st);
	__atomic_store_n(&gState, st, __ATOMIC_RELEASE);

	wuji_boot_log("wuji: haptics: ready=%u mode=%u L=0x%04x(ram=%u) R=0x%04x(ram=%u) play=%u\r\n",
	              (unsigned)st->hw.ready_mask, (unsigned)st->bootMode,
	              (unsigned)st->hw.left.chip_id, st->hw.left.ram_loaded ? 1U : 0U,
	              (unsigned)st->hw.right.chip_id, st->hw.right.ram_loaded ? 1U : 0U,
	              (unsigned)st->playMode);

	if (!read_only && st->workerRunning) {
		uint32_t selftest = 0U;
		PE_parse_boot_argn("wuji-haptics-selftest", &selftest, sizeof(selftest));
		if (selftest != 0U) {
			IOLockLock(st->lock);
			st->hasPendingSelftest = true;
			IOLockUnlock(st->lock);
			thread_wakeup((event_t)&gWakeTok);
		}
	}
}

extern "C" int
wuji_haptics_trigger_pattern(enum wuji_haptic_pattern pat, int8_t balance)
{
	WujiHapticsState *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
	if (!st || !st->hwReady) {
		return -ENODEV;
	}
	if (st->bootMode < 2U || !st->workerRunning) {
		return -EPERM;
	}
	struct wuji_haptics_seq seq;
	if (!wuji_haptics_build_pattern(pat, &seq)) {
		return -EINVAL;
	}

	IOLockLock(st->lock);
	bool ok = wuji_haptics_budget_try_consume(&st->budget, now_ms(),
	                                          seq.total_active_ms, seq.total_wall_ms);
	if (ok) {
		st->pendingSeq     = seq;
		st->pendingBalance = balance;
		st->hasPendingSeq  = true;
	}
	IOLockUnlock(st->lock);

	if (!ok) {
		return -EBUSY;
	}
	thread_wakeup((event_t)&gWakeTok);
	return 0;
}

extern "C" void
wuji_haptics_stop_all(void)
{
	WujiHapticsState *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
	if (!st || !st->hwReady || st->bootMode < 2U) {
		return;
	}
	__atomic_store_n(&st->abortFlag, 1U, __ATOMIC_RELEASE);
	IOLockLock(st->lock);
	st->hasPendingSeq      = false;
	st->hasPendingSelftest = false;
	st->hasPendingStop     = true;
	IOLockUnlock(st->lock);
	thread_wakeup((event_t)&gWakeTok);
}

extern "C" size_t
wuji_haptics_format_status(char *buf, size_t cap)
{
	if (!buf || cap == 0U) {
		return 0U;
	}
	WujiHapticsState *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
	if (!st) {
		uint32_t mode = 0U;
		PE_parse_boot_argn("wuji-haptics", &mode, sizeof(mode));
		int n = snprintf(buf, cap, "v=2 mode=%u ready=0", (unsigned)mode);
		return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
	}

	IOLockLock(st->lock);
	int n = snprintf(buf, cap,
	    "v=2 mode=%u ready=%u L=%u(0x%04x,rev=0x%02x,ram=%u,glb=0x%02x,flt=%u) "
	    "R=%u(0x%04x,rev=0x%02x,ram=%u,glb=0x%02x,flt=%u) "
	    "play=%u bal=%d xfer=%u fail=%u played=%u throt=%u",
	    (unsigned)st->bootMode, (unsigned)st->hw.ready_mask,
	    st->hw.left.present ? 1U : 0U, (unsigned)st->hw.left.chip_id, (unsigned)st->hw.left.rev_id,
	    st->hw.left.ram_loaded ? 1U : 0U, (unsigned)st->hw.left.last_glbrd5, (unsigned)st->hw.left.fault_count,
	    st->hw.right.present ? 1U : 0U, (unsigned)st->hw.right.chip_id, (unsigned)st->hw.right.rev_id,
	    st->hw.right.ram_loaded ? 1U : 0U, (unsigned)st->hw.right.last_glbrd5, (unsigned)st->hw.right.fault_count,
	    (unsigned)st->playMode, (int)st->balance,
	    (unsigned)st->hw.i2c.xfer_count, (unsigned)st->hw.i2c.fail_count,
	    (unsigned)st->playedCount, (unsigned)st->budget.throttled_count);
	IOLockUnlock(st->lock);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" int
wuji_haptics_cmd_fmt(const char *arg, char *out, size_t cap)
{
	struct wuji_haptics_parsed_cmd parsed;
	if (!wuji_haptics_parse_cmd(arg, &parsed)) {
		if (out && cap > 0U) {
			snprintf(out, cap, "vib: invalid cmd");
		}
		return -EINVAL;
	}

	if (parsed.kind == WUJI_HAPT_CMD_STATUS) {
		(void)wuji_haptics_format_status(out, cap);
		return 0;
	}

	WujiHapticsState *st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
	if (!st || !st->hwReady) {
		if (out && cap > 0U) {
			snprintf(out, cap, "vib: not ready (set wuji-haptics=2)");
		}
		return -ENODEV;
	}

	if (parsed.kind == WUJI_HAPT_CMD_STOP) {
		wuji_haptics_stop_all();
		if (out && cap > 0U) {
			snprintf(out, cap, "vib: stop queued");
		}
		return 0;
	}

	if (parsed.kind == WUJI_HAPT_CMD_SET_PLAY) {
		IOLockLock(st->lock);
		st->playMode = parsed.play_mode;
		IOLockUnlock(st->lock);
		if (out && cap > 0U) {
			snprintf(out, cap, "vib: play_mode=%u", (unsigned)parsed.play_mode);
		}
		return 0;
	}

	if (parsed.kind == WUJI_HAPT_CMD_SET_BAL) {
		IOLockLock(st->lock);
		st->balance = parsed.balance;
		IOLockUnlock(st->lock);
		if (out && cap > 0U) {
			snprintf(out, cap, "vib: balance=%d", (int)parsed.balance);
		}
		return 0;
	}

	if (st->bootMode < 2U || !st->workerRunning) {
		if (out && cap > 0U) {
			snprintf(out, cap, "vib: read-only mode=%u (use wuji-haptics=2)", (unsigned)st->bootMode);
		}
		return -EPERM;
	}

	if (parsed.kind == WUJI_HAPT_CMD_SELFTEST) {
		IOLockLock(st->lock);
		bool ok = wuji_haptics_budget_try_consume(&st->budget, now_ms(), 90U, 350U);
		if (ok) {
			st->hasPendingSelftest = true;
		}
		IOLockUnlock(st->lock);
		if (!ok) {
			if (out && cap > 0U) snprintf(out, cap, "vib: throttled");
			return -EBUSY;
		}
		thread_wakeup((event_t)&gWakeTok);
		if (out && cap > 0U) snprintf(out, cap, "vib: selftest queued");
		return 0;
	}

	/* WUJI_HAPT_CMD_PATTERN */
	IOLockLock(st->lock);
	bool ok = wuji_haptics_budget_try_consume(&st->budget, now_ms(),
	                                          parsed.seq.total_active_ms,
	                                          parsed.seq.total_wall_ms);
	if (ok) {
		st->pendingSeq     = parsed.seq;
		st->pendingBalance = st->balance;
		st->hasPendingSeq  = true;
	}
	IOLockUnlock(st->lock);

	if (!ok) {
		if (out && cap > 0U) snprintf(out, cap, "vib: throttled");
		return -EBUSY;
	}
	thread_wakeup((event_t)&gWakeTok);
	if (out && cap > 0U) {
		snprintf(out, cap, "vib: queued %s (%u steps, %ums)",
		         wuji_haptics_pattern_name(parsed.seq.pattern),
		         (unsigned)parsed.seq.step_count,
		         (unsigned)parsed.seq.total_active_ms);
	}
	return 0;
}

extern "C" int
wuji_haptics_cmd(const char *arg)
{
	char out[256];
	out[0] = '\0';
	int rc = wuji_haptics_cmd_fmt(arg, out, sizeof(out));
	if (out[0] != '\0') {
		wuji_usb_log("%s\r\n", out);
	}
	return rc;
}
