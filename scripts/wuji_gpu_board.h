/* SPDX-License-Identifier: MIT */
#ifndef WUJI_GPU_BOARD_H
#define WUJI_GPU_BOARD_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Trigger incremental SM8850 Adreno 840v2 bring-up up to target_stage (0..8) on a
 * dedicated kernel thread so COM4 never blocks. Returns 0 if dispatched, -1 if busy,
 * -2 if invalid stage. */
int    wuji_gpu_trigger_stage(uint8_t target_stage);

/* Override bring-up profile (0 = design, 1 = annibale) before S0 runs. Returns 0 on success. */
int    wuji_gpu_set_profile(uint32_t profile);

/* Format concise human-readable GPU status summary (stages, soc/speedbin, failure, timings). */
size_t wuji_gpu_format_status(char *out, size_t max_len);

/* Drain pending live bring-up register/stage trace lines captured via boot_progress_trace(). */
size_t wuji_gpu_drain_trace(char *out, size_t max_len);

/* Total trace lines captured and dropped so far. */
void   wuji_gpu_trace_counts(uint32_t *lines, uint32_t *dropped);

/* Auto-start GPU S0..S10 at early boot if boot-arg wuji-gpu-auto=1 is set. */
void   wuji_gpu_boot_autostart(void);

#ifdef __cplusplus
}
#endif
#endif /* WUJI_GPU_BOARD_H */
