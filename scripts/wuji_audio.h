/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Audio Subsystem API:
 * Dual AW88480 SmartPA + AudioReach GPR + Primary MI2S RX SD1 + CoreAudio HAL.
 *
 * Boot-args:
 *   - wuji-audio=0|1|2  (0=off/inert [default], 1=AW88480 I2C4 probe only,
 *                        2=full AudioReach GPR + Primary MI2S SD1 + AW88480 + CoreAudio HAL)
 *   - wuji-audio-pa=    (optional 32-bit PA override for 64 KiB DMA ring; default 0xD0000000)
 *   - wuji-audio-vol=   (optional initial volume 0..100; default 40)
 *   - wuji-audio-bits=  (optional stream PCM width 16 or 24; default 16)
 *
 * Hookable ADSP Transport Interface:
 *   Compiled standalone with ZERO weak_import / N_WEAK_DEF (XnuPrelink safe).
 *   When fix19-adsp-imu brings up GLINK-SMEM ("adsp_apps"), it calls
 *   wuji_audio_register_adsp_transport() to attach the live GPR channel transport.
 *
 * USB Console Commands (usbmux:6278 / COM4):
 *   - audio | audio status | audio probe | audio test [l|r|lr|off] | audio vol <0..100> | audio mute|unmute|stop
 */
#ifndef WUJI_AUDIO_H
#define WUJI_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Thin Hookable ADSP Transport Interface (Zero weak_import) --- */
typedef void (*wuji_audio_adsp_state_cb)(void *cb_ctx, bool channel_up);
typedef void (*wuji_audio_adsp_rx_cb)(void *cb_ctx, const uint8_t *data, uint32_t length);

struct wuji_audio_adsp_ops {
	bool  (*is_ready)(void *ctx);
	void *(*open_channel)(void *ctx, const char *name,
	                      uint32_t intent_size, uint32_t intent_count,
	                      wuji_audio_adsp_state_cb on_state,
	                      wuji_audio_adsp_rx_cb on_rx,
	                      void *cb_ctx);
	void  (*close_channel)(void *ctx, void *ch);
	int   (*send)(void *ctx, void *ch, const void *data, uint32_t length);
};

/* Register (or replace/clear with NULL) the ADSP GLINK transport provider. */
void wuji_audio_register_adsp_transport(const struct wuji_audio_adsp_ops *ops, void *ctx);

/* Returns true iff a registered ADSP transport reports ready. */
bool wuji_audio_adsp_ready(void);

/* --- Kernel Audio Lifecycle & Diagnostic Entry Points --- */

/* Late-init entry point (idempotent; strictly inert when wuji-audio=0 or unset). */
void wuji_audio_start(void);

/* USB console `audio` diagnostic command handler. */
int wuji_audio_cmd(const char *arg);

/* Execute an `audio` command and format a compact single-line status reply into `out`. */
int wuji_audio_cmd_fmt(const char *arg, char *out, size_t cap);

/* Format compact one-line audio subsystem diagnostic status. */
size_t wuji_audio_format_status(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_AUDIO_H */
