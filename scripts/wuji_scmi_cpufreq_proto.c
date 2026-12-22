/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 ARM SCMI Performance Protocol (0x13, v2/v3 & v4.0 0x40000) + Dual-Cluster CPU Auto Governor.
 * Pure freestanding C (no libc/OS headers) for identical kernel + host ASan/UBSan execution. */
#include "wuji_scmi_cpufreq_proto.h"

uint32_t
wuji_scmi_perf_to_mhz(const struct wuji_scmi_domain *d, uint32_t perf)
{
	if (perf == 0U) return 0U;
	if (d && d->sustained_freq_khz > 0U && d->sustained_perf > 0U) {
		uint64_t khz = ((uint64_t)perf * (uint64_t)d->sustained_freq_khz + (d->sustained_perf / 2U))
		               / (uint64_t)d->sustained_perf;
		return (uint32_t)((khz + 500ULL) / 1000ULL);
	}
	if (perf > 100000U) return (perf + 500U) / 1000U;
	return perf;
}

static uint32_t
indicative_to_mhz(uint32_t freq_raw)
{
	if (freq_raw == 0U) return 0U;
	/* SCMI v4 indicative_freq is in kHz (e.g. 384000..4608000) or MHz */
	if (freq_raw > 100000U) return (freq_raw + 500U) / 1000U;
	return freq_raw;
}

static uint32_t
find_nearest_opp_idx(const struct wuji_scmi_domain *d, uint32_t perf_or_idx)
{
	if (!d || d->opp_count == 0U) return 0U;
	uint32_t best = 0U;
	uint32_t best_diff = 0xFFFFFFFFU;
	for (uint32_t i = 0U; i < d->opp_count; i++) {
		uint32_t p = d->opp_perf[i];
		uint32_t diff = (p >= perf_or_idx) ? (p - perf_or_idx) : (perf_or_idx - p);
		if (diff < best_diff) {
			best_diff = diff;
			best = i;
		}
	}
	return best;
}

uint32_t
wuji_scmi_domain_set_arg(const struct wuji_scmi_domain *d, uint32_t idx)
{
	if (!d || d->opp_count == 0U) return 0U;
	if (idx >= d->opp_count) idx = d->opp_count - 1U;
	return d->use_lidx ? d->opp_lidx[idx] : d->opp_perf[idx];
}

int
wuji_scmi_perf_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                   uint32_t *perf_out, int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer || !perf_out) return -1;
	uint32_t tx[1] = { domain_id };
	uint32_t rx[4] = { 0, 0, 0, 0 };
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_LEVEL_GET, WUJI_SCMI_PROTO_PERF, 0x10U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 1U, rx, 4U, &rx_n);
	if (rc != 0 || rx_n < 2U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	if (st != 0) return -3;
	*perf_out = rx[1];
	return 0;
}

int
wuji_scmi_perf_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                   uint32_t perf_level, int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer) return -1;
	uint32_t tx[2] = { domain_id, perf_level };
	uint32_t rx[4] = { 0, 0, 0, 0 };
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_LEVEL_SET, WUJI_SCMI_PROTO_PERF, 0x11U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 2U, rx, 4U, &rx_n);
	if (rc != 0 || rx_n < 1U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	return (st == 0) ? 0 : -3;
}

int
wuji_scmi_perf_limits_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                          uint32_t *range_max_out, uint32_t *range_min_out,
                          int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer) return -1;
	uint32_t tx[1] = { domain_id };
	uint32_t rx[4] = { 0, 0, 0, 0 };
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_LIMITS_GET, WUJI_SCMI_PROTO_PERF, 0x12U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 1U, rx, 4U, &rx_n);
	if (rc != 0 || rx_n < 3U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	if (st != 0) return -3;
	if (range_max_out) *range_max_out = rx[1];
	if (range_min_out) *range_min_out = rx[2];
	return 0;
}

int
wuji_scmi_perf_limits_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                          uint32_t range_max, uint32_t range_min,
                          int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer) return -1;
	uint32_t tx[3] = { domain_id, range_max, range_min };
	uint32_t rx[4] = { 0, 0, 0, 0 };
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_LIMITS_SET, WUJI_SCMI_PROTO_PERF, 0x13U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 3U, rx, 4U, &rx_n);
	if (rc != 0 || rx_n < 1U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	return (st == 0) ? 0 : -3;
}

int
wuji_scmi_perf_describe_fc(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                           uint32_t message_id, struct wuji_scmi_fastchannel *fc_out,
                           int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer || !fc_out) return -1;
	for (size_t z = 0; z < sizeof(*fc_out); z++) ((uint8_t *)fc_out)[z] = 0U;
	uint32_t tx[2] = { domain_id, message_id };
	uint32_t rx[16];
	for (size_t i = 0; i < 16U; i++) rx[i] = 0U;
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_DESCRIBE_FC, WUJI_SCMI_PROTO_PERF, 0x14U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 2U, rx, 16U, &rx_n);
	if (rc != 0 || rx_n < 6U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	if (st != 0) return -3;

	fc_out->attributes = rx[1];
	fc_out->has_db     = (rx[1] & 1U) ? 1U : 0U;
	fc_out->db_width   = (uint8_t)((rx[1] >> 1) & 3U);
	fc_out->rate_limit = rx[2];
	fc_out->chan_addr  = ((uint64_t)rx[4] << 32) | (uint64_t)rx[3];
	fc_out->chan_size  = rx[5];
	if (fc_out->has_db && rx_n >= 12U) {
		fc_out->db_addr          = ((uint64_t)rx[7]  << 32) | (uint64_t)rx[6];
		fc_out->db_set_mask      = ((uint64_t)rx[9]  << 32) | (uint64_t)rx[8];
		fc_out->db_preserve_mask = ((uint64_t)rx[11] << 32) | (uint64_t)rx[10];
	}
	fc_out->valid = (fc_out->chan_addr != 0ULL && fc_out->chan_size >= 4U) ? 1U : 0U;
	return fc_out->valid ? 0 : -4;
}

int
wuji_scmi_probe_perf(const struct wuji_scmi_transport *tr,
                     uint32_t *proto_ver_out,
                     uint32_t *num_domains_out,
                     struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                     int32_t *last_scmi_status_out)
{
	if (!tr || !tr->xfer || !domains) return -1;
	if (proto_ver_out) *proto_ver_out = 0U;
	if (num_domains_out) *num_domains_out = 0U;
	if (last_scmi_status_out) *last_scmi_status_out = 0;

	uint32_t rx[26];
	uint32_t rx_n = 0U;

	/* 1. PERF_PROTOCOL_VERSION (0x00) */
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_VERSION, WUJI_SCMI_PROTO_PERF, 1U);
	if (tr->xfer(tr->ctx, hdr, NULL, 0U, rx, 26U, &rx_n) != 0 || rx_n < 2U) return -10;
	if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
	if ((int32_t)rx[0] != 0) return -11;
	uint32_t pver = rx[1];
	if (proto_ver_out) *proto_ver_out = pver;
	bool is_v4 = (pver >= 0x00040000U);

	/* 2. PERF_PROTOCOL_ATTRIBUTES (0x01) */
	hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_PROTO_ATTRS, WUJI_SCMI_PROTO_PERF, 2U);
	if (tr->xfer(tr->ctx, hdr, NULL, 0U, rx, 26U, &rx_n) != 0 || rx_n < 2U) return -12;
	if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
	if ((int32_t)rx[0] != 0) return -13;
	uint32_t ndom = rx[1] & 0xFFFFU;
	if (ndom == 0U) return -14;
	if (ndom > WUJI_SCMI_MAX_DOMAINS) ndom = WUJI_SCMI_MAX_DOMAINS;

	for (uint32_t d = 0U; d < ndom; d++) {
		struct wuji_scmi_domain *dom = &domains[d];
		for (size_t z = 0; z < sizeof(*dom); z++) ((uint8_t *)dom)[z] = 0U;
		dom->domain_id = d;

		/* 3. PERF_DOMAIN_ATTRIBUTES (0x03) */
		uint32_t tx1[1] = { d };
		hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_DOMAIN_ATTRS, WUJI_SCMI_PROTO_PERF, (uint16_t)(10U + d));
		if (tr->xfer(tr->ctx, hdr, tx1, 1U, rx, 26U, &rx_n) != 0 || rx_n < 5U) return -20;
		if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
		if ((int32_t)rx[0] != 0) return -21;
		dom->domain_attrs       = rx[1];
		dom->level_indexing     = is_v4 ? ((rx[1] >> 25) & 1U) : 0U;
		dom->sustained_freq_khz = rx[3];
		dom->sustained_perf     = rx[4];
		if (rx_n >= 9U) {
			for (uint32_t w = 0U; w < 4U; w++) {
				uint32_t v = rx[5U + w];
				dom->name[w * 4U + 0U] = (char)(v & 0xFFU);
				dom->name[w * 4U + 1U] = (char)((v >> 8) & 0xFFU);
				dom->name[w * 4U + 2U] = (char)((v >> 16) & 0xFFU);
				dom->name[w * 4U + 3U] = (char)((v >> 24) & 0xFFU);
			}
			dom->name[15] = '\0';
		}

		/* 4. PERF_DESCRIBE_LEVELS (0x04): paginate until remaining == 0 */
		uint32_t level_idx = 0U;
		for (uint32_t iter = 0U; iter < 64U && dom->opp_count < WUJI_SCMI_MAX_OPPS; iter++) {
			uint32_t tx2[2] = { d, level_idx };
			hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_DESCRIBE_LEVELS, WUJI_SCMI_PROTO_PERF, (uint16_t)(30U + d * 16U + iter));
			if (tr->xfer(tr->ctx, hdr, tx2, 2U, rx, 26U, &rx_n) != 0 || rx_n < 2U) break;
			if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
			if ((int32_t)rx[0] != 0) break;
			uint32_t ret_cnt = rx[1] & 0xFFFFU;
			uint32_t rem_cnt = (rx[1] >> 16) & 0xFFFFU;
			if (ret_cnt == 0U) break;
			uint32_t avail_words = (rx_n > 2U) ? (rx_n - 2U) : 0U;
			uint32_t stride = (is_v4 && avail_words >= ret_cnt * 5U) ? 5U : 3U;
			for (uint32_t k = 0U; k < ret_cnt && dom->opp_count < WUJI_SCMI_MAX_OPPS; k++) {
				if (2U + k * stride + stride > rx_n) break;
				uint32_t perf_val = rx[2U + k * stride + 0U];
				uint32_t set_arg  = perf_val;
				uint32_t mhz      = wuji_scmi_perf_to_mhz(dom, perf_val);
				uint32_t l_idx    = level_idx + k;
				if (stride == 5U) {
					uint32_t ind_f = rx[2U + k * stride + 3U];
					l_idx          = rx[2U + k * stride + 4U];
					if (ind_f > 0U) mhz = indicative_to_mhz(ind_f);
					if (dom->level_indexing) set_arg = l_idx;
				}
				if (dom->opp_count > 0U && dom->opp_perf[dom->opp_count - 1U] == set_arg &&
				    dom->opp_mhz[dom->opp_count - 1U] == mhz) continue;
				dom->opp_perf[dom->opp_count] = set_arg;
				dom->opp_lidx[dom->opp_count] = l_idx;
				dom->opp_mhz[dom->opp_count]  = mhz;
				dom->opp_count++;
			}
			level_idx += ret_cnt;
			if (rem_cnt == 0U) break;
		}

		/* Ensure OPPs are sorted ascending by MHz (or perf_level if MHz equal) */
		for (uint32_t a = 0U; a < dom->opp_count; a++) {
			for (uint32_t b = a + 1U; b < dom->opp_count; b++) {
				if (dom->opp_mhz[b] < dom->opp_mhz[a] ||
				    (dom->opp_mhz[b] == dom->opp_mhz[a] && dom->opp_perf[b] < dom->opp_perf[a])) {
					uint32_t tp = dom->opp_perf[a]; dom->opp_perf[a] = dom->opp_perf[b]; dom->opp_perf[b] = tp;
					uint32_t tl = dom->opp_lidx[a]; dom->opp_lidx[a] = dom->opp_lidx[b]; dom->opp_lidx[b] = tl;
					uint32_t tm = dom->opp_mhz[a];  dom->opp_mhz[a]  = dom->opp_mhz[b];  dom->opp_mhz[b]  = tm;
				}
			}
		}

		/* 5. PERF_LEVEL_GET (0x08): capture current UEFI boot frequency */
		uint32_t cur_p = 0U;
		if (wuji_scmi_perf_get(tr, d, &cur_p, last_scmi_status_out) == 0) {
			dom->cur_perf = cur_p;
			dom->hw_get_raw = cur_p;
			if (dom->opp_count > 0U) {
				dom->cur_idx = find_nearest_opp_idx(dom, cur_p);
				dom->cur_mhz = dom->opp_mhz[dom->cur_idx];
			} else {
				dom->cur_mhz = wuji_scmi_perf_to_mhz(dom, cur_p);
				dom->cur_idx = 0U;
			}
			dom->boot_mhz = dom->cur_mhz;
			dom->target_idx = dom->cur_idx;
		}

		/* 6. PERF_LIMITS_GET (0x06): inspect boot min/max clamp (non-fatal if unsupported) */
		uint32_t lmax = 0U, lmin = 0U;
		int32_t opt_st = 0;
		if (wuji_scmi_perf_limits_get(tr, d, &lmax, &lmin, &opt_st) == 0) {
			dom->lim_init_max = lmax;
			dom->lim_init_min = lmin;
			dom->lim_max      = lmax;
			dom->lim_min      = lmin;
		}

		/* 7. PERF_DESCRIBE_FASTCHANNEL (0x0B): mandatory on SM8850 PDP (ClockDxe.efi 0x4c88, 0x50a0) */
		(void)wuji_scmi_perf_describe_fc(tr, d, WUJI_SCMI_MSG_LEVEL_SET, &dom->fc_set, &opt_st);
		(void)wuji_scmi_perf_describe_fc(tr, d, WUJI_SCMI_MSG_LEVEL_GET, &dom->fc_get, &opt_st);
	}

	if (num_domains_out) *num_domains_out = ndom;
	return 0;
}

int32_t
wuji_tsens_decode_status(uint32_t raw_reg)
{
	if ((raw_reg & WUJI_TSENS_VALID_BIT) == 0U) {
		return WUJI_TSENS_INVALID_DC;
	}
	/* 12-bit signed two's-complement temperature in decidegrees C (0.1 C). */
	return (int32_t)((raw_reg & 0xFFFU) << 20) >> 20;
}

void
wuji_cpufreq_compute_cluster_busy(uint64_t dt_ticks,
                                  const uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS],
                                  uint64_t prev_idle[WUJI_CPUFREQ_NUM_CPUS],
                                  uint16_t busy_pm_out[WUJI_SCMI_MAX_DOMAINS])
{
	if (!cur_idle || !prev_idle || !busy_pm_out) return;
	for (uint32_t d = 0U; d < WUJI_SCMI_MAX_DOMAINS; d++) {
		busy_pm_out[d] = 0U;
	}
	for (uint32_t c = 0U; c < WUJI_CPUFREQ_NUM_CPUS; c++) {
		uint64_t idle = cur_idle[c];
		uint64_t prev = prev_idle[c];
		prev_idle[c] = idle;
		if (dt_ticks == 0ULL) continue;
		/* Offline or not-yet-started CPU returns 0 idle ticks continuously; do not treat as 100% busy. */
		if (idle == 0ULL && prev == 0ULL) continue;
		if (idle < prev) continue;
		uint64_t di = idle - prev;
		uint32_t busy = 0U;
		if (di < dt_ticks) {
			uint64_t active = dt_ticks - di;
			busy = (uint32_t)((active * 1000ULL) / dt_ticks);
			if (busy > 1000U) busy = 1000U;
		}
		uint32_t dom = (c < WUJI_CPUFREQ_DOM0_CPUS) ? 0U : 1U;
		if (busy > (uint32_t)busy_pm_out[dom]) {
			busy_pm_out[dom] = (uint16_t)busy;
		}
	}
}

void
wuji_cpufreq_gov_init(struct wuji_cpufreq_gov *g, uint32_t mode,
                      const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                      uint32_t num_domains)
{
	if (!g) return;
	for (size_t z = 0; z < sizeof(*g); z++) ((uint8_t *)g)[z] = 0U;
	g->mode = mode;
	if (num_domains > WUJI_SCMI_MAX_DOMAINS) num_domains = WUJI_SCMI_MAX_DOMAINS;
	for (uint32_t d = 0U; d < num_domains; d++) {
		uint32_t cnt = domains[d].opp_count;
		g->max_idx[d] = (cnt > 0U) ? (cnt - 1U) : 0U;
		/* fix26: Screen-ON idle floor lowered to OPP 0 (~400-600 MHz) for skin-comfort thermals and battery. */
		g->min_idx[d] = 0U;
		g->cur_idx[d] = domains[d].cur_idx;
		if (g->cur_idx[d] > g->max_idx[d]) g->cur_idx[d] = g->max_idx[d];
	}
}

static uint32_t
find_opp_for_mhz(const struct wuji_scmi_domain *d, uint32_t flr, uint32_t top, uint64_t target_mhz)
{
	if (!d || d->opp_count == 0U) return flr;
	if (top >= d->opp_count) top = d->opp_count - 1U;
	if (flr > top) flr = top;
	for (uint32_t i = flr; i <= top; i++) {
		if ((uint64_t)d->opp_mhz[i] >= target_mhz) {
			return i;
		}
	}
	return top;
}

void
wuji_cpufreq_gov_step_ex(struct wuji_cpufreq_gov *g,
                         const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                         uint32_t num_domains,
                         uint64_t now_ms,
                         uint32_t touch_events,
                         uint32_t gpu_submits,
                         int32_t gpu_temp_dc,
                         uint32_t thermal_flags,
                         const uint16_t *cluster_busy_pm,
                         uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS])
{
	if (!g || !domains || !desired_idx_out) return;
	if (num_domains > WUJI_SCMI_MAX_DOMAINS) num_domains = WUJI_SCMI_MAX_DOMAINS;

	const bool screen_off = (thermal_flags & WUJI_THERM_SCREEN_OFF) != 0U;

	if (touch_events != g->last_touch_ev) {
		g->last_touch_ev = touch_events;
		if (!screen_off) {
			g->touch_hold_until_ms = now_ms + 400ULL;
			g->boost_count++;
		}
	}

	/* fix13: Sliding-window GPU submit rate detector.
	 * Idle iPadOS Clock widget ticks at ~12-13 submits/sec; holding peak clocks on every submit
	 * baked the SoC at 59 C idle and forced thermal throttling on scroll. Only boost on genuine
	 * animation/rendering bursts (>= 8 submits immediately or >= 24 submits/sec over 250 ms). */
	if (g->gpu_win_start_ms == 0ULL || now_ms < g->gpu_win_start_ms) {
		g->gpu_win_start_ms      = now_ms;
		g->gpu_win_start_submits = gpu_submits;
		g->last_gpu_hint         = gpu_submits;
	} else {
		uint32_t delta = gpu_submits - g->gpu_win_start_submits;
		uint64_t dt    = now_ms - g->gpu_win_start_ms;
		g->last_gpu_hint = gpu_submits;
		if (delta >= 8U) {
			uint64_t rate = (dt > 0ULL) ? ((uint64_t)delta * 1000ULL) / dt : ((uint64_t)delta * 4U);
			g->gpu_rate_hz = (rate > 10000ULL) ? 10000U : (uint32_t)rate;
			if (!screen_off) {
				g->gpu_hold_until_ms = now_ms + 250ULL;
			}
			g->gpu_win_start_ms      = now_ms;
			g->gpu_win_start_submits = gpu_submits;
		} else if (dt >= 250ULL) {
			uint64_t rate = ((uint64_t)delta * 1000ULL) / dt;
			g->gpu_rate_hz = (uint32_t)rate;
			if (rate >= 24ULL && !screen_off) {
				g->gpu_hold_until_ms = now_ms + 250ULL;
			}
			g->gpu_win_start_ms      = now_ms;
			g->gpu_win_start_submits = gpu_submits;
		}
	}

	/* Track A: SM8850 skin-comfort 3-tier thermal wall (70 / 76 / 82 C) with 3 C hysteresis (67 / 73 / 79 C).
	 * Touch boost, GPU bursts, and CPU busy demand NEVER bypass the thermal wall at >= 70 C. */
	const bool flag_emerg = (thermal_flags & WUJI_THERM_EMERGENCY) != 0U;
	const bool flag_lim   = (thermal_flags & WUJI_THERM_LIMITED) != 0U;
	uint8_t tier = (g->therm_tier > 3U) ? 3U : g->therm_tier;

	/* Escalate immediately when entering a hotter tier or thermal flag is asserted. */
	if (flag_emerg || gpu_temp_dc >= WUJI_THERM_TIER3_ENTER_DC) {
		tier = 3U;
	} else if (gpu_temp_dc >= WUJI_THERM_TIER2_ENTER_DC) {
		if (tier < 2U) tier = 2U;
	} else if (flag_lim || gpu_temp_dc >= WUJI_THERM_TIER1_ENTER_DC) {
		if (tier < 1U) tier = 1U;
	}

	/* Step down only once temperature cools to/below each tier's hysteresis clear point. */
	if (tier == 3U && !flag_emerg && gpu_temp_dc <= WUJI_THERM_TIER3_CLEAR_DC) {
		tier = 2U;
	}
	if (tier == 2U && gpu_temp_dc <= WUJI_THERM_TIER2_CLEAR_DC) {
		tier = 1U;
	}
	if (tier == 1U && !flag_lim && gpu_temp_dc <= WUJI_THERM_TIER1_CLEAR_DC) {
		tier = 0U;
	}
	g->therm_tier = tier;

	bool touch_active = !screen_off && (now_ms <= g->touch_hold_until_ms && g->touch_hold_until_ms != 0ULL);
	bool gpu_active   = !screen_off && (now_ms <= g->gpu_hold_until_ms && g->gpu_hold_until_ms != 0ULL);
	bool gpu_heavy    = gpu_active && (g->gpu_rate_hz >= 85U) && (gpu_temp_dc < WUJI_THERM_TIER1_ENTER_DC) && (tier == 0U);

	const bool can_step_down = (now_ms >= g->last_step_down_ms + 60ULL);
	bool any_step_down = false;

	for (uint32_t d = 0U; d < num_domains; d++) {
		uint32_t top = g->max_idx[d];
		uint32_t flr = screen_off ? 0U : g->min_idx[d];
		uint32_t cur = g->cur_idx[d];
		if (cur > top) cur = top;
		uint32_t want = cur;

		uint32_t busy = (cluster_busy_pm != NULL) ? (uint32_t)cluster_busy_pm[d] : 0U;
		if (busy > 1000U) busy = 1000U;
		g->last_busy_pm[d] = (uint16_t)busy;

		if (g->mode == 0U) {
			want = cur;
		} else if (g->mode == 1U) {
			want = top;
		} else if (screen_off) {
			/* Standby: keep flr=0 and ignore CPU busy_pm boost for minimal idle power. */
			if (can_step_down && cur > 0U) {
				uint32_t step = (busy < 250U) ? 3U : 2U;
				want = (cur > step) ? (cur - step) : 0U;
				any_step_down = true;
			} else {
				want = cur;
			}
		} else {
			/* Interactive skin-comfort floors (fix26): keep 120 Hz scroll without pinning d0 on light load. */
			uint32_t inter_floor = 0U;
			if (gpu_heavy) {
				inter_floor = (d == 0U) ? ((top * 75U) / 100U) : ((top * 80U) / 100U);
			} else if (touch_active) {
				inter_floor = (d == 0U) ? ((top * 55U) / 100U) : ((top * 65U) / 100U);
			} else if (gpu_active) {
				inter_floor = (d == 0U) ? ((top * 40U) / 100U) : ((top * 48U) / 100U);
			}

			/* schedutil-style CPU utilization demand scaling with 1.25x headroom & instant 85%+ hispeed. */
			uint32_t demand = 0U;
			if (busy >= WUJI_CPUFREQ_BUSY_HISPEED_PM) {
				demand = top;
			} else if (busy >= WUJI_CPUFREQ_BUSY_MIN_PM) {
				uint32_t headroom = (busy * 125U) / 100U;
				if (headroom > 1000U) headroom = 1000U;
				uint32_t lin_demand = flr + ((top > flr) ? (((top - flr) * headroom) / 1000U) : 0U);
				uint32_t cur_scaled = 0U;
				if (domains[d].opp_count > 0U && cur < domains[d].opp_count && domains[d].opp_mhz[cur] > 0U) {
					uint64_t target_mhz = ((uint64_t)domains[d].opp_mhz[cur] * (uint64_t)busy * 125ULL) / 100000ULL;
					cur_scaled = find_opp_for_mhz(&domains[d], flr, top, target_mhz);
				} else {
					cur_scaled = (cur * headroom) / 1000U;
					if (cur_scaled > top) cur_scaled = top;
				}
				demand = (lin_demand > cur_scaled) ? lin_demand : cur_scaled;
			}

			/* fix25/fix27: Prevent pure non-interactive background spikes from slamming
			 * Performance (d0) or Prime (d1) to max OPP when touch and GPU are both inactive.
			 * Cap non-interactive d0 busy scaling to ~65% OPP (~2.4-2.5 GHz vs 3.63 GHz) and
			 * d1 to ~75% OPP while interactive/touch/GPU bursts keep full 100% top OPP. */
			if (d == 0U && !touch_active && !gpu_active) {
				uint32_t bg_d0_cap = (top * 65U) / 100U;
				if (demand > bg_d0_cap) demand = bg_d0_cap;
			} else if (d == 1U && !touch_active && !gpu_active) {
				uint32_t bg_prime_cap = (top * 75U) / 100U;
				if (demand > bg_prime_cap) demand = bg_prime_cap;
			}

			uint32_t target_floor = flr;
			if (inter_floor > target_floor) target_floor = inter_floor;
			if (demand > target_floor) target_floor = demand;

			if (target_floor >= cur) {
				want = target_floor;
			} else if (can_step_down) {
				uint32_t step = (busy < 250U && !touch_active && !gpu_active) ? 3U : 2U;
				want = (cur > target_floor + step) ? (cur - step) : target_floor;
				any_step_down = true;
			} else {
				want = cur;
			}
		}

		/* Thermal wall strictly enforced AFTER all demand and interactive boost calculations. */
		if (tier == 3U) {
			/* >= 82 C or WUJI_THERM_EMERGENCY (clears <= 79 C): 35% d0 / 25% d1 */
			uint32_t cap = (d == 0U) ? ((top * 35U) / 100U) : ((top * 25U) / 100U);
			if (want > cap) want = cap;
		} else if (tier == 2U) {
			/* >= 76 C (clears <= 73 C): 55% d0 / 42% d1 */
			uint32_t cap = (d == 0U) ? ((top * 55U) / 100U) : ((top * 42U) / 100U);
			if (want > cap) want = cap;
		} else if (tier == 1U) {
			/* >= 70 C or WUJI_THERM_LIMITED (clears <= 67 C): 70% d0 / 55% d1 */
			uint32_t cap = (d == 0U) ? ((top * 70U) / 100U) : ((top * 55U) / 100U);
			if (want > cap) want = cap;
		}

		if (want > top) want = top;
		desired_idx_out[d] = want;
	}

	if (any_step_down) {
		g->last_step_down_ms = now_ms;
	}
}

void
wuji_cpufreq_gov_step(struct wuji_cpufreq_gov *g,
                      const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                      uint32_t num_domains,
                      uint64_t now_ms,
                      uint32_t touch_events,
                      uint32_t gpu_submits,
                      int32_t gpu_temp_dc,
                      uint32_t thermal_flags,
                      uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS])
{
	wuji_cpufreq_gov_step_ex(g, domains, num_domains, now_ms, touch_events,
	                         gpu_submits, gpu_temp_dc, thermal_flags, NULL, desired_idx_out);
}
