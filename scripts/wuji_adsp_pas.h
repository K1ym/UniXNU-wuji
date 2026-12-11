/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Hexagon ADSP PAS loader header.
 * Re-exports the shared wuji_adsp_iface.h C ABI plus diagnostic stats.
 */
#ifndef WUJI_ADSP_PAS_H
#define WUJI_ADSP_PAS_H

#include "wuji_adsp_iface.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Diagnostic counters snapshot exported for USB console ('adsp') and probes. */
struct wuji_adsp_diag {
	int32_t  stage;         /* wuji_adsp_state_t or negative -step on failure */
	int32_t  last_err;
	uint32_t ipcc_irqs;
	int32_t  slave_bits;    /* SMP2P slave-kernel bits (-1 if absent) */
	uint32_t smem_items;    /* bit0=443,1=429,2=478,3=479,4=480,8=part,9=global */
	uint32_t qmp_status;    /* state | link_bits<<8 */
	uint32_t rsc_drv_id;
	uint32_t adsp_kib;
	uint32_t ready_ms;
	uint32_t glink_rx;
	uint32_t glink_tx;
	uint32_t glink_flags;   /* up_mask | (version_agreed<<14) | (broken<<15) */
	uint32_t unknown_opens;
	int32_t  last_scm_status; /* Sm8750ScmStatus of last PAS SMC */
	int64_t  last_scm_x0;
	uint64_t last_scm_x1;
	uint32_t scm_calls;
	uint32_t scm_waitq;
	uint32_t rpmh_votes;    /* lcx | (lmx<<8) | (bcm_cnt<<16) */
	char     note[96];
};

void wuji_adsp_get_diag(struct wuji_adsp_diag *out);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_ADSP_PAS_H */
