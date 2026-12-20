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
extern volatile uint32_t pagani_screen_state;
int32_t  adreno830_thermal_state(uint32_t *flags);
uint32_t adreno830_cpu_hint(void);
uint32_t wuji_measure_cpu_mhz_core(uint32_t *core_out);
uint64_t wuji_cpu_idle_mach(int cpu);
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
}

namespace {

struct WujiFcMap {
	IOMemoryDescriptor *desc;
	IOMemoryMap        *map;
	volatile uint32_t  *va32;
	volatile uint64_t  *va64;
};

struct WujiCpuFreqState {
	IOMemoryDescriptor *txDesc;
	IOMemoryMap        *txMap;
	IOMemoryDescriptor *shmDesc;
	IOMemoryMap        *shmMap;
	volatile uint32_t  *txBase;
	volatile struct wuji_scmi_shmem *shm;
	thread_call_t       govCall;

	WujiFcMap           fcSetVal[WUJI_SCMI_MAX_DOMAINS];
	WujiFcMap           fcSetDb[WUJI_SCMI_MAX_DOMAINS];
	WujiFcMap           fcGetVal[WUJI_SCMI_MAX_DOMAINS];
	WujiFcMap           tsensWin[WUJI_SCMI_MAX_DOMAINS];
	int32_t             cpuTempDc[WUJI_SCMI_MAX_DOMAINS];
	int32_t             lastGpuTempDc;
	uint32_t            fcWrites[WUJI_SCMI_MAX_DOMAINS];
	int32_t             limSetRc[WUJI_SCMI_MAX_DOMAINS];

	volatile uint32_t   started;
	volatile uint32_t   ready;
	volatile uint32_t   govRunning;
	volatile uint32_t   govRerun;
	uint64_t            lastTouchKickAbs;
	uint64_t            lastIdleSampleAbs;
	uint64_t            lastCpuIdle[WUJI_CPUFREQ_NUM_CPUS];
	uint16_t            lastBusyPm[WUJI_SCMI_MAX_DOMAINS];
	int32_t             probeRc;
	int32_t             lastScmiSt;
	uint32_t            protoVer;
	uint32_t            numDomains;
	uint32_t            initShmStat;
	uint32_t            initMeasMhz;
	uint32_t            initMeasCore;
	uint32_t            boostMeasMhz;
	uint32_t            boostMeasCore;
	struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS];
	struct wuji_cpufreq_gov gov;
};

static WujiCpuFreqState gCf = {};

static bool
map_fc_reg(uint64_t pa, WujiFcMap *out)
{
	if (!out || pa == 0ULL || pa > 0x000000FFFFFFFFFFULL) return false;
	uint64_t page = pa & ~0xFFFULL;
	uint64_t off  = pa & 0xFFFULL;
	if (off > 0xFFCULL) return false;
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)page, 0x1000ULL, kIODirectionInOut);
	if (!d) return false;
	IOMemoryMap *m = d->map(kIOMapInhibitCache);
	if (!m) {
		d->release();
		return false;
	}
	uintptr_t va = m->getVirtualAddress() + (uintptr_t)off;
	out->desc = d;
	out->map  = m;
	out->va32 = reinterpret_cast<volatile uint32_t *>(va);
	out->va64 = ((off <= 0xFF8ULL) && ((va & 7U) == 0U)) ? reinterpret_cast<volatile uint64_t *>(va) : nullptr;
	return true;
}

static int
apply_domain_perf(uint32_t d, uint32_t arg, const struct wuji_scmi_transport *tr, int32_t *st_out)
{
	if (d >= WUJI_SCMI_MAX_DOMAINS) return -1;
	const struct wuji_scmi_fastchannel *fc = &gCf.domains[d].fc_set;
	/* Match shipping SM8850 ClockDxe.efi (0x509c..0x50b0): write perf level to FastChannel MMIO + ring doorbell! */
	if (fc->valid && gCf.fcSetVal[d].va32 != nullptr) {
		*gCf.fcSetVal[d].va32 = arg;
		__asm__ volatile("dsb sy" ::: "memory");
		if (fc->has_db && gCf.fcSetDb[d].va32 != nullptr) {
			if (fc->db_width == 1U && gCf.fcSetDb[d].va64 != nullptr) {
				uint64_t dbv = fc->db_set_mask;
				if (fc->db_preserve_mask != 0ULL) {
					dbv |= (*gCf.fcSetDb[d].va64 & fc->db_preserve_mask);
				}
				*gCf.fcSetDb[d].va64 = dbv;
			} else {
				uint32_t dbv  = (uint32_t)fc->db_set_mask;
				uint32_t pres = (uint32_t)fc->db_preserve_mask;
				if (pres != 0U) {
					dbv |= (*gCf.fcSetDb[d].va32 & pres);
				}
				*gCf.fcSetDb[d].va32 = dbv;
			}
			__asm__ volatile("dsb sy" ::: "memory");
		}
		gCf.fcWrites[d]++;
		if (st_out) *st_out = 0;
		return 0;
	}
	return wuji_scmi_perf_set(tr, d, arg, st_out);
}

static uint32_t
read_domain_hw_perf(uint32_t d, const struct wuji_scmi_transport *tr)
{
	if (d >= WUJI_SCMI_MAX_DOMAINS) return 0U;
	if (gCf.domains[d].fc_get.valid && gCf.fcGetVal[d].va32 != nullptr) {
		uint32_t v = *gCf.fcGetVal[d].va32;
		gCf.domains[d].hw_get_raw = v;
		return v;
	}
	uint32_t p = 0U;
	int32_t st = 0;
	if (tr && wuji_scmi_perf_get(tr, d, &p, &st) == 0) {
		gCf.domains[d].hw_get_raw = p;
		return p;
	}
	return gCf.domains[d].hw_get_raw;
}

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
	if (__atomic_exchange_n(&gCf.govRunning, 1U, __ATOMIC_ACQ_REL) != 0U) {
		__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
		return;
	}
	__atomic_store_n(&gCf.govRerun, 0U, __ATOMIC_RELAXED);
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
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}
		gCf.txMap  = gCf.txDesc->map(kIOMapInhibitCache);
		gCf.shmMap = gCf.shmDesc->map(kIOMapInhibitCache);
		if (!gCf.txMap || !gCf.shmMap) {
			gCf.probeRc = -101;
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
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
			wuji_boot_log("wuji: cpufreq: SCMI probe failed rc=%d st=%d shm=0x%x\r\n",
			              gCf.probeRc, gCf.lastScmiSt, gCf.initShmStat);
			printf("wuji: cpufreq: SCMI probe failed rc=%d st=%d shm=0x%x\n",
			       gCf.probeRc, gCf.lastScmiSt, gCf.initShmStat);
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}

		wuji_cpufreq_gov_init(&gCf.gov, mode, gCf.domains, gCf.numDomains);
		gCf.lastIdleSampleAbs = mach_absolute_time();
		for (uint32_t c = 0U; c < WUJI_CPUFREQ_NUM_CPUS; c++) {
			gCf.lastCpuIdle[c] = wuji_cpu_idle_mach((int)c);
		}
		gCf.lastBusyPm[0] = 0U;
		gCf.lastBusyPm[1] = 0U;
		gCf.initMeasMhz = wuji_measure_cpu_mhz_core(&gCf.initMeasCore);

		/* Map SM8850 CPU cluster TSENS blocks (canoe_v2.dts: tsens1@0c22a000, tsens3@0c22c000). */
		(void)map_fc_reg(WUJI_TSENS1_PA, &gCf.tsensWin[0]);
		(void)map_fc_reg(WUJI_TSENS3_PA, &gCf.tsensWin[1]);
		gCf.cpuTempDc[0] = WUJI_TSENS_INVALID_DC;
		gCf.cpuTempDc[1] = WUJI_TSENS_INVALID_DC;
		gCf.lastGpuTempDc = WUJI_TSENS_INVALID_DC;

		/* Map FastChannel MMIO + doorbells (verified from shipping SM8850 ClockDxe.efi 0x4c88/0x50a0)
		 * and lift any UEFI/PDP boot range_max limits via PERF_LIMITS_SET (0x05). */
		for (uint32_t d = 0U; d < gCf.numDomains; d++) {
			struct wuji_scmi_domain *dom = &gCf.domains[d];
			if (dom->fc_set.valid) {
				(void)map_fc_reg(dom->fc_set.chan_addr, &gCf.fcSetVal[d]);
				if (dom->fc_set.has_db && dom->fc_set.db_addr != 0ULL) {
					(void)map_fc_reg(dom->fc_set.db_addr, &gCf.fcSetDb[d]);
				}
			}
			if (dom->fc_get.valid) {
				(void)map_fc_reg(dom->fc_get.chan_addr, &gCf.fcGetVal[d]);
			}
			if (mode != 0U && dom->opp_count > 0U) {
				uint32_t top = dom->opp_count - 1U;
				int32_t lst = 0;
				gCf.limSetRc[d] = wuji_scmi_perf_limits_set(
				    &tr, d, dom->opp_perf[top], dom->opp_perf[0], &lst);
				uint32_t lmax = 0U, lmin = 0U;
				if (wuji_scmi_perf_limits_get(&tr, d, &lmax, &lmin, &lst) == 0) {
					dom->lim_max = lmax;
					dom->lim_min = lmin;
				}
			}
		}

		/* Initial boot boost so SpringBoard & backboardd launch at full Oryon clocks */
		gCf.gov.touch_hold_until_ms = now_ms() + 8000ULL;
		if (mode != 0U) {
			for (uint32_t d = 0U; d < gCf.numDomains; d++) {
				struct wuji_scmi_domain *dom = &gCf.domains[d];
				if (dom->opp_count == 0U) continue;
				uint32_t top = dom->opp_count - 1U;
				int32_t st = 0;
				if (apply_domain_perf(d, wuji_scmi_domain_set_arg(dom, top), &tr, &st) == 0) {
					gCf.gov.cur_idx[d] = top;
					dom->cur_idx  = top;
					dom->cur_perf = wuji_scmi_domain_set_arg(dom, top);
					dom->cur_mhz  = dom->opp_mhz[top];
					gCf.gov.set_ok++;
				}
			}
			IODelay(3000);
			gCf.boostMeasMhz = wuji_measure_cpu_mhz_core(&gCf.boostMeasCore);

			/* Self-healing ClockDxe level-index fallback: if physical Oryon silicon clock did NOT
			 * move after writing opp_perf[top] and opp_lidx[top] differs, try opp_lidx[top]! */
			if (gCf.initMeasMhz > 0U && gCf.boostMeasMhz <= gCf.initMeasMhz + 300U) {
				bool any_diff = false;
				for (uint32_t d = 0U; d < gCf.numDomains; d++) {
					struct wuji_scmi_domain *dom = &gCf.domains[d];
					if (dom->opp_count > 0U && dom->opp_perf[dom->opp_count - 1U] != dom->opp_lidx[dom->opp_count - 1U]) {
						any_diff = true;
					}
				}
				if (any_diff) {
					for (uint32_t d = 0U; d < gCf.numDomains; d++) {
						struct wuji_scmi_domain *dom = &gCf.domains[d];
						if (dom->opp_count == 0U) continue;
						uint32_t top = dom->opp_count - 1U;
						int32_t st = 0;
						(void)wuji_scmi_perf_limits_set(&tr, d, dom->opp_lidx[top], dom->opp_lidx[0], &st);
						(void)apply_domain_perf(d, dom->opp_lidx[top], &tr, &st);
						(void)wuji_scmi_perf_set(&tr, d, dom->opp_lidx[top], &st);
					}
					IODelay(3000);
					uint32_t c2 = 0U;
					uint32_t m2 = wuji_measure_cpu_mhz_core(&c2);
					if (m2 > gCf.boostMeasMhz + 300U) {
						gCf.boostMeasMhz  = m2;
						gCf.boostMeasCore = c2;
						for (uint32_t d = 0U; d < gCf.numDomains; d++) {
							gCf.domains[d].use_lidx = 1U;
						}
					}
				}
			}
			for (uint32_t d = 0U; d < gCf.numDomains; d++) {
				(void)read_domain_hw_perf(d, &tr);
			}
		}

		__atomic_store_n(&gCf.ready, 1U, __ATOMIC_RELEASE);
		wuji_boot_log("wuji: cpufreq: SCMI v0x%x dom=%u meas=%u(c%u)->%u(c%u)MHz d0=%u/%uMHz(fc=0x%llx/db=0x%llx/a=0x%x li=%u/%u lim=%u..%u) d1=%u/%uMHz(fc=0x%llx/db=0x%llx/a=0x%x lim=%u..%u) mode=%u\r\n",
		        gCf.protoVer, gCf.numDomains,
		        gCf.initMeasMhz, gCf.initMeasCore, gCf.boostMeasMhz, gCf.boostMeasCore,
		        gCf.domains[0].boot_mhz,
		        gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U,
		        (unsigned long long)gCf.domains[0].fc_set.chan_addr,
		        (unsigned long long)gCf.domains[0].fc_set.db_addr,
		        gCf.domains[0].fc_set.attributes,
		        gCf.domains[0].level_indexing, gCf.domains[0].use_lidx,
		        gCf.domains[0].lim_init_max, gCf.domains[0].lim_max,
		        (gCf.numDomains > 1U) ? gCf.domains[1].boot_mhz : 0U,
		        (gCf.numDomains > 1U && gCf.domains[1].opp_count)
		            ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U,
		        (unsigned long long)((gCf.numDomains > 1U) ? gCf.domains[1].fc_set.chan_addr : 0ULL),
		        (unsigned long long)((gCf.numDomains > 1U) ? gCf.domains[1].fc_set.db_addr : 0ULL),
		        (gCf.numDomains > 1U) ? gCf.domains[1].fc_set.attributes : 0U,
		        (gCf.numDomains > 1U) ? gCf.domains[1].lim_init_max : 0U,
		        (gCf.numDomains > 1U) ? gCf.domains[1].lim_max : 0U,
		        mode);
		printf("wuji: cpufreq: SCMI v0x%x dom=%u meas=%u(c%u)->%u(c%u)MHz d0=%u/%uMHz(fc=0x%llx/db=0x%llx li=%u/%u) d1=%u/%uMHz(fc=0x%llx/db=0x%llx) mode=%u\n",
		        gCf.protoVer, gCf.numDomains,
		        gCf.initMeasMhz, gCf.initMeasCore, gCf.boostMeasMhz, gCf.boostMeasCore,
		        gCf.domains[0].boot_mhz,
		        gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U,
		        (unsigned long long)gCf.domains[0].fc_set.chan_addr,
		        (unsigned long long)gCf.domains[0].fc_set.db_addr,
		        gCf.domains[0].level_indexing, gCf.domains[0].use_lidx,
		        (gCf.numDomains > 1U) ? gCf.domains[1].boot_mhz : 0U,
		        (gCf.numDomains > 1U && gCf.domains[1].opp_count)
		            ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U,
		        (unsigned long long)((gCf.numDomains > 1U) ? gCf.domains[1].fc_set.chan_addr : 0ULL),
		        (unsigned long long)((gCf.numDomains > 1U) ? gCf.domains[1].fc_set.db_addr : 0ULL),
		        mode);
	}

	/* Periodic 20 ms governor step */
	struct wuji_scmi_transport tr = { &gCf, sm8850_pdp_scmi_xfer };
	uint32_t touch_ev = __atomic_load_n(&pagani_input_touch_events, __ATOMIC_ACQUIRE);
	uint32_t gpu_hint = adreno830_cpu_hint();
	uint32_t tflags = 0U;
	int32_t  gpu_temp_dc = adreno830_thermal_state(&tflags);
	gCf.lastGpuTempDc = gpu_temp_dc;

	static const uint32_t kTsensCnt[2] = { WUJI_TSENS1_COUNT, WUJI_TSENS3_COUNT };
	int32_t max_temp_dc = gpu_temp_dc;
	for (uint32_t td = 0U; td < WUJI_SCMI_MAX_DOMAINS; td++) {
		int32_t hottest = WUJI_TSENS_INVALID_DC;
		if (gCf.tsensWin[td].va32 != nullptr) {
			volatile uint32_t *base = gCf.tsensWin[td].va32;
			for (uint32_t s = 0U; s < kTsensCnt[td]; s++) {
				int32_t dc = wuji_tsens_decode_status(base[(WUJI_TSENS_STATUS_OFF / 4U) + s]);
				if (dc > hottest) hottest = dc;
			}
		}
		gCf.cpuTempDc[td] = hottest;
		if (hottest > max_temp_dc) max_temp_dc = hottest;
	}
	const bool screen_off = ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
	if (screen_off) {
		tflags |= WUJI_THERM_SCREEN_OFF;
	}

	const uint64_t sample_abs = mach_absolute_time();
	if (gCf.lastIdleSampleAbs == 0ULL || sample_abs < gCf.lastIdleSampleAbs) {
		gCf.lastIdleSampleAbs = sample_abs;
		for (uint32_t c = 0U; c < WUJI_CPUFREQ_NUM_CPUS; c++) {
			gCf.lastCpuIdle[c] = wuji_cpu_idle_mach((int)c);
		}
		gCf.lastBusyPm[0] = 0U;
		gCf.lastBusyPm[1] = 0U;
	} else {
		const uint64_t dt_abs = sample_abs - gCf.lastIdleSampleAbs;
		uint64_t dt_ns = 0ULL;
		absolutetime_to_nanoseconds(dt_abs, &dt_ns);
		/* Skip micro-windows (< 2 ms, e.g. immediate touch-kick rerun) to avoid noisy spikes. */
		if (dt_ns >= 2000000ULL) {
			uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS];
			for (uint32_t c = 0U; c < WUJI_CPUFREQ_NUM_CPUS; c++) {
				cur_idle[c] = wuji_cpu_idle_mach((int)c);
			}
			wuji_cpufreq_compute_cluster_busy(dt_abs, cur_idle, gCf.lastCpuIdle, gCf.lastBusyPm);
			gCf.lastIdleSampleAbs = sample_abs;
		}
	}

	uint32_t want[WUJI_SCMI_MAX_DOMAINS] = { 0U, 0U };
	wuji_cpufreq_gov_step_ex(&gCf.gov, gCf.domains, gCf.numDomains, now_ms(),
	                         touch_ev, gpu_hint, max_temp_dc, tflags, gCf.lastBusyPm, want);

	for (uint32_t d = 0U; d < gCf.numDomains; d++) {
		if (gCf.domains[d].opp_count == 0U) continue;
		uint32_t wi = want[d];
		if (wi >= gCf.domains[d].opp_count) wi = gCf.domains[d].opp_count - 1U;
		if (wi != gCf.gov.cur_idx[d] || gCf.gov.set_ok < gCf.numDomains) {
			int32_t st = 0;
			uint32_t arg = wuji_scmi_domain_set_arg(&gCf.domains[d], wi);
			int rc = apply_domain_perf(d, arg, &tr, &st);
			gCf.lastScmiSt = st;
			if (rc == 0) {
				gCf.gov.cur_idx[d] = wi;
				gCf.domains[d].cur_idx = wi;
				gCf.domains[d].cur_perf = arg;
				gCf.domains[d].cur_mhz  = gCf.domains[d].opp_mhz[wi];
				gCf.gov.set_ok++;
			} else {
				gCf.gov.set_err++;
			}
		}
	}

	/* Re-arm in 20 ms (mode 1: 1000 ms, screen-OFF at min OPP: 250 ms, mode 0: stop) */
	if (gCf.govCall && gCf.gov.mode != 0U) {
		uint32_t period_ms = 20U;
		if (gCf.gov.mode == 1U) {
			period_ms = 1000U;
		} else if (screen_off && gCf.gov.cur_idx[0] == 0U &&
		           (gCf.numDomains < 2U || gCf.gov.cur_idx[1] == 0U)) {
			period_ms = 250U;
		}
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(period_ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
	__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_SEQ_CST);
	if (__atomic_exchange_n(&gCf.govRerun, 0U, __ATOMIC_SEQ_CST) != 0U &&
	    gCf.govCall && gCf.gov.mode != 0U) {
		(void)thread_call_enter(gCf.govCall);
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

extern "C" void
wuji_cpufreq_kick_touch(void)
{
	if (!__atomic_load_n(&gCf.started, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) ||
	    !gCf.govCall || gCf.gov.mode == 0U) {
		return;
	}
	uint64_t now_abs = 0ULL;
	clock_get_uptime(&now_abs);
	uint64_t last_abs = __atomic_load_n(&gCf.lastTouchKickAbs, __ATOMIC_RELAXED);
	if (last_abs != 0ULL && now_abs >= last_abs) {
		uint64_t dt_ns = 0ULL;
		absolutetime_to_nanoseconds(now_abs - last_abs, &dt_ns);
		if (dt_ns < 50000000ULL) {
			return;
		}
	}
	__atomic_store_n(&gCf.lastTouchKickAbs, now_abs, __ATOMIC_RELAXED);
	__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
	(void)thread_call_enter(gCf.govCall);
}

extern "C" void
wuji_cpufreq_wake_now(void)
{
	if (!__atomic_load_n(&gCf.started, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) ||
	    !gCf.govCall || gCf.gov.mode == 0U) {
		return;
	}
	__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
	(void)thread_call_enter(gCf.govCall);
}

extern "C" void
wuji_cpufreq_set_mode(uint32_t mode)
{
	if (mode > 2U) mode = 2U;
	gCf.gov.mode = mode;
	if (__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) && gCf.govCall && mode != 0U) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(20U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
}

extern "C" size_t
wuji_cpufreq_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0U;
	uint32_t live_core = 0U;
	uint32_t live_mhz  = wuji_measure_cpu_mhz_core(&live_core);
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE)) {
		int r = snprintf(buf, cap,
		    "  CPUF scmi=err(rc=%d st=%d shm=0x%x) live=%uMHz(c%u)\r\n",
		    gCf.probeRc, gCf.lastScmiSt, gCf.initShmStat, live_mhz, live_core);
		return (r > 0) ? ((size_t)r < cap ? (size_t)r : cap - 1U) : 0U;
	}
	uint32_t d0_max = gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U;
	uint32_t d1_max = (gCf.numDomains > 1U && gCf.domains[1].opp_count)
	                  ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U;
	uint32_t get0 = (gCf.domains[0].fc_get.valid && gCf.fcGetVal[0].va32) ? *gCf.fcGetVal[0].va32 : gCf.domains[0].hw_get_raw;
	uint32_t get1 = (gCf.numDomains > 1U && gCf.domains[1].fc_get.valid && gCf.fcGetVal[1].va32)
	                ? *gCf.fcGetVal[1].va32 : ((gCf.numDomains > 1U) ? gCf.domains[1].hw_get_raw : 0U);
	uint32_t p0_top = gCf.domains[0].opp_count ? gCf.domains[0].opp_perf[gCf.domains[0].opp_count - 1U] : 0U;
	uint32_t p1_top = (gCf.numDomains > 1U && gCf.domains[1].opp_count)
	                  ? gCf.domains[1].opp_perf[gCf.domains[1].opp_count - 1U] : 0U;
	int r = snprintf(buf, cap,
	    "  CPUF scmi=ok(v%x) mode=%u live=%uMHz(c%u) d0=%u/%uMHz(boot=%u %u/%u) d1=%u/%uMHz(boot=%u %u/%u) busy=%u/%u%% tcpu=%d/%ddC tgpu=%ddC tier=%u ghz=%u set=%u/%u boost=%u\r\n"
	    "  CPUF-HW meas=%u(c%u)->%u(c%u)MHz d0[at=%x li=%u/%u p=%u..%u fc=%llx/db=%llx(a=%x,m=%llx) lim=%u..%u(%d) get=%u fcw=%u] d1[p=%u..%u fc=%llx/db=%llx(a=%x) lim=%u..%u(%d) get=%u fcw=%u]\r\n",
	    gCf.protoVer, gCf.gov.mode, live_mhz, live_core,
	    gCf.domains[0].cur_mhz, d0_max, gCf.domains[0].boot_mhz, gCf.domains[0].cur_idx, gCf.domains[0].opp_count,
	    (gCf.numDomains > 1U) ? gCf.domains[1].cur_mhz : 0U, d1_max,
	    (gCf.numDomains > 1U) ? gCf.domains[1].boot_mhz : 0U,
	    (gCf.numDomains > 1U) ? gCf.domains[1].cur_idx : 0U,
	    (gCf.numDomains > 1U) ? gCf.domains[1].opp_count : 0U,
	    (unsigned)(gCf.gov.last_busy_pm[0] / 10U),
	    (unsigned)(gCf.gov.last_busy_pm[1] / 10U),
	    (int)gCf.cpuTempDc[0], (int)gCf.cpuTempDc[1], (int)gCf.lastGpuTempDc, (unsigned)gCf.gov.therm_tier, (unsigned)gCf.gov.gpu_rate_hz,
	    gCf.gov.set_ok, gCf.gov.set_err, gCf.gov.boost_count,
	    gCf.initMeasMhz, gCf.initMeasCore, gCf.boostMeasMhz, gCf.boostMeasCore,
	    gCf.domains[0].domain_attrs, gCf.domains[0].level_indexing, gCf.domains[0].use_lidx,
	    gCf.domains[0].opp_perf[0], p0_top,
	    (unsigned long long)gCf.domains[0].fc_set.chan_addr,
	    (unsigned long long)gCf.domains[0].fc_set.db_addr,
	    gCf.domains[0].fc_set.attributes,
	    (unsigned long long)gCf.domains[0].fc_set.db_set_mask,
	    gCf.domains[0].lim_init_max, gCf.domains[0].lim_max, gCf.limSetRc[0], get0, gCf.fcWrites[0],
	    (gCf.numDomains > 1U) ? gCf.domains[1].opp_perf[0] : 0U, p1_top,
	    (unsigned long long)((gCf.numDomains > 1U) ? gCf.domains[1].fc_set.chan_addr : 0ULL),
	    (unsigned long long)((gCf.numDomains > 1U) ? gCf.domains[1].fc_set.db_addr : 0ULL),
	    (gCf.numDomains > 1U) ? gCf.domains[1].fc_set.attributes : 0U,
	    (gCf.numDomains > 1U) ? gCf.domains[1].lim_init_max : 0U,
	    (gCf.numDomains > 1U) ? gCf.domains[1].lim_max : 0U,
	    (gCf.numDomains > 1U) ? gCf.limSetRc[1] : 0, get1,
	    (gCf.numDomains > 1U) ? gCf.fcWrites[1] : 0U);
	return (r > 0) ? ((size_t)r < cap ? (size_t)r : cap - 1U) : 0U;
}
