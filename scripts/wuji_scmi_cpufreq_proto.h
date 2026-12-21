/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (TB324ZC / qcom,canoe) ARM SCMI Performance Protocol (0x13) over qcom,pdp-scmi
 * + Automatic Dual-Cluster CPU Frequency Governor (touch-boost + GPU hint + thermal safety).
 * Pure freestanding C: shared identically between XNU kernel and ASan+UBSan host tests. */
#ifndef WUJI_SCMI_CPUFREQ_PROTO_H
#define WUJI_SCMI_CPUFREQ_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Verified SM8850 (canoe_v2.dts) PDP-SCMI Hardware Addresses --- */
#define WUJI_PDP0_TX_MBOX_BASE    0x19980000ULL /* qcom,pdp0@0x19980000 tx (size 0x300) */
#define WUJI_PDP0_TX_MBOX_SIZE    0x00001000ULL
#define WUJI_PDP0_TX_CMD_OFF      0x00000100U   /* APSS_CPUCP_TX_MBOX_CMD(chan=0) */
#define WUJI_PDP0_TX_CMD_TRIG_OFF 0x00000104U   /* + APSS_CPUCP_MBOX_CMD_OFF (0x4) */

#define WUJI_PDP_SRAM_BASE        0x81F08000ULL /* pdp-sram@81f08000 (size 0x200) */
#define WUJI_PDP_SRAM_SIZE        0x00001000ULL
#define WUJI_PDP_SCMI_TX_OFF      0x00000100U   /* scmi-shmem@100 (phandle 0xa7, size 0x80) */
#define WUJI_PDP_SCMI_SHMEM_SIZE  0x00000080U

/* --- Standard ARM SCMI v2/v3/v4 Protocol 0x13 (Performance Domain Management) --- */
#define WUJI_SCMI_PROTO_PERF          0x13U
#define WUJI_SCMI_MSG_VERSION         0x00U
#define WUJI_SCMI_MSG_PROTO_ATTRS     0x01U
#define WUJI_SCMI_MSG_DOMAIN_ATTRS    0x03U
#define WUJI_SCMI_MSG_DESCRIBE_LEVELS 0x04U
#define WUJI_SCMI_MSG_LIMITS_SET      0x05U
#define WUJI_SCMI_MSG_LIMITS_GET      0x06U
#define WUJI_SCMI_MSG_LEVEL_SET       0x07U
#define WUJI_SCMI_MSG_LEVEL_GET       0x08U
#define WUJI_SCMI_MSG_DESCRIBE_FC     0x0BU

#define WUJI_SCMI_SHMEM_STAT_FREE     0x00000001U
#define WUJI_SCMI_SHMEM_STAT_ERROR    0x00000002U

#define WUJI_SCMI_MAX_DOMAINS         2U   /* Domain 0: CPU 0..5 (Perf), Domain 1: CPU 6..7 (Prime) */
#define WUJI_SCMI_MAX_OPPS            64U
#define WUJI_CPUFREQ_NUM_CPUS         8U
#define WUJI_CPUFREQ_DOM0_CPUS        6U
#define WUJI_CPUFREQ_BUSY_MIN_PM      150U /* >= 15.0% busiest core starts schedutil demand scaling */
#define WUJI_CPUFREQ_BUSY_HISPEED_PM  850U /* >= 85.0% busiest core jumps immediately to top OPP */

struct wuji_scmi_shmem {
	uint32_t reserved0;       /* +0x00 */
	uint32_t channel_status;  /* +0x04 */
	uint32_t reserved1[2];    /* +0x08..+0x0C */
	uint32_t flags;           /* +0x10 */
	uint32_t length;          /* +0x14 */
	uint32_t msg_header;      /* +0x18 */
	uint32_t msg_payload[26]; /* +0x1C..+0x7B (96 bytes inside 0x80 shmem) */
};

/* ARM SCMI DEN0056D/E PERF_DESCRIBE_FASTCHANNEL (0x0B) 44-byte descriptor (verified in SM8850 ClockDxe.efi). */
struct wuji_scmi_fastchannel {
	uint8_t  valid;
	uint8_t  has_db;
	uint8_t  db_width;        /* 0=32-bit, 1=64-bit */
	uint8_t  pad;
	uint32_t attributes;
	uint32_t rate_limit;
	uint64_t chan_addr;
	uint32_t chan_size;
	uint64_t db_addr;
	uint64_t db_set_mask;
	uint64_t db_preserve_mask;
};

struct wuji_scmi_domain {
	uint32_t domain_id;
	uint32_t domain_attrs;
	uint32_t level_indexing;
	uint32_t use_lidx;        /* 0=write opp_perf[i], 1=write opp_lidx[i] (ClockDxe index fallback) */
	uint32_t sustained_freq_khz;
	uint32_t sustained_perf;
	uint32_t opp_count;
	uint32_t opp_perf[WUJI_SCMI_MAX_OPPS];
	uint32_t opp_lidx[WUJI_SCMI_MAX_OPPS];
	uint32_t opp_mhz[WUJI_SCMI_MAX_OPPS];
	uint32_t cur_perf;
	uint32_t cur_mhz;
	uint32_t cur_idx;
	uint32_t target_idx;
	uint32_t boot_mhz;
	uint32_t lim_init_min;
	uint32_t lim_init_max;
	uint32_t lim_min;
	uint32_t lim_max;
	uint32_t hw_get_raw;
	struct wuji_scmi_fastchannel fc_set;
	struct wuji_scmi_fastchannel fc_get;
	char     name[16];
};

struct wuji_scmi_transport {
	void *ctx;
	/* Perform one synchronous SCMI transaction: writes payload_words, rings doorbell,
	 * polls channel_status FREE up to timeout, returns 0 on transport OK (resp_words filled). */
	int (*xfer)(void *ctx, uint32_t header,
	            const uint32_t *tx_words, uint32_t tx_nwords,
	            uint32_t *rx_words, uint32_t rx_cap, uint32_t *rx_nwords);
};

/* SM8850 (canoe_v2.dts) CPU cluster TSENS blocks (qcom,tsens-v2, status regs at +0xa0 + 4*i) */
#define WUJI_TSENS1_PA                0x0C22A000ULL /* dom0 (Perf 6x Oryon): 12 sensors */
#define WUJI_TSENS1_COUNT             12U
#define WUJI_TSENS3_PA                0x0C22C000ULL /* dom1 (Prime 2x Oryon): 4 sensors */
#define WUJI_TSENS3_COUNT             4U
#define WUJI_TSENS_STATUS_OFF         0x00A0U
#define WUJI_TSENS_VALID_BIT          (1U << 21)
#define WUJI_TSENS_INVALID_DC         (-1000)

/* Thermal / power hint bits passed in thermal_flags to wuji_cpufreq_gov_step() */
#define WUJI_THERM_VALID              0x1U
#define WUJI_THERM_LIMITED            0x2U
#define WUJI_THERM_EMERGENCY          0x4U
#define WUJI_THERM_SCREEN_OFF         (1U << 8)

/* Track A: SM8850 skin-comfort thermal wall tiers (decidegrees C) with 3 C hysteresis */
#define WUJI_THERM_TIER1_ENTER_DC     700  /* >= 70.0 C or WUJI_THERM_LIMITED -> cap 70% d0 / 55% d1 */
#define WUJI_THERM_TIER1_CLEAR_DC     670  /* <= 67.0 C clears tier 1 -> tier 0 */
#define WUJI_THERM_TIER2_ENTER_DC     760  /* >= 76.0 C -> cap 55% d0 / 42% d1 */
#define WUJI_THERM_TIER2_CLEAR_DC     730  /* <= 73.0 C clears tier 2 -> tier 1 */
#define WUJI_THERM_TIER3_ENTER_DC     820  /* >= 82.0 C or WUJI_THERM_EMERGENCY -> cap 35% d0 / 25% d1 */
#define WUJI_THERM_TIER3_CLEAR_DC     790  /* <= 79.0 C clears tier 3 -> tier 2 */

struct wuji_cpufreq_gov {
	uint32_t mode;            /* 0=probe-only, 1=max, 2=auto (default) */
	uint32_t last_touch_ev;
	uint32_t last_gpu_hint;
	uint64_t touch_hold_until_ms;
	uint64_t gpu_hold_until_ms;
	uint64_t last_step_down_ms;
	uint64_t gpu_win_start_ms;
	uint32_t gpu_win_start_submits;
	uint32_t gpu_rate_hz;
	uint32_t boost_count;
	uint32_t set_ok;
	uint32_t set_err;
	uint32_t cur_idx[WUJI_SCMI_MAX_DOMAINS];
	uint32_t min_idx[WUJI_SCMI_MAX_DOMAINS];
	uint32_t max_idx[WUJI_SCMI_MAX_DOMAINS];
	uint16_t last_busy_pm[WUJI_SCMI_MAX_DOMAINS]; /* 0..1000 busiest-core utilization per cluster */
	uint8_t  therm_tier;      /* 0=cool, 1=>=70C(<=67C), 2=>=76C(<=73C), 3=>=82C(<=79C) */
	uint8_t  therm_pad[3];
};

static inline uint32_t
wuji_scmi_make_header(uint8_t msg_id, uint8_t proto_id, uint16_t token)
{
	return ((uint32_t)msg_id & 0xFFU) |
	       (((uint32_t)proto_id & 0xFFU) << 10) |
	       (((uint32_t)token & 0x3FFU) << 18);
}

uint32_t wuji_scmi_perf_to_mhz(const struct wuji_scmi_domain *d, uint32_t perf);
uint32_t wuji_scmi_domain_set_arg(const struct wuji_scmi_domain *d, uint32_t idx);
int      wuji_scmi_probe_perf(const struct wuji_scmi_transport *tr,
                              uint32_t *proto_ver_out,
                              uint32_t *num_domains_out,
                              struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                              int32_t *last_scmi_status_out);
int      wuji_scmi_perf_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                            uint32_t *perf_out, int32_t *scmi_status_out);
int      wuji_scmi_perf_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                            uint32_t perf_level, int32_t *scmi_status_out);
int      wuji_scmi_perf_limits_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                                   uint32_t *range_max_out, uint32_t *range_min_out,
                                   int32_t *scmi_status_out);
int      wuji_scmi_perf_limits_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                                   uint32_t range_max, uint32_t range_min,
                                   int32_t *scmi_status_out);
int      wuji_scmi_perf_describe_fc(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                                    uint32_t message_id, struct wuji_scmi_fastchannel *fc_out,
                                    int32_t *scmi_status_out);

int32_t  wuji_tsens_decode_status(uint32_t raw_reg);
void     wuji_cpufreq_compute_cluster_busy(uint64_t dt_ticks,
                                           const uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS],
                                           uint64_t prev_idle[WUJI_CPUFREQ_NUM_CPUS],
                                           uint16_t busy_pm_out[WUJI_SCMI_MAX_DOMAINS]);
void     wuji_cpufreq_gov_init(struct wuji_cpufreq_gov *g, uint32_t mode,
                               const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                               uint32_t num_domains);
void     wuji_cpufreq_gov_step_ex(struct wuji_cpufreq_gov *g,
                                  const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                                  uint32_t num_domains,
                                  uint64_t now_ms,
                                  uint32_t touch_events,
                                  uint32_t gpu_submits,
                                  int32_t gpu_temp_dc,
                                  uint32_t thermal_flags,
                                  const uint16_t *cluster_busy_pm,
                                  uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS]);
void     wuji_cpufreq_gov_step(struct wuji_cpufreq_gov *g,
                               const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                               uint32_t num_domains,
                               uint64_t now_ms,
                               uint32_t touch_events,
                               uint32_t gpu_submits,
                               int32_t gpu_temp_dc,
                               uint32_t thermal_flags,
                               uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS]);

#ifdef __cplusplus
}
#endif
#endif
