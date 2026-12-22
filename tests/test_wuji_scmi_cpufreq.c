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

	/* Touch boost uses fix26 skin-comfort interactive floor (55% d0, 65% d1 -> 8/9 on top=15) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1000ULL, 1U, 0U, 500, WUJI_THERM_VALID, want);
	assert(gov.min_idx[0] == 0U && gov.min_idx[1] == 0U);
	assert(want[0] == 8U && want[1] == 9U && gov.boost_count == 1U && gov.therm_tier == 0U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* Still held across 400 ms touch hold window */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1300ULL, 1U, 0U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 8U && want[1] == 9U);
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1400ULL, 1U, 0U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 8U && want[1] == 9U);

	/* Fast step-down after 400 ms touch hold expires (busy=0 < 250pm & idle => -3 OPPs every 60 ms!) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1460ULL, 1U, 3U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 5U && want[1] == 6U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	/* Within 60 ms cooldown (< 1520 ms) stays put */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1500ULL, 1U, 3U, 500, WUJI_THERM_VALID, want);
	assert(want[0] == 5U && want[1] == 6U);
	/* Next steps drain cleanly to OPP 0 */
	for (uint32_t k = 1U; k <= 4U; k++) {
		wuji_cpufreq_gov_step(&gov, doms, ndom, 1520ULL + (uint64_t)k * 60ULL, 1U, 3U, 500, WUJI_THERM_VALID, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == 0U && want[1] == 0U);

	/* Moderate GPU burst (60 Hz = 48 submits / 800 ms, < 85 Hz) boosts to fix26 gpu_active floor (40%/48% -> 6/7) */
	gov.cur_idx[0] = 0U; gov.cur_idx[1] = 0U;
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6500ULL, 1U, 87U, 550, WUJI_THERM_VALID, want);
	assert(want[0] == 6U && want[1] == 7U);

	/* GPU hold is 250 ms: still held at 6750 ms, drops at 6760 ms */
	gov.cur_idx[0] = 6U; gov.cur_idx[1] = 7U;
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6750ULL, 1U, 87U, 550, WUJI_THERM_VALID, want);
	assert(want[0] == 6U && want[1] == 7U);
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6760ULL, 1U, 87U, 550, WUJI_THERM_VALID, want);
	assert(want[0] == 3U && want[1] == 4U);

	/* Sub-85 Hz GPU burst (80 Hz = 8 submits / 100 ms) is gpu_active only (6/7), NOT gpu_heavy */
	gov.cur_idx[0] = 0U; gov.cur_idx[1] = 0U;
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6860ULL, 1U, 95U, 650, WUJI_THERM_VALID, want);
	assert(want[0] == 6U && want[1] == 7U && gov.therm_tier == 0U);

	/* Heavy GPU burst (>= 85 Hz, e.g. 100 Hz = 8 submits / 80 ms) while < 70 C (69.9 C) boosts to 75%/80% (11/12)! */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6940ULL, 1U, 103U, 699, WUJI_THERM_VALID, want);
	assert(want[0] == 11U && want[1] == 12U && gov.therm_tier == 0U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* Track A skin-comfort thermal wall (fix26): 70 C enters tier 1 (70%/55% = 10/8), 76 C tier 2 (55%/42% = 8/6), 82 C tier 3 (35%/25% = 5/3).
	 * At t=7020, touch floor is 8/9 and can_step_down=true (60ms elapsed): d0 steps 11->9 (under cap 10), d1 steps 12->10 then caps to 8. */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 7020ULL, 2U, 111U, 700, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 1U && want[0] == 9U && want[1] == 8U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	wuji_cpufreq_gov_step(&gov, doms, ndom, 7100ULL, 3U, 119U, 760, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 2U && want[0] == 8U && want[1] == 6U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	wuji_cpufreq_gov_step(&gov, doms, ndom, 7180ULL, 4U, 127U, 820, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 3U && want[0] == 5U && want[1] == 3U);

	/* Screen-off steps down by 3 OPPs per 60 ms all the way to OPP 0 and ignores touch while off */
	gov.cur_idx[0] = 5U; gov.cur_idx[1] = 5U;
	for (uint32_t k = 1U; k <= 3U; k++) {
		wuji_cpufreq_gov_step(&gov, doms, ndom, 7240ULL + (uint64_t)k * 60ULL, 4U + k, 127U, 450, WUJI_THERM_SCREEN_OFF, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == 0U && want[1] == 0U && gov.therm_tier == 0U);

	/* Emergency flag overrides even when cool */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 9000ULL, 20U, 127U, 600, WUJI_THERM_VALID | WUJI_THERM_EMERGENCY, want);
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
	 *   gpu_heavy (75/80%): 20 / 24  (>= 85 Hz)
	 *   touch     (55/65%): 14 / 19
	 *   gpu_act   (40/48%): 10 / 14  (>= 24 Hz)
	 *   tier 1    (70/55%): 18 / 16  (enter >= 70.0 C / LIMITED, clear <= 67.0 C)
	 *   tier 2    (55/42%): 14 / 12  (enter >= 76.0 C,           clear <= 73.0 C)
	 *   tier 3    (35/25%):  9 /  7  (enter >= 82.0 C / EMERG,   clear <= 79.0 C) */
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

	/* Warm up touch boost: 55%/65% = 14/19 */
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 550, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 14U && want[1] == 19U);

	/* 69.9 C (699 dC): STILL tier 0! Heavy 160 Hz burst gets 75%/80% (20/24) */
	t += 50ULL; submits += 8U;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 699, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 20U && want[1] == 24U);

	const uint16_t b_full[2] = { 1000U, 1000U };

	/* 70.0 C (700 dC): enters Tier 1! Even at 100% CPU busy, capped to 70%/55% (18/16) */
	t += 50ULL; submits += 8U;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 700, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);

	/* Hysteresis band 67.1..69.9 C holds Tier 1 */
	t += 50ULL; submits += 8U;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 671, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);

	/* 67.0 C (670 dC): clears Tier 1 -> Tier 0! Heavy burst (NULL busy) resumes 20/24 */
	t += 50ULL; submits += 8U;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 670, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 20U && want[1] == 24U);

	/* 75.9 C enters Tier 1 (not Tier 2); 76.0 C enters Tier 2 (55%/42% = 14/12) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 759, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 760, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);

	/* Hysteresis band 73.1..75.9 C holds Tier 2; 73.0 C drops to Tier 1 (not Tier 0) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 731, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 730, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);

	/* 82.0 C enters Tier 3 (35%/25% = 9/7); 79.1 C holds Tier 3; 79.0 C drops to Tier 2 */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 820, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 791, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 790, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);

	/* Instant cool-down from Tier 3 (84.0 C) directly to 66.0 C cascades cleanly 3 -> 0 (touch 14/19) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 840, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 660, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 14U && want[1] == 19U);

	/* WUJI_THERM_LIMITED holds Tier 1 at 55 C until flag clears */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 550, WUJI_THERM_VALID | WUJI_THERM_LIMITED, b_full, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step(&gov, doms, 2U, t, touch, submits, 550, WUJI_THERM_VALID, want);
	assert(gov.therm_tier == 0U && want[0] == 14U && want[1] == 19U);

	/* WUJI_THERM_EMERGENCY holds Tier 3 at 75 C; clearing flag drops to Tier 2 (75 > 73 C) */
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 750, WUJI_THERM_VALID | WUJI_THERM_EMERGENCY, b_full, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);
	t += 50ULL; touch++;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, touch, submits, 750, WUJI_THERM_VALID, b_full, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);
}

static void
test_schedutil_busy_and_thermal_wall(void)
{
	/* Verify wuji_cpufreq_compute_cluster_busy() across 8 CPUs (0..5 -> d0, 6..7 -> d1) */
	uint64_t prev[WUJI_CPUFREQ_NUM_CPUS] = { 1000, 1000, 1000, 1000, 1000, 0, 2000, 2000 };
	uint64_t cur[WUJI_CPUFREQ_NUM_CPUS]  = { 1900, 1500, 1800, 1950, 2000, 0, 2000, 2900 };
	uint16_t busy[WUJI_SCMI_MAX_DOMAINS] = { 999U, 999U };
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
	doms[0].domain_id = 0U; doms[0].opp_count = 28U; doms[0].cur_idx = 0U;
	for (uint32_t i = 0U; i < 28U; i++) {
		doms[0].opp_mhz[i] = 600U + (i * (3628U - 600U)) / 27U;
	}
	doms[1].domain_id = 1U; doms[1].opp_count = 31U; doms[1].cur_idx = 0U;
	for (uint32_t i = 0U; i < 31U; i++) {
		doms[1].opp_mhz[i] = 800U + (i * (4740U - 800U)) / 30U;
	}

	struct wuji_cpufreq_gov gov;
	wuji_cpufreq_gov_init(&gov, 2U, doms, 2U);
	assert(gov.min_idx[0] == 0U && gov.min_idx[1] == 0U);
	uint32_t want[2] = { 0U, 0U };
	uint64_t t = 1000ULL;

	/* 1. Low background utilization (< 150pm) stays at OPP 0 */
	uint16_t b_low[2] = { 100U, 149U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 500, WUJI_THERM_VALID, b_low, want);
	assert(want[0] == 0U && want[1] == 0U);
	assert(gov.last_busy_pm[0] == 100U && gov.last_busy_pm[1] == 149U);

	/* 2. Moderate utilization (500pm = 50% busy on d0, 0 on d1): d0 = 0 + (27*625)/1000 = 16, d1 stays 0 */
	t += 20ULL;
	uint16_t b_mid[2] = { 500U, 0U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 500, WUJI_THERM_VALID, b_mid, want);
	assert(want[0] == 16U && want[1] == 0U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 3. Non-interactive 80% busy on d0 is capped to ~65% OPP (idx 17, ~2.5 GHz), d1 stays 0 */
	t += 20ULL;
	uint16_t b_hi[2] = { 800U, 0U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 500, WUJI_THERM_VALID, b_hi, want);
	assert(want[0] == 17U && want[1] == 0U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 4. Non-interactive Prime spike (850pm busy on d1, touch=0, gpu=0) is capped to ~75% OPP (idx 22)!
	 *    d0 has busy=100 < 250pm & !touch & !gpu => fast step-down by 3 OPPs (17 -> 14)! */
	t += 20ULL;
	uint16_t b_prime[2] = { 100U, 850U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 0U, 0U, 550, WUJI_THERM_VALID, b_prime, want);
	assert(want[1] == 22U && gov.therm_tier == 0U);
	assert(want[0] == 14U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 4b. Step-down during active touch (busy=100 < 250pm, touch=1): d0 holds touch floor 14, d1 steps down 22 -> 20 */
	t += 60ULL;
	uint16_t b_light[2] = { 100U, 0U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 1U, 0U, 550, WUJI_THERM_VALID, b_light, want);
	assert(want[0] == 14U && want[1] == 20U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 4c. Step-down when busy >= 250pm (even without touch/gpu): steps down by 2 OPPs (14 -> 12) */
	gov.touch_hold_until_ms = 0ULL;
	t += 60ULL;
	uint16_t b_med_down[2] = { 300U, 0U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 1U, 0U, 550, WUJI_THERM_VALID, b_med_down, want);
	assert(want[0] == 12U && want[1] == 17U); /* d0 busy=300 -> -2 OPPs; d1 busy=0 & idle -> -3 OPPs */
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 4d. Non-interactive 95% busy on both clusters: d0 capped at 65% (17), d1 capped at 75% (22). */
	gov.touch_hold_until_ms = 0ULL;
	t += 20ULL;
	uint16_t b_full[2] = { 950U, 950U };
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 1U, 0U, 600, WUJI_THERM_VALID, b_full, want);
	assert(want[0] == 17U && want[1] == 22U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 5. Interactive touch burst with 95% busy unlocks full 100% (27/30)! */
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 2U, 0U, 600, WUJI_THERM_VALID, b_full, want);
	assert(want[0] == 27U && want[1] == 30U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* 6. Skin-comfort thermal wall STRICTLY enforces caps even at 100% CPU busy + touch! */
	uint16_t b_max[2] = { 1000U, 1000U };
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 2U, 0U, 700, WUJI_THERM_VALID, b_max, want);
	assert(gov.therm_tier == 1U && want[0] == 18U && want[1] == 16U);
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 3U, 0U, 760, WUJI_THERM_VALID, b_max, want);
	assert(gov.therm_tier == 2U && want[0] == 14U && want[1] == 12U);
	t += 20ULL;
	wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 4U, 0U, 820, WUJI_THERM_VALID, b_max, want);
	assert(gov.therm_tier == 3U && want[0] == 9U && want[1] == 7U);

	/* 7. Screen-off ignores 100% CPU busy_pm and steps down by 2 OPPs/60ms (busy >= 250) to OPP 0! */
	gov.cur_idx[0] = 6U; gov.cur_idx[1] = 6U;
	for (uint32_t k = 1U; k <= 4U; k++) {
		t += 60ULL;
		wuji_cpufreq_gov_step_ex(&gov, doms, 2U, t, 4U + k, 0U, 500, WUJI_THERM_SCREEN_OFF, b_max, want);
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
	printf("wuji sm8850 pdp-scmi cpufreq (v3 + v4 + FastChannel 0x0B + Limits 0x05/0x06 + schedutil busy + 70/76/82C skin-comfort + 400ms touch + fast step-down) tests: ALL PASS\n");
	return 0;
}
