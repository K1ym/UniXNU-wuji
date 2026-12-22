// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe) Hexagon ADSP Sensor Hub Driver:
//   - APPS SMMU 0x15000000 Stage-1 4K context bank for compute-cb@4 SIDs {0x1006, 0x1046, 0x1066, 0x1086}
//   - SM8850 FastRPC (SID_POS=56, CB_SID=6, PD_SENSORS=2) over GLINK "fastrpcglink-apps-dsp"
//   - SSCPACK1 archive (/private/var/wuji/sensors/pack.bin) + writable RAM overlay for apps_std
//   - QRTR v1 + Service Locator (instance 74) + QMI SNS (SVC 400) over GLINK "IPCRTR"
//   - Real ST LSM6DSV 6-axis IMU streaming into WujiAccelService + WujiGyroService
//
// Zero static C++ constructors; all runtime buffers are heap-allocated only when enabled.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <vm/memory_types.h>

extern "C" {
#include "wuji_accel_service.h"
#include "wuji_adsp_iface.h"
#include "wuji_adsp_pas_proto.h"
#include "wuji_fastrpc.h"
#include "wuji_qcom_qrtr.h"
#include "wuji_sensors_smmu.h"
#include "wuji_wcn_power.h"
#include "wuji_sensors_ssc.h"
#include "wuji_sns_imu.h"
#include "wuji_sscpack_fs.h"
}

extern "C" void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);

namespace {

constexpr uint32_t kQrtrLocalNode  = 1U;
constexpr uint32_t kServLocPort    = 1U;
constexpr uint32_t kSnsClientPort  = 2U;
constexpr size_t   kMaxPackBytes   = 4U * 1024U * 1024U;
constexpr uint32_t kSnsDefaultHz   = 25U;

/* Verified Wuji SM8850 Service Registry domain table (modem_a.img:/image/adsp*.jsn, all instance=74) */
static const char *const kAudioSvcs[] = { "avs/audio", nullptr };
static const QcomPdDomain kWujiDomains[] = {
	{ "msm/adsp/root_pd",    74U, nullptr    },
	{ "msm/adsp/sensor_pd",  74U, nullptr    },
	{ "msm/adsp/audio_pd",   74U, kAudioSvcs },
	{ "msm/adsp/ois_pd",     74U, nullptr    },
	{ "msm/adsp/charger_pd", 74U, nullptr    },
};

enum SnsStage {
	kSnsOff        = 0,
	kSnsChannels   = 1,
	kSnsPackLoaded = 2,
	kSnsSmmuReady  = 3,
	kSnsFrpcAttach = 4,
	kSnsFrpcListen = 5,
	kSnsSvc400Up   = 6,
	kSnsSuidFound  = 7,
	kSnsStreaming  = 8,
};

struct FrpcPending {
	IOLock   *lock;
	uint64_t  wantCtx;
	int32_t   retval;
	bool      waiting;
	bool      done;
};

struct QmiRxSlot {
	uint32_t len;
	uint8_t  data[WUJI_ADSP_MAX_MESSAGE];
};

constexpr unsigned kQmiRxSlots = 16U;

struct SnsRuntime {
	uint32_t snsMode;
	volatile int32_t  stage;
	volatile int32_t  lastErr;
	volatile uint32_t axisMask;

	/* GLINK channels */
	WujiAdspChannel  *ipcrtrCh;
	WujiAdspChannel  *fastrpcCh;
	volatile uint32_t ipcrtrUp;
	volatile uint32_t fastrpcUp;

	/* QRTR router + QMI indication ring */
	IOLock   *qrtrLock;
	QcomQrtr  qrtr;
	uint32_t  servlocReqs;
	uint32_t  servlocAns;
	uint32_t  sscNode;
	uint32_t  sscPort;
	volatile uint32_t sscReady;
	volatile uint32_t qmiWake;

	IOLock    *qmiRxLock;
	QmiRxSlot *qmiRxRing;   /* heap-allocated kQmiRxSlots */
	QmiRxSlot  qmiScratch;  /* qmiSnsThread dequeue buffer (off kernel stack) */
	uint32_t   qmiRxHead;
	uint32_t   qmiRxCount;
	uint32_t   qmiRxDrops;

	/* QMI SNS wire-level diagnostics */
	volatile uint32_t qmiTx;
	volatile uint32_t qmiRx;
	volatile uint32_t qmiRsp;
	volatile uint32_t qmiRspErr;
	volatile uint32_t qmiInd;
	volatile uint32_t qmiIndBytes;
	volatile uint32_t qmiLastMsg;
	volatile uint32_t qmiLastErr;
	volatile uint32_t qmiSuidEvt;
	volatile uint32_t qmiDrop;

	/* SSCPACK1 virtual FS */
	uint8_t          *packBuf;
	size_t            packSize;
	uint8_t          *overlayPool;
	struct wuji_sscfs sscfs;

	/* APPS SMMU + 2 MiB WC IOVA arena */
	IOMemoryMap               *smmuMap;
	volatile uint8_t          *smmuVa;
	struct wuji_sns_smmu_plan  smmuPlan;
	IOBufferMemoryDescriptor  *ptBuf;     /* 3 x 4 KiB L1/L2/L3 */
	IOBufferMemoryDescriptor  *arenaBuf;  /* 2 MiB contiguous DMA arena */
	IOMemoryMap               *arenaWcMap;
	uint8_t                   *arenaWcVa;

	/* FastRPC state */
	FrpcPending          frpcWait;
	struct wuji_fastrpc  rpc;
	uint8_t             *revInBuf;
	uint8_t             *revOutBuf;
	volatile int32_t     lastAttachRv;
	volatile int32_t     lastInit2Rv;

	/* QMI SNS discovered SUIDs & streaming state */
	uint16_t             qmiTxn;
	struct wuji_ssc_suid suidAccel;
	struct wuji_ssc_suid suidGyro;
	struct wuji_ssc_suid suidAls;
	struct wuji_ssc_suid suidHall;
	struct wuji_ssc_suid suidMag;
	volatile uint32_t    wantAccelHz;
	volatile uint32_t    wantGyroHz;
	volatile uint32_t    curAccelHz;
	volatile uint32_t    curGyroHz;
	volatile uint32_t    rateDirty;

	/* Live telemetry & hysteresis filter */
	struct wuji_sns_orient_filter orientFilter;
	volatile uint32_t accelSamples;
	volatile uint32_t gyroSamples;
	volatile uint32_t orientChanges;
	volatile int32_t  lastAx, lastAy, lastAz;
	volatile int32_t  lastGx, lastGy, lastGz;
};

/* Tiny static footprint (< 32 bytes in __DATA) */
volatile uint32_t gSnsStartOnce = 0U;
volatile uint32_t gSnsAxisMask  = 0U;
SnsRuntime       *gSns          = nullptr;

void
cleanInvalRange(const void *va, size_t bytes)
{
	uint64_t ctr = 0ULL;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = static_cast<uintptr_t>(4U) << ((ctr >> 16) & 15U);
	if (line == 0U || line > 4096U) line = 64U;
	uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~(line - 1U);
	const uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
	for (; p < end; p += line) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

uint32_t
smmuRd32(void *ctx, uint32_t off)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(rt->smmuVa + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

void
smmuWr32(void *ctx, uint32_t off, uint32_t val)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	*reinterpret_cast<volatile uint32_t *>(rt->smmuVa + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

void
smmuDelayUs(void *ctx, uint32_t us)
{
	(void)ctx;
	IODelay(us);
}

/* --- Load /private/var/wuji/sensors/pack.bin via BSD VFS --- */
bool
loadSscPackFromVfs(SnsRuntime *rt)
{
	static const char *const kPaths[] = {
		"/private/var/wuji/sensors/pack.bin",
		"/private/var/ngpu/sensors/pack.bin",
	};
	vfs_context_t vctx = vfs_context_kernel();

	/* Retry up to 45 s (90 x 500 ms) while /private/var & ngpu addon finish unpacking.
	 * Keep full file read + SSCPACK1 validation inside the retry loop so a non-atomic
	 * mid-write pack.bin is freed and retried cleanly until complete. */
	for (unsigned attempt = 0U; attempt < 90U; ++attempt) {
		for (unsigned p = 0U; p < 2U; ++p) {
			vnode_t vp = NULLVP;
			if (vnode_open(kPaths[p], FREAD, 0, 0, &vp, vctx) != 0) {
				continue;
			}
			struct vnode_attr va;
			VATTR_INIT(&va);
			VATTR_WANTED(&va, va_data_size);
			size_t fileSize = 0U;
			bool sizeOk = (vnode_getattr(vp, &va, vctx) == 0 &&
			               VATTR_IS_SUPPORTED(&va, va_data_size) &&
			               va.va_data_size >= WUJI_SSCPACK_HEADER_BYTES &&
			               va.va_data_size <= kMaxPackBytes);
			if (sizeOk) {
				fileSize = (size_t)va.va_data_size;
			}
			uint8_t *buf = sizeOk ? static_cast<uint8_t *>(IOMallocData(fileSize)) : nullptr;
			if (!buf) {
				vnode_close(vp, FREAD, vctx);
				continue;
			}

			size_t done = 0U;
			bool ok = true;
			while (done < fileSize) {
				const int want = (fileSize - done > (1U << 20)) ? (1 << 20) : (int)(fileSize - done);
				int resid = want;
				int err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf + done), want, (off_t)done,
				                  UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(vctx), &resid, vfs_context_proc(vctx));
				if (err != 0 || resid == want) {
					ok = false;
					break;
				}
				done += (size_t)(want - resid);
			}
			vnode_close(vp, FREAD, vctx);

			if (ok && done == fileSize &&
			    wuji_sscfs_init(&rt->sscfs, buf, fileSize, rt->overlayPool, WUJI_SSCPACK_OVERLAY_POOL_SZ) == 0) {
				rt->packBuf  = buf;
				rt->packSize = fileSize;
				return true;
			}
			IOFreeData(buf, fileSize);
		}
		if (attempt + 1U < 90U) {
			IOSleep(500);
		}
	}
	return false;
}

/* --- APPS SMMU 0x15000000 Setup for compute-cb@4 SIDs {0x1006, 0x1046, 0x1066, 0x1086} --- */
int
setupSensorsSmmu(SnsRuntime *rt)
{
	IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)WUJI_SMMU_PA_BASE,
	                                                (IOByteCount)WUJI_SMMU_MAP_SIZE);
	rt->smmuMap = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (mem) mem->release();
	if (!rt->smmuMap) return -ENOMEM;
	rt->smmuVa = reinterpret_cast<volatile uint8_t *>(rt->smmuMap->getVirtualAddress());

	/* Allocate 3 x 4 KiB page tables (L1, L2, L3) and 2 MiB contiguous DMA arena strictly below 36-bit PA */
	constexpr uint64_t kSmmu36Mask = ((UINT64_C(1) << 36) - 1ULL) & ~0xFFFULL; /* 0x0000000FFFFFF000 */
	const IOOptionBits dmaOpts = (IOOptionBits)kIODirectionInOut |
	                             (IOOptionBits)kIOMemoryMapperNone |
	                             (IOOptionBits)kIOMemoryPhysicallyContiguous;
	rt->ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, dmaOpts, 3U * 4096U, kSmmu36Mask);
	rt->arenaBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, dmaOpts, WUJI_SNS_IOVA_SIZE, kSmmu36Mask);
	if (!rt->ptBuf || !rt->arenaBuf ||
	    rt->ptBuf->prepare() != kIOReturnSuccess ||
	    rt->arenaBuf->prepare() != kIOReturnSuccess) {
		return -ENOMEM;
	}

	uint8_t *ptVa    = static_cast<uint8_t *>(rt->ptBuf->getBytesNoCopy());
	uint8_t *arenaWb = static_cast<uint8_t *>(rt->arenaBuf->getBytesNoCopy());
	IOByteCount ptLen = 0, arenaLen = 0;
	const uint64_t l1Pa    = rt->ptBuf->getPhysicalSegment(0U, &ptLen, kIOMemoryMapperNone);
	const uint64_t l2Pa    = l1Pa + 4096ULL;
	const uint64_t l3Pa    = l1Pa + 8192ULL;
	const uint64_t arenaPa = rt->arenaBuf->getPhysicalSegment(0U, &arenaLen, kIOMemoryMapperNone);
	if (!l1Pa || (l1Pa & 0xFFFULL) || ptLen < 3U * 4096U ||
	    !arenaPa || (arenaPa & 0xFFFULL) || arenaLen < WUJI_SNS_IOVA_SIZE) {
		return -ENOMEM;
	}

	/* Zero, clean+invalidate WB alias, and switch arena pages to Normal-NC (VM_WIMG_WCOMB)
	 * to match the SMMU Stage-1 MAIR0=0x44 Normal-NC leaf PTEs. */
	bzero(arenaWb, WUJI_SNS_IOVA_SIZE);
	cleanInvalRange(arenaWb, WUJI_SNS_IOVA_SIZE);
	for (uint64_t off = 0ULL; off < WUJI_SNS_IOVA_SIZE; off += 4096ULL) {
		pmap_set_cache_attributes((ppnum_t)((arenaPa + off) >> 12), VM_WIMG_WCOMB);
	}

	rt->arenaWcMap = rt->arenaBuf->createMappingInTask(kernel_task, 0,
	                                                   kIOMapAnywhere | kIOMapWriteCombineCache);
	if (!rt->arenaWcMap) return -ENOMEM;
	rt->arenaWcVa = reinterpret_cast<uint8_t *>(rt->arenaWcMap->getVirtualAddress());

	int rc = wuji_sns_smmu_build_pt(
		reinterpret_cast<uint64_t *>(ptVa + 0U),    l1Pa,
		reinterpret_cast<uint64_t *>(ptVa + 4096U), l2Pa,
		reinterpret_cast<uint64_t *>(ptVa + 8192U), l3Pa,
		arenaPa, WUJI_SNS_IOVA_SIZE);
	if (rc != WUJI_SNS_SMMU_OK) return rc;
	cleanInvalRange(ptVa, 3U * 4096U);

	struct wuji_sns_smmu_io io = { rt, smmuRd32, smmuWr32, smmuDelayUs };
	if (wuji_apps_smmu_lock() != 0) return -ENOMEM;
	rc = wuji_sns_smmu_plan(&io, &rt->smmuPlan);
	if (rc == WUJI_SNS_SMMU_OK) {
		rc = wuji_sns_smmu_commit(&io, &rt->smmuPlan, l1Pa);
	}
	wuji_apps_smmu_unlock();
	if (rc != WUJI_SNS_SMMU_OK) return rc;

	wuji_boot_log("wuji: sns: SMMU CB=%u ASID=%u SMRs=[%u,%u,%u,%u] arena=0x%llx->0x%x\r\n",
	              rt->smmuPlan.cb, rt->smmuPlan.asid,
	              rt->smmuPlan.smr_slots[0], rt->smmuPlan.smr_slots[1],
	              rt->smmuPlan.smr_slots[2], rt->smmuPlan.smr_slots[3],
	              (unsigned long long)arenaPa, WUJI_SNS_IOVA_BASE);
	return 0;
}

/* --- GLINK "IPCRTR" Callbacks (runs on ADSP thread, non-blocking) --- */
int
qrtrSendCb(void *ctx, const uint8_t *packet, uint32_t length)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !rt->ipcrtrCh) return -1;
	return (wuji_adsp_send(rt->ipcrtrCh, packet, length) == 0) ? 0 : -1;
}

void
servlocReceiveCb(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                 const uint8_t *data, uint32_t length)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	rt->servlocReqs++;
	uint8_t answer[512];
	const uint32_t n = qcom_servloc_answer(kWujiDomains,
	                                       (unsigned)(sizeof(kWujiDomains) / sizeof(kWujiDomains[0])),
	                                       data, length, answer, sizeof(answer));
	if (n > 0U && qcom_qrtr_send_data(q, port, node, from, answer, n) == 0) {
		rt->servlocAns++;
	}
}

void
snsClientReceiveCb(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                   const uint8_t *data, uint32_t length)
{
	(void)q; (void)port; (void)node; (void)from;
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !rt->qmiRxLock || !rt->qmiRxRing) {
		return;
	}
	if (length == 0U || length > WUJI_ADSP_MAX_MESSAGE) {
		__atomic_fetch_add(&rt->qmiDrop, 1U, __ATOMIC_RELAXED);
		return;
	}
	IOLockLock(rt->qmiRxLock);
	if (rt->qmiRxCount < kQmiRxSlots) {
		QmiRxSlot &sl = rt->qmiRxRing[(rt->qmiRxHead + rt->qmiRxCount) % kQmiRxSlots];
		memcpy(sl.data, data, length);
		sl.len = length;
		rt->qmiRxCount++;
		__atomic_fetch_add(&rt->qmiRx, 1U, __ATOMIC_RELAXED);
	} else {
		rt->qmiRxDrops++;
		__atomic_fetch_add(&rt->qmiDrop, 1U, __ATOMIC_RELAXED);
	}
	IOLockUnlock(rt->qmiRxLock);
	__atomic_store_n(&rt->qmiWake, 1U, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->qmiWake);
}

void
ipcrtrStateCb(void *ctx, int up)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !rt->qrtrLock) return;
	__atomic_store_n(&rt->ipcrtrUp, up ? 1U : 0U, __ATOMIC_RELEASE);
	IOLockLock(rt->qrtrLock);
	if (up) {
		rt->qrtr.hello_sent     = 0U;
		rt->qrtr.hello_received = 0U;
		rt->qrtr.remote_count   = 0U;
		rt->qrtr.remote_node    = QCOM_QRTR_NODE_BROADCAST;
		qcom_qrtr_start(&rt->qrtr);
	}
	IOLockUnlock(rt->qrtrLock);
	__atomic_store_n(&rt->qmiWake, 1U, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->qmiWake);
}

void
ipcrtrReceiveCb(void *ctx, const uint8_t *data, uint32_t length)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !rt->qrtrLock) return;
	IOLockLock(rt->qrtrLock);
	(void)qcom_qrtr_receive(&rt->qrtr, data, length);
	const int idx = qcom_qrtr_find_remote(&rt->qrtr, WUJI_SNS_CLIENT_SVC_ID);
	if (idx >= 0) {
		const uint32_t node = rt->qrtr.remote[idx].node;
		const uint32_t port = rt->qrtr.remote[idx].port;
		const bool wasReady = (__atomic_load_n(&rt->sscReady, __ATOMIC_ACQUIRE) != 0U);
		if (!wasReady || rt->sscNode != node || rt->sscPort != port) {
			rt->sscNode = node;
			rt->sscPort = port;
			__atomic_store_n(&rt->sscReady, 1U, __ATOMIC_RELEASE);
			__atomic_store_n(&rt->qmiWake, 1U, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&rt->qmiWake);
		}
	}
	IOLockUnlock(rt->qrtrLock);
}

/* --- GLINK "fastrpcglink-apps-dsp" Callbacks --- */
void
fastrpcStateCb(void *ctx, int up)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt) return;
	__atomic_store_n(&rt->fastrpcUp, up ? 1U : 0U, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->fastrpcUp);
}

void
fastrpcReceiveCb(void *ctx, const uint8_t *data, uint32_t length)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !rt->frpcWait.lock) return;
	struct wuji_fastrpc_rsp rsp;
	if (wuji_fastrpc_parse_rsp(data, length, &rsp) != 0) return;
	/* Ignore v2 early-wakeup hints (version==2, rsp_flags==1); wait for completion. */
	if (rsp.is_early_wakeup) return;

	IOLockLock(rt->frpcWait.lock);
	if (rt->frpcWait.waiting && wuji_fastrpc_ctx_matches(rsp.ctx, rt->frpcWait.wantCtx)) {
		rt->frpcWait.retval = rsp.retval;
		rt->frpcWait.done   = true;
		IOLockWakeup(rt->frpcWait.lock, &rt->frpcWait.done, true);
	}
	IOLockUnlock(rt->frpcWait.lock);
}

int
fastrpcXchg(void *ctx, const struct wuji_fastrpc_msg *msg, int32_t *dsp_retval)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !rt->fastrpcCh || !rt->frpcWait.lock) return -ENODEV;

	IOLockLock(rt->frpcWait.lock);
	rt->frpcWait.wantCtx = msg->ctx;
	rt->frpcWait.retval  = -1;
	rt->frpcWait.waiting = true;
	rt->frpcWait.done    = false;
	IOLockUnlock(rt->frpcWait.lock);

	if (wuji_adsp_send(rt->fastrpcCh, msg, (uint32_t)sizeof(*msg)) != 0) {
		IOLockLock(rt->frpcWait.lock);
		rt->frpcWait.waiting = false;
		IOLockUnlock(rt->frpcWait.lock);
		return -EIO;
	}

	/* adsp_listener[1]_next2 blocks indefinitely until DSP requests a file; others timeout in 5 s */
	const bool isListenerNext2 =
	    (msg->handle == WUJI_FRPC_HDL_LISTENER1 && msg->sc == WUJI_FRPC_SC_LISTENER1_NEXT2) ||
	    (msg->handle == WUJI_FASTRPC_HDL_LISTENER && msg->sc == WUJI_FRPC_SC_LISTENER_NEXT2);
	const uint32_t timeoutMs = isListenerNext2 ? (60U * 1000U) : 5000U;
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);

	IOLockLock(rt->frpcWait.lock);
	while (!rt->frpcWait.done) {
		int wr = IOLockSleepDeadline(rt->frpcWait.lock, &rt->frpcWait.done, deadline, THREAD_UNINT);
		if (wr == THREAD_TIMED_OUT && !rt->frpcWait.done) {
			rt->frpcWait.waiting = false;
			IOLockUnlock(rt->frpcWait.lock);
			return -ETIMEDOUT;
		}
	}
	const int32_t rv = rt->frpcWait.retval;
	rt->frpcWait.waiting = false;
	IOLockUnlock(rt->frpcWait.lock);

	if (dsp_retval) *dsp_retval = rv;
	return 0;
}

/* --- Rate callbacks from WujiAccelService & WujiGyroService --- */
uint32_t
intervalUsToHz(uint32_t iv_us)
{
	if (iv_us == 0U) return 0U;
	uint32_t hz = 1000000U / iv_us;
	if (hz < 10U) hz = 10U;
	if (hz > 200U) hz = 200U;
	return hz;
}

void
accelRateChangedCb(void *ctx, uint32_t interval_us)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt) return;
	__atomic_store_n(&rt->wantAccelHz, intervalUsToHz(interval_us), __ATOMIC_RELEASE);
	__atomic_store_n(&rt->rateDirty, 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&rt->qmiWake, 1U, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->qmiWake);
}

void
gyroRateChangedCb(void *ctx, uint32_t interval_us)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt) return;
	__atomic_store_n(&rt->wantGyroHz, intervalUsToHz(interval_us), __ATOMIC_RELEASE);
	__atomic_store_n(&rt->rateDirty, 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&rt->qmiWake, 1U, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->qmiWake);
}

/* --- QMI SNS Indication Handlers --- */
void
onSuidFound(void *ctx, const char *dtype, struct wuji_ssc_suid suid)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || !dtype || !wuji_ssc_suid_valid(suid)) return;
	__atomic_fetch_add(&rt->qmiSuidEvt, 1U, __ATOMIC_RELAXED);
	if (strcmp(dtype, "accel") == 0 && !wuji_ssc_suid_valid(rt->suidAccel)) {
		rt->suidAccel = suid;
		wuji_boot_log("wuji: sns: SUID accel = %016llx:%016llx\r\n",
		              (unsigned long long)suid.hi, (unsigned long long)suid.lo);
	} else if (strcmp(dtype, "gyro") == 0 && !wuji_ssc_suid_valid(rt->suidGyro)) {
		rt->suidGyro = suid;
		wuji_boot_log("wuji: sns: SUID gyro  = %016llx:%016llx\r\n",
		              (unsigned long long)suid.hi, (unsigned long long)suid.lo);
	} else if (strcmp(dtype, "ambient_light") == 0 && !wuji_ssc_suid_valid(rt->suidAls)) {
		rt->suidAls = suid;
	} else if (strcmp(dtype, "hall") == 0 && !wuji_ssc_suid_valid(rt->suidHall)) {
		rt->suidHall = suid;
	} else if (strcmp(dtype, "mag") == 0 && !wuji_ssc_suid_valid(rt->suidMag)) {
		rt->suidMag = suid;
	}
	if (wuji_ssc_suid_valid(rt->suidAccel) && __atomic_load_n(&rt->stage, __ATOMIC_ACQUIRE) < kSnsSuidFound) {
		__atomic_store_n(&rt->stage, kSnsSuidFound, __ATOMIC_RELEASE);
	}
}

void
onSensorSample(void *ctx, struct wuji_ssc_suid suid, uint64_t ts,
               const uint32_t data_f32[3], uint32_t count, uint32_t status)
{
	(void)status;
	SnsRuntime *rt = static_cast<SnsRuntime *>(ctx);
	if (!rt || count < 3U) return;

	const uint32_t mask = __atomic_load_n(&gSnsAxisMask, __ATOMIC_RELAXED);
	if (wuji_ssc_suid_valid(rt->suidAccel) && wuji_ssc_suid_eq(suid, rt->suidAccel)) {
		int32_t fx = 0, fy = 0, fz = 0;
		wuji_sns_transform_accel_fixed16(data_f32, mask, &fx, &fy, &fz);
		__atomic_store_n(&rt->lastAx, fx, __ATOMIC_RELAXED);
		__atomic_store_n(&rt->lastAy, fy, __ATOMIC_RELAXED);
		__atomic_store_n(&rt->lastAz, fz, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rt->accelSamples, 1U, __ATOMIC_RELAXED);

		bool changed = false;
		const int32_t ori = wuji_sns_orient_update(&rt->orientFilter, fx, fy, fz, &changed);
		if (changed) {
			__atomic_fetch_add(&rt->orientChanges, 1U, __ATOMIC_RELAXED);
			wuji_accel_set_live_orient((int)ori);
		}
		/* Feed live gravity into WujiAccelService (both full Q16.16 and milli-G compatibility) */
		if (rt->snsMode >= 2U) {
			wuji_accel_push_live_fixed16(fx, fy, fz, ts);
			if (__atomic_load_n(&rt->stage, __ATOMIC_ACQUIRE) < kSnsStreaming) {
				__atomic_store_n(&rt->stage, kSnsStreaming, __ATOMIC_RELEASE);
			}
		}
	} else if (wuji_ssc_suid_valid(rt->suidGyro) && wuji_ssc_suid_eq(suid, rt->suidGyro)) {
		int32_t gx = 0, gy = 0, gz = 0;
		wuji_sns_transform_gyro_fixed16(data_f32, mask, &gx, &gy, &gz);
		__atomic_store_n(&rt->lastGx, gx, __ATOMIC_RELAXED);
		__atomic_store_n(&rt->lastGy, gy, __ATOMIC_RELAXED);
		__atomic_store_n(&rt->lastGz, gz, __ATOMIC_RELAXED);
		__atomic_fetch_add(&rt->gyroSamples, 1U, __ATOMIC_RELAXED);
		if (rt->snsMode >= 2U) {
			wuji_gyro_push_live_fixed16(gx, gy, gz, ts);
		}
	}
}

void
sendQmiReq(SnsRuntime *rt, const uint8_t *qmi, uint32_t len)
{
	if (!rt || !rt->qrtrLock || len == 0U || !__atomic_load_n(&rt->sscReady, __ATOMIC_ACQUIRE)) {
		return;
	}
	IOLockLock(rt->qrtrLock);
	int qrc = qcom_qrtr_send_data(&rt->qrtr, kSnsClientPort, rt->sscNode, rt->sscPort, qmi, len);
	IOLockUnlock(rt->qrtrLock);
	if (qrc == 0) {
		__atomic_fetch_add(&rt->qmiTx, 1U, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&rt->qmiDrop, 1U, __ATOMIC_RELAXED);
	}
}

void
applySensorRates(SnsRuntime *rt)
{
	uint8_t qmi[256];
	if (wuji_ssc_suid_valid(rt->suidAccel)) {
		const uint32_t want = __atomic_load_n(&rt->wantAccelHz, __ATOMIC_ACQUIRE);
		if (want != rt->curAccelHz) {
			uint32_t n = (want > 0U)
				? wuji_ssc_build_sensor_config(++rt->qmiTxn, rt->suidAccel, want,
				                               WUJI_SSC_DELIVERY_NO_WAKEUP, qmi, sizeof(qmi))
				: wuji_ssc_build_disable_req(++rt->qmiTxn, rt->suidAccel, qmi, sizeof(qmi));
			if (n > 0U) {
				sendQmiReq(rt, qmi, n);
				rt->curAccelHz = want;
			}
		}
	}
	if (wuji_ssc_suid_valid(rt->suidGyro)) {
		const uint32_t want = __atomic_load_n(&rt->wantGyroHz, __ATOMIC_ACQUIRE);
		if (want != rt->curGyroHz) {
			uint32_t n = (want > 0U)
				? wuji_ssc_build_sensor_config(++rt->qmiTxn, rt->suidGyro, want,
				                               WUJI_SSC_DELIVERY_NO_WAKEUP, qmi, sizeof(qmi))
				: wuji_ssc_build_disable_req(++rt->qmiTxn, rt->suidGyro, qmi, sizeof(qmi));
			if (n > 0U) {
				sendQmiReq(rt, qmi, n);
				rt->curGyroHz = want;
			}
		}
	}
}

/* --- Worker Thread 1: FastRPC Reverse-RPC Listener (SM8850 SID_POS=56, SID=6, PD=2) --- */
void
fastrpcThread(void *arg, wait_result_t)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(arg);
	thread_set_thread_name(current_thread(), "wuji-sns-frpc");

	if (wuji_adsp_wait_ready(180000U) != 0) {
		rt->lastErr = -ETIMEDOUT;
		wuji_boot_log("wuji: sns: fastrpc timed out waiting for ADSP (180s)\r\n");
		return;
	}

	/* Load SSCPACK1 archive (optional: continues with RAM overlay if pack.bin not staged yet) */
	if (loadSscPackFromVfs(rt)) {
		__atomic_store_n(&rt->stage, kSnsPackLoaded, __ATOMIC_RELEASE);
		wuji_boot_log("wuji: sns: loaded SSCPACK1 (%u bytes, %u entries)\r\n",
		              (unsigned)rt->packSize, (unsigned)rt->sscfs.entry_count);
	} else {
		(void)wuji_sscfs_init(&rt->sscfs, nullptr, 0U, rt->overlayPool, WUJI_SSCPACK_OVERLAY_POOL_SZ);
		wuji_boot_log("wuji: sns: /private/var/wuji/sensors/pack.bin not found (overlay-only)\r\n");
	}

	/* Setup APPS SMMU 0x15000000 + 2 MiB WC IOVA arena */
	int rc = setupSensorsSmmu(rt);
	if (rc != 0) {
		rt->lastErr = rc;
		wuji_boot_log("wuji: sns: SMMU setup failed rc=%d\r\n", rc);
		return;
	}
	__atomic_store_n(&rt->stage, kSnsSmmuReady, __ATOMIC_RELEASE);

	if (wuji_fastrpc_init(&rt->rpc, rt->arenaWcVa, WUJI_SNS_IOVA_BASE, WUJI_SNS_IOVA_SIZE,
	                      fastrpcXchg, rt, &rt->sscfs) != 0) {
		rt->lastErr = -EINVAL;
		return;
	}

	/* Wait up to 15 s for GLINK "fastrpcglink-apps-dsp" channel UP */
	for (unsigned w = 0U; w < 150U && !__atomic_load_n(&rt->fastrpcUp, __ATOMIC_ACQUIRE); ++w) {
		IOSleep(100);
	}
	if (!__atomic_load_n(&rt->fastrpcUp, __ATOMIC_ACQUIRE)) {
		rt->lastErr = -ETIMEDOUT;
		return;
	}

	/* INIT_ATTACH (handle=1, sc=0x00010000, in[0]=tgid, msg.pid=0, PD=2) */
	int32_t rv = -1;
	unsigned attachAttempt = 0U;
	for (unsigned attempt = 0U; attempt < 30U; ++attempt) {
		attachAttempt = attempt + 1U;
		rc = wuji_fastrpc_init_attach(&rt->rpc, &rv);
		rt->lastAttachRv = rv;
		if (rc == 0 && rv == 0) break;
		IOSleep(500);
	}
	if (rc != 0 || rv != 0) {
		rt->lastErr = (rc != 0) ? rc : rv;
		wuji_boot_log("wuji: sns: FastRPC INIT_ATTACH(PD=2) failed rc=%d rv=0x%x\r\n", rc, (unsigned)rv);
		return;
	}
	__atomic_store_n(&rt->stage, kSnsFrpcAttach, __ATOMIC_RELEASE);
	wuji_boot_log("wuji: sns: FastRPC INIT_ATTACH(PD=2) ok (try=%u)\r\n", attachAttempt);

	/* Stock libadsprpc.so order: adsp_listener[1]_init2 FIRST, then adsp_default_listener[1]_register */
	rc = wuji_fastrpc_listener_init2(&rt->rpc, &rv);
	rt->lastInit2Rv = rv;
	if (rc != 0 || rv != 0) {
		rt->lastErr = (rc != 0) ? rc : rv;
		wuji_boot_log("wuji: sns: FastRPC listener init2 failed rc=%d rv=0x%x\r\n", rc, (unsigned)rv);
		return;
	}
	wuji_boot_log("wuji: sns: FastRPC %s (hdl=%u) init2 ok\r\n",
	              rt->rpc.use_listener1 ? "adsp_listener1" : "adsp_listener",
	              rt->rpc.use_listener1 ? WUJI_FRPC_HDL_LISTENER1 : WUJI_FASTRPC_HDL_LISTENER);
	rc = wuji_fastrpc_register_default_listener(&rt->rpc, &rv);
	if (rc != 0 || rv != 0) {
		rt->lastErr = (rc != 0) ? rc : rv;
		wuji_boot_log("wuji: sns: FastRPC register_default_listener failed rc=%d rv=0x%x\r\n", rc, (unsigned)rv);
		return;
	}
	__atomic_store_n(&rt->stage, kSnsFrpcListen, __ATOMIC_RELEASE);
	wuji_boot_log("wuji: sns: FastRPC sensor_pd listener active (%s hdl=%u, def_listener_hdl=0x%x, SID=6 @ bit 56)\r\n",
	              rt->rpc.use_listener1 ? "adsp_listener1" : "adsp_listener",
	              rt->rpc.use_listener1 ? WUJI_FRPC_HDL_LISTENER1 : WUJI_FASTRPC_HDL_LISTENER,
	              (unsigned)rt->rpc.def_listener_hdl);
	/* Wake qmiSnsThread so it refreshes SUID queries once sensor_pd loads SSCPACK1 configs */
	__atomic_store_n(&rt->qmiWake, 1U, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->qmiWake);

	/* Reverse-RPC service loop serving remotectl + apps_std (initial prevRes = -1 per libadsprpc) */
	uint32_t prevCtx = 0U;
	int32_t  prevRes = -1;
	uint32_t prevOutLen = 0U;
	for (;;) {
		uint32_t ctx = 0U, hdl = 0U, sc = 0U, inLen = 0U;
		rc = wuji_fastrpc_listener_next2(&rt->rpc, prevCtx, prevRes,
		                                 rt->revOutBuf, prevOutLen,
		                                 &ctx, &hdl, &sc,
		                                 rt->revInBuf, WUJI_FRPC_INBUFS_MAX, &inLen, &rv);
		if (rc == 0 && rv == WUJI_FRPC_AEE_EINTERRUPTED) {
			/* libsdsprpc.so:54a30: AEE_EINTERRUPTED (0x2e) resets state and retries cleanly */
			prevCtx = 0U; prevRes = -1; prevOutLen = 0U;
			continue;
		}
		if (rc == -ETIMEDOUT) {
			prevCtx = 0U; prevRes = -1; prevOutLen = 0U;
			continue;
		}
		if (rc != 0 || rv != 0) {
			IOSleep(100);
			prevCtx = 0U; prevRes = -1; prevOutLen = 0U;
			continue;
		}
		prevOutLen = 0U;
		prevRes = wuji_fastrpc_dispatch_reverse(&rt->rpc, hdl, sc,
		                                        rt->revInBuf, inLen,
		                                        rt->revOutBuf, WUJI_FRPC_OUTBUFS_MAX, &prevOutLen);
		prevCtx = ctx;
	}
}

/* --- Worker Thread 2: QRTR / QMI SNS (SVC 400) Discovery & Streaming --- */
void
qmiSnsThread(void *arg, wait_result_t)
{
	SnsRuntime *rt = static_cast<SnsRuntime *>(arg);
	thread_set_thread_name(current_thread(), "wuji-sns-qmi");

	if (wuji_adsp_wait_ready(180000U) != 0) {
		wuji_boot_log("wuji: sns: qmi timed out waiting for ADSP (180s)\r\n");
		return;
	}

	/* Wait up to 90 s for QRTR NEW_SERVER advertising SNS_CLIENT_SVC_ID = 400 (0x190)
	 * so fastrpcThread has ample headroom to load pack.bin and attach sensor_pd. */
	for (unsigned w = 0U; w < 900U && !__atomic_load_n(&rt->sscReady, __ATOMIC_ACQUIRE); ++w) {
		IOSleep(100);
	}
	if (!__atomic_load_n(&rt->sscReady, __ATOMIC_ACQUIRE)) {
		wuji_boot_log("wuji: sns: QRTR SVC 400 (0x190) not advertised within 90s\r\n");
		return;
	}
	if (__atomic_load_n(&rt->stage, __ATOMIC_ACQUIRE) < kSnsSvc400Up) {
		__atomic_store_n(&rt->stage, kSnsSvc400Up, __ATOMIC_RELEASE);
	}
	wuji_boot_log("wuji: sns: QRTR SVC 400 ready at %u:%u\r\n", rt->sscNode, rt->sscPort);

	/* Query SUIDs for Wuji LSM6DSV core IMU + companion SSC sensors */
	static const char *const kSensorTypes[] = { "accel", "gyro", "ambient_light", "hall", "mag" };
	for (unsigned i = 0U; i < 5U; ++i) {
		uint8_t req[160];
		uint32_t n = wuji_ssc_build_suid_req(++rt->qmiTxn, kSensorTypes[i], true, true, req, sizeof(req));
		if (n > 0U) sendQmiReq(rt, req, n);
	}

	/* Hook dynamic ReportInterval callbacks from WujiAccelService & WujiGyroService */
	wuji_accel_set_rate_cb(accelRateChangedCb, rt);
	wuji_gyro_set_rate_cb(gyroRateChangedCb, rt);

	static const struct wuji_ssc_ind_cbs kCbs = { onSuidFound, onSensorSample };
	uint64_t nextSuidRetry = 0ULL;
	clock_interval_to_deadline(2000U, kMillisecondScale, &nextSuidRetry);
	uint32_t suidRetries = 0U;
	uint32_t rspErrLogs = 0U;
	uint32_t indErrLogs = 0U;
	bool     frpcListenSeen = false;

	for (;;) {
		/* Drain queued QMI packets */
		for (;;) {
			QmiRxSlot &pkt = rt->qmiScratch;
			bool have = false;
			IOLockLock(rt->qmiRxLock);
			if (rt->qmiRxCount > 0U) {
				pkt = rt->qmiRxRing[rt->qmiRxHead];
				rt->qmiRxHead = (rt->qmiRxHead + 1U) % kQmiRxSlots;
				rt->qmiRxCount--;
				have = true;
			}
			IOLockUnlock(rt->qmiRxLock);
			if (!have) break;

			QcomQmiMessage qm;
			if (qcom_qmi_parse(pkt.data, pkt.len, &qm) != 0) {
				__atomic_fetch_add(&rt->qmiDrop, 1U, __ATOMIC_RELAXED);
				continue;
			}
			__atomic_store_n(&rt->qmiLastMsg, qm.message, __ATOMIC_RELAXED);
			if (qm.type == QCOM_QMI_RESPONSE) {
				__atomic_fetch_add(&rt->qmiRsp, 1U, __ATOMIC_RELAXED);
				struct wuji_ssc_qmi_resp qr;
				int prc = wuji_ssc_parse_qmi_resp(pkt.data, pkt.len, &qr);
				if (prc > 0 && (qr.qmi_result != 0U || qr.qmi_error != 0U ||
				                (qr.has_sns_err && qr.sns_err != 0U))) {
					const uint32_t errCode = qr.qmi_error ? qr.qmi_error : qr.sns_err;
					__atomic_fetch_add(&rt->qmiRspErr, 1U, __ATOMIC_RELAXED);
					__atomic_store_n(&rt->qmiLastErr, errCode, __ATOMIC_RELAXED);
					if (rspErrLogs < 5U) {
						rspErrLogs++;
						wuji_boot_log("wuji: sns: QMI RSP err msg=0x%x txn=%u res=%u qerr=%u sns=%u(%u)\r\n",
						              (unsigned)qr.msg_id, (unsigned)qr.txn,
						              (unsigned)qr.qmi_result, (unsigned)qr.qmi_error,
						              qr.has_sns_err ? 1U : 0U, (unsigned)qr.sns_err);
					}
				} else if (prc < 0) {
					__atomic_fetch_add(&rt->qmiRspErr, 1U, __ATOMIC_RELAXED);
					__atomic_store_n(&rt->qmiLastErr, (uint32_t)(-prc), __ATOMIC_RELAXED);
				}
			} else if (qm.type == QCOM_QMI_INDICATION) {
				__atomic_fetch_add(&rt->qmiInd, 1U, __ATOMIC_RELAXED);
				__atomic_fetch_add(&rt->qmiIndBytes, pkt.len, __ATOMIC_RELAXED);
				int irc = wuji_ssc_parse_qmi_ind(pkt.data, pkt.len, &kCbs, rt);
				if (irc < 0) {
					__atomic_fetch_add(&rt->qmiDrop, 1U, __ATOMIC_RELAXED);
					__atomic_store_n(&rt->qmiLastErr, (uint32_t)(-irc), __ATOMIC_RELAXED);
					if (indErrLogs < 5U) {
						indErrLogs++;
						wuji_boot_log("wuji: sns: QMI IND parse err=%d msg=0x%x len=%u\r\n",
						              irc, (unsigned)qm.message, (unsigned)pkt.len);
					}
				}
			} else {
				__atomic_fetch_add(&rt->qmiDrop, 1U, __ATOMIC_RELAXED);
			}
		}

		/* Configure / re-rate accel & gyro as soon as SUIDs arrive or ReportInterval changes */
		if (rt->snsMode >= 2U &&
		    (wuji_ssc_suid_valid(rt->suidAccel) || wuji_ssc_suid_valid(rt->suidGyro))) {
			__atomic_store_n(&rt->rateDirty, 0U, __ATOMIC_RELEASE);
			applySensorRates(rt);
		}

		/* Immediately refresh SUID queries once FastRPC apps_std listener starts feeding SSCPACK1 */
		if (!frpcListenSeen && __atomic_load_n(&rt->stage, __ATOMIC_ACQUIRE) >= kSnsFrpcListen) {
			frpcListenSeen = true;
			nextSuidRetry = 0ULL;
			suidRetries = 0U;
		}

		/* Re-query missing accel/gyro SUIDs every 2 s (wall-clock, up to 60x = 120 s) */
		const uint64_t now = mach_absolute_time();
		if ((!wuji_ssc_suid_valid(rt->suidAccel) || !wuji_ssc_suid_valid(rt->suidGyro)) &&
		    suidRetries < 60U && now >= nextSuidRetry) {
			clock_interval_to_deadline(2000U, kMillisecondScale, &nextSuidRetry);
			const bool defaultOnly = (suidRetries < 5U);
			suidRetries++;
			uint8_t req[160];
			if (!wuji_ssc_suid_valid(rt->suidAccel)) {
				uint32_t n = wuji_ssc_build_suid_req(++rt->qmiTxn, "accel", true, defaultOnly, req, sizeof(req));
				if (n > 0U) sendQmiReq(rt, req, n);
			}
			if (!wuji_ssc_suid_valid(rt->suidGyro)) {
				uint32_t n = wuji_ssc_build_suid_req(++rt->qmiTxn, "gyro", true, defaultOnly, req, sizeof(req));
				if (n > 0U) sendQmiReq(rt, req, n);
			}
		}

		/* Sleep until next QMI packet or rate update */
		if (__atomic_exchange_n(&rt->qmiWake, 0U, __ATOMIC_ACQ_REL) == 0U) {
			assert_wait_timeout((event_t)&rt->qmiWake, THREAD_UNINT, 500U, kMillisecondScale);
			if (__atomic_exchange_n(&rt->qmiWake, 0U, __ATOMIC_ACQ_REL) != 0U) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
	}
}

} /* namespace */

extern "C" void
wuji_sns_imu_start(void)
{
	uint32_t adspArg = 0U;
	if (!PE_parse_boot_argn("wuji-adsp", &adspArg, sizeof(adspArg)) || adspArg == 0U) {
		return; /* Strictly inert when wuji-adsp=0 or unset */
	}
	uint32_t roArg = 0U;
	bool hasRo = PE_parse_boot_argn("wuji-adsp-ro", &roArg, sizeof(roArg)) != 0;
	uint32_t snsArg = 0U;
	bool hasSns = PE_parse_boot_argn("wuji-sns", &snsArg, sizeof(snsArg)) != 0;

	struct wuji_adsp_boot_policy pol = wuji_adsp_resolve_policy(adspArg, hasRo, roArg, hasSns, snsArg);
	if (!pol.boot_pas || pol.sns_mode == 0U) {
		return;
	}

	if (__atomic_exchange_n(&gSnsStartOnce, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}

	uint32_t axisArg = 0U;
	if (PE_parse_boot_argn("wuji-sns-axis", &axisArg, sizeof(axisArg))) {
		__atomic_store_n(&gSnsAxisMask, axisArg & WUJI_SNS_AXIS_MASK_ALL, __ATOMIC_RELEASE);
	}

	SnsRuntime *rt = static_cast<SnsRuntime *>(IOMallocData(sizeof(SnsRuntime)));
	uint8_t *ovPool = static_cast<uint8_t *>(IOMallocData(WUJI_SSCPACK_OVERLAY_POOL_SZ));
	uint8_t *revIn  = static_cast<uint8_t *>(IOMallocData(WUJI_FRPC_INBUFS_MAX));
	uint8_t *revOut = static_cast<uint8_t *>(IOMallocData(WUJI_FRPC_OUTBUFS_MAX));
	QmiRxSlot *qring = static_cast<QmiRxSlot *>(IOMallocData(sizeof(QmiRxSlot) * kQmiRxSlots));
	if (!rt || !ovPool || !revIn || !revOut || !qring) {
		if (qring)  IOFreeData(qring, sizeof(QmiRxSlot) * kQmiRxSlots);
		if (revOut) IOFreeData(revOut, WUJI_FRPC_OUTBUFS_MAX);
		if (revIn)  IOFreeData(revIn, WUJI_FRPC_INBUFS_MAX);
		if (ovPool) IOFreeData(ovPool, WUJI_SSCPACK_OVERLAY_POOL_SZ);
		if (rt)     IOFreeData(rt, sizeof(SnsRuntime));
		return;
	}
	bzero(rt, sizeof(*rt));
	rt->snsMode     = pol.sns_mode;
	rt->overlayPool = ovPool;
	rt->revInBuf    = revIn;
	rt->revOutBuf   = revOut;
	rt->qmiRxRing   = qring;
	rt->qrtrLock    = IOLockAlloc();
	rt->qmiRxLock   = IOLockAlloc();
	rt->frpcWait.lock = IOLockAlloc();
	rt->wantAccelHz = (pol.sns_mode >= 2U) ? kSnsDefaultHz : 0U;
	rt->wantGyroHz  = 0U; /* On-demand when CoreMotion requests non-zero ReportInterval */
	wuji_sns_orient_init(&rt->orientFilter, wuji_accel_get_orientation(), 6U);

	if (!rt->qrtrLock || !rt->qmiRxLock || !rt->frpcWait.lock) {
		return;
	}

	/* Initialize QRTR router + Wuji Service Locator (SVC 0x40, port 1) + QMI SNS client port 2 */
	qcom_qrtr_init(&rt->qrtr, kQrtrLocalNode, qrtrSendCb, rt);
	qcom_qrtr_add_service(&rt->qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE,
	                      kServLocPort, servlocReceiveCb, rt);
	qcom_qrtr_add_service(&rt->qrtr, 0U, 0U, kSnsClientPort, snsClientReceiveCb, rt);

	/* Register GLINK channels with ADSP before/during ADSP boot */
	static const WujiAdspClient kIpcrtrCli  = { ipcrtrStateCb, ipcrtrReceiveCb };
	static const WujiAdspClient kFastrpcCli = { fastrpcStateCb, fastrpcReceiveCb };
	rt->ipcrtrCh  = wuji_adsp_channel(WUJI_ADSP_QRTR_CHANNEL, 2048U, 12U, 0, &kIpcrtrCli, rt);
	rt->fastrpcCh = wuji_adsp_channel(WUJI_ADSP_FASTRPC_CHANNEL, 512U, 12U, 0, &kFastrpcCli, rt);
	__atomic_store_n(&rt->stage, kSnsChannels, __ATOMIC_RELEASE);
	__atomic_store_n(&gSns, rt, __ATOMIC_RELEASE);

	thread_t th1 = nullptr, th2 = nullptr;
	if (kernel_thread_start(fastrpcThread, rt, &th1) == KERN_SUCCESS) {
		thread_deallocate(th1);
	}
	if (kernel_thread_start(qmiSnsThread, rt, &th2) == KERN_SUCCESS) {
		thread_deallocate(th2);
	}
}

extern "C" void
wuji_sns_imu_set_axis_mask(uint32_t mask)
{
	__atomic_store_n(&gSnsAxisMask, mask & WUJI_SNS_AXIS_MASK_ALL, __ATOMIC_RELEASE);
}

extern "C" uint32_t
wuji_sns_imu_get_axis_mask(void)
{
	return __atomic_load_n(&gSnsAxisMask, __ATOMIC_ACQUIRE);
}

extern "C" size_t
wuji_sns_imu_format_status(char *buf, size_t cap)
{
	if (!buf || cap == 0U) return 0U;
	SnsRuntime *rt = __atomic_load_n(&gSns, __ATOMIC_ACQUIRE);
	if (!rt) {
		int n = snprintf(buf, cap, "IMU: off (set wuji-adsp=2) axis=0x%02x",
		                 (unsigned)wuji_sns_imu_get_axis_mask());
		return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
	}
	uint32_t gfsr = 0U, fsr = 0U;
	uint64_t far  = 0ULL;
	if (rt->smmuVa && rt->stage >= kSnsSmmuReady) {
		struct wuji_sns_smmu_io io = { rt, smmuRd32, smmuWr32, smmuDelayUs };
		wuji_sns_smmu_read_faults(&io, &rt->smmuPlan, &gfsr, &fsr, &far);
	}
	int n = snprintf(
		buf, cap,
		"IMU: st=%d err=%d axis=0x%02x smmu=(cb=%u,asid=%u,gfsr=0x%x,fsr=0x%x) "
		"frpc=(up=%u,ok=%u,err=%u,rev=%u,open=%u/%u) qrtr=(up=%u,svc400=%u:%u,sl=%u/%u) "
		"qmi=(tx=%u,rx=%u,rsp=%u/%u,ind=%u/%uB,m=0x%x,e=%u,su=%u,dr=%u) "
		"suid=(a=%u,g=%u,als=%u,h=%u,m=%u) acc=(%u,%uHz,%d,%d,%d) gyr=(%u,%uHz,%d,%d,%d) ori=%d(%u)",
		(int)__atomic_load_n(&rt->stage, __ATOMIC_ACQUIRE), (int)rt->lastErr,
		(unsigned)wuji_sns_imu_get_axis_mask(),
		(unsigned)rt->smmuPlan.cb, (unsigned)rt->smmuPlan.asid, (unsigned)gfsr, (unsigned)fsr,
		(unsigned)__atomic_load_n(&rt->fastrpcUp, __ATOMIC_ACQUIRE),
		(unsigned)rt->rpc.calls_ok, (unsigned)rt->rpc.calls_err, (unsigned)rt->rpc.rev_calls,
		(unsigned)rt->sscfs.opens_ok, (unsigned)rt->sscfs.opens_miss,
		(unsigned)__atomic_load_n(&rt->ipcrtrUp, __ATOMIC_ACQUIRE),
		(unsigned)rt->sscNode, (unsigned)rt->sscPort,
		(unsigned)rt->servlocReqs, (unsigned)rt->servlocAns,
		(unsigned)__atomic_load_n(&rt->qmiTx, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiRx, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiRsp, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiRspErr, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiInd, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiIndBytes, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiLastMsg, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiLastErr, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiSuidEvt, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->qmiDrop, __ATOMIC_RELAXED),
		wuji_ssc_suid_valid(rt->suidAccel) ? 1U : 0U,
		wuji_ssc_suid_valid(rt->suidGyro)  ? 1U : 0U,
		wuji_ssc_suid_valid(rt->suidAls)   ? 1U : 0U,
		wuji_ssc_suid_valid(rt->suidHall)  ? 1U : 0U,
		wuji_ssc_suid_valid(rt->suidMag)   ? 1U : 0U,
		(unsigned)__atomic_load_n(&rt->accelSamples, __ATOMIC_RELAXED),
		(unsigned)rt->curAccelHz,
		(int)__atomic_load_n(&rt->lastAx, __ATOMIC_RELAXED),
		(int)__atomic_load_n(&rt->lastAy, __ATOMIC_RELAXED),
		(int)__atomic_load_n(&rt->lastAz, __ATOMIC_RELAXED),
		(unsigned)__atomic_load_n(&rt->gyroSamples, __ATOMIC_RELAXED),
		(unsigned)rt->curGyroHz,
		(int)__atomic_load_n(&rt->lastGx, __ATOMIC_RELAXED),
		(int)__atomic_load_n(&rt->lastGy, __ATOMIC_RELAXED),
		(int)__atomic_load_n(&rt->lastGz, __ATOMIC_RELAXED),
		(int)rt->orientFilter.stable_orient,
		(unsigned)__atomic_load_n(&rt->orientChanges, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
