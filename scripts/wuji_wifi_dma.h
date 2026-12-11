/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) WCN7860 (Peach, 17cb:110e)
 * Stage 2 pure-C DMA arena allocator (0xB0000000 Normal-NC 128 MiB),
 * DesignWare PCIe0 iMSI group 0 state machine (SPI 141 / INTID 173),
 * OTP board_id BDF selector, stable MAC derivation, and direct AP scan ring.
 *
 * Pure freestanding C11, zero heap allocations, 100% host-testable under ASan+UBSan.
 */
#ifndef WUJI_WIFI_DMA_H
#define WUJI_WIFI_DMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SM8850 Low-4GB Normal-NC Wi-Fi DMA Arena Constants ---- */
#define WUJI_WIFI_DMA_BASE_PA         0xB0000000ULL
#define WUJI_WIFI_DMA_ARENA_BYTES     (128U * 1024U * 1024U)
#define WUJI_WIFI_DMA_MSI_SINK_BYTES  4096U       /* Page 0 reserved permanently for iMSI sink */
#define WUJI_WIFI_DMA_MIN_ALIGN       4096U       /* 4 KiB minimum allocation granularity */
#define WUJI_WIFI_DMA_MAX_ALIGN       (16U << 20) /* 16 MiB cap for power-of-two alignment */
#define WUJI_WIFI_DMA_MAX_BLOCKS      16384U

/* Linux DMA directions matching Ath12kWifi lx_platform.dma_map/dma_sync */
enum wuji_dma_dir {
	WUJI_DMA_BIDIRECTIONAL = 0,
	WUJI_DMA_TO_DEVICE     = 1,
	WUJI_DMA_FROM_DEVICE   = 2,
};

enum wuji_dma_state {
	WUJI_DMA_STATE_EMPTY    = 0,
	WUJI_DMA_STATE_RUNNING  = 1,
	WUJI_DMA_STATE_STOPPING = 2,
};

struct wuji_wifi_dma_block {
	uint32_t offset;
	uint32_t bytes;
	uint32_t requested;
	uint32_t used;
};

struct wuji_wifi_dma_arena {
	uint8_t                    *cpu_base;
	uint64_t                    iova_base;
	struct wuji_wifi_dma_block *blocks;
	uint32_t                    state;
	uint32_t                    arena_bytes;
	uint32_t                    capacity;
	uint32_t                    block_count;
	uint32_t                    live_allocs;
	uint32_t                    used_bytes;
	uint32_t                    peak_bytes;
	uint64_t                    alloc_failures;
};

/*
 * Initialize the DMA arena over an already-mapped Normal-NC CPU window.
 * Permanently reserves [0..4095] as the DesignWare iMSI target sink page.
 * Returns 0 on success, negative errno (-22 EINVAL, -16 EBUSY) on failure.
 */
int wuji_wifi_dma_init(struct wuji_wifi_dma_arena *a,
                       void *cpu_va, uint64_t iova_base, uint32_t arena_bytes,
                       struct wuji_wifi_dma_block *blocks, uint32_t capacity);

/*
 * Allocate `req_bytes` (rounded up to >= 4 KiB, aligned to power-of-two
 * up to 16 MiB). Zeroes the allocation and returns CPU VA + 32-bit bus IOVA.
 * Returns 0 on success, -12 (ENOMEM) if exhausted, negative errno on bad args.
 */
int wuji_wifi_dma_alloc(struct wuji_wifi_dma_arena *a, size_t req_bytes,
                        void **cpu_out, uint64_t *bus_out);

/*
 * Free a previously allocated block and coalesce adjacent free regions.
 * `req_bytes` and `bus_addr` may be 0 when caller only passes `cpu_ptr`;
 * nonzero values must match the live allocation exactly.
 */
int wuji_wifi_dma_free(struct wuji_wifi_dma_arena *a, size_t req_bytes,
                       void *cpu_ptr, uint64_t bus_addr);

/*
 * Translate a live CPU pointer inside an allocated DMA block (including
 * valid sub-slices) to its bus IOVA. Sets *bus_out = 0 and returns negative
 * errno for page-0, freed, out-of-bounds, or non-arena pointers.
 */
int wuji_wifi_dma_map(const struct wuji_wifi_dma_arena *a,
                      const void *cpu_ptr, size_t bytes, int dir,
                      uint64_t *bus_out);

/* Validate that [bus_addr, bus_addr + bytes) lies inside a live allocation. */
int wuji_wifi_dma_bus_valid(const struct wuji_wifi_dma_arena *a,
                            uint64_t bus_addr, size_t bytes, int dir);

/* Stop new allocations/maps while permitting frees & sync validation during drain. */
int wuji_wifi_dma_stop(struct wuji_wifi_dma_arena *a);

/* ---- DesignWare PCIe0 Group-0 iMSI Controller (SPI 141 / INTID 173) ---- */
#define WUJI_DW_MSI_ADDR_LO          0x0820U
#define WUJI_DW_MSI_ADDR_HI          0x0824U
#define WUJI_DW_MSI_ENABLE0          0x0828U
#define WUJI_DW_MSI_MASK0            0x082CU
#define WUJI_DW_MSI_STATUS0          0x0830U

#define WUJI_PCIE0_MSI_SPI           141U
#define WUJI_PCIE0_MSI_INTID         (32U + WUJI_PCIE0_MSI_SPI) /* GICv3 INTID 173 */
#define WUJI_IMSI_EMPTY_STORM_LIMIT  128U

enum wuji_imsi_state {
	WUJI_IMSI_IDLE     = 0,
	WUJI_IMSI_PREPARED = 1,
	WUJI_IMSI_ARMED    = 2,
	WUJI_IMSI_STOPPED  = 3,
	WUJI_IMSI_FAULTED  = 4,
};

struct wuji_wifi_imsi_ops {
	void *ctx;
	uint32_t (*read32)(void *ctx, uint32_t reg_off);
	void     (*write32)(void *ctx, uint32_t reg_off, uint32_t val);
	int      (*attach_irq)(void *ctx, uint32_t intid, bool edge,
	                       void (*handler)(void *), void *arg);
	int      (*mask_irq)(void *ctx, uint32_t intid, bool masked);
	void     (*wake)(void *ctx);
	void     (*delay_us)(void *ctx, uint32_t us);
};

struct wuji_wifi_imsi {
	struct wuji_wifi_imsi_ops ops;
	uint64_t                  sink_pa;
	uint32_t                  state;
	bool                      attached;
	bool                      controls_started;
	volatile uint32_t         irq_access;
	volatile uint32_t         irq_calls;
	volatile uint32_t         pending_bits;
	volatile uint32_t         seen_bits;
	volatile uint32_t         irq_count;
	volatile uint32_t         empty_count;
	volatile uint32_t         storm_tripped;
	int                       last_error;
};

int      wuji_wifi_imsi_prepare(struct wuji_wifi_imsi *m, uint64_t sink_pa,
                                const struct wuji_wifi_imsi_ops *ops);
int      wuji_wifi_imsi_arm(struct wuji_wifi_imsi *m);
void     wuji_wifi_imsi_isr(void *cookie);
uint32_t wuji_wifi_imsi_take_pending(struct wuji_wifi_imsi *m);
int      wuji_wifi_imsi_stop(struct wuji_wifi_imsi *m);

/* ---- Peach OTP board_id BDF Selector, Stable MAC & Direct Scan Ring ---- */

/* Format BDF filename for OTP board_id (0 / 0xff -> "bdwlan.elf", 1..0xfe -> "bdwlan.e%02x"). */
bool wuji_wifi_select_bdf_name(uint32_t board_id, char *out, size_t cap);

/* Derive a deterministic locally-administered unicast MAC from seed bytes. */
void wuji_wifi_derive_mac(const uint8_t *seed, size_t seed_len, uint8_t mac_out[6]);

#define WUJI_WIFI_SCAN_RING_CAP 64U

enum wuji_wifi_sec_bits {
	WUJI_WIFI_SEC_PRIVACY  = (1U << 0),
	WUJI_WIFI_SEC_WPA2_PSK = (1U << 1),
	WUJI_WIFI_SEC_WPA3_SAE = (1U << 2),
	WUJI_WIFI_SEC_8021X    = (1U << 3),
};

struct wuji_wifi_scan_entry {
	uint8_t  bssid[6];
	uint8_t  ssid_len;
	uint8_t  sec_flags;
	char     ssid[33];
	uint32_t freq_mhz;
	int8_t   signal_dbm;
	uint16_t caps;
	uint32_t seen_seq;
};

struct wuji_wifi_scan_ring {
	struct wuji_wifi_scan_entry entries[WUJI_WIFI_SCAN_RING_CAP];
	uint32_t                    count;
	uint32_t                    total_inserts;
	uint32_t                    scan_gen;
};

void     wuji_wifi_scan_ring_reset(struct wuji_wifi_scan_ring *ring);
uint8_t  wuji_wifi_parse_ie_security(uint16_t caps, const uint8_t *ie, size_t ie_len);
void     wuji_wifi_scan_ring_upsert(struct wuji_wifi_scan_ring *ring,
                                    const uint8_t bssid[6],
                                    const uint8_t *ssid, uint8_t ssid_len,
                                    uint32_t freq_mhz, int8_t signal_dbm,
                                    uint16_t caps, const uint8_t *ie, size_t ie_len);
size_t   wuji_wifi_scan_ring_format(const struct wuji_wifi_scan_ring *ring,
                                    char *buf, size_t buf_cap, uint32_t max_rows);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_WIFI_DMA_H */
