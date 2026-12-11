/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Native Immediate Landscape Rotation
 * Accelerometer IOHIDEventService (24A446 arm64e PAC ABI).
 *
 * Publishes an AppleVendor Accelerometer IOHIDEventService (0xFF00 / 0x0003)
 * streaming 3-axis Q16.16 gravity vectors at 25 Hz on its own IOWorkLoop so
 * iPadOS 27 backboardd / BKOrientationManager rotates SpringBoard & apps natively.
 *
 * Designed for direct fix19 forward-compatibility: ADSP/SSC LSM6DSV feeds live
 * samples via wuji_accel_set_live_sample_mg() into the exact same service.
 *
 * Shared pure-C orientation/gravity math is inlined in this header so both
 * wuji_accel_service.cpp (arm64e kernel) and tests/test_wuji_accel.c (ASan/UBSan)
 * compile against a single source of truth with zero floating-point instructions.
 */
#ifndef WUJI_ACCEL_SERVICE_H
#define WUJI_ACCEL_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Orientation states (matches Apple iOS/iPadOS gravity convention) */
#define WUJI_ORIENT_DISABLED             (-1) /* Stream paused / no accel events */
#define WUJI_ORIENT_PORTRAIT             0    /* Upright:          ( 0, -1G, 0) */
#define WUJI_ORIENT_LANDSCAPE_LEFT       1    /* 90 deg CCW:       (-1G,  0, 0) */
#define WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN 2    /* 180 deg inverted: ( 0, +1G, 0) */
#define WUJI_ORIENT_LANDSCAPE_RIGHT      3    /* 90 deg CW:        (+1G,  0, 0) */

/* Q16.16 IOFixed 1.0 G constant and milli-G reference */
#define WUJI_ACCEL_ONE_G_MG              1000
#define WUJI_ACCEL_ONE_G_FIXED16         65536 /* 0x00010000 */

/* Report interval bounds (microseconds) */
#define WUJI_ACCEL_DEFAULT_INTERVAL_US   40000U  /* 25 Hz */
#define WUJI_ACCEL_MIN_INTERVAL_US       10000U  /* 100 Hz */
#define WUJI_ACCEL_MAX_INTERVAL_US       100000U /* 10 Hz */

/* Verified AppleVendor HID usage & LocationID */
#define WUJI_ACCEL_USAGE_PAGE            0xFF00U /* kHIDPage_AppleVendor */
#define WUJI_ACCEL_USAGE                 0x0003U /* kHIDUsage_AppleVendor_Accelerometer */
#define WUJI_ACCEL_LOCATION_ID           0x57554A41U /* 'WUJA' */

/* Pure-integer helpers (zero FP/SIMD) */
static inline bool
wuji_accel_orient_valid(int orient)
{
	return (orient >= WUJI_ORIENT_DISABLED) && (orient <= WUJI_ORIENT_LANDSCAPE_RIGHT);
}

static inline int32_t
wuji_accel_mg_to_fixed16(int32_t mg)
{
	return (int32_t)(((int64_t)mg * (int64_t)WUJI_ACCEL_ONE_G_FIXED16) / (int64_t)WUJI_ACCEL_ONE_G_MG);
}

static inline bool
wuji_accel_orient_to_gravity_mg(int orient, int32_t *x_mg, int32_t *y_mg, int32_t *z_mg)
{
	int32_t x = 0, y = 0, z = 0;
	bool active = true;
	switch (orient) {
	case WUJI_ORIENT_PORTRAIT:
		x = 0;
		y = -WUJI_ACCEL_ONE_G_MG;
		z = 0;
		break;
	case WUJI_ORIENT_LANDSCAPE_LEFT:
		x = -WUJI_ACCEL_ONE_G_MG;
		y = 0;
		z = 0;
		break;
	case WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN:
		x = 0;
		y = WUJI_ACCEL_ONE_G_MG;
		z = 0;
		break;
	case WUJI_ORIENT_LANDSCAPE_RIGHT:
		x = WUJI_ACCEL_ONE_G_MG;
		y = 0;
		z = 0;
		break;
	default:
		active = false;
		break;
	}
	if (x_mg) *x_mg = x;
	if (y_mg) *y_mg = y;
	if (z_mg) *z_mg = z;
	return active;
}

static inline bool
wuji_accel_orient_to_fixed16(int orient, int32_t *fx, int32_t *fy, int32_t *fz)
{
	int32_t xm = 0, ym = 0, zm = 0;
	bool active = wuji_accel_orient_to_gravity_mg(orient, &xm, &ym, &zm);
	if (fx) *fx = wuji_accel_mg_to_fixed16(xm);
	if (fy) *fy = wuji_accel_mg_to_fixed16(ym);
	if (fz) *fz = wuji_accel_mg_to_fixed16(zm);
	return active;
}

static inline int
wuji_accel_next_orient(int cur)
{
	if (cur < WUJI_ORIENT_PORTRAIT || cur >= WUJI_ORIENT_LANDSCAPE_RIGHT) {
		return WUJI_ORIENT_PORTRAIT;
	}
	return cur + 1;
}

static inline uint32_t
wuji_accel_clamp_interval_us(uint32_t us)
{
	if (us == 0U) {
		return 0U; /* 0 = client requested pause */
	}
	if (us < WUJI_ACCEL_MIN_INTERVAL_US) {
		return WUJI_ACCEL_MIN_INTERVAL_US;
	}
	if (us > WUJI_ACCEL_MAX_INTERVAL_US) {
		return WUJI_ACCEL_MAX_INTERVAL_US;
	}
	return us;
}

static inline const char *
wuji_accel_orient_name(int orient)
{
	switch (orient) {
	case WUJI_ORIENT_PORTRAIT:             return "portrait";
	case WUJI_ORIENT_LANDSCAPE_LEFT:       return "landscape-left";
	case WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN: return "upside-down";
	case WUJI_ORIENT_LANDSCAPE_RIGHT:      return "landscape-right";
	case WUJI_ORIENT_DISABLED:             return "off";
	default:                               return "invalid";
	}
}

/* Kernel API exported by wuji_accel_service.cpp */

/* Register and start WujiAccelService (gated by boot-arg wuji-rot=1, default enabled=1). */
void wuji_accel_start(void);

/* Switch active orientation: 0=portrait, 1=landscape-left, 2=upside-down, 3=landscape-right,
 * -1=disable/pause. Returns 0 on success, -22 (-EINVAL) on invalid argument. */
int wuji_accel_set_orientation(int orient);

/* Cycle orientation 0 -> 1 -> 2 -> 3 -> 0 (or -1 -> 0); returns new orientation 0..3. */
int wuji_accel_cycle_orientation(void);

/* Lock-free query of current orientation (-1 or 0..3), safe from wuji_input_hw / wuji_edge. */
int wuji_accel_get_orientation(void);

/* Format compact one-line status string for USB console `rot` command. */
size_t wuji_accel_format_status(char *buf, size_t cap);

/* fix19 forward-compatibility hook: feed live ADSP/SSC LSM6DSV sample in milli-G. */
void wuji_accel_set_live_sample_mg(int32_t x_mg, int32_t y_mg, int32_t z_mg);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_ACCEL_SERVICE_H */
