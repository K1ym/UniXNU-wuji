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
	uint32_t want[2] = { 0, 0 };

	/* fix16: Touch boost uses cool interactive ceiling (72% d0, 58% d1), not 100% 4.74 GHz */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 1000ULL, 1U, 0U, 500, 1U, want);
	assert(want[0] == 10U && want[1] == 8U && gov.boost_count == 1U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* Still held across 1500 ms inertial scroll fling window (fix17) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 2400ULL, 1U, 0U, 500, 1U, want);
	assert(want[0] == 10U && want[1] == 8U);

	/* Gentle step-down after 1500 ms touch hold expires (even with 12 Hz idle Clock widget submits!) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 2700ULL, 1U, 3U, 500, 1U, want);
	assert(want[0] == 9U && want[1] == 7U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	for (uint32_t k = 1U; k <= 12U; k++) {
		wuji_cpufreq_gov_step(&gov, doms, ndom, 2700ULL + (uint64_t)k * 250ULL, 1U, 3U + k * 3U, 500, 1U, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == gov.min_idx[0] && want[1] == gov.min_idx[1] && gov.min_idx[0] <= 4U);

	/* Moderate GPU burst (60 Hz = 48 submits / 800 ms, < 75 Hz) boosts to cool UI animation tier (65%/52%) */
	gov.cur_idx[0] = 4U; gov.cur_idx[1] = 4U;
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6500ULL, 1U, 87U, 550, 1U, want);
	assert(want[0] == 9U && want[1] == 7U);

	/* Heavy GPU burst (80 Hz = 8 submits / 100 ms, >= 75 Hz) while cool (< 68 C) boosts to 82%/70% */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6600ULL, 1U, 95U, 550, 1U, want);
	assert(want[0] == 12U && want[1] == 10U);

	/* Strict thermal wall at 72 C & 78 C applies EVEN during active touch! */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6100ULL, 2U, 100U, 730, 1U, want);
	assert(want[0] <= 8U && want[1] <= 6U);
	wuji_cpufreq_gov_step(&gov, doms, ndom, 6200ULL, 3U, 100U, 790, 1U, want);
	assert(want[0] <= 6U && want[1] <= 4U);

	/* Screen-off steps down all the way to OPP 0 */
	gov.cur_idx[0] = 5U; gov.cur_idx[1] = 5U;
	for (uint32_t k = 1U; k <= 8U; k++) {
		wuji_cpufreq_gov_step(&gov, doms, ndom, 7000ULL + (uint64_t)k * 100ULL, 3U, 100U, 450, WUJI_THERM_SCREEN_OFF, want);
		gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];
	}
	assert(want[0] == 0U && want[1] == 0U);

	/* Emergency thermal cap (>= 85 C) clamps tightly even during touch */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 9000ULL, 4U, 100U, 860, 5U, want);
	assert(want[0] <= 4U && want[1] <= 3U);

	/* SM8850 TSENS 12-bit signed decidegrees decoder */
	assert(wuji_tsens_decode_status(0U) == WUJI_TSENS_INVALID_DC);
	assert(wuji_tsens_decode_status(WUJI_TSENS_VALID_BIT | 425U) == 425);
	assert(wuji_tsens_decode_status(WUJI_TSENS_VALID_BIT | 0xFF6U) == -10);

	assert(wuji_scmi_perf_set(&tr, 0U, doms[0].opp_perf[15], &st) == 0);
	assert(f.cur_perf[0] == (idx_mode ? 15U : doms[0].opp_perf[15]));
	f.fail_next = true;
	assert(wuji_scmi_perf_set(&tr, 0U, doms[0].opp_perf[0], &st) != 0);
}

int
main(void)
{
	run_case(0x00030000U, false, false);
	run_case(0x00040000U, false, true);
	run_case(0x00040000U, true,  true);
	printf("wuji sm8850 pdp-scmi cpufreq (v3 + v4 + FastChannel 0x0B + Limits 0x05/0x06) tests: ALL PASS\n");
	return 0;
}
