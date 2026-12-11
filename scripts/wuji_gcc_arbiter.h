/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850 (qcom,canoe / Lenovo Legion Y700 Wuji TB324ZC) shared GCC vote register
 * lock-free atomic CAS arbiters:
 *
 * 1) GCC+0x52008 (GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1), verified against gcc-canoe.ko:
 *   - bits  0..6  (0x0000007F): PCIe0 / WCN7860 Wi-Fi (wuji_wifi_pcie.cpp)
 *   - bits 18..21 (0x003C0000): QUPv3 Wrap1 common clocks (core_2x, core, m_axi, s_ahb)
 *   - bits 22..25 (0x03C00000): QUPv3 Wrap1 sibling SE0..SE3
 *   - bit  26     (0x04000000): QUPv3 Wrap1 SE4 I2C4 (dual AW88480 SmartPA, wuji_aw88480_proto.c)
 *   - bit  27     (0x08000000): QUPv3 Wrap1 sibling SE5
 *   - bit  28     (0x10000000): QUPv3 Wrap1 SE6 I2C6 (dual AW8693x haptics, wuji_haptics_hw.c)
 *   Companion vote register GCC+0x52010:
 *   - bit  16     (0x00010000): QUPv3 Wrap1 sibling SE7 UART (0xa9c000)
 *
 * 2) GCC+0x52018 (GCC_APCS_CLOCK_BRANCH_ENA_VOTE_3), verified against gcc-canoe.ko:
 *   - bits  8..11 (0x00000F00): QUPv3 Wrap3 common clocks (m_ahb, s_ahb, core, core_2x)
 *   - bits 12..16,18..21 (0x003DF000): QUPv3 Wrap3 siblings (SE0..SE4, IBI1/2)
 *   - bit  17     (0x00020000): QUPv3 Wrap3 SE5 HSUART0 (WCN7860 Bluetooth, wuji_bt.cpp)
 *   - bits 22..26 (0x07C00000): QUPv3 Wrap4 common + SE0 (Goodix Touch SPI19, wuji_input_hw.cpp)
 *   - bit  31     (0x80000000): PCIe0 PHY AUX clock (WCN7860 Wi-Fi, wuji_wifi_pcie.cpp)
 *
 * Companion GPLL0 vote register GCC+0x52020 (GCC_APCS_GPLL_ENA_VOTE):
 *   - bit  0      (0x00000001): GPLL0 (600 MHz / out_even 300 MHz)
 *
 * Pure freestanding C11 (-mgeneral-regs-only, zero FP/SIMD, host-testable).
 */
#ifndef WUJI_GCC_ARBITER_H
#define WUJI_GCC_ARBITER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GCC register offsets from GCC base (0x00100000) */
#define WUJI_GCC_VOTE_REG_52008          0x52008U
#define WUJI_GCC_VOTE_REG_52010          0x52010U
#define WUJI_GCC_VOTE_REG_52018          0x52018U
#define WUJI_GCC_VOTE_REG_52020          0x52020U

/* Domain bitmasks inside GCC+0x52008 */
#define WUJI_GCC_52008_PCIE0_BITS        0x0000006FU /* slv|mstr|cfg|aux|slv_q2a|cnoc_sf */
#define WUJI_GCC_52008_PCIE0_PIPE_BIT    (1U << 4)   /* pcie_0_pipe_clk */
#define WUJI_GCC_52008_PCIE0_ALL         0x0000007FU /* bits 0..6 */

#define WUJI_GCC_52008_QUP1_CORE_2X_BIT  (1U << 18)  /* halt 0x2315C */
#define WUJI_GCC_52008_QUP1_CORE_BIT     (1U << 19)  /* halt 0x23148 */
#define WUJI_GCC_52008_QUP1_M_AXI_BIT    (1U << 20)  /* halt/hwcg 0x23140 */
#define WUJI_GCC_52008_QUP1_S_AHB_BIT    (1U << 21)  /* halt/hwcg 0x23144 */
#define WUJI_GCC_52008_QUP1_COMMON       0x003C0000U /* bits 18..21 */
#define WUJI_GCC_52008_QUP1_SIBLINGS     0x0FC00000U /* bits 22..27 (SE0..SE5) */
#define WUJI_GCC_52008_QUP1_SE4_BIT      (1U << 26)  /* halt 0x183CC (Audio I2C4 AW88480) */
#define WUJI_GCC_52008_QUP1_SE6_BIT      (1U << 28)  /* halt 0x18644 (Haptics I2C6 AW8693x) */
#define WUJI_GCC_52008_AUDIO_ALL         (WUJI_GCC_52008_QUP1_COMMON | WUJI_GCC_52008_QUP1_SE4_BIT)
#define WUJI_GCC_52008_HAPTICS_ALL       (WUJI_GCC_52008_QUP1_COMMON | WUJI_GCC_52008_QUP1_SE6_BIT)
/* Siblings from SE4 perspective: SE0..SE3, SE5, and SE6 (Haptics) */
#define WUJI_GCC_52008_QUP1_SIBLINGS_SE4 \
	((WUJI_GCC_52008_QUP1_SIBLINGS & ~WUJI_GCC_52008_QUP1_SE4_BIT) | WUJI_GCC_52008_QUP1_SE6_BIT)

/* Sibling SE7 bit inside GCC+0x52010 */
#define WUJI_GCC_52010_QUP1_SE7_BIT      (1U << 16)

/* Domain bitmasks inside GCC+0x52018 (3-way shared: BT QUP3 + Touch QUP4 + Wi-Fi PHY AUX) */
#define WUJI_GCC_52018_QUP3_M_AHB_BIT    (1U << 8)   /* halt/hwcg 0x233F0 */
#define WUJI_GCC_52018_QUP3_S_AHB_BIT    (1U << 9)   /* halt/hwcg 0x233F4 */
#define WUJI_GCC_52018_QUP3_CORE_BIT     (1U << 10)  /* halt 0x233F8 */
#define WUJI_GCC_52018_QUP3_CORE_2X_BIT  (1U << 11)  /* halt 0x2340C */
#define WUJI_GCC_52018_QUP3_COMMON       0x00000F00U /* bits 8..11 */
#define WUJI_GCC_52018_QUP3_SIBLINGS     0x003DF000U /* bits 12..16, 18..21 (SE0..SE4, IBI1/2) */
#define WUJI_GCC_52018_QUP3_SE5_BIT      (1U << 17)  /* halt 0xA8630 (BT HSUART0 0x01994000) */
#define WUJI_GCC_52018_BT_ALL            (WUJI_GCC_52018_QUP3_COMMON | WUJI_GCC_52018_QUP3_SE5_BIT)
#define WUJI_GCC_52018_QUP4_TOUCH_ALL    0x07C00000U /* bits 22..26 (Goodix Touch QUP4 SE0) */
#define WUJI_GCC_52018_PCIE0_PHY_AUX_BIT (1U << 31)  /* halt 0x6B054 (Wi-Fi PCIe0 PHY AUX) */

/* Non-zero FOURCC owner tags for CAS lock diagnostics and domain enforcement */
#define WUJI_GCC_OWNER_NONE              0x00000000U
#define WUJI_GCC_OWNER_HAPT              0x48415054U /* "HAPT" */
#define WUJI_GCC_OWNER_WIFI              0x57494649U /* "WIFI" */
#define WUJI_GCC_OWNER_AUDI              0x41554449U /* "AUDI" */
#define WUJI_GCC_OWNER_BT                0x42545552U /* "BTUR" */
#define WUJI_GCC_OWNER_TOUCH             0x54554348U /* "TUCH" */

/* Default bounded spin count before returning -ETIMEDOUT */
#define WUJI_GCC_ARBITER_DEFAULT_SPINS   1000000U

/* POSIX-compatible negative error codes (no <errno.h> dependency in freestanding kernel C) */
#define WUJI_GCC_ERR_PERM                (-1)
#define WUJI_GCC_ERR_INVAL               (-22)
#define WUJI_GCC_ERR_TIMEDOUT            (-110)

/* Shared process/kernel-wide atomic owner words */
extern volatile uint32_t wuji_gcc_52008_owner;
extern volatile uint32_t wuji_gcc_52018_owner;

typedef uint32_t (*wuji_gcc_rd32_fn)(void *ctx, uint32_t reg_off);
typedef void     (*wuji_gcc_wr32_fn)(void *ctx, uint32_t reg_off, uint32_t val);

/* ---- GCC+0x52008 Arbiter (Wi-Fi PCIe0 + Haptics QUP1 SE6) ---- */

uint32_t wuji_gcc_52008_allowed_mask(uint32_t owner_tag);

int wuji_gcc_52008_lock(volatile uint32_t *owner_word, uint32_t owner_tag, uint32_t max_spins);
int wuji_gcc_52008_unlock(volatile uint32_t *owner_word, uint32_t owner_tag);

int wuji_gcc_52008_rmw(volatile uint32_t *owner_word,
                       uint32_t owner_tag,
                       uint32_t reg_off,
                       uint32_t set_mask,
                       uint32_t clear_mask,
                       uint32_t max_spins,
                       wuji_gcc_rd32_fn rd,
                       wuji_gcc_wr32_fn wr,
                       void *ctx,
                       uint32_t *before_out,
                       uint32_t *after_out);

int wuji_gcc_52008_mmio_rmw(volatile uint32_t *reg_ptr,
                            uint32_t owner_tag,
                            uint32_t set_mask,
                            uint32_t clear_mask,
                            uint32_t *before_out,
                            uint32_t *after_out);

uint32_t wuji_gcc_52008_qup1_se6_release_mask(uint32_t saved_52008,
                                              uint32_t live_52008,
                                              uint32_t live_52010);

/* Compute the exact bitmask safe to clear inside GCC+0x52008 when releasing QUP1 SE4 (Audio I2C4):
 *   - Never clears bits that were already voted in saved_52008 before SE4 enable.
 *   - Never clears Wrap1 common bits (18..21) while any sibling SE0..SE3/SE5/SE6
 *     (live_52008 & WUJI_GCC_52008_QUP1_SIBLINGS_SE4) or SE7
 *     (live_52010 & WUJI_GCC_52010_QUP1_SE7_BIT) is voted.
 *   - Never touches PCIe0 bits (0..6) or Haptics SE6 (bit 28). */
uint32_t wuji_gcc_52008_qup1_se4_release_mask(uint32_t saved_52008,
                                              uint32_t live_52008,
                                              uint32_t live_52010);

/* ---- GCC+0x52018 3-Way Arbiter (BT QUP3 SE5 + Touch QUP4 SE0 + Wi-Fi PCIe0 PHY AUX) ---- */

/* Return the strict bitmask an owner tag is permitted to modify inside GCC+0x52018.
 * Returns 0 for unknown/invalid tags (including HAPT, which belongs to 0x52008). */
uint32_t wuji_gcc_52018_allowed_mask(uint32_t owner_tag);

/* Acquire/release the lock-free atomic CAS spinlock for GCC+0x52018.
 * Pass owner_word == NULL to use the global wuji_gcc_52018_owner word. */
int wuji_gcc_52018_lock(volatile uint32_t *owner_word, uint32_t owner_tag, uint32_t max_spins);
int wuji_gcc_52018_unlock(volatile uint32_t *owner_word, uint32_t owner_tag);

/* Perform an atomic-serialized RMW of GCC+0x52018 via caller-supplied register callbacks.
 * Enforces strict 3-way domain isolation (BT / TOUCH / WIFI). */
int wuji_gcc_52018_rmw(volatile uint32_t *owner_word,
                       uint32_t owner_tag,
                       uint32_t reg_off,
                       uint32_t set_mask,
                       uint32_t clear_mask,
                       uint32_t max_spins,
                       wuji_gcc_rd32_fn rd,
                       wuji_gcc_wr32_fn wr,
                       void *ctx,
                       uint32_t *before_out,
                       uint32_t *after_out);

/* Convenience MMIO RMW helper for kernel callers holding a non-cacheable pointer to GCC+0x52018. */
int wuji_gcc_52018_mmio_rmw(volatile uint32_t *reg_ptr,
                            uint32_t owner_tag,
                            uint32_t set_mask,
                            uint32_t clear_mask,
                            uint32_t *before_out,
                            uint32_t *after_out);

/* Compute the exact bitmask safe to clear inside GCC+0x52018 when releasing QUP3 SE5 (BT):
 *   - Always drops only bits not already voted in saved_52018.
 *   - Keeps QUP3 common bits (8..11) if any Wrap3 sibling (live_52018 & WUJI_GCC_52018_QUP3_SIBLINGS)
 *     is currently voted, or if `gate_only` is true (IBS clock-gate drops bit 17 only).
 *   - Never touches Touch (22..26), Wi-Fi PHY AUX (31), or Wrap3 siblings. */
uint32_t wuji_gcc_52018_qup3_se5_release_mask(uint32_t saved_52018,
                                              uint32_t live_52018,
                                              bool gate_only);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_GCC_ARBITER_H */
