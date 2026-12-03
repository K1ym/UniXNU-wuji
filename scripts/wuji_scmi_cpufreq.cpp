// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (TB324ZC / qcom,canoe) PDP-SCMI Dual-Cluster CPU Frequency Driver + Auto Governor (r65).
// Hardware map verified from stock canoe_v2.dts:
//   qcom,pdp0@0x19980000 (qcom,cpucp-v2 TX doorbell chan 0 at +0x100/+0x104)
//   pdp-sram@0x81f08000 / scmi-shmem@0x100 (0x81f08100, size 0x80)
//   qcom,pdp-scmi / protocol@13 (ARM SCMI PERF: Domain 0 = CPU 0..5, Domain 1 = CPU 6..7)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include "wuji_scmi_cpufreq_proto.h"

extern "C" {
extern volatile uint32_t pagani_input_touch_events;
int32_t  adreno830_thermal_state(uint32_t *flags) __attribute__((weak_import));
uint32_t adreno830_cpu_hint(void) __attribute__((weak_import));
}

namespace {

struct WujiCpuFreqState {
	IOMemoryDescriptor *txDesc;
	IOMemoryMap        *txMap;
	IOMemoryDescriptor *shmDesc;
	IOMemoryMap        *shmMap;
	volatile uint32_t  *txBase;
	volatile struct wuji_scmi_shmem *shm;
	thread_call_t       govCall;

	volatile uint32_t   started;
	volatile uint32_t   ready;
	int32_t             probeRc;
	int32_t             lastScmiSt;
	uint32_t            protoVer;
	uint32_t            numDomains;
	uint32_t            initShmStat;
	struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS];
	struct wuji_cpufreq_gov gov;
};

static WujiCpuFreqState gCf = {};

static int
sm8850_pdp_scmi_xfer(void *ctx, uint32_t header,
                     const uint32_t *tx_words, uint32_t tx_nwords,
                     uint32_t *rx_words, uint32_t rx_cap, uint32_t *rx_nwords)
{
	WujiCpuFreqState *s = static_cast<WujiCpuFreqState *>(ctx);
	if (!s || !s->txBase || !s->shm || tx_nwords > 20U) return -1;

	/* Wait up to 10 ms for channel FREE before starting */
	for (unsigned w = 0; w < 500U; w++) {
		uint32_t st = s->shm->channel_status;
		if (st & WUJI_SCMI_SHMEM_STAT_FREE) break;
		if (w == 499U) return -2;
		IODelay(20);
	}

	/* Claim channel: clear FREE bit, polling mode (flags=0), write header + payload */
	s->shm->channel_status = 0U;
	s->shm->flags = 0U;
	s->shm->length = 4U + tx_nwords * 4U;
	s->shm->msg_header = header;
	for (uint32_t i = 0U; i < tx_nwords; i++) {
		s->shm->msg_payload[i] = tx_words[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");

	/* Ring qcom,cpucp-v2 TX doorbell channel 0: APSS_CPUCP_TX_MBOX_CMD(0) = +0x100, +0x104 */
	s->txBase[WUJI_PDP0_TX_CMD_OFF / 4U] = 0U;
	s->txBase[WUJI_PDP0_TX_CMD_TRIG_OFF / 4U] = 0U;
	__asm__ volatile("dsb sy" ::: "memory");

	/* Poll completion (channel_status bit 0 FREE = 1) up to 30 ms */
	uint32_t st = 0U;
	for (unsigned w = 0; w < 1500U; w++) {
		st = s->shm->channel_status;
		if (st & WUJI_SCMI_SHMEM_STAT_FREE) break;
		IODelay(20);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (!(st & WUJI_SCMI_SHMEM_STAT_FREE)) return -3;
	if (st & WUJI_SCMI_SHMEM_STAT_ERROR) return -4;

	uint32_t len = s->shm->length;
	if (len < 4U || len > WUJI_PDP_SCMI_SHMEM_SIZE - 0x14U) return -5;
	uint32_t nw = (len - 4U) / 4U;
	if (nw > rx_cap) nw = rx_cap;
	for (uint32_t i = 0U; i < nw; i++) {
		rx_words[i] = s->shm->msg_payload[i];
	}
	if (rx_nwords) *rx_nwords = nw;
	return 0;
}

static uint64_t
now_ms(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
wuji_cpufreq_gov_cb(thread_call_param_t, thread_call_param_t)
{
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE)) {
		/* One-time hardware probe + init */
		uint32_t mode = 2U; /* default: automatic governor with touch-boost + GPU hint + thermal safety */
		PE_parse_boot_argn("wuji-cpufreq", &mode, sizeof(mode));

		gCf.txDesc = IOMemoryDescriptor::withPhysicalAddress(
		    (IOPhysicalAddress)WUJI_PDP0_TX_MBOX_BASE, WUJI_PDP0_TX_MBOX_SIZE, kIODirectionInOut);
		gCf.shmDesc = IOMemoryDescriptor::withPhysicalAddress(
		    (IOPhysicalAddress)WUJI_PDP_SRAM_BASE, WUJI_PDP_SRAM_SIZE, kIODirectionInOut);
		if (!gCf.txDesc || !gCf.shmDesc) {
			gCf.probeRc = -100;
			return;
		}
		gCf.txMap  = gCf.txDesc->map(kIOMapInhibitCache);
		gCf.shmMap = gCf.shmDesc->map(kIOMapInhibitCache);
		if (!gCf.txMap || !gCf.shmMap) {
			gCf.probeRc = -101;
			return;
		}
		gCf.txBase = reinterpret_cast<volatile uint32_t *>(gCf.txMap->getVirtualAddress());
		gCf.shm    = reinterpret_cast<volatile struct wuji_scmi_shmem *>(
		    gCf.shmMap->getVirtualAddress() + WUJI_PDP_SCMI_TX_OFF);
		gCf.initShmStat = gCf.shm->channel_status;

		struct wuji_scmi_transport tr = { &gCf, sm8850_pdp_scmi_xfer };
		gCf.probeRc = wuji_scmi_probe_perf(&tr, &gCf.protoVer, &gCf.numDomains,
		                                   gCf.domains, &gCf.lastScmiSt);
		if (gCf.probeRc != 0 || gCf.numDomains == 0U) {
			kprintf("wuji: cpufreq: SCMI probe failed rc=%d st=%d shm=0x%x\n",
			        gCf.probeRc, gCf.lastScmiSt, gCf.initShmStat);
			return;
		}

		wuji_cpufreq_gov_init(&gCf.gov, mode, gCf.domains, gCf.numDomains);
		/* Initial boot boost so SpringBoard & backboardd launch fast */
		gCf.gov.touch_hold_until_ms = now_ms() + 8000ULL;
		__atomic_store_n(&gCf.ready, 1U, __ATOMIC_RELEASE);
		kprintf("wuji: cpufreq: SCMI v0x%x domains=%u d0=%u/%uMHz(%u) d1=%u/%uMHz(%u) mode=%u\n",
		        gCf.protoVer, gCf.numDomains,
		        gCf.domains[0].boot_mhz,
		        gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U,
		        gCf.domains[0].opp_count,
		        (gCf.numDomains > 1U) ? gCf.domains[1].boot_mhz : 0U,
		        (gCf.numDomains > 1U && gCf.domains[1].opp_count)
		            ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U,
		        (gCf.numDomains > 1U) ? gCf.domains[1].opp_count : 0U,
		        mode);
	}

	/* Periodic 20 ms governor step */
	struct wuji_scmi_transport tr = { &gCf, sm8850_pdp_scmi_xfer };
	uint32_t touch_ev = __atomic_load_n(&pagani_input_touch_events, __ATOMIC_RELAXED);
	uint32_t gpu_hint = (&adreno830_cpu_hint) ? adreno830_cpu_hint() : 0U;
	uint32_t tflags = 0U;
	int32_t  temp_dc = (&adreno830_thermal_state) ? adreno830_thermal_state(&tflags) : 0;

	uint32_t want[WUJI_SCMI_MAX_DOMAINS] = { 0U, 0U };
	wuji_cpufreq_gov_step(&gCf.gov, gCf.domains, gCf.numDomains, now_ms(),
	                      touch_ev, gpu_hint, temp_dc, tflags, want);

	for (uint32_t d = 0U; d < gCf.numDomains; d++) {
		if (gCf.domains[d].opp_count == 0U) continue;
		uint32_t wi = want[d];
		if (wi >= gCf.domains[d].opp_count) wi = gCf.domains[d].opp_count - 1U;
		if (wi != gCf.gov.cur_idx[d] || gCf.gov.set_ok < gCf.numDomains) {
			int32_t st = 0;
			int rc = wuji_scmi_perf_set(&tr, d, gCf.domains[d].opp_perf[wi], &st);
			gCf.lastScmiSt = st;
			if (rc == 0) {
				gCf.gov.cur_idx[d] = wi;
				gCf.domains[d].cur_idx = wi;
				gCf.domains[d].cur_perf = gCf.domains[d].opp_perf[wi];
				gCf.domains[d].cur_mhz  = gCf.domains[d].opp_mhz[wi];
				gCf.gov.set_ok++;
			} else {
				gCf.gov.set_err++;
			}
		}
	}

	/* Re-arm in 20 ms (mode 1: 1000 ms, mode 0: stop) */
	if (gCf.govCall && gCf.gov.mode != 0U) {
		uint32_t period_ms = (gCf.gov.mode == 1U) ? 1000U : 20U;
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(period_ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
}

} /* namespace */

extern "C" void
wuji_cpufreq_schedule_start(void)
{
	if (__atomic_exchange_n(&gCf.started, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	gCf.govCall = thread_call_allocate(wuji_cpufreq_gov_cb, nullptr);
	if (gCf.govCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(1200U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
}

extern "C" size_t
wuji_cpufreq_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0U;
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE)) {
		int r = snprintf(buf, cap,
		    "  CPUF scmi=err(rc=%d st=%d shm=0x%x)\r\n",
		    gCf.probeRc, gCf.lastScmiSt, gCf.initShmStat);
		return (r > 0) ? ((size_t)r < cap ? (size_t)r : cap - 1U) : 0U;
	}
	uint32_t d0_max = gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U;
	uint32_t d1_max = (gCf.numDomains > 1U && gCf.domains[1].opp_count)
	                  ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U;
	int r = snprintf(buf, cap,
	    "  CPUF scmi=ok(v%x) mode=%u d0=%u/%uMHz(boot=%u %u/%u) d1=%u/%uMHz(boot=%u %u/%u) set=%u/%u boost=%u\r\n",
	    gCf.protoVer, gCf.gov.mode,
	    gCf.domains[0].cur_mhz, d0_max, gCf.domains[0].boot_mhz, gCf.domains[0].cur_idx, gCf.domains[0].opp_count,
	    (gCf.numDomains > 1U) ? gCf.domains[1].cur_mhz : 0U, d1_max,
	    (gCf.numDomains > 1U) ? gCf.domains[1].boot_mhz : 0U,
	    (gCf.numDomains > 1U) ? gCf.domains[1].cur_idx : 0U,
	    (gCf.numDomains > 1U) ? gCf.domains[1].opp_count : 0U,
	    gCf.gov.set_ok, gCf.gov.set_err, gCf.gov.boost_count);
	return (r > 0) ? ((size_t)r < cap ? (size_t)r : cap - 1U) : 0U;
}
