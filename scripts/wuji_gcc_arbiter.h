/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850 (qcom,canoe / Lenovo Legion Y700 Wuji TB324ZC) shared GCC+0x52008
 * (GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1) lock-free atomic CAS arbiter.
 *
 * Shared register layout verified bit-for-bit against stock gcc-canoe.ko:
 *   - bits  0..6  (0x0000007F): PCIe0 / WCN7860 Wi-Fi (wuji_wifi_pcie.cpp)
 *   - bits 18..21 (0x003C0000): QUPv3 Wrap1 common clocks (core_2x, core, m_axi, s_ahb)
 *   - bits 22..27 (0x0FC00000): QUPv3 Wrap1 sibling SE0..SE5 (audio WCD/PA, USB repeater, LED)
 *   - bit  28     (0x10000000): QUPv3 Wrap1 SE6 I2C6 (dual AW8693x haptics, wuji_haptics_hw.c)
 *
 * Companion vote register GCC+0x52010:
 *   - bit  16     (0x00010000): QUPv3 Wrap1 sibling SE7 UART (0xa9c000)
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
#define WUJI_GCC_52008_QUP1_SE6_BIT      (1U << 28)  /* halt 0x18644 (Haptics I2C6) */
#define WUJI_GCC_52008_HAPTICS_ALL       (WUJI_GCC_52008_QUP1_COMMON | WUJI_GCC_52008_QUP1_SE6_BIT)

/* Sibling SE7 bit inside GCC+0x52010 */
#define WUJI_GCC_52010_QUP1_SE7_BIT      (1U << 16)

/* Non-zero FOURCC owner tags for CAS lock diagnostics and domain enforcement */
#define WUJI_GCC_OWNER_NONE              0x00000000U
#define WUJI_GCC_OWNER_HAPT              0x48415054U /* "HAPT" */
#define WUJI_GCC_OWNER_WIFI              0x57494649U /* "WIFI" */

/* Default bounded spin count before returning -ETIMEDOUT */
#define WUJI_GCC_ARBITER_DEFAULT_SPINS   1000000U

/* POSIX-compatible negative error codes (no <errno.h> dependency in freestanding kernel C) */
#define WUJI_GCC_ERR_PERM                (-1)
#define WUJI_GCC_ERR_INVAL               (-22)
#define WUJI_GCC_ERR_TIMEDOUT            (-110)

/* Shared process/kernel-wide atomic owner word for GCC+0x52008 */
extern volatile uint32_t wuji_gcc_52008_owner;

typedef uint32_t (*wuji_gcc_rd32_fn)(void *ctx, uint32_t reg_off);
typedef void     (*wuji_gcc_wr32_fn)(void *ctx, uint32_t reg_off, uint32_t val);

/* Return the strict bitmask an owner tag is permitted to modify inside GCC+0x52008.
 * Returns 0 for unknown/invalid tags so callers cannot silently touch arbitrary bits. */
uint32_t wuji_gcc_52008_allowed_mask(uint32_t owner_tag);

/* Acquire/release the lock-free atomic CAS spinlock.
 * Pass owner_word == NULL to use the global wuji_gcc_52008_owner word.
 * Pass max_spins == 0 to use WUJI_GCC_ARBITER_DEFAULT_SPINS. */
int wuji_gcc_52008_lock(volatile uint32_t *owner_word, uint32_t owner_tag, uint32_t max_spins);
int wuji_gcc_52008_unlock(volatile uint32_t *owner_word, uint32_t owner_tag);

/* Perform an atomic-serialized RMW of GCC+0x52008 via caller-supplied register callbacks.
 * Enforces owner domain isolation: rejects any set_mask/clear_mask bit outside
 * wuji_gcc_52008_allowed_mask(owner_tag) with WUJI_GCC_ERR_INVAL before touching MMIO.
 * Computes: after = (before & ~clear_mask) | set_mask. */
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

/* Convenience MMIO RMW helper for kernel callers (e.g. wuji_wifi_pcie.cpp) that already hold
 * a direct non-cacheable pointer to GCC+0x52008. Uses global wuji_gcc_52008_owner. */
int wuji_gcc_52008_mmio_rmw(volatile uint32_t *reg_ptr,
                            uint32_t owner_tag,
                            uint32_t set_mask,
                            uint32_t clear_mask,
                            uint32_t *before_out,
                            uint32_t *after_out);

/* Compute the exact bitmask safe to clear inside GCC+0x52008 when releasing QUP1 SE6:
 *   - Never clears bits that were already voted in saved_52008 before SE6 enable.
 *   - Never clears Wrap1 common bits (18..21) while any sibling SE0..SE5
 *     (live_52008 & WUJI_GCC_52008_QUP1_SIBLINGS) or SE7
 *     (live_52010 & WUJI_GCC_52010_QUP1_SE7_BIT) is voted.
 *   - Never touches PCIe0 bits (0..6) or sibling SE0..SE5 bits (22..27). */
uint32_t wuji_gcc_52008_qup1_se6_release_mask(uint32_t saved_52008,
                                              uint32_t live_52008,
                                              uint32_t live_52010);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_GCC_ARBITER_H */
