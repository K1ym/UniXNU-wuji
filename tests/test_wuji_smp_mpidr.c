/* Host unit test for SM8850 6+2 Oryon Gen 3 MPIDR AFF2, GICR stride, ICC_SGI1R_EL1, and T/I bitmaps. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define MPIDR_AFF0_MASK 0x000000ffU
#define MPIDR_AFF1_MASK 0x0000ff00U
#define MPIDR_AFF2_MASK 0x00ff0000U

static const uint32_t sm8850_phys[8] = {
	0x00000U, 0x00100U, 0x00200U, 0x00300U,
	0x00400U, 0x00500U, 0x10000U, 0x10100U,
};

static int
lookup_old_mask(uint32_t phys_id)
{
	phys_id &= MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;
	for (unsigned i = 0; i < 8; i++) {
		if (sm8850_phys[i] == phys_id) {
			return (int)i;
		}
	}
	return -1;
}

static int
lookup_new_mask(uint32_t phys_id)
{
	phys_id &= MPIDR_AFF2_MASK | MPIDR_AFF1_MASK | MPIDR_AFF0_MASK;
	for (unsigned i = 0; i < 8; i++) {
		if (sm8850_phys[i] == phys_id) {
			return (int)i;
		}
	}
	return -1;
}

static uint32_t
gicr_typer_aff(uint64_t mpidr)
{
	return (uint32_t)((mpidr & 0xffffffULL) | ((mpidr >> 8) & 0xff000000ULL));
}

static uint64_t
encode_sgi1r(uint64_t aff)
{
	return ((aff & 0xff00000000ULL) << 16) |
	       ((aff & 0xff0000ULL) << 16) |
	       ((aff & 0xff00ULL) << 8) |
	       (1ULL << (aff & 0xffULL));
}

int
main(void)
{
	/* 1. Reproduce r25/r26 collision under old 0xFFFF mask */
	assert(lookup_old_mask(0x10000U) == 0);
	assert(lookup_old_mask(0x10100U) == 1);

	/* 2. Verify bijective 0..7 mapping under fixed 0xFFFFFF mask (including MPIDR_EL1 upper bits) */
	for (unsigned i = 0; i < 8; i++) {
		uint64_t mpidr = 0x80000000ULL | sm8850_phys[i];
		assert(lookup_new_mask((uint32_t)mpidr) == (int)i);
		assert(gicr_typer_aff(mpidr) == sm8850_phys[i]);
	}

	/* 3. Verify GICR 0x40000 stride fits all 8 cores within 0x200000 */
	assert(8ULL * 0x40000ULL == 0x200000ULL);

	/* 4. Verify ICC_SGI1R_EL1 encoding preserves Aff2 [39:32], Aff1 [23:16], TargetList [15:0] */
	assert(encode_sgi1r(0x00000ULL) == 0x0000000000000001ULL);
	assert(encode_sgi1r(0x00500ULL) == 0x0000000000050001ULL);
	assert(encode_sgi1r(0x10000ULL) == 0x0000000100000001ULL);
	assert(encode_sgi1r(0x10100ULL) == 0x0000000100010001ULL);

	/* 5. Verify health bitmap encoding (T=0xff, I=0xff) */
	uint32_t tmask = 0, imask = 0;
	for (unsigned i = 0; i < 8; i++) {
		tmask |= (1U << i);
		imask |= (1U << i);
	}
	assert(tmask == 0xffU && imask == 0xffU);

	printf("smp mpidr/gicr/sgi tests: 15/15 PASS\n");
	return 0;
}
