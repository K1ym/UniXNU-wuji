/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850 shared GCC+0x52008 lock-free atomic CAS arbiter implementation.
 */
#include "wuji_gcc_arbiter.h"

volatile uint32_t wuji_gcc_52008_owner = WUJI_GCC_OWNER_NONE;

static inline void
arbiter_cpu_relax(void)
{
#if defined(__aarch64__)
	__asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
	__asm__ volatile("pause" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static uint32_t
arbiter_mmio_rd32(void *ctx, uint32_t reg_off)
{
	(void)reg_off;
	volatile const uint32_t *p = (volatile const uint32_t *)ctx;
	uint32_t v = *p;
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

static void
arbiter_mmio_wr32(void *ctx, uint32_t reg_off, uint32_t val)
{
	(void)reg_off;
	volatile uint32_t *p = (volatile uint32_t *)ctx;
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
	*p = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
	*p = val;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

uint32_t
wuji_gcc_52008_allowed_mask(uint32_t owner_tag)
{
	switch (owner_tag) {
	case WUJI_GCC_OWNER_HAPT:
		return WUJI_GCC_52008_HAPTICS_ALL;
	case WUJI_GCC_OWNER_WIFI:
		return WUJI_GCC_52008_PCIE0_ALL;
	default:
		return 0U;
	}
}

int
wuji_gcc_52008_lock(volatile uint32_t *owner_word, uint32_t owner_tag, uint32_t max_spins)
{
	if (owner_tag == WUJI_GCC_OWNER_NONE) {
		return WUJI_GCC_ERR_INVAL;
	}
	volatile uint32_t *lock = owner_word ? owner_word : &wuji_gcc_52008_owner;
	uint32_t limit = max_spins ? max_spins : WUJI_GCC_ARBITER_DEFAULT_SPINS;

	for (uint32_t i = 0U; i < limit; ++i) {
		uint32_t expected = WUJI_GCC_OWNER_NONE;
		if (__atomic_compare_exchange_n(lock, &expected, owner_tag, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return 0;
		}
		arbiter_cpu_relax();
	}
	return WUJI_GCC_ERR_TIMEDOUT;
}

int
wuji_gcc_52008_unlock(volatile uint32_t *owner_word, uint32_t owner_tag)
{
	if (owner_tag == WUJI_GCC_OWNER_NONE) {
		return WUJI_GCC_ERR_INVAL;
	}
	volatile uint32_t *lock = owner_word ? owner_word : &wuji_gcc_52008_owner;
	uint32_t expected = owner_tag;
	if (!__atomic_compare_exchange_n(lock, &expected, WUJI_GCC_OWNER_NONE, false,
	                                 __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
		return WUJI_GCC_ERR_PERM;
	}
	return 0;
}

int
wuji_gcc_52008_rmw(volatile uint32_t *owner_word,
                   uint32_t owner_tag,
                   uint32_t reg_off,
                   uint32_t set_mask,
                   uint32_t clear_mask,
                   uint32_t max_spins,
                   wuji_gcc_rd32_fn rd,
                   wuji_gcc_wr32_fn wr,
                   void *ctx,
                   uint32_t *before_out,
                   uint32_t *after_out)
{
	if (!rd || !wr) {
		return WUJI_GCC_ERR_INVAL;
	}
	uint32_t allowed = wuji_gcc_52008_allowed_mask(owner_tag);
	if (allowed == 0U || ((set_mask | clear_mask) & ~allowed) != 0U) {
		return WUJI_GCC_ERR_INVAL;
	}

	int rc = wuji_gcc_52008_lock(owner_word, owner_tag, max_spins);
	if (rc != 0) {
		return rc;
	}

	uint32_t before = rd(ctx, reg_off);
	uint32_t after  = (before & ~clear_mask) | set_mask;
	if (after != before) {
		wr(ctx, reg_off, after);
	}

	(void)wuji_gcc_52008_unlock(owner_word, owner_tag);

	if (before_out) {
		*before_out = before;
	}
	if (after_out) {
		*after_out = after;
	}
	return 0;
}

int
wuji_gcc_52008_mmio_rmw(volatile uint32_t *reg_ptr,
                        uint32_t owner_tag,
                        uint32_t set_mask,
                        uint32_t clear_mask,
                        uint32_t *before_out,
                        uint32_t *after_out)
{
	if (!reg_ptr) {
		return WUJI_GCC_ERR_INVAL;
	}
	return wuji_gcc_52008_rmw(NULL, owner_tag, 0U, set_mask, clear_mask, 0U,
	                          arbiter_mmio_rd32, arbiter_mmio_wr32,
	                          (void *)(uintptr_t)reg_ptr, before_out, after_out);
}

uint32_t
wuji_gcc_52008_qup1_se6_release_mask(uint32_t saved_52008,
                                     uint32_t live_52008,
                                     uint32_t live_52010)
{
	uint32_t candidate = WUJI_GCC_52008_QUP1_SE6_BIT;
	bool siblings_active = ((live_52008 & WUJI_GCC_52008_QUP1_SIBLINGS) != 0U) ||
	                       ((live_52010 & WUJI_GCC_52010_QUP1_SE7_BIT) != 0U);
	if (!siblings_active) {
		candidate |= WUJI_GCC_52008_QUP1_COMMON;
	}
	/* Never drop any bit that was already voted prior to haptics acquisition. */
	return candidate & ~saved_52008;
}
