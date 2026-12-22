/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Native Immediate Landscape Rotation
 * Accelerometer & Gyroscope IOHIDEventServices (24A446 arm64e PAC ABI).
 *
 * Publishes:
 *   - WujiAccelService (0xFF00 / 0x0003, LocationID 'WUJA') streaming 3-axis Q16.16
 *     gravity vectors to iPadOS 27 backboardd / BKOrientationManager & CoreMotion.
 *   - WujiGyroService        (0xFF00 / 0x0009, LocationID 'WUJG') streaming 3-axis Q16.16
 *     deg/s angular velocity on demand when CoreMotion sets non-zero ReportInterval.
 *   - WujiOrientationService (0x0020 / 0x008A, LocationID 'WUJO') dispatching CoreMotion
 *     orientation events (type=1, field 0x000A0004) with 0xFF15/0x0002 timestamp children.
 *
 * Seamless fix19 live ST LSM6DSV integration:
 *   - Live samples arrive via wuji_accel_push_live_fixed16() or wuji_accel_feed_live_mg()
 *     (and wuji_accel_set_live_sample_mg()).
 *   - Manual override (rot <0..3|off> or VolUp+VolDown) cleanly latches manual mode
 *     without fighting live IMU samples until wuji_accel_set_live_mode(true) ('rot live').
 *
 * Shared pure-C orientation/gravity math is inlined in this header so both
 * wuji_accel_service.cpp (arm64e kernel) and host unit tests compile against
 * a single source of truth with zero floating-point instructions.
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
#define WUJI_ACCEL_MIN_INTERVAL_US       5000U   /* 200 Hz */
#define WUJI_ACCEL_MAX_INTERVAL_US       100000U /* 10 Hz */
#define WUJI_ACCEL_IDLE_FLOOR_US         100000U /* 10 Hz keep-alive floor while screen is ON */

/* Verified AppleVendor HID usages & LocationIDs */
#define WUJI_ACCEL_USAGE_PAGE            0xFF00U /* kHIDPage_AppleVendor */
#define WUJI_ACCEL_USAGE                 0x0003U /* kHIDUsage_AppleVendor_Accelerometer */
#define WUJI_ACCEL_LOCATION_ID           0x57554A41U /* 'WUJA' */

#define WUJI_GYRO_USAGE_PAGE             0xFF00U /* kHIDPage_AppleVendor */
#define WUJI_GYRO_USAGE                  0x0009U /* kHIDUsage_AppleVendor_Gyro */
#define WUJI_GYRO_LOCATION_ID            0x57554A47U /* 'WUJG' */

#define WUJI_ORI_USAGE_PAGE              0x0020U /* kHIDPage_Sensor */
#define WUJI_ORI_USAGE                   0x008AU /* kHIDUsage_Snsr_Orientation_DeviceOrientation */
#define WUJI_ORI_LOCATION_ID             0x57554A4FU /* 'WUJO' */

/* IOHIDEvent orientation / vendor timestamp constants (24A446 binary-verified) */
#define WUJI_HID_ORIENT_TYPE_CM_USAGE    1U          /* kIOHIDOrientationTypeCMUsage */
#define WUJI_HID_ORIENT_FIELD_USAGE      0x000A0004U /* kIOHIDEventFieldOrientationUsage */
#define WUJI_HID_TS_USAGE_PAGE           0xFF15U     /* AppleVendor timestamp page */
#define WUJI_HID_TS_USAGE                0x0002U     /* AppleVendor timestamp usage */

/* CoreMotion orientation usages (kCMDeviceOrientation -> HID usage) */
#define WUJI_CM_ORIENT_AMBIGUOUS         0x64U /* 100 */
#define WUJI_CM_ORIENT_PORTRAIT          0x65U /* 101 */
#define WUJI_CM_ORIENT_PORTRAIT_UPSIDE   0x66U /* 102 */
#define WUJI_CM_ORIENT_LANDSCAPE_LEFT    0x67U /* 103 */
#define WUJI_CM_ORIENT_LANDSCAPE_RIGHT   0x68U /* 104 */

/* Callback invoked when backboardd/CoreMotion updates ReportInterval (us; 0 = paused). */
typedef void (*WujiSensorRateCb)(void *ctx, uint32_t interval_us);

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

static inline uint32_t
wuji_accel_clamp_active_interval_us(uint32_t us, bool screen_on)
{
	if (us == 0U) {
		return screen_on ? WUJI_ACCEL_IDLE_FLOOR_US : 0U;
	}
	return wuji_accel_clamp_interval_us(us);
}

static inline uint32_t
wuji_accel_orient_to_cm_usage(int orient)
{
	switch (orient) {
	case WUJI_ORIENT_PORTRAIT:             return WUJI_CM_ORIENT_PORTRAIT;
	case WUJI_ORIENT_LANDSCAPE_LEFT:       return WUJI_CM_ORIENT_LANDSCAPE_LEFT;
	case WUJI_ORIENT_PORTRAIT_UPSIDE_DOWN: return WUJI_CM_ORIENT_PORTRAIT_UPSIDE;
	case WUJI_ORIENT_LANDSCAPE_RIGHT:      return WUJI_CM_ORIENT_LANDSCAPE_RIGHT;
	default:                               return WUJI_CM_ORIENT_AMBIGUOUS;
	}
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

/* Register and start WujiAccelService + WujiGyroService + WujiOrientationService (gated by wuji-rot=1, default 1). */
void wuji_accel_start(void);

/* Switch active orientation manually (latches manual override over live IMU):
 * 0=portrait, 1=landscape-left, 2=upside-down, 3=landscape-right, -1=disable/pause.
 * Returns 0 on success, -22 (-EINVAL) on invalid argument. */
int wuji_accel_set_orientation(int orient);

/* Cycle orientation 0 -> 1 -> 2 -> 3 -> 0 (for VolUp+VolDown hardware shortcut). */
int wuji_accel_cycle_orientation(void);

/* Return current active orientation (-1..3). */
int wuji_accel_get_orientation(void);

/* Format concise single-line status for USB CDC console ('rot') and hardware probe. */
size_t wuji_accel_format_status(char *buf, size_t cap);

/* Live ST LSM6DSV acceleration feeds (both milli-G and full Q16.16 fixed-point).
 * Ignored for HID dispatch while manual override is latched, until wuji_accel_set_live_mode(true). */
void wuji_accel_set_live_sample_mg(int32_t x_mg, int32_t y_mg, int32_t z_mg);
void wuji_accel_feed_live_mg(int32_t gx, int32_t gy, int32_t gz);
void wuji_accel_push_live_fixed16(int32_t fx, int32_t fy, int32_t fz, uint64_t ts);

/* Update smoothed orientation state from live IMU hysteresis filter (no-op if manually overridden). */
void wuji_accel_set_live_orient(int orient);

/* Switch between live LSM6DSV mode (on=true, clears manual override) and manual orientation mode. */
void wuji_accel_set_live_mode(bool on);
bool wuji_accel_is_live_mode(void);

/* Register dynamic ReportInterval rate callback for live ADSP SSC reconfiguration. */
void wuji_accel_set_rate_cb(WujiSensorRateCb cb, void *ctx);

/* WujiGyroService (0xFF00 / 0x0009) live Q16.16 deg/s feed & rate callback */
void   wuji_gyro_push_live_fixed16(int32_t gx, int32_t gy, int32_t gz, uint64_t ts);
void   wuji_gyro_set_rate_cb(WujiSensorRateCb cb, void *ctx);
size_t wuji_gyro_format_status(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_ACCEL_SERVICE_H */
