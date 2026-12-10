/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host ASan+UBSan unit tests for SM8850 PDP-SCMI Protocol 0x13 (v3 + v4.0 0x40000) + Auto Governor. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wuji_scmi_cpufreq_proto.c"

struct fake_pdp {
	uint32_t proto_ver;
	bool     level_indexing;
	uint32_t dom_opps[2][16];
	uint32_t cur_perf[2];
	uint32_t set_calls;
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
run_case(uint32_t ver, bool idx_mode)
{
	struct fake_pdp f;
	memset(&f, 0, sizeof(f));
	f.proto_ver = ver;
	f.level_indexing = idx_mode;
	for (uint32_t i = 0U; i < 16U; i++) {
		f.dom_opps[0][i] = 384U + i * 216U;  /* 384..3624 MHz */
		f.dom_opps[1][i] = 1000U + i * 240U; /* 1000..4600 MHz */
	}
	f.cur_perf[0] = idx_mode ? 0U : 384U;
	f.cur_perf[1] = idx_mode ? 2U : 1480U;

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

	struct wuji_cpufreq_gov gov;
	wuji_cpufreq_gov_init(&gov, 2U, doms, ndom);
	uint32_t want[2] = { 0, 0 };

	wuji_cpufreq_gov_step(&gov, doms, ndom, 1000ULL, 1U, 0U, 500, 1U, want);
	assert(want[0] == 15U && want[1] == 15U && gov.boost_count == 1U);
	gov.cur_idx[0] = want[0]; gov.cur_idx[1] = want[1];

	/* Still held at peak during 2500 ms touch boost window (covers app launch) */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 3000ULL, 1U, 0U, 500, 1U, want);
	assert(want[0] == 15U && want[1] == 15U);

	/* Gentle step-down after touch hold expires */
	wuji_cpufreq_gov_step(&gov, doms, ndom, 3800ULL, 1U, 0U, 500, 1U, want);
	assert(want[0] == 14U && want[1] == 14U);

	gov.cur_idx[0] = 8U; gov.cur_idx[1] = 8U;
	wuji_cpufreq_gov_step(&gov, doms, ndom, 5000ULL, 1U, 42U, 550, 1U, want);
	assert(want[0] >= 14U && want[1] >= 14U);

	wuji_cpufreq_gov_step(&gov, doms, ndom, 5100ULL, 2U, 42U, 950, 5U, want);
	assert(want[0] <= 9U && want[1] <= 9U);

	assert(wuji_scmi_perf_set(&tr, 0U, doms[0].opp_perf[15], &st) == 0);
	assert(f.cur_perf[0] == (idx_mode ? 15U : doms[0].opp_perf[15]));
	f.fail_next = true;
	assert(wuji_scmi_perf_set(&tr, 0U, doms[0].opp_perf[0], &st) != 0);
}

int
main(void)
{
	run_case(0x00030000U, false);
	run_case(0x00040000U, false);
	run_case(0x00040000U, true);
	printf("wuji sm8850 pdp-scmi cpufreq (v3 + v4 + idx) + auto-governor tests: ALL PASS\n");
	return 0;
}
