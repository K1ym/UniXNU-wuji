/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Kernel Dual AW88480 SmartPA Driver.
 * Owns MMIO mappings for GCC SE4, QUP1 SE4 (0x00A90000), TLMM I2C4 (GPIO 36/37),
 * TLMM active-low Resets (GPIO 114 Left / GPIO 69 Right), and Primary MI2S
 * (Main TLMM GPIO 122..125). All runtime state is heap-allocated.
 */
#ifndef WUJI_AW88480_H
#define WUJI_AW88480_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wuji_aw88480_drv_status {
	bool     mapped;
	bool     read_only;
	bool     mi2s_active;
	bool     muted;
	uint8_t  ready_mask;       /* bit0=Left(0x34), bit1=Right(0x37) */
	uint8_t  volume_pct;       /* 0..100 */
	uint8_t  left_state;
	uint8_t  right_state;
	uint16_t left_id;
	uint16_t right_id;
	uint16_t left_sysst;
	uint16_t right_sysst;
	uint16_t left_faults;
	uint16_t right_faults;
	uint16_t left_atten;
	uint16_t right_atten;
	uint32_t left_acf_regs;
	uint32_t right_acf_regs;
	uint32_t i2c_xfers;
	uint32_t i2c_fails;
	int      last_err;
};

/* Bring up QUP1 SE4 + dual AW88480 (0x34 Left, 0x37 Right).
 * When read_only is true, probes CHIPID (0x2418) without modifying amp registers.
 * acf_blob/acf_len are optional runtime-loaded aw882xx_acf.bin bytes (NULL -> open deterministic PCM init). */
int  wuji_aw88480_drv_init(bool read_only, const uint8_t *acf_blob, size_t acf_len, uint16_t slot_bits);

/* Re-probe both AW88480 chips on I2C4 (non-destructive if already active). */
int  wuji_aw88480_drv_probe(void);

/* Configure Primary MI2S RX/TX pins (Main TLMM GPIO 122..125, mux 1, 8 mA active / PD sleep). */
int  wuji_aw88480_drv_set_mi2s_pins(bool active);

/* Power up & unmute both AW88480 amps (MUST be called ONLY after Primary MI2S BCLK/WS are live!). */
int  wuji_aw88480_drv_start_amps(void);

/* Click-free mute + power-down of both AW88480 amps. */
int  wuji_aw88480_drv_stop_amps(void);

/* Set master volume 0..100 (0=mute; 1..100 hard-capped at -6.0 dB floor). */
int  wuji_aw88480_drv_set_volume(uint8_t pct);

/* Set mute state. */
int  wuji_aw88480_drv_set_mute(bool mute);

/* Poll SYSST on both amps and auto-shutdown on hardware faults (OTHS/OCDS/NOCLKS/BSTOCS/UVLS). */
int  wuji_aw88480_drv_check_health(uint16_t *l_sysst, uint16_t *r_sysst);

/* Stop amps, restore pins, release GCC SE4 clock vote, and unmap MMIO. */
void wuji_aw88480_drv_teardown(void);

/* Snapshot driver status & format a single-line diagnostic string. */
void   wuji_aw88480_drv_get_status(struct wuji_aw88480_drv_status *out);
size_t wuji_aw88480_drv_format_status(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_AW88480_H */
