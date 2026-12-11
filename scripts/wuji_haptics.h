/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Kernel Haptics Subsystem API.
 * Boot-args:
 *   - wuji-haptics=0|1|2  (0=off/inert [default], 1=probe/read-only, 2=active)
 *   - wuji-haptics-play=0|1|2  (0=AUTO_CONT [default], 1=PREFER_RAM, 2=FORCE_CONT)
 *   - wuji-haptics-selftest=0|1 (1=run L 2x -> R 2x -> Dual L+R at boot when mode=2)
 *
 * Exports:
 *   - SYSCTL_PROC kern.wuji_haptics (read status; write root or entitled command)
 *   - IOService "WujiHaptics" under IOService::getPlatform()
 *   - USB console command entry wuji_haptics_cmd(const char *arg)
 */
#ifndef WUJI_HAPTICS_H
#define WUJI_HAPTICS_H

#include <stddef.h>
#include <stdint.h>

#include "wuji_haptics_patterns.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Schedule delayed late-init haptics bring-up (idempotent; no-op when wuji-haptics=0). */
void wuji_haptics_schedule_start(void);

/* Direct late-init entry point (may be called from serialized wuji_periphs_late_cb). */
void wuji_haptics_start(void);

/* USB console `vib` command entry point (e.g. NULL/"", "l", "r", "lr", "sweep", "test", "stop"). */
int wuji_haptics_cmd(const char *arg);

/* Execute a haptics command string and format a single-line status/reply into `out`. */
int wuji_haptics_cmd_fmt(const char *arg, char *out, size_t cap);

/* Non-blocking in-kernel haptic trigger (e.g. button press or orientation toggle). */
int wuji_haptics_trigger_pattern(enum wuji_haptic_pattern pat, int8_t balance);

/* Immediately preempt any in-flight sequence and 2-step STOP both actuators. */
void wuji_haptics_stop_all(void);

/* Format compact one-line status string (safe when inert or active). */
size_t wuji_haptics_format_status(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_HAPTICS_H */
