/* SPDX-License-Identifier: MIT */
/* Generated for Lenovo Legion Y700 Wuji (TB324ZC, SM8850 qcom,canoe v2, Adreno 840v2 gen8-2-1)
 * from shipping canoe_v2.dts and pinned gen80200_* firmware digests. */
#ifndef WUJI_GPU_INPUTS_H
#define WUJI_GPU_INPUTS_H
#include <stdint.h>

#define WUJI_GPU_CHIP_ID           0x44050A01u
#define WUJI_GPU_SOC_ID            660u
#define WUJI_GPU_UBWC_MODE         6u
#define WUJI_GPU_MIN_ACCESS_LENGTH 32u
#define WUJI_GPU_HIGHEST_BANK_BIT  16u

/* MMIO windows (canoe_v2.dts) */
#define WUJI_GPU_WINDOW_GPU         {0x03D00000ull, 0x00040000ull}
#define WUJI_GPU_WINDOW_RSCC        {0x03D50000ull, 0x00010000ull}
#define WUJI_GPU_WINDOW_CX_DBGC     {0x03D61000ull, 0x00003000ull}
#define WUJI_GPU_WINDOW_CX_MISC     {0x03D9E000ull, 0x00002000ull}
#define WUJI_GPU_WINDOW_GMU         {0x03D37000ull, 0x00068000ull}
#define WUJI_GPU_WINDOW_GMU_AO      {0x03D40000ull, 0x00010000ull}
#define WUJI_GPU_WINDOW_GPUCC       {0x03D90000ull, 0x00009800ull}
#define WUJI_GPU_WINDOW_GCC         {0x00100000ull, 0x001F0000ull}
#define WUJI_GPU_WINDOW_SMMU        {0x03DA0000ull, 0x00040000ull}
#define WUJI_GPU_WINDOW_CMD_DB      {0x81C60000ull, 0x00020000ull}
#define WUJI_GPU_WINDOW_SMEM        {0x81D00000ull, 0x00200000ull}
#define WUJI_GPU_WINDOW_ZAP         {0x9959A000ull, 0x00002000ull}
#define WUJI_GPU_WINDOW_QFPROM      {0x221C8000ull, 0x00001000ull}
#define WUJI_GPU_WINDOW_RSC_DRV2    {0x18920000ull, 0x00010000ull}
#define WUJI_GPU_WINDOW_AOSS_MSGRAM {0x0C300000ull, 0x00000400ull}
#define WUJI_GPU_WINDOW_IPCC        {0x01106000ull, 0x00001000ull}
#define WUJI_GPU_WINDOW_TSENS_TM    {0x0C22E000ull, 0x000001FFull}
#define WUJI_GPU_WINDOW_LLCC { \
    {0x31800000ull, 0x00200000ull}, {0x32800000ull, 0x00200000ull}, \
    {0x31C00000ull, 0x00200000ull}, {0x32C00000ull, 0x00200000ull}, \
    {0x34800000ull, 0x00200000ull}, {0x34C00000ull, 0x00200000ull}}

/* GIC INTIDs = SPI + 32 (canoe_v2.dts) */
#define WUJI_GPU_IRQ_GPU            332u
#define WUJI_GPU_IRQ_CX_HOST        112u
#define WUJI_GPU_IRQ_HFI            336u
#define WUJI_GPU_IRQ_GMU            337u
#define WUJI_GPU_IRQ_SMMU_GLOBAL    706u
#define WUJI_GPU_IRQ_SMMU_CB        {710u, 711u, 712u, 713u}
#define WUJI_GPU_IRQ_SCM_WAITQ      0u

/* GPU SMMU SIDs & QFPROM speed_bin (canoe_v2.dts: offset 0x142, bits <3, 9>) */
#define WUJI_GPU_SID_GPU            0u
#define WUJI_GPU_SID_LPAC           1u
#define WUJI_GPU_SID_GMU            5u
#define WUJI_GPU_QFPROM_SPEEDBIN_OFFSET 0x142u
#define WUJI_GPU_SPEEDBIN_BITS          9u
#define WUJI_GPU_SPEEDBIN_BIT_OFFSET    3u

#define WUJI_GPU_BIN_COUNT          4u
#define WUJI_GPU_COMMON_LEVEL_COUNT 16u
#define WUJI_GPU_BIN0_COUNT 16u
static const Adreno830Level wujiGpuBin0[WUJI_GPU_BIN0_COUNT] = {
    {160000u, 0x32u, 1u, 1u, 1u, 0u, 0x00000000u},
    {191000u, 0x33u, 1u, 1u, 2u, 0u, 0x00000000u},
    {222000u, 0x34u, 1u, 1u, 2u, 0u, 0x00000000u},
    {282000u, 0x36u, 1u, 2u, 2u, 0u, 0xca2e5ffdu},
    {342000u, 0x38u, 1u, 2u, 2u, 0u, 0xe22a5ffdu},
    {382000u, 0x3cu, 1u, 2u, 2u, 0u, 0xa22c5ffdu},
    {422000u, 0x40u, 2u, 3u, 5u, 0u, 0xa22c5ffdu},
    {461000u, 0x4cu, 2u, 3u, 5u, 0u, 0xe82e5ffdu},
    {500000u, 0x50u, 2u, 3u, 5u, 0u, 0xe82c5ffdu},
    {578000u, 0x80u, 3u, 3u, 7u, 0u, 0xc02c5ffdu},
    {646000u, 0x90u, 3u, 5u, 7u, 0u, 0xc02c5ffdu},
    {726000u, 0xc0u, 5u, 5u, 8u, 0u, 0x882f5ffdu},
    {826000u, 0xe0u, 6u, 7u, 9u, 0u, 0xa82c5ffdu},
    {902000u, 0x100u, 6u, 7u, 9u, 0u, 0xa82b5ffdu},
    {1000000u, 0x180u, 8u, 9u, 10u, 0u, 0x882a5ffdu},
    {1050000u, 0x1a0u, 11u, 11u, 11u, 0u, 0x88295ffdu},
};
#define WUJI_GPU_BIN1_COUNT 18u
static const Adreno830Level wujiGpuBin1[WUJI_GPU_BIN1_COUNT] = {
    {160000u, 0x32u, 1u, 1u, 1u, 0u, 0x00000000u},
    {191000u, 0x33u, 1u, 1u, 2u, 0u, 0x00000000u},
    {222000u, 0x34u, 1u, 1u, 2u, 0u, 0x00000000u},
    {282000u, 0x36u, 1u, 2u, 2u, 0u, 0xca2e5ffdu},
    {342000u, 0x38u, 1u, 2u, 2u, 0u, 0xe22a5ffdu},
    {382000u, 0x3cu, 1u, 2u, 2u, 0u, 0xa22c5ffdu},
    {422000u, 0x40u, 2u, 3u, 5u, 0u, 0xa22c5ffdu},
    {461000u, 0x4cu, 2u, 3u, 5u, 0u, 0xe82e5ffdu},
    {500000u, 0x50u, 2u, 3u, 5u, 0u, 0xe82c5ffdu},
    {578000u, 0x80u, 3u, 3u, 7u, 0u, 0xc02c5ffdu},
    {646000u, 0x90u, 3u, 5u, 7u, 0u, 0xc02c5ffdu},
    {726000u, 0xc0u, 5u, 5u, 8u, 0u, 0x882f5ffdu},
    {826000u, 0xe0u, 6u, 7u, 9u, 0u, 0xa82c5ffdu},
    {902000u, 0x100u, 6u, 7u, 9u, 0u, 0xa82b5ffdu},
    {1000000u, 0x180u, 8u, 9u, 10u, 0u, 0x882a5ffdu},
    {1050000u, 0x1a0u, 8u, 9u, 10u, 0u, 0x88295ffdu},
    {1100000u, 0x1b0u, 10u, 11u, 11u, 0u, 0x88295ffdu},
    {1200000u, 0x1c0u, 11u, 11u, 11u, 0u, 0xa02e5ffdu},
};
#define WUJI_GPU_BIN2_COUNT 18u
static const Adreno830Level wujiGpuBin2[WUJI_GPU_BIN2_COUNT] = {
    {160000u, 0x32u, 1u, 1u, 1u, 0u, 0x00000000u},
    {191000u, 0x33u, 1u, 1u, 2u, 0u, 0x00000000u},
    {222000u, 0x34u, 1u, 1u, 2u, 0u, 0x00000000u},
    {282000u, 0x36u, 1u, 2u, 2u, 0u, 0xca2e5ffdu},
    {342000u, 0x38u, 1u, 2u, 2u, 0u, 0xe22a5ffdu},
    {382000u, 0x3cu, 1u, 2u, 2u, 0u, 0xa22c5ffdu},
    {422000u, 0x40u, 2u, 3u, 5u, 0u, 0xa22c5ffdu},
    {461000u, 0x4cu, 2u, 3u, 5u, 0u, 0xe82e5ffdu},
    {500000u, 0x50u, 2u, 3u, 5u, 0u, 0xe82c5ffdu},
    {578000u, 0x80u, 3u, 3u, 7u, 0u, 0xc02c5ffdu},
    {646000u, 0x90u, 3u, 5u, 7u, 0u, 0xc02c5ffdu},
    {726000u, 0xc0u, 5u, 5u, 8u, 0u, 0x882f5ffdu},
    {826000u, 0xe0u, 6u, 7u, 9u, 0u, 0xa82c5ffdu},
    {902000u, 0x100u, 6u, 7u, 9u, 0u, 0xa82b5ffdu},
    {1000000u, 0x180u, 8u, 9u, 10u, 0u, 0x882a5ffdu},
    {1050000u, 0x1a0u, 8u, 9u, 10u, 0u, 0x88295ffdu},
    {1100000u, 0x1b0u, 10u, 11u, 11u, 0u, 0x88295ffdu},
    {1200000u, 0x1c0u, 10u, 11u, 11u, 0u, 0xa02e5ffdu},
};
#define WUJI_GPU_BIN3_COUNT 18u
static const Adreno830Level wujiGpuBin3[WUJI_GPU_BIN3_COUNT] = {
    {160000u, 0x32u, 1u, 1u, 1u, 0u, 0x00000000u},
    {191000u, 0x33u, 1u, 1u, 2u, 0u, 0x00000000u},
    {222000u, 0x34u, 1u, 1u, 2u, 0u, 0x00000000u},
    {282000u, 0x36u, 1u, 2u, 2u, 0u, 0xca2e5ffdu},
    {342000u, 0x38u, 1u, 2u, 2u, 0u, 0xe22a5ffdu},
    {382000u, 0x3cu, 1u, 2u, 2u, 0u, 0xa22c5ffdu},
    {422000u, 0x40u, 2u, 3u, 5u, 0u, 0xa22c5ffdu},
    {461000u, 0x4cu, 2u, 3u, 5u, 0u, 0xe82e5ffdu},
    {500000u, 0x50u, 2u, 3u, 5u, 0u, 0xe82c5ffdu},
    {578000u, 0x80u, 3u, 3u, 7u, 0u, 0xc02c5ffdu},
    {646000u, 0x90u, 3u, 5u, 7u, 0u, 0xc02c5ffdu},
    {726000u, 0xc0u, 5u, 5u, 8u, 0u, 0x882f5ffdu},
    {826000u, 0xe0u, 6u, 7u, 9u, 0u, 0xa82c5ffdu},
    {902000u, 0x100u, 6u, 7u, 9u, 0u, 0xa82b5ffdu},
    {1000000u, 0x180u, 8u, 9u, 10u, 0u, 0x882a5ffdu},
    {1050000u, 0x1a0u, 8u, 9u, 10u, 0u, 0x88295ffdu},
    {1100000u, 0x1b0u, 10u, 11u, 11u, 0u, 0x88295ffdu},
    {1200000u, 0x1c0u, 10u, 11u, 11u, 0u, 0xa02e5ffdu},
};

static const uint32_t wujiGpuDdrKbps[12] = {0u, 2136718u, 5285156u, 6074218u, 6671875u, 8171875u, 10687500u, 12449218u, 14398437u, 16500000u, 18671875u, 20832031u};
#define WUJI_GPU_DDR_KBPS_COUNT 12u
#define WUJI_GPU_CNOC_LEVELS {0u, 100u}
#define WUJI_GPU_GMU_COUNT 4u
#define WUJI_GPU_GMU_KHZ  {475000u, 575000u, 700000u, 750000u}
#define WUJI_GPU_GMU_VLVL {0x38u, 0x40u, 0x80u, 0x100u}

#define WUJI_GPU_BIN_SPEED     {0xddu, 0xfcu, 0x111u, 0x0u}
#define WUJI_GPU_BIN_INITIAL   {13u, 15u, 16u, 16u}
#define WUJI_GPU_BIN_SKU_COUNT {0u, 0u, 0u, 1u}
#define WUJI_GPU_BIN_SKU       {{0x0u, 0x0u, 0x0u, 0x0u}, {0x0u, 0x0u, 0x0u, 0x0u}, {0x0u, 0x0u, 0x0u, 0x0u}, {0x0u, 0x0u, 0x0u, 0x0u}}

#define WUJI_GPU_FW_GMU_BYTES 114231ull
static const uint8_t WUJI_GPU_FW_GMU_SHA256[32] = {0x25u, 0x9cu, 0x6au, 0x9fu, 0x3bu, 0x59u, 0x33u, 0x3du, 0xa4u, 0xd9u, 0x9au, 0x96u, 0x6du, 0xc3u, 0x13u, 0x85u, 0x3bu, 0x57u, 0x19u, 0x89u, 0xb3u, 0x50u, 0x22u, 0x46u, 0x4cu, 0xebu, 0x38u, 0xe9u, 0xaau, 0xefu, 0x4eu, 0x8cu}; /* gen80200_gmu.bin 259c6a9f3b59333da4d99a966dc313853b571989b35022464ceb38e9aaef4e8c */
#define WUJI_GPU_FW_SQE_BYTES 121172ull
static const uint8_t WUJI_GPU_FW_SQE_SHA256[32] = {0x1fu, 0x1cu, 0x7bu, 0xaeu, 0x80u, 0x50u, 0xa9u, 0x91u, 0x09u, 0x02u, 0xecu, 0x42u, 0xb3u, 0xd7u, 0x41u, 0xffu, 0x3au, 0x68u, 0xbcu, 0x21u, 0x11u, 0x4du, 0xeau, 0x96u, 0x6au, 0x50u, 0x2au, 0xdeu, 0x2au, 0x9bu, 0x60u, 0x6du}; /* gen80200_sqe.fw 1f1c7bae8050a9910902ec42b3d741ff3a68bc21114dea966a502ade2a9b606d */
#define WUJI_GPU_FW_AQE_BYTES 25880ull
static const uint8_t WUJI_GPU_FW_AQE_SHA256[32] = {0xedu, 0x79u, 0x16u, 0xcau, 0x84u, 0xe6u, 0x63u, 0xd6u, 0x3fu, 0xa9u, 0x4bu, 0x0du, 0x40u, 0xccu, 0x8cu, 0x22u, 0x2eu, 0x36u, 0x2eu, 0x6cu, 0xffu, 0x86u, 0x0cu, 0x53u, 0x9au, 0x8cu, 0xcau, 0x30u, 0xd3u, 0x72u, 0x1bu, 0x68u}; /* gen80200_aqe.fw ed7916ca84e663d63fa94b0d40cc8c222e362e6cff860c539a8cca30d3721b68 */
#define WUJI_GPU_FW_ZAP_BYTES 12288ull
static const uint8_t WUJI_GPU_FW_ZAP_SHA256[32] = {0x21u, 0x81u, 0x40u, 0xbfu, 0x23u, 0x41u, 0x84u, 0xd4u, 0x5au, 0x03u, 0x55u, 0x87u, 0x93u, 0xc8u, 0x63u, 0xb5u, 0xd6u, 0x6du, 0xdeu, 0x7au, 0x6cu, 0x20u, 0xd0u, 0xd0u, 0xd3u, 0xc0u, 0x67u, 0xd8u, 0xabu, 0x8eu, 0x42u, 0x5bu}; /* gen80200_zap.mbn 218140bf234184d45a03558793c863b5d66dde7a6c20d0d0d3c067d8ab8e425b */

#endif /* WUJI_GPU_INPUTS_H */
