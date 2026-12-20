/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host unit test for Lenovo Legion Y700 Wuji WCN7860 (Peach, 17cb:110e) Stage 2:
 *   1. 0xB0000000 Normal-NC DMA arena allocator (page-0 MSI sink protection,
 *      >= 4 KiB power-of-two alignment, coalescing free, dma_map/bus_valid
 *      bounds & rejection of non-arena/page-0/freed/interior pointers, stop drain).
 *   2. DesignWare PCIe0 group-0 iMSI controller (INTID 173 level-triggered,
 *      0x820..0x830 readback verify, W1C status, empty-IRQ storm guard >= 128,
 *      quiesce fence waiting for in-flight ISR exit).
 *   3. Peach OTP board_id BDF selector (0, 0x01..0xfe, 0xff, >0xff).
 *   4. Deterministic locally-administered unicast MAC derivation.
 *   5. Direct AP scan result ring (dedup, RSSI eviction, RSN WPA2/WPA3 IE parser,
 *      sorted console formatting).
 *   6. Exact Ath12kWifi@61c3fac nw_abi + iPadOS 27.0.1 (24A446) Apple80211 wire
 *      struct sizes, offsets, scan policy, and scan-multiple helpers.
 *
 * Build & run:
 *   clang -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror \
 *         -I../scripts ../scripts/wuji_wifi_dma.c test_wuji_wifi_stage2.c -o /tmp/test_stage2
 *   /tmp/test_stage2
 */
#include "wuji_wifi_dma.h"
#include "wuji_wifi_net.h"
#include "wuji_wifi_stage2.h"

#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Compile-time ABI & Wire Layout Verification ---- */
_Static_assert(sizeof(struct wuji_apple80211req) == 40U, "apple80211req size");
_Static_assert(offsetof(struct wuji_apple80211req, req_data) == 32U, "apple80211req req_data");
_Static_assert(sizeof(struct wuji_wifi_scan_result) == 0x8E8U, "scan_result size");
_Static_assert(offsetof(struct wuji_wifi_scan_result, ssid_length) == 0x60U, "scan_result ssid");
_Static_assert(offsetof(struct wuji_wifi_scan_result, age_ms) == 0x84U, "scan_result age_ms");
_Static_assert(offsetof(struct wuji_wifi_scan_result, elements) == 0x8CU, "scan_result elements");
_Static_assert(offsetof(struct wuji_wifi_scan_result, timestamp) == 0x8D0U, "scan_result timestamp");
_Static_assert(sizeof(struct wuji_wifi_assoc_params) == 0x7CU, "assoc_params size");
_Static_assert(offsetof(struct wuji_wifi_assoc_params, key_length) == 0x30U, "assoc_params key_len");
_Static_assert(offsetof(struct wuji_wifi_assoc_params, key_cipher) == 0x34U, "assoc_params cipher");
_Static_assert(offsetof(struct wuji_wifi_assoc_params, key) == 0x3CU, "assoc_params key");
_Static_assert(sizeof(struct wuji_wifi_assoc_req) == 592U, "assoc_req legacy size");
_Static_assert(offsetof(struct wuji_wifi_assoc_req, network) == 0x0CU, "assoc_req legacy off");
_Static_assert(sizeof(struct wuji_wifi_assoc_req27) == 656U, "assoc_req27 size");
_Static_assert(offsetof(struct wuji_wifi_assoc_req27, network) == 0x10U, "assoc_req27 off");
_Static_assert(sizeof(struct wuji_wifi_assoc_event27) == 540U, "assoc_event27 size");
_Static_assert(offsetof(struct wuji_wifi_assoc_event27, result) == 0x214U, "assoc_event27 result");
_Static_assert(offsetof(struct wuji_wifi_assoc_event27, has_result) == 0x218U, "assoc_event27 has_result");
_Static_assert(sizeof(struct wuji_wifi_channels_list) == 4824U, "channels_list size");
_Static_assert(sizeof(struct wuji_wifi_link_event) == 32U, "link_event size");
_Static_assert(sizeof(struct wuji_apple80211_uc_hdr) == 8U, "uc_hdr size");
_Static_assert(sizeof(struct wuji_apple80211_ring_hdr) == 0x30U, "ring_hdr size");
_Static_assert(offsetof(struct wuji_apple80211_ring_hdr, payload_len) == 0x18U, "ring_hdr len");
_Static_assert(offsetof(struct wuji_apple80211_ring_hdr, event_code) == 0x1CU, "ring_hdr code");
_Static_assert(offsetof(struct wuji_apple80211_ring_hdr, ifname) == 0x20U, "ring_hdr ifname");

/* Verify Ath12kWifi nw_abi.h 64-bit struct layout invariants */
_Static_assert(sizeof(struct lx_platform) == 17U * sizeof(void *), "lx_platform vtable count");
_Static_assert(sizeof(struct nw_wifi_events) == 7U * sizeof(void *), "nw_wifi_events vtable count");
_Static_assert(sizeof(struct nw_wifi_stats) == 24U, "nw_wifi_stats size");
_Static_assert(sizeof(struct nw_bss_info) == 1084U &&
               offsetof(struct nw_bss_info, ie) == 58U &&
               sizeof(((struct nw_bss_info *)0)->ie) == 1024U,
               "nw_bss_info 1024 B IE layout");
_Static_assert(sizeof(struct nw_wifi_status) == 72U &&
               offsetof(struct nw_wifi_status, tx_rate_100kbps) == 64U &&
               offsetof(struct nw_wifi_status, phy_mode) == 68U &&
               offsetof(struct nw_wifi_status, mcs) == 69U &&
               offsetof(struct nw_wifi_status, nss) == 70U &&
               offsetof(struct nw_wifi_status, bw_code) == 71U,
               "nw_wifi_status phy/bw layout");
_Static_assert(NW_PHY_NONE == 0 && NW_PHY_11A == 1 && NW_PHY_11B == 2 && NW_PHY_11G == 3 &&
               NW_PHY_11N == 4 && NW_PHY_11AC == 5 && NW_PHY_11AX == 6 && NW_PHY_11BE == 7,
               "nw_phy_mode enum values");
_Static_assert(NW_BW_UNKNOWN == 0 && NW_BW_20 == 1 && NW_BW_40 == 2 &&
               NW_BW_80 == 3 && NW_BW_160 == 4 && NW_BW_320 == 5,
               "nw_bw_code enum values");
_Static_assert(WUJI_WIFI_SCAN_FREQUENCIES_MAX == NW_WIFI_SCAN_FREQUENCIES_MAX, "scan freq cap");

static void test_dma_arena(void) {
	const uint32_t arena_sz = 1024U * 1024U; /* 1 MiB test arena at 0xB0000000 */
	void *raw_mem = aligned_alloc(4096U, arena_sz);
	assert(raw_mem != NULL);
	struct wuji_wifi_dma_block *blocks =
	    (struct wuji_wifi_dma_block *)calloc(256U, sizeof(*blocks));
	assert(blocks != NULL);

	struct wuji_wifi_dma_arena a;
	memset(&a, 0, sizeof(a));

	/* Bad alignment / non-pow2 / overlap rejections */
	assert(wuji_wifi_dma_init(&a, (uint8_t *)raw_mem + 64, WUJI_WIFI_DMA_BASE_PA, arena_sz, blocks, 256U) == -22);
	assert(wuji_wifi_dma_init(&a, raw_mem, WUJI_WIFI_DMA_BASE_PA, 12288U, blocks, 256U) == -22);
	assert(wuji_wifi_dma_init(&a, raw_mem, 0xB0001000ULL, arena_sz, blocks, 256U) == -22);

	/* Valid init reserves page 0 [0..4095] as MSI sink */
	assert(wuji_wifi_dma_init(&a, raw_mem, WUJI_WIFI_DMA_BASE_PA, arena_sz, blocks, 256U) == 0);
	assert(a.used_bytes == 4096U && a.peak_bytes == 4096U && a.live_allocs == 0U);
	/* Double init rejected */
	assert(wuji_wifi_dma_init(&a, raw_mem, WUJI_WIFI_DMA_BASE_PA, arena_sz, blocks, 256U) == -16);

	/* Page 0 cannot be mapped or freed */
	uint64_t bus = 0xDEADBEEFULL;
	assert(wuji_wifi_dma_map(&a, raw_mem, 64U, WUJI_DMA_BIDIRECTIONAL, &bus) == -22 && bus == 0ULL);
	assert(wuji_wifi_dma_free(&a, 0U, raw_mem, 0ULL) == -22);

	/* Small request (100 B) is rounded up to 4 KiB minimum granularity & 4 KiB aligned */
	void *p1 = NULL, *p2 = NULL, *p3 = NULL;
	uint64_t b1 = 0, b2 = 0, b3 = 0;
	assert(wuji_wifi_dma_alloc(&a, 100U, &p1, &b1) == 0);
	assert(p1 == (uint8_t *)raw_mem + 4096U && b1 == WUJI_WIFI_DMA_BASE_PA + 4096ULL);
	assert((b1 & 4095ULL) == 0ULL);

	/* 64 KiB request must be 64 KiB aligned */
	assert(wuji_wifi_dma_alloc(&a, 60000U, &p2, &b2) == 0);
	assert((b2 & 0xFFFFULL) == 0ULL && b2 >= WUJI_WIFI_DMA_BASE_PA + 0x10000ULL);
	assert(a.live_allocs == 2U);

	/* 12 KiB request rounds to 16 KiB and is 16 KiB aligned */
	assert(wuji_wifi_dma_alloc(&a, 12000U, &p3, &b3) == 0);
	assert((b3 & 0x3FFFULL) == 0ULL);

	/* dma_map accepts base and valid interior sub-slice; rejects non-arena & out-of-range */
	assert(wuji_wifi_dma_map(&a, p2, 4096U, WUJI_DMA_TO_DEVICE, &bus) == 0 && bus == b2);
	assert(wuji_wifi_dma_map(&a, (uint8_t *)p2 + 128U, 256U, WUJI_DMA_FROM_DEVICE, &bus) == 0 &&
	       bus == b2 + 128ULL);
	int stack_var = 42;
	assert(wuji_wifi_dma_map(&a, &stack_var, 4U, WUJI_DMA_TO_DEVICE, &bus) == -22 && bus == 0ULL);
	assert(wuji_wifi_dma_map(&a, p1, 4096U, 99, &bus) == -22 && bus == 0ULL);
	assert(wuji_wifi_dma_bus_valid(&a, b2 + 64ULL, 1024U, WUJI_DMA_FROM_DEVICE) == 0);
	assert(wuji_wifi_dma_bus_valid(&a, WUJI_WIFI_DMA_BASE_PA, 64U, WUJI_DMA_FROM_DEVICE) == -22);

	/* Free rejects mismatched size/bus, interior pointer, and double free */
	assert(wuji_wifi_dma_free(&a, 200U, p1, b1) == -22);
	assert(wuji_wifi_dma_free(&a, 100U, p1, b1 + 4096ULL) == -22);
	assert(wuji_wifi_dma_free(&a, 0U, (uint8_t *)p2 + 64U, 0ULL) == -22);

	/* Free all three in arbitrary order -> coalesces back to 1 single free block! */
	assert(wuji_wifi_dma_free(&a, 0U, p2, 0ULL) == 0);
	assert(wuji_wifi_dma_free(&a, 100U, p1, b1) == 0);
	assert(wuji_wifi_dma_free(&a, 12000U, p3, b3) == 0);
	assert(wuji_wifi_dma_free(&a, 0U, p1, 0ULL) == -22); /* double free rejected */
	assert(a.live_allocs == 0U && a.used_bytes == 4096U && a.block_count == 1U);
	assert(a.blocks[0].offset == 4096U && a.blocks[0].bytes == arena_sz - 4096U);

	/* Stop refuses new alloc/map, allows free & bus_valid during drain */
	assert(wuji_wifi_dma_alloc(&a, 8192U, &p1, &b1) == 0);
	assert(wuji_wifi_dma_stop(&a) == 0);
	assert(wuji_wifi_dma_alloc(&a, 4096U, &p2, &b2) == -108);
	assert(wuji_wifi_dma_map(&a, p1, 4096U, WUJI_DMA_TO_DEVICE, &bus) == -22);
	assert(wuji_wifi_dma_bus_valid(&a, b1, 4096U, WUJI_DMA_FROM_DEVICE) == 0);
	assert(wuji_wifi_dma_free(&a, 8192U, p1, b1) == 0);

	free(blocks);
	free(raw_mem);
	printf("[PASS] test_dma_arena\n");
}

struct mock_imsi_hw {
	uint32_t addr_lo;
	uint32_t addr_hi;
	uint32_t enable0;
	uint32_t mask0;
	uint32_t status0;
	bool     irq_attached;
	bool     irq_edge;
	uint32_t irq_intid;
	bool     irq_masked;
	uint32_t wakes;
	uint32_t delays;
	void   (*handler)(void *);
	void    *handler_arg;
};

static uint32_t mock_rd32(void *ctx, uint32_t off) {
	struct mock_imsi_hw *hw = (struct mock_imsi_hw *)ctx;
	switch (off) {
	case WUJI_DW_MSI_ADDR_LO: return hw->addr_lo;
	case WUJI_DW_MSI_ADDR_HI: return hw->addr_hi;
	case WUJI_DW_MSI_ENABLE0: return hw->enable0;
	case WUJI_DW_MSI_MASK0:   return hw->mask0;
	case WUJI_DW_MSI_STATUS0: return hw->status0;
	default: return 0xDEADBEEFU;
	}
}

static void mock_wr32(void *ctx, uint32_t off, uint32_t val) {
	struct mock_imsi_hw *hw = (struct mock_imsi_hw *)ctx;
	switch (off) {
	case WUJI_DW_MSI_ADDR_LO: hw->addr_lo = val; break;
	case WUJI_DW_MSI_ADDR_HI: hw->addr_hi = val; break;
	case WUJI_DW_MSI_ENABLE0: hw->enable0 = val; break;
	case WUJI_DW_MSI_MASK0:   hw->mask0   = val; break;
	case WUJI_DW_MSI_STATUS0: hw->status0 &= ~val; break; /* W1C */
	default: break;
	}
}

static int mock_attach(void *ctx, uint32_t intid, bool edge, void (*h)(void *), void *arg) {
	struct mock_imsi_hw *hw = (struct mock_imsi_hw *)ctx;
	hw->irq_attached = true;
	hw->irq_intid    = intid;
	hw->irq_edge     = edge;
	hw->handler      = h;
	hw->handler_arg  = arg;
	return 0;
}

static int mock_mask(void *ctx, uint32_t intid, bool masked) {
	struct mock_imsi_hw *hw = (struct mock_imsi_hw *)ctx;
	assert(intid == WUJI_PCIE0_MSI_INTID);
	hw->irq_masked = masked;
	return 0;
}

static void mock_wake(void *ctx) { ((struct mock_imsi_hw *)ctx)->wakes++; }
static void mock_delay(void *ctx, uint32_t us) { (void)us; ((struct mock_imsi_hw *)ctx)->delays++; }

static void test_imsi_controller_and_storm_guard(void) {
	struct mock_imsi_hw hw;
	memset(&hw, 0, sizeof(hw));
	hw.status0 = 0x00000005U; /* stale vectors before prepare */

	struct wuji_wifi_imsi_ops ops = {
		&hw, mock_rd32, mock_wr32, mock_attach, mock_mask, mock_wake, mock_delay
	};
	struct wuji_wifi_imsi m;
	memset(&m, 0, sizeof(m));

	/* Unaligned or >32-bit sink rejected */
	assert(wuji_wifi_imsi_prepare(&m, 0xB0000100ULL, &ops) == -22);
	assert(wuji_wifi_imsi_prepare(&m, 0x100000000ULL, &ops) == -22);

	/* Prepare programs 0xB0000000 sink, W1C stale status, attaches level-triggered INTID 173 masked */
	assert(wuji_wifi_imsi_prepare(&m, WUJI_WIFI_DMA_BASE_PA, &ops) == 0);
	assert(hw.addr_lo == 0xB0000000U && hw.addr_hi == 0U);
	assert(hw.status0 == 0U && hw.mask0 == 0xFFFFFFFFU && hw.enable0 == 0U);
	assert(hw.irq_attached && hw.irq_intid == 173U && hw.irq_edge == false && hw.irq_masked);

	/* Arm enables all 32 vectors and unmasks INTID 173 + mask0 */
	assert(wuji_wifi_imsi_arm(&m) == 0);
	assert(hw.enable0 == 0xFFFFFFFFU && hw.mask0 == 0U && !hw.irq_masked);

	/* Deliver vectors 0 and 3 -> W1C clears status0, pending accumulates, wake fires */
	hw.status0 = (1U << 0) | (1U << 3);
	hw.handler(hw.handler_arg);
	assert(hw.status0 == 0U && m.irq_count == 1U && m.empty_count == 0U && hw.wakes == 1U);
	hw.status0 = (1U << 7);
	hw.handler(hw.handler_arg);
	assert(wuji_wifi_imsi_take_pending(&m) == ((1U << 0) | (1U << 3) | (1U << 7)));
	assert(wuji_wifi_imsi_take_pending(&m) == 0U);

	/* Empty-IRQ storm guard: 127 empty IRQs do not trip; a real IRQ resets counter */
	for (unsigned i = 0; i < 127U; ++i) {
		hw.status0 = 0U;
		hw.handler(hw.handler_arg);
	}
	assert(m.empty_count == 127U && m.storm_tripped == 0U && !hw.irq_masked);
	hw.status0 = (1U << 1);
	hw.handler(hw.handler_arg);
	assert(m.empty_count == 0U && m.storm_tripped == 0U);
	assert(wuji_wifi_imsi_take_pending(&m) == (1U << 1));

	/* 128 consecutive empty IRQs trip storm guard -> masks INTID 173 + mask0 */
	for (unsigned i = 0; i < 128U; ++i) {
		hw.status0 = 0U;
		hw.handler(hw.handler_arg);
	}
	assert(m.storm_tripped == 1U && hw.irq_masked && hw.mask0 == 0xFFFFFFFFU);

	/* Stop quiesces cleanly */
	assert(wuji_wifi_imsi_stop(&m) == 0);
	assert(m.state == WUJI_IMSI_STOPPED && hw.enable0 == 0U && hw.mask0 == 0xFFFFFFFFU);

	/* Late ISR after stop is completely ignored (no MMIO reads!) */
	uint32_t count_before = m.irq_count;
	hw.status0 = 0x1U;
	hw.handler(hw.handler_arg);
	assert(m.irq_count == count_before && hw.status0 == 0x1U);

	printf("[PASS] test_imsi_controller_and_storm_guard\n");
}

static void test_bdf_selector_and_mac(void) {
	char bdf[24];
	assert(wuji_wifi_select_bdf_name(0x00U, bdf, sizeof(bdf)) && strcmp(bdf, "bdwlan.elf") == 0);
	assert(wuji_wifi_select_bdf_name(0x01U, bdf, sizeof(bdf)) && strcmp(bdf, "bdwlan.e01") == 0);
	assert(wuji_wifi_select_bdf_name(0x4FU, bdf, sizeof(bdf)) && strcmp(bdf, "bdwlan.e4f") == 0);
	assert(wuji_wifi_select_bdf_name(0xFFU, bdf, sizeof(bdf)) && strcmp(bdf, "bdwlan.elf") == 0);
	assert(wuji_wifi_select_bdf_name(0x1234U, bdf, sizeof(bdf)) && strcmp(bdf, "bdwlan12.e34") == 0);
	assert(!wuji_wifi_select_bdf_name(0x10000U, bdf, sizeof(bdf)));
	assert(!wuji_wifi_select_bdf_name(0x01U, bdf, 4U));

	const uint8_t seed_a[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
	const uint8_t seed_b[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x89 };
	uint8_t mac1[6], mac2[6], mac3[6];
	wuji_wifi_derive_mac(seed_a, sizeof(seed_a), mac1);
	wuji_wifi_derive_mac(seed_a, sizeof(seed_a), mac2);
	wuji_wifi_derive_mac(seed_b, sizeof(seed_b), mac3);
	assert(memcmp(mac1, mac2, 6U) == 0);
	assert(memcmp(mac1, mac3, 6U) != 0);
	assert((mac1[0] & 0x03U) == 0x02U); /* locally administered, unicast */
	assert((mac3[0] & 0x03U) == 0x02U);

	printf("[PASS] test_bdf_selector_and_mac\n");
}

static void test_scan_ring_and_net_helpers(void) {
	struct wuji_wifi_scan_ring ring;
	memset(&ring, 0, sizeof(ring));
	wuji_wifi_scan_ring_reset(&ring);

	/* RSN IE with WPA2-PSK (00-0f-ac:2) + WPA3-SAE (00-0f-ac:8) */
	const uint8_t rsn_wpa23[] = {
		48, 22,
		0x01, 0x00,             /* version 1 */
		0x00, 0x0F, 0xAC, 0x04, /* group CCMP */
		0x01, 0x00,             /* 1 pairwise */
		0x00, 0x0F, 0xAC, 0x04, /* pairwise CCMP */
		0x02, 0x00,             /* 2 AKMs */
		0x00, 0x0F, 0xAC, 0x02, /* WPA2-PSK */
		0x00, 0x0F, 0xAC, 0x08, /* WPA3-SAE */
	};
	const uint8_t b1[6] = { 0xAA, 0xBB, 0xCC, 0x00, 0x00, 0x01 };
	const uint8_t b2[6] = { 0xAA, 0xBB, 0xCC, 0x00, 0x00, 0x02 };

	wuji_wifi_scan_ring_upsert(&ring, b1, (const uint8_t *)"WujiLab5G", 9U, 5180U, -48, 0x0011U,
	                           rsn_wpa23, sizeof(rsn_wpa23));
	wuji_wifi_scan_ring_upsert(&ring, b2, (const uint8_t *)"GuestOpen", 9U, 2437U, -72, 0x0001U,
	                           NULL, 0U);
	/* Dedup update stronger signal on b1 */
	wuji_wifi_scan_ring_upsert(&ring, b1, (const uint8_t *)"WujiLab5G", 9U, 5180U, -42, 0x0011U,
	                           rsn_wpa23, sizeof(rsn_wpa23));
	assert(ring.count == 2U);
	assert(ring.entries[0].signal_dbm == -42);
	assert((ring.entries[0].sec_flags & (WUJI_WIFI_SEC_WPA2_PSK | WUJI_WIFI_SEC_WPA3_SAE)) ==
	       (WUJI_WIFI_SEC_WPA2_PSK | WUJI_WIFI_SEC_WPA3_SAE));
	assert(ring.entries[1].sec_flags == 0U);

	char txt[512];
	size_t n = wuji_wifi_scan_ring_format(&ring, txt, sizeof(txt), 8U);
	assert(n > 0U && strstr(txt, "WujiLab5G") != NULL && strstr(txt, "[WPA2/3]") != NULL);
	assert(strstr(txt, "GuestOpen") != NULL && strstr(txt, "[OPEN]") != NULL);

	/* Fill past capacity (64) and verify weakest RSSI eviction keeps strongest AP */
	for (uint32_t i = 0; i < 80U; ++i) {
		uint8_t bx[6] = { 0x02, 0x10, 0x20, 0x30, (uint8_t)(i >> 8), (uint8_t)i };
		int8_t rssi = (int8_t)(-90 + (int)(i % 40U));
		wuji_wifi_scan_ring_upsert(&ring, bx, (const uint8_t *)"AP", 2U, 2412U, rssi, 0x0001U, NULL, 0U);
	}
	assert(ring.count == WUJI_WIFI_SCAN_RING_CAP);

	/* Verify Apple80211 caps (bits 22 and 46) & scan policy */
	uint8_t caps[WUJI_WIFI_CAPS_BYTES];
	wuji_wifi_caps_fill(caps);
	assert((caps[22U / 8U] & (1U << (22U % 8U))) != 0U);
	assert((caps[46U / 8U] & (1U << (46U % 8U))) != 0U);

	struct wuji_wifi_air_state air;
	memset(&air, 0, sizeof(air));
	uint32_t f24[2] = { 2412U, 5180U };
	assert(wuji_wifi_scan_on_air(&air, WUJI_WIFI_LINK_NONE, 0ULL, true, f24, 2U, 10000ULL));
	assert(!wuji_wifi_scan_on_air(&air, WUJI_WIFI_LINK_JOINING, 0ULL, true, f24, 2U, 10000ULL));
	assert(!wuji_wifi_scan_on_air(&air, WUJI_WIFI_LINK_UP, 5000ULL, true, f24, 2U, 10000ULL));
	assert(wuji_wifi_scan_on_air(&air, WUJI_WIFI_LINK_UP, 25000ULL, true, f24, 2U, 30000ULL));
	wuji_wifi_air_mark(&air, f24, 2U, 30000ULL);
	assert(!wuji_wifi_scan_on_air(&air, WUJI_WIFI_LINK_UP, 26000ULL, true, f24, 2U, 35000ULL));
	assert(wuji_wifi_scan_on_air(&air, WUJI_WIFI_LINK_UP, 50000ULL, true, f24, 2U, 50000ULL));

	printf("[PASS] test_scan_ring_and_net_helpers\n");
}

static void test_lun4_wait_and_ctl_policy(void) {
	uint32_t sleep_ms = 999U;
	/* Ready immediately -> DONE */
	assert(wuji_wifi_lun4_wait_step(true, false, false, 0U,
	                                WUJI_WIFI_LUN4_WAIT_MAX_MS,
	                                WUJI_WIFI_LUN4_WAIT_STEP_MS, &sleep_ms) == WUJI_WAIT_DONE);
	assert(sleep_ms == 0U);

	/* Boot-time -ENXIO retries up to 120s in 1s increments, then times out */
	uint32_t waited = 0U;
	unsigned iters = 0U;
	for (;;) {
		enum wuji_wifi_wait_action act = wuji_wifi_lun4_wait_step(
		    false, true, false, waited,
		    WUJI_WIFI_LUN4_WAIT_MAX_MS, WUJI_WIFI_LUN4_WAIT_STEP_MS, &sleep_ms);
		if (act == WUJI_WAIT_TIMEOUT) break;
		assert(act == WUJI_WAIT_RETRY && sleep_ms == WUJI_WIFI_LUN4_WAIT_STEP_MS);
		waited += sleep_ms;
		iters++;
		assert(iters <= 120U);
	}
	assert(waited == WUJI_WIFI_LUN4_WAIT_MAX_MS && iters == 120U && sleep_ms == 0U);

	/* Partial tail clamp when remaining < step */
	assert(wuji_wifi_lun4_wait_step(false, true, false, 119600U,
	                                WUJI_WIFI_LUN4_WAIT_MAX_MS,
	                                WUJI_WIFI_LUN4_WAIT_STEP_MS, &sleep_ms) == WUJI_WAIT_RETRY);
	assert(sleep_ms == 400U);

	/* Stop request cancels immediately; non-retryable error fails immediately */
	assert(wuji_wifi_lun4_wait_step(false, true, true, 5000U,
	                                WUJI_WIFI_LUN4_WAIT_MAX_MS,
	                                WUJI_WIFI_LUN4_WAIT_STEP_MS, &sleep_ms) == WUJI_WAIT_STOPPED);
	assert(wuji_wifi_lun4_wait_step(false, false, false, 0U,
	                                WUJI_WIFI_LUN4_WAIT_MAX_MS,
	                                WUJI_WIFI_LUN4_WAIT_STEP_MS, &sleep_ms) == WUJI_WAIT_FAIL);

	/* Control socket readiness policy (prevents supplicant storm while nw_stage < 4) */
	assert(!wuji_wifi_ctl_ready(WUJI_WIFI_MODE_STAGE2, 4U, true));
	assert(!wuji_wifi_ctl_ready(WUJI_WIFI_MODE_STAGE3, 0U, false));
	assert(!wuji_wifi_ctl_ready(WUJI_WIFI_MODE_STAGE3, 2U, false));
	assert(!wuji_wifi_ctl_ready(WUJI_WIFI_MODE_STAGE3, 4U, false));
	assert(wuji_wifi_ctl_ready(WUJI_WIFI_MODE_STAGE3, 4U, true));

	printf("[PASS] test_lun4_wait_and_ctl_policy\n");
}

static void test_packet_classifier(void) {
	struct wuji_wifi_pkt_stats st;
	memset(&st, 0, sizeof(st));
	struct wuji_wifi_pkt_info info;

	/* Null / runt frames -> OTHER */
	assert(wuji_wifi_classify_eth(NULL, 0U, &info) == WUJI_PKT_OTHER);
	uint8_t runt[10] = { 0 };
	assert(wuji_wifi_classify_eth(runt, sizeof(runt), &info) == WUJI_PKT_OTHER);
	wuji_wifi_pkt_stats_add(&st, WUJI_PKT_OTHER);

	/* ARP request (42 B) */
	uint8_t arp[42];
	memset(arp, 0, sizeof(arp));
	arp[12] = 0x08U; arp[13] = 0x06U;
	arp[21] = 1U; /* ARP request */
	arp[28] = 192U; arp[29] = 168U; arp[30] = 1U; arp[31] = 10U;
	arp[38] = 192U; arp[39] = 168U; arp[40] = 1U; arp[41] = 1U;
	assert(wuji_wifi_classify_eth(arp, sizeof(arp), &info) == WUJI_PKT_ARP);
	assert(info.ethertype == 0x0806U && info.arp_op == 1U);
	assert(info.ip_src[0] == 192U && info.ip_src[3] == 10U);
	assert(info.ip_dst[0] == 192U && info.ip_dst[3] == 1U);
	wuji_wifi_pkt_stats_add(&st, info.kind);

	/* Truncated ARP (20 B) still classified as ARP without OOB read */
	assert(wuji_wifi_classify_eth(arp, 20U, &info) == WUJI_PKT_ARP);
	assert(info.arp_op == 0U);

	/* EAPOL (0x888E) */
	uint8_t eapol[20];
	memset(eapol, 0, sizeof(eapol));
	eapol[12] = 0x88U; eapol[13] = 0x8EU;
	assert(wuji_wifi_classify_eth(eapol, sizeof(eapol), &info) == WUJI_PKT_EAPOL);
	wuji_wifi_pkt_stats_add(&st, info.kind);

	/* IPv6 (0x86DD) */
	uint8_t ip6[54];
	memset(ip6, 0, sizeof(ip6));
	ip6[12] = 0x86U; ip6[13] = 0xDDU;
	assert(wuji_wifi_classify_eth(ip6, sizeof(ip6), &info) == WUJI_PKT_IP6);
	wuji_wifi_pkt_stats_add(&st, info.kind);

	/* IPv4 TCP (not DHCP) */
	uint8_t ip4_tcp[54];
	memset(ip4_tcp, 0, sizeof(ip4_tcp));
	ip4_tcp[12] = 0x08U; ip4_tcp[13] = 0x00U;
	ip4_tcp[14] = 0x45U; /* v4, ihl=20 */
	ip4_tcp[23] = 6U;    /* TCP */
	assert(wuji_wifi_classify_eth(ip4_tcp, sizeof(ip4_tcp), &info) == WUJI_PKT_IP4);
	wuji_wifi_pkt_stats_add(&st, info.kind);

	/* IPv4 UDP non-DHCP (DNS port 53) */
	uint8_t ip4_dns[46];
	memset(ip4_dns, 0, sizeof(ip4_dns));
	ip4_dns[12] = 0x08U; ip4_dns[13] = 0x00U;
	ip4_dns[14] = 0x45U;
	ip4_dns[23] = 17U; /* UDP */
	ip4_dns[34] = 0xD0U; ip4_dns[35] = 0x01U;
	ip4_dns[36] = 0x00U; ip4_dns[37] = 53U;
	assert(wuji_wifi_classify_eth(ip4_dns, sizeof(ip4_dns), &info) == WUJI_PKT_IP4);
	wuji_wifi_pkt_stats_add(&st, info.kind);

	/* DHCP Offer with IPv4 options (ihl=24), pad option 0, subnet opt 1, msg type 53=2 (OFFER) */
	uint8_t dhcp[14 + 24 + 8 + 256];
	memset(dhcp, 0, sizeof(dhcp));
	dhcp[12] = 0x08U; dhcp[13] = 0x00U;
	dhcp[14] = 0x46U; /* v4, ihl=24 */
	dhcp[23] = 17U;   /* UDP */
	uint8_t *udp = dhcp + 14 + 24;
	udp[0] = 0U; udp[1] = 67U; /* sport 67 */
	udp[2] = 0U; udp[3] = 68U; /* dport 68 */
	uint8_t *bootp = udp + 8;
	bootp[4] = 0xDEU; bootp[5] = 0xADU; bootp[6] = 0xBEU; bootp[7] = 0xEFU;
	bootp[10] = 0x80U; bootp[11] = 0x00U;
	bootp[16] = 10U; bootp[17] = 0U; bootp[18] = 0U; bootp[19] = 42U; /* yiaddr */
	bootp[236] = 99U; bootp[237] = 130U; bootp[238] = 83U; bootp[239] = 99U; /* magic */
	bootp[240] = 0U; /* pad */
	bootp[241] = 1U; bootp[242] = 4U; /* subnet mask */
	bootp[243] = 255U; bootp[244] = 255U; bootp[245] = 255U; bootp[246] = 0U;
	bootp[247] = 53U; bootp[248] = 1U; bootp[249] = 2U; /* DHCP Offer */
	bootp[250] = 255U; /* end */
	assert(wuji_wifi_classify_eth(dhcp, sizeof(dhcp), &info) == WUJI_PKT_DHCP);
	assert(info.dhcp_msg_type == 2U);
	assert(info.dhcp_xid[0] == 0xDEU && info.dhcp_xid[3] == 0xEFU);
	assert(info.dhcp_flags[0] == 0x80U && info.dhcp_flags[1] == 0x00U);
	assert(info.ip_src[0] == 10U && info.ip_src[3] == 42U);
	wuji_wifi_pkt_stats_add(&st, info.kind);

	/* Malformed DHCP option length exceeding buffer -> safe (ASan/UBSan), msg_type=0 */
	bootp[241] = 50U; bootp[242] = 200U;
	assert(wuji_wifi_classify_eth(dhcp, sizeof(dhcp), &info) == WUJI_PKT_DHCP);
	assert(info.dhcp_msg_type == 0U);

	/* Bad IPv4 IHL (< 20) -> classified as IP4 without OOB read */
	uint8_t bad_ihl[42];
	memset(bad_ihl, 0, sizeof(bad_ihl));
	bad_ihl[12] = 0x08U; bad_ihl[13] = 0x00U;
	bad_ihl[14] = 0x42U; /* v4, ihl=8 (invalid) */
	bad_ihl[23] = 17U;
	assert(wuji_wifi_classify_eth(bad_ihl, sizeof(bad_ihl), &info) == WUJI_PKT_IP4);

	/* Verify stats: DHCP incremented both dhcp and ip4 */
	assert(st.other == 1U && st.arp == 1U && st.eapol == 1U &&
	       st.ip6 == 1U && st.dhcp == 1U && st.ip4 == 3U);

	printf("[PASS] test_packet_classifier\n");
}

static void test_rssi_bounds_event27_and_scan_watchdog(void) {
	/* 24A446 APPLE80211_IOC_RSSI_BOUNDS (ioctl 106, 16 B) */
	assert(WUJI_WIFI_IOC_RSSI_BOUNDS == 106);
	assert(sizeof(struct wuji_wifi_rssi_bounds) == 16U);
	assert(offsetof(struct wuji_wifi_rssi_bounds, version) == 0U);
	assert(offsetof(struct wuji_wifi_rssi_bounds, rssi_min) == 4U);
	assert(offsetof(struct wuji_wifi_rssi_bounds, rssi_max) == 8U);
	assert(offsetof(struct wuji_wifi_rssi_bounds, rssi_threshold) == 12U);
	wuji_wifi_fill_rssi_bounds(NULL); /* NULL-safe */
	struct wuji_wifi_rssi_bounds rb;
	memset(&rb, 0xAA, sizeof(rb));
	wuji_wifi_fill_rssi_bounds(&rb);
	assert(rb.version == 1U);
	assert(rb.rssi_min == -100);
	assert(rb.rssi_max == -20);
	assert(rb.rssi_threshold == -80);

	/* 24A446 APPLE80211_M_RSSI_CHANGED (event 39, >= 592 B) */
	assert(sizeof(struct wuji_wifi_rssi_event27) == 592U);
	assert(sizeof(struct wuji_wifi_rssi_event27) == WUJI_WIFI_RSSI_EVENT27_BYTES);
	assert(offsetof(struct wuji_wifi_rssi_event27, rssi_valid) == 0U);
	assert(offsetof(struct wuji_wifi_rssi_event27, rssi) == 4U);
	wuji_wifi_fill_rssi_event27(NULL, -55); /* NULL-safe */
	struct wuji_wifi_rssi_event27 ev;
	memset(&ev, 0xCC, sizeof(ev));
	wuji_wifi_fill_rssi_event27(&ev, -54);
	assert(ev.rssi_valid == 1U && ev.rssi == -54);
	assert(ev.reserved[0] == 0U && ev.reserved[1] == 0U && ev.reserved[2] == 0U);
	for (size_t i = 0U; i < sizeof(ev.optional_measurements); ++i) {
		assert(ev.optional_measurements[i] == 0U);
	}

	/* Scan planner: cached scan (type 3) must schedule fast SCAN_DONE when fresh BSSs exist,
	 * and fall through to on-air scan when cache is empty/stale. */
	struct wuji_wifi_air_state air;
	memset(&air, 0, sizeof(air));
	uint32_t freqs[2] = { 2412U, 5180U };
	uint32_t delay_ms = 999U;

	assert(wuji_wifi_scan_plan(WUJI_WIFI_SCAN_TYPE_CACHED, &air, WUJI_WIFI_LINK_NONE, 0ULL,
	                           true, freqs, 2U, 10000ULL, &delay_ms) == WUJI_SCAN_MODE_CACHED_FAST);
	assert(delay_ms == WUJI_WIFI_CACHED_SCAN_FAST_MS && delay_ms == 50U);

	assert(wuji_wifi_scan_plan(WUJI_WIFI_SCAN_TYPE_CACHED, &air, WUJI_WIFI_LINK_NONE, 0ULL,
	                           false, freqs, 2U, 10000ULL, &delay_ms) == WUJI_SCAN_MODE_ON_AIR);
	assert(delay_ms == 0U);

	assert(wuji_wifi_scan_plan(1U, &air, WUJI_WIFI_LINK_NONE, 0ULL,
	                           true, freqs, 2U, 10000ULL, &delay_ms) == WUJI_SCAN_MODE_ON_AIR);
	assert(delay_ms == 0U);

	assert(wuji_wifi_scan_plan(1U, &air, WUJI_WIFI_LINK_JOINING, 0ULL,
	                           true, freqs, 2U, 10000ULL, &delay_ms) == WUJI_SCAN_MODE_CACHED_COOLDOWN);
	assert(delay_ms == WUJI_WIFI_CACHED_SCAN_COOLDOWN_MS && delay_ms == 1500U);

	assert(wuji_wifi_scan_plan(1U, &air, WUJI_WIFI_LINK_UP, 5000ULL,
	                           true, freqs, 2U, 10000ULL, &delay_ms) == WUJI_SCAN_MODE_CACHED_COOLDOWN);
	assert(delay_ms == WUJI_WIFI_CACHED_SCAN_COOLDOWN_MS);

	assert(wuji_wifi_scan_plan(1U, &air, WUJI_WIFI_LINK_UP, 25000ULL,
	                           true, freqs, 2U, 30000ULL, &delay_ms) == WUJI_SCAN_MODE_ON_AIR);
	assert(delay_ms == 0U);

	/* Stuck-scan watchdog (> 15s without onScanDone) */
	assert(!wuji_wifi_scan_watchdog_expired(false, 1000ULL, 50000ULL, WUJI_WIFI_SCAN_WATCHDOG_MS));
	assert(!wuji_wifi_scan_watchdog_expired(true, 0ULL, 50000ULL, WUJI_WIFI_SCAN_WATCHDOG_MS));
	assert(!wuji_wifi_scan_watchdog_expired(true, 20000ULL, 19999ULL, WUJI_WIFI_SCAN_WATCHDOG_MS));
	assert(!wuji_wifi_scan_watchdog_expired(true, 10000ULL, 24999ULL, WUJI_WIFI_SCAN_WATCHDOG_MS));
	assert(wuji_wifi_scan_watchdog_expired(true, 10000ULL, 25000ULL, WUJI_WIFI_SCAN_WATCHDOG_MS));
	assert(wuji_wifi_scan_watchdog_expired(true, 10000ULL, 100000ULL, WUJI_WIFI_SCAN_WATCHDOG_MS));

	printf("[PASS] test_rssi_bounds_event27_and_scan_watchdog\n");
}

static void test_phy_mode_channels_and_caps(void) {
	/* Supported PHY mode bitmask */
	assert(WUJI_APPLE80211_SUPPORTED_MODES ==
	       (WUJI_APPLE80211_MODE_AUTO | WUJI_APPLE80211_MODE_11A | WUJI_APPLE80211_MODE_11B |
	        WUJI_APPLE80211_MODE_11G | WUJI_APPLE80211_MODE_11N | WUJI_APPLE80211_MODE_11AC |
	        WUJI_APPLE80211_MODE_11AX | WUJI_APPLE80211_MODE_11BE));
	assert(WUJI_APPLE80211_SUPPORTED_MODES == 0x039FU);

	/* Direct phy_mode mapping */
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11A, 5180U)  == WUJI_APPLE80211_MODE_11A);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11B, 2412U)  == WUJI_APPLE80211_MODE_11B);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11G, 2437U)  == WUJI_APPLE80211_MODE_11G);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11N, 2462U)  == WUJI_APPLE80211_MODE_11N);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11AC, 5220U) == WUJI_APPLE80211_MODE_11AC);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11AX, 5745U) == WUJI_APPLE80211_MODE_11AX);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_11BE, 6115U) == WUJI_APPLE80211_MODE_11BE);

	/* Fallback when phy_mode is NW_PHY_NONE or out-of-range */
	assert(wuji_wifi_apple_phy_mode(NW_PHY_NONE, 2412U) == WUJI_APPLE80211_MODE_11G);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_NONE, 5180U) == WUJI_APPLE80211_MODE_11A);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_NONE, 5935U) == WUJI_APPLE80211_MODE_11AX);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_NONE, 6115U) == WUJI_APPLE80211_MODE_11AX);
	assert(wuji_wifi_apple_phy_mode(NW_PHY_NONE, 0U)    == 0U);
	assert(wuji_wifi_apple_phy_mode(99U, 5500U)         == WUJI_APPLE80211_MODE_11A);

	/* Channel number conversion (2.4 GHz, 5 GHz, 6 GHz) */
	assert(wuji_wifi_channel_number(2412U) == 1U);
	assert(wuji_wifi_channel_number(2437U) == 6U);
	assert(wuji_wifi_channel_number(2472U) == 13U);
	assert(wuji_wifi_channel_number(2484U) == 14U);
	assert(wuji_wifi_channel_number(5180U) == 36U);
	assert(wuji_wifi_channel_number(5260U) == 52U);
	assert(wuji_wifi_channel_number(5500U) == 100U);
	assert(wuji_wifi_channel_number(5720U) == 144U);
	assert(wuji_wifi_channel_number(5745U) == 149U);
	assert(wuji_wifi_channel_number(5825U) == 165U);
	assert(wuji_wifi_channel_number(5935U) == 2U);
	assert(wuji_wifi_channel_number(5955U) == 1U);
	assert(wuji_wifi_channel_number(6115U) == 33U);
	assert(wuji_wifi_channel_number(7115U) == 233U);
	assert(wuji_wifi_channel_number(0U)    == 0U);
	assert(wuji_wifi_channel_number(7120U) == 0U);

	/* 6 GHz channel -> MHz inverse */
	assert(wuji_wifi_channel_to_mhz(2U, WUJI_APPLE80211_C_FLAG_6GHZ) == 5935U);
	assert(wuji_wifi_channel_to_mhz(1U, WUJI_APPLE80211_C_FLAG_6GHZ) == 5955U);
	assert(wuji_wifi_channel_to_mhz(233U, WUJI_APPLE80211_C_FLAG_6GHZ) == 7115U);

	/* Channel flags (band | bandwidth) */
	assert(wuji_wifi_channel_flags(2437U, NW_BW_UNKNOWN) == (WUJI_APPLE80211_C_FLAG_2GHZ | WUJI_APPLE80211_C_FLAG_20MHZ));
	assert(wuji_wifi_channel_flags(2437U, NW_BW_20)      == (WUJI_APPLE80211_C_FLAG_2GHZ | WUJI_APPLE80211_C_FLAG_20MHZ));
	assert(wuji_wifi_channel_flags(2437U, NW_BW_40)      == (WUJI_APPLE80211_C_FLAG_2GHZ | WUJI_APPLE80211_C_FLAG_40MHZ));
	assert(wuji_wifi_channel_flags(5180U, NW_BW_80)      == (WUJI_APPLE80211_C_FLAG_5GHZ | WUJI_APPLE80211_C_FLAG_80MHZ));
	assert(wuji_wifi_channel_flags(5260U, NW_BW_160)     == (WUJI_APPLE80211_C_FLAG_5GHZ | WUJI_APPLE80211_C_FLAG_160MHZ));
	assert(wuji_wifi_channel_flags(6115U, NW_BW_160)     == (WUJI_APPLE80211_C_FLAG_6GHZ | WUJI_APPLE80211_C_FLAG_160MHZ));
	assert(wuji_wifi_channel_flags(6115U, NW_BW_320)     == (WUJI_APPLE80211_C_FLAG_6GHZ | WUJI_APPLE80211_C_FLAG_160MHZ));
	assert(wuji_wifi_channel_flags(0U, NW_BW_80)         == 0U);

	/* Expanded card capabilities bitmask */
	uint8_t caps[WUJI_WIFI_CAPS_BYTES];
	wuji_wifi_caps_fill(caps);
	static const uint8_t expected_bits[] = {
		1, 2, 3, 6, 9, 10, 13, 14, 17, 18, 19, 22, 46, 48, 49, 75, 76
	};
	for (size_t i = 0U; i < sizeof(expected_bits); ++i) {
		uint8_t b = expected_bits[i];
		assert((caps[b / 8U] & (1U << (b % 8U))) != 0U);
	}
	/* Verify exact popcount matches expected_bits count */
	unsigned pop = 0U;
	for (size_t i = 0U; i < sizeof(caps); ++i) {
		pop += (unsigned)__builtin_popcount(caps[i]);
	}
	assert(pop == sizeof(expected_bits));

	printf("[PASS] test_phy_mode_channels_and_caps\n");
}

int main(void) {
	test_dma_arena();
	test_imsi_controller_and_storm_guard();
	test_bdf_selector_and_mac();
	test_scan_ring_and_net_helpers();
	test_lun4_wait_and_ctl_policy();
	test_packet_classifier();
	test_rssi_bounds_event27_and_scan_watchdog();
	test_phy_mode_channels_and_caps();
	printf("ALL wuji_wifi_stage2 TESTS PASSED!\n");
	return 0;
}
