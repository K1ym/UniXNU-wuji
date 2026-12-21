/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host ASan+UBSan unit tests for SM8850 PDP-SCMI Protocol 0x13 (v3 + v4.0 0x40000) + Auto Governor. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wuji_scmi_cpufreq_proto.c"

struct fake_pdp {
	uint32_t proto_ver;
	bool     level_indexing;
	bool     has_fastchannel;
	uint32_t dom_opps[2][16];
	uint32_t cur_perf[2];
	uint32_t lim_min[2];
	uint32_t lim_max[2];
	uint32_t set_calls;
	uint32_t lim_set_calls;
	bool     fail_next;
};

static int
fake_xfer(void *ctx, uint32_t header,
          const uint32_t *tx, uint32_t tx_n,
          uint32_t *rx, uint32_t rx_cap, uint32_t *rx_n)
{
	struct fake_pdp *f = (struct fake_pdp *)ctx;
	if (f->fail_next) { f->fail_next = false; return -3; }
	uint8_t msg_id   = (uint8_t)(header & 0xFFU);
	uint8_t proto_id = (uint8_t)((header >> 10) & 0xFFU);
	assert(proto_id == WUJI_SCMI_PROTO_PERF);
	memset(rx, 0, rx_cap * sizeof(uint32_t));

	if (msg_id == WUJI_SCMI_MSG_VERSION) {
		rx[0] = 0U; rx[1] = f->proto_ver; *rx_n = 2U;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_PROTO_ATTRS) {
		rx[0] = 0U; rx[1] = 2U; *rx_n = 2U;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_DOMAIN_ATTRS) {
		assert(tx_n == 1U && tx[0] < 2U);
		uint32_t d = tx[0];
		rx[0] = 0U;
		rx[1] = 0xC0000000U | (f->level_indexing ? (1U << 25) : 0U);
		rx[2] = 0U;
		rx[3] = (d == 0U) ? 3628800U : 4608000U;
		rx[4] = (d == 0U) ? 3628U    : 4608U;
		const char *nm = (d == 0U) ? "cpu-perf" : "cpu-prime";
		memcpy(&rx[5], nm, strlen(nm) + 1U);
		*rx_n = 9U;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_DESCRIBE_LEVELS) {
		assert(tx_n == 2U && tx[0] < 2U);
		uint32_t d = tx[0], idx = tx[1];
		uint32_t stride = (f->proto_ver >= 0x40000U) ? 5U : 3U;
		uint32_t max_per_msg = (rx_cap - 2U) / stride;
		uint32_t ret = (idx < 16U) ? (((16U - idx) > max_per_msg) ? max_per_msg : (16U - idx)) : 0U;
		uint32_t rem = (idx + ret < 16U) ? (16U - idx - ret) : 0U;
		rx[0] = 0U;
		rx[1] = (rem << 16) | ret;
		for (uint32_t k = 0U; k < ret; k++) {
			rx[2U + k * stride + 0U] = f->dom_opps[d][idx + k];
			rx[2U + k * stride + 1U] = 100U + (idx + k) * 50U;
			rx[2U + k * stride + 2U] = 0U;
			if (stride == 5U) {
				rx[2U + k * stride + 3U] = f->dom_opps[d][idx + k] * 1000U; /* kHz */
				rx[2U + k * stride + 4U] = idx + k;                         /* level_index */
			}
		}
		*rx_n = 2U + ret * stride;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_LIMITS_GET) {
		assert(tx_n == 1U && tx[0] < 2U);
		rx[0] = 0U;
		rx[1] = f->lim_max[tx[0]];
		rx[2] = f->lim_min[tx[0]];
		*rx_n = 3U;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_LIMITS_SET) {
		assert(tx_n == 3U && tx[0] < 2U);
		f->lim_max[tx[0]] = tx[1];
		f->lim_min[tx[0]] = tx[2];
		f->lim_set_calls++;
		rx[0] = 0U; *rx_n = 1U;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_DESCRIBE_FC) {
		assert(tx_n == 2U && tx[0] < 2U);
		if (!f->has_fastchannel) {
			rx[0] = (uint32_t)(-2); /* SCMI_NOT_SUPPORTED */
			*rx_n = 1U;
			return 0;
		}
		uint32_t d = tx[0], mid = tx[1];
		rx[0] = 0U;
		if (mid == WUJI_SCMI_MSG_LEVEL_SET) {
			rx[1]  = 0x1U; /* has_db=1, 32-bit doorbell */
			rx[2]  = 100U; /* rate_limit */
			rx[3]  = 0x81F08200U + d * 0x10U; /* chan_addr_lo */
			rx[4]  = 0U;                      /* chan_addr_hi */
			rx[5]  = 4U;                      /* chan_size */
			rx[6]  = 0x19980100U + d * 0x8U;  /* db_addr_lo */
			rx[7]  = 0U;
			rx[8]  = 0x1U;                    /* db_set_mask_lo */
			rx[9]  = 0U;
			rx[10] = 0U;                      /* db_preserve_mask_lo */
			rx[11] = 0U;
			*rx_n  = 12U;
		} else if (mid == WUJI_SCMI_MSG_LEVEL_GET) {
			rx[1] = 0x0U; /* read-only, no doorbell */
			rx[2] = 0U;
			rx[3] = 0x81F08240U + d * 0x10U;
			rx[4] = 0U;
			rx[5] = 4U;
			*rx_n = 6U;
		} else {
			rx[0] = (uint32_t)(-2);
			*rx_n = 1U;
		}
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_LEVEL_GET) {
		assert(tx_n == 1U && tx[0] < 2U);
		rx[0] = 0U; rx[1] = f->cur_perf[tx[0]]; *rx_n = 2U;
		return 0;
	}
	if (msg_id == WUJI_SCMI_MSG_LEVEL_SET) {
		assert(tx_n == 2U && tx[0] < 2U);
		f->cur_perf[tx[0]] = tx[1];
		f->set_calls++;
		rx[0] = 0U; *rx_n = 1U;
		return 0;
	}
	return -99;
}

static void
run_case(uint32_t ver, bool idx_mode, bool has_fc)
{
	struct fake_pdp f;
	memset(&f, 0, sizeof(f));
	f.proto_ver = ver;
	f.level_indexing = idx_mode;
	f.has_fastchannel = has_fc;
	for (uint32_t i = 0U; i < 16U; i++) {
		f.dom_opps[0][i] = 384U + i * 216U;  /* 384..3624 MHz */
		f.dom_opps[1][i] = 1000U + i * 240U; /* 1000..4600 MHz */
	}
	f.cur_perf[0] = idx_mode ? 0U : 384U;
	f.cur_perf[1] = idx_mode ? 2U : 1480U;
	f.lim_min[0]  = idx_mode ? 0U : 384U;
	f.lim_max[0]  = idx_mode ? 6U : 1680U; /* simulated UEFI boot clamp! */
	f.lim_min[1]  = idx_mode ? 0U : 1000U;
	f.lim_max[1]  = idx_mode ? 3U : 1720U;

	struct wuji_scmi_transport tr = { &f, fake_xfer };
	uint32_t out_ver = 0U, ndom = 0U;
	int32_t st = 0;
	struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS];
	assert(wuji_scmi_probe_perf(&tr, &out_ver, &ndom, doms, &st) == 0);
	assert(out_ver == ver && ndom == 2U && st == 0);
	assert(doms[0].opp_count == 16U && doms[1].opp_count == 16U);
	assert(doms[0].cur_idx == 0U && doms[0].cur_mhz == 384U);
	assert(doms[1].cur_idx == 2U && doms[1].cur_mhz == 1480U);
	assert(doms[0].opp_mhz[15] >= 3620U && doms[1].opp_mhz[15] >= 4590U);
	assert(doms[0].opp_lidx[15] == 15U && doms[1].opp_lidx[15] == 15U);
	assert(doms[0].lim_init_max == f.lim_max[0] && doms[1].lim_init_max == f.lim_max[1]);

	/* Verify FastChannel descriptor parsing matches ClockDxe.efi 44-byte layout */
	if (has_fc) {
		assert(doms[0].fc_set.valid == 1U && doms[0].fc_set.has_db == 1U);
		assert(doms[0].fc_set.chan_addr == 0x81F08200ULL);
		assert(doms[0].fc_set.db_addr   == 0x19980100ULL);
		assert(doms[0].fc_set.db_set_mask == 1ULL && doms[0].fc_set.db_preserve_mask == 0ULL);
		assert(doms[1].fc_set.chan_addr == 0x81F08210ULL && doms[1].fc_set.db_addr == 0x19980108ULL);
		assert(doms[0].fc_get.valid == 1U && doms[0].fc_get.has_db == 0U);
		assert(doms[0].fc_get.chan_addr == 0x81F08240ULL);
	} else {
		assert(doms[0].fc_set.valid == 0U && doms[0].fc_get.valid == 0U);
	}

	/* Verify PERF_LIMITS_SET (0x05) lifts simulated boot clamp */
	assert(wuji_scmi_perf_limits_set(&tr, 1U, doms[1].opp_perf[15], doms[1].opp_perf[0], &st) == 0);
	uint32_t rmax = 0U, rmin = 0U;
	assert(wuji_scmi_perf_limits_get(&tr, 1U, &rmax, &rmin, &st) == 0);
	assert(rmax == doms[1].opp_perf[15] && rmin == doms[1].opp_perf[0]);

	/* Verify wuji_scmi_domain_set_arg honors use_lidx fallback */
	assert(wuji_scmi_domain_set_arg(&doms[1], 15U) == doms[1].opp_perf[15]);
	doms[1].use_lidx = 1U;
	assert(wuji_scmi_domain_set_arg(&doms[1], 15U) == 15U);
	doms[1].use_lidx = 0U;

	struct wuji_cpufreq_gov gov;
	wuji_cpufreq_gov_init(&gov, 2U, doms, ndom);
	assert(gov.therm_tier == 0U);
	uint32_t want[2] = { 0, 0 };

	/* Touch boost uses cool interactive ceiling (80% d0, 85% d1 -> 12/12 on top=15) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1000ULL, 1U, 0U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 12U && want[1] == 12U && gov.boost_count == 1U && gov.therm_tier == 0U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* Still held across 650 ms touch hold window */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1550ULL, 1U, 0U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 12U && want[1] == 12U);
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1650ULL, 1U, 0U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 12U && want[1] == 12U);

	/* Gentle step-down after 650 ms touch hold expires (even with 12 Hz idle Clock widget submits!) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1750ULL, 1U, 3U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 11U && want[1] == 11U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	for (uint32_t k = 1U; k <= 12U; k++) {
		wuji_cpufreq_gov_step(&gov, doms, ndom, 1750ULL + (uint64_t)k * 250ULL, 1U, 3U + k * 3U, 500, WUJI_THERM_VALID, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == gov.min_idx[0] && want[1] == gov.min_idx[1] && gov.min_idx[0] <= 4U);

	/* Moderate GPU burst (60 Hz = 48 submits / 800 ms, < 75 Hz) boosts to cool UI animation tier (72%/70% -> 10/10) */
	gov.cur_idx[0] = 4U; gov.cur_idx[1] = 4U;
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6500ULL, 1U, 87U, 550, WUJI_THERM_VALID, want);
	assert(want[0] == 10U && want[1] == 10U);

	/* Heavy GPU burst (80 Hz = 8 submits / 100 ms, >= 75 Hz) while < 84 C (e.g. 82 C) boosts to 90%/92% (13/13)! */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6600ULL, 1U, 95U, 820, WUJI_THERM_VALID, want);
	assert(want[0] == 13U && want[1] == 13U && gov.therm_tier == 0U);

	/* Track A thermal wall (fix25): 84 C enters tier 1 (70%/55%), 89 C enters tier 2 (55%/42%), 94 C enters tier 3 (35%/25%) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6700ULL, 2U, 103U, 840, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 10U && want[1] == 8U);
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6800ULL, 3U, 111U, 890, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 2U && want[0] == 8U && want[1] == 6U);
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6900ULL, 4U, 119U, 940, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 3U && want[0] == 5U && want[1] == 3U);

	/* Screen-off steps down all the way to OPP 0 and ignores touch while off */
	gov.cur_idx[0] = 5U; gov.cur_idx[1] = 5U;
	for (uint32_t k = 1U; k <= 8U; k++) {
		wuji_cpufreq_gov_step(&gov, doms, ndom, 7000ULL + (uint64_t)k * 100ULL, 4U + k, 119U, 450, WUJI_THERM_SCREEN_OFF, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == 0U && want[1] == 0U && gov.therm_tier == 0U);

	/* Emergency flag overrides even when cool */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 9000ULL, 20U, 119U, 600, WUJI_THERM_VALID | WUJI_THERM_EMERGENCY, want);
	assert(gov.therm_tier == 3U && want[0] <= 5U && want[1] <= 3U);

	/* SM8850 TSENS 12-bit signed decidegrees decoder */
	assert(wuji_tsens_decode_status(0U) == WUJI_TSENS_INVALID_DC);
	assert(wuji_tsens_decode_status(WUJI_TSENS_VALID_BIT | 425U) == 425);
	assert(wuji_tsens_decode_status(WUJI_TSENS_VALID_BIT | 0xFF6U) == -10);

	assert(wuji_scmi_perf_set(&tr, 0U, doms[0].opp_perf[15], &st) == 0);
	assert(f.cur_perf[0] == (idx_mode ? 15U : doms[0].opp_perf[15]));
	f.fail_next = true;
	assert(wuji_scmi_perf_set(&tr, 0U, doms[0].opp_perf[0], &st) != 0);
}

static void
test_thermal_hysteresis_wuji_opps(void)
{
	/* Realistic TB324ZC SM8850 OPP tables: d0 = 28 OPPs (top=27), d1 = 31 OPPs (top=30).
	 *   gpu_heavy (90/92%): 24 / 27
	 *   touch     (80/85%): 21 / 25
	 *   gpu_act   (72/70%): 19 / 21
	 *   tier 1    (70/55%): 18 / 16  (enter >= 84.0 C / LIMITED, clear <= 81.0 C)
	 *   tier 2    (55/42%): 14 / 12  (enter >= 89.0 C,           clear <= 86.0 C)
	 *   tier 3    (35/25%):  9 /  7  (enter >= 94.0 C / EMERG,   clear <= 90.0 C) */
	struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS];
	memset(doms, 0, sizeof(doms));
	doms[0].domain_id = 0U; doms[0].opp_count = 28U; doms[0].cur_idx = 7U;
	doms[1].domain_id = 1U; doms[1].opp_count = 31U; doms[1].cur_idx = 7U;

	struct wuji_cpufreq_gov gov;
	wuji_cpufreq_gov_init(&gov, 2U, doms, 2U);
	uint32_t want[2] = { 0U, 0U };
	uint64_t t = 1000ULL;
	uint32_t touch = 1U;
	uint32_t submits = 0U;

	/* Warm up GPU submit window so 75+ Hz heavy burst is active */
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 700, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 21U && want[1] == 25U);

	/* 83.9 C (839 dC): STILL tier 0! Heavy 80 Hz burst gets full 90%/92% (24/27) */
	t += 100ULL; submits += 8U;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 839, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 24U && want[1] == 27U);

	/* 84.0 C (840 dC): enters Tier 1; touch CANNOT bypass (clamped 21/25 -> 18/16) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 840, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);

	/* Hysteresis band 81.1..83.9 C holds Tier 1 (does NOT bounce back to 21/25 or 24/27) */
	t += 50ULL; submits += 8U;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 825, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 811, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);

	/* 81.0 C (810 dC): clears Tier 1 -> Tier 0! Heavy burst resumes 24/27 */
	t += 50ULL; submits += 8U;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 810, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 24U && want[1] == 27U);

	/* 88.9 C enters Tier 1 (not Tier 2); 89.0 C enters Tier 2 (55%/42% = 14/12) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 889, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 890, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);

	/* Hysteresis band 86.1..88.9 C holds Tier 2; 86.0 C drops to Tier 1 (not Tier 0) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 861, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 860, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);

	/* 94.0 C enters Tier 3 (35%/25% = 9/7); 90.1 C holds Tier 3; 90.0 C drops to Tier 2 */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 940, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 901, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 900, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);

	/* Instant cool-down from Tier 3 (96.0 C) directly to 80.0 C cascades cleanly 3 -> 0 */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 960, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 800, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 21U && want[1] == 25U);

	/* WUJI_THERM_LIMITED holds Tier 1 at 65 C until flag clears */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 650, WUJI_THERM_VALID | WUJI_THERM_LIMITED, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 650, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 21U && want[1] == 25U);

	/* WUJI_THERM_EMERGENCY holds Tier 3 at 88 C; clearing flag drops to Tier 2 (88 > 86 C) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 880, WUJI_THERM_VALID | WUJI_THERM_EMERGENCY, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 880, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);
}

static void
test_schedutil_busy_and_thermal_wall(void)
{
	/* Verify wuji_cpufreq_compute_cluster_busy() across 8 CPUs (0..5 -> d0, 6..7 -> d1) */
	uint64_t prev[WUJI_CPUFREQ_NUM_CPUS] = { 1000, 1000, 1000, 1000, 1000, 0, 2000, 2000 };
	uint64_t cur[WUJI_CPUFREQ_NUM_CPUS]  = { 1900, 1500, 1800, 1950, 2000, 0, 2000, 2900 };
	uint16_t busy[WUJI_SCMI_MAX_DOMAINS] = { 999U, 999U };
	/* dt = 1000:
	 *   cpu0: di=900 -> 100pm; cpu1: di=500 -> 500pm; cpu2: 200pm; cpu3: 50pm; cpu4: 0pm;
	 *   cpu5: 0/0 (offline!) -> MUST be 0pm (not 1000pm)! => d0 max = 500pm
	 *   cpu6: prev=2000 cur=2000 -> di=0 -> 1000pm (100% busy!); cpu7: di=900 -> 100pm => d1 max = 1000pm */
	wuji_cpufreq_compute_cluster_busy(1000ULL, cur, prev, busy);
	assert(busy[0] == 500U && busy[1] == 1000U);

	/* Zero dt_ticks and backward idle delta are safe (0 busy, no UB/underflow) */
	uint64_t back[WUJI_CPUFREQ_NUM_CPUS] = { 100, 100, 100, 100, 100, 0, 100, 100 };
	uint64_t prev_copy[WUJI_CPUFREQ_NUM_CPUS];
	memcpy(prev_copy, prev, sizeof(prev_copy));
	wuji_cpufreq_compute_cluster_busy(0ULL, back, prev_copy, busy);
	assert(busy[0] == 0U && busy[1] == 0U);
	wuji_cpufreq_compute_cluster_busy(1000ULL, back, prev, busy);
	assert(busy[0] == 0U && busy[1] == 0U);

	/* Build realistic SM8850 OPP tables: d0 = 28 OPPs (600..3628 MHz), d1 = 31 OPPs (800..4740 MHz) */
	struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS];
	memset(doms, 0, sizeof(doms));
	doms[0].domain_id = 0U; doms[0].opp_count = 28U; doms[0].cur_idx = 7U;
	for (uint32_t i = 0U; i < 28U; i++) {
		doms[0].opp_mhz[i] = 600U + (i * (3628U - 600U)) / 27U;
	}
	doms[1].domain_id = 1U; doms[1].opp_count = 31U; doms[1].cur_idx = 7U;
	for (uint32_t i = 0U; i < 31U; i++) {
		doms[1].opp_mhz[i] = 800U + (i * (4740U - 800U)) / 30U;
	}

	struct wuji_cpufreq_gov gov;
	wuji_cpufreq_gov_init(&gov, 2U, doms, 2U);
	uint32_t want[2] = { 0U, 0U };
	uint64_t t = 1000ULL;

	/* 1. Low background utilization (< 150pm) does NOT boost from idle min_idx (7/7) */
	uint16_t b_low[2] = { 100U, 149U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 500, WUJI_THERM_VALID, b_low, want);
	assert(want[0] == gov.min_idx[0] && want[1] == gov.min_idx[1]);
	assert(gov.last_busy_pm[0] == 100U && gov.last_busy_pm[1] == 149U);

	/* 2. Moderate utilization (500pm = 50% busy on d0, 0 on d1): d0 ramps smoothly with 1.25x headroom, d1 stays idle */
	t += 20ULL;
	uint16_t b_mid[2] = { 500U, 0U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 500, WUJI_THERM_VALID, b_mid, want);
	/* d0: flr=7, top=27, headroom=625 => 7 + (20*625)/1000 = 19; d1 stays at flr=7 */
	assert(want[0] == 19U && want[1] == gov.min_idx[1]);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 3. Sustained 80% busy on d0 ramps further via cur_scaled/linear demand */
	t += 20ULL;
	uint16_t b_hi[2] = { 800U, 0U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 500, WUJI_THERM_VALID, b_hi, want);
	assert(want[0] == 27U && want[1] == gov.min_idx[1]);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 4. Non-interactive Prime spike (850pm busy on d1, touch=0, gpu=0) is capped to ~75% OPP (idx 22)! */
	t += 20ULL;
	uint16_t b_prime[2] = { 100U, 850U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 550, WUJI_THERM_VALID, b_prime, want);
	assert(want[1] == 22U && gov.therm_tier == 0U);
	/* d0 does not cliff-drop (dt < 80ms since last_step_down_ms=0 -> can_step_down=true -> 26) */
	assert(want[0] == 26U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 4b. Non-interactive 95% busy on both clusters: d0 reaches full 100% (idx 27), d1 stays capped at 75% (idx 22). */
	t += 20ULL;
	uint16_t b_full[2] = { 950U, 950U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 600, WUJI_THERM_VALID, b_full, want);
	assert(want[0] == 27U && want[1] == 22U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 5. Interactive touch burst with 95% busy on both clusters unlocks full 100% (idx 27 = 3.63 GHz, idx 30 = 4.74 GHz)! */
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 1U, 0U, 600, WUJI_THERM_VALID, b_full, want);
	assert(want[0] == 27U && want[1] == 30U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 6. Thermal wall STRICTLY enforces caps even at 100% CPU busy + touch! */
	uint16_t b_max[2] = { 1000U, 1000U };
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 1U, 0U, 840, WUJI_THERM_VALID, b_max, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 2U, 0U, 890, WUJI_THERM_VALID, b_max, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 3U, 0U, 940, WUJI_THERM_VALID, b_max, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);

	/* 7. Screen-off ignores 100% CPU busy_pm and steps all the way down to OPP 0! */
	gov.cur_idx[0] = 6U; gov.cur_idx[1] = 6U;
	for (uint32_t k = 1U; k <= 8U; k++) {
		t += 100ULL;
		wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 3U + k, 0U, 500, WUJI_THERM_SCREEN_OFF, b_max, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == 0U && want[1] == 0U && gov.therm_tier == 0U);
}

int
main(void)
{
	run_case(0x00030000U, false, false);
	run_case(0x00040000U, false, true);
	run_case(0x00040000U, true,  true);
	test_thermal_hysteresis_wuji_opps();
	test_schedutil_busy_and_thermal_wall();
	printf("wuji sm8850 pdp-scmi cpufreq (v3 + v4 + FastChannel 0x0B + Limits 0x05/0x06 + schedutil busy + 84/89/94C hysteresis + 650ms touch + 75%% bg Prime cap) tests: ALL PASS\n");
	return 0;
}
