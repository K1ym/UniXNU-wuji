/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "wuji_wifi_proto.h"
#include <string.h>

/*
 * 7 Wuji WCN7860 (Peach) RPMh VRM rails verified from canoe_v2.dts + dtbo_35_wuji.dts.
 * Includes Wuji-specific L3K_E1 (1200 mV, vdd-wlan-ant-share, pmr735d_l3).
 */
const struct wuji_wifi_rail_spec kWujiWcnRails[] = {
	{ "L2G_E0", "ldog2", 1800U, 7U, true },  /* vdd-wlan-aon */
	{ "L3G_E0", "ldog3", 1200U, 7U, true },  /* vdd-wlan-io12 */
	{ "S1J_E1", "smpj1", 1000U, 7U, true },  /* vdd-wlan-cx (892..1000 mV) */
	{ "S2J_E1", "smpj2", 1000U, 7U, true },  /* vdd-wlan-dig (892..1000 mV) */
	{ "S7F_E0", "smpf7", 1340U, 7U, true },  /* vdd-wlan-rfa2 (1328..1340 mV) */
	{ "S8F_E0", "smpf8", 1960U, 7U, true },  /* vdd-wlan-rfa1 (1876..2000 mV) */
	{ "L3K_E1", "ldok3", 1200U, 7U, true },  /* vdd-wlan-ant-share (Wuji-specific) */
};
const size_t kWujiWcnRailCount = sizeof(kWujiWcnRails) / sizeof(kWujiWcnRails[0]);

/* 2 Wuji PCIe0 QMP PHY RPMh VRM rails (canoe_v2.dts) */
const struct wuji_wifi_rail_spec kWujiPcie0PhyRails[] = {
	{ "L3I_E0", "ldoi3",  880U, 5U, true },  /* vdda-phy (0.88 V) */
	{ "L1D_E0", "ldod1", 1200U, 5U, true },  /* vdda-pll (1.20 V) */
};
const size_t kWujiPcie0PhyRailCount = sizeof(kWujiPcie0PhyRails) / sizeof(kWujiPcie0PhyRails[0]);

uint8_t
wuji_pcie_sid_crc8(uint16_t rid)
{
	const uint8_t b[2] = { (uint8_t)(rid >> 8), (uint8_t)(rid & 0xFFU) };
	uint8_t c = 0U;
	for (unsigned i = 0; i < 2U; ++i) {
		c ^= b[i];
		for (unsigned k = 0; k < 8U; ++k) {
			if (c & 0x80U)
				c = (uint8_t)((c << 1) ^ 0x07U);
			else
				c = (uint8_t)(c << 1);
		}
	}
	return c;
}

bool
wuji_pcie_build_sid_table(const uint16_t *rids, uint32_t count, uint32_t tbl[256])
{
	if (!tbl || (!rids && count > 0U) || count > 255U)
		return false;
	memset(tbl, 0, 256U * sizeof(uint32_t));

	for (uint32_t j = 0; j < count; ++j) {
		uint8_t h = wuji_pcie_sid_crc8(rids[j]);
		unsigned steps = 0U;
		while (tbl[h] != 0U) {
			if (++steps >= 256U)
				return false;
			uint8_t cur = h;
			h = (uint8_t)(h + 1U);
			if ((tbl[cur] & 0xFFU) == 0U)
				tbl[cur] |= (uint32_t)h;
		}
		tbl[h] = ((uint32_t)rids[j] << 16) | ((j & 0xFFU) << 8);
	}
	return true;
}

bool
wuji_pcie_size_bar0(uint32_t bar0_mask, uint32_t max_window,
                    uint32_t *size_out, bool *is_64bit_out)
{
	if (!size_out || !is_64bit_out || max_window == 0U)
		return false;
	/* Reject I/O BAR (bit 0 == 1) or all-ones/zero invalid probe reads */
	if ((bar0_mask & 1U) != 0U || bar0_mask == 0U || bar0_mask == 0xFFFFFFFFU)
		return false;
	uint32_t addr_mask = bar0_mask & ~0xFU;
	if (addr_mask == 0U)
		return false;
	uint32_t size = (~addr_mask) + 1U;
	/* Must be a clean power of two, >= 4 KiB, and fit inside max_window */
	if (size < 4096U || size > max_window || (size & (size - 1U)) != 0U)
		return false;
	/* Verify no gaps in upper mask bits (all bits above size-1 must be 1) */
	if (addr_mask != ~(size - 1U))
		return false;
	*size_out = size;
	*is_64bit_out = ((bar0_mask & 0x6U) == 0x4U);
	return true;
}

uint32_t
wuji_pcie_rp_mem_window(uint64_t base, uint64_t size)
{
	if (size == 0U)
		return 0U;
	uint64_t limit = base + size - 1ULL;
	uint32_t hi = (uint32_t)(limit & 0xFFF00000ULL);
	uint32_t lo = (uint32_t)((base >> 16) & 0xFFF0ULL);
	return hi | lo;
}

static bool
smr_overlaps(uint16_t id_a, uint16_t mask_a, uint16_t id_b, uint16_t mask_b)
{
	/* Two masked stream-ID matchers overlap iff they agree on all unmasked bits of both */
	uint16_t common_care = (uint16_t)(~(mask_a | mask_b) & 0x7FFFU);
	return ((id_a & common_care) == (id_b & common_care));
}

struct wuji_pcie_smmu_plan
wuji_pcie_smmu_plan_masked(
    uint32_t num_smrg, uint32_t ncb,
    const uint32_t *smr_tbl, const uint32_t *s2cr_tbl, const uint32_t *sctlr_tbl,
    uint16_t sid, uint16_t mask)
{
	struct wuji_pcie_smmu_plan out;
	memset(&out, 0, sizeof(out));

	if (!smr_tbl || !s2cr_tbl || !sctlr_tbl || num_smrg < 2U || num_smrg > 128U ||
	    ncb < 16U || ncb > 128U || (sid & ~0x7FFFU) != 0U || (mask & ~0x7FFFU) != 0U) {
		out.err = 1U;
		return out;
	}

	uint16_t canon_sid = (uint16_t)(sid & (uint16_t)(~mask));
	uint32_t want_smr  = (1U << 31) | ((uint32_t)mask << 16) | (uint32_t)canon_sid;

	/* Track which context banks are referenced by any valid SMR */
	bool bank_used[128];
	memset(bank_used, 0, sizeof(bank_used));

	int free_slot = -1;
	for (uint32_t i = 0; i < num_smrg; ++i) {
		uint32_t smr = smr_tbl[i];
		uint32_t s2cr = s2cr_tbl[i];
		bool valid = (smr & (1U << 31)) != 0U;
		if (valid) {
			uint32_t type = (s2cr >> 16) & 3U;
			uint32_t cb = s2cr & 0xFFU;
			if (type == 0U && cb < ncb)
				bank_used[cb] = true;

			uint16_t cur_id   = (uint16_t)(smr & 0x7FFFU);
			uint16_t cur_mask = (uint16_t)((smr >> 16) & 0x7FFFU);

			if (i > 0U && (cur_id & (uint16_t)(~cur_mask)) == canon_sid && cur_mask == mask) {
				/* Exact match on non-UFS slot: safe to reuse if it points to a bypass bank */
				if (type == 0U && cb >= 8U && cb < ncb && (sctlr_tbl[cb] & 1U) == 0U) {
					out.ok = true;
					out.reuse = true;
					out.slot = (uint16_t)i;
					out.bank = (uint16_t)cb;
					out.smr_val = want_smr;
					out.s2cr_val = cb;
					return out;
				}
				out.err = 2U;
				return out;
			}
			if (smr_overlaps(cur_id, cur_mask, canon_sid, mask)) {
				out.err = 2U;
				return out;
			}
		} else if (i > 0U && free_slot < 0) {
			/* Never touch slot 0 (reserved for UFS) */
			free_slot = (int)i;
		}
	}

	if (free_slot < 0) {
		out.err = 3U;
		return out;
	}

	/* Allocate a fresh high unused bank (scanning downward from ncb-1, keeping CB0..7 untouched) */
	int free_bank = -1;
	for (int b = (int)ncb - 1; b >= 8; --b) {
		if (!bank_used[b] && (sctlr_tbl[b] & 1U) == 0U) {
			free_bank = b;
			break;
		}
	}
	if (free_bank < 0) {
		out.err = 4U;
		return out;
	}

	out.ok = true;
	out.reuse = false;
	out.slot = (uint16_t)free_slot;
	out.bank = (uint16_t)free_bank;
	out.smr_val = want_smr;
	out.s2cr_val = (uint32_t)free_bank;
	return out;
}
