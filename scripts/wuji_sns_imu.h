/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Hexagon ADSP Sensor Hub Driver
 * (APPS SMMU + FastRPC + SSCPACK1 + QRTR/QMI SNS SVC 400 -> ST LSM6DSV IMU).
 */
#ifndef WUJI_SNS_IMU_H
#define WUJI_SNS_IMU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start Wuji ADSP Sensor Hub (gated by wuji-adsp=2 or wuji-adsp>=1 + wuji-sns>=1;
 * 100% inert when wuji-adsp=0 or unset). */
void wuji_sns_imu_start(void);

/* Update field-calibration axis mask live (bits 0..4: FLIP_X/Y/Z, SWAP_XY, GYRO_NEG). */
void wuji_sns_imu_set_axis_mask(uint32_t mask);
uint32_t wuji_sns_imu_get_axis_mask(void);

/* Format concise single-line IMU/SNS status for USB CDC console ('imu' / 'sns'). */
size_t wuji_sns_imu_format_status(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_SNS_IMU_H */
