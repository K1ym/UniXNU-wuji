/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) WCN7860 (Peach, 17cb:110e)
 * Stage 2 DMA Arena Allocator, DesignWare iMSI Controller, BDF Selector,
 * Deterministic MAC Derivation, and Direct AP Scan Ring.
 */
#include "wuji_wifi_dma.h"
#include <string.h>

/* ---- Internal Helpers ---- */

static bool
ranges_overlap(uintptr_t a, size_t an, uintptr_t b, size_t bn)
{
	return a < b + bn && b < a + an;
}

static bool
is_pow2_u32(uint32_t v)
{
	return v != 0U && (v & (v - 1U)) == 0U;
}

/* ---- 0xB0000000 Normal-NC DMA Arena Allocator ---- */

int
wuji_wifi_dma_init(struct wuji_wifi_dma_arena *a,
                   void *cpu_va, uint64_t iova_base, uint32_t arena_bytes,
                   struct wuji_wifi_dma_block *blocks, uint32_t capacity)
{
	if (!a || !cpu_va || !blocks || capacity == 0U || capacity > WUJI_WIFI_DMA_MAX_BLOCKS) {
		return -22;
	}
	if (arena_bytes < 8192U || arena_bytes > WUJI_WIFI_DMA_ARENA_BYTES || !is_pow2_u32(arena_bytes)) {
		return -22;
	}
	if (iova_base == 0ULL || (iova_base & (uint64_t)(arena_bytes - 1U)) != 0ULL ||
	    iova_base > (uint64_t)UINT32_MAX - (uint64_t)arena_bytes + 1ULL) {
		return -22;
	}
	if (((uintptr_t)cpu_va & 4095U) != 0U) {
		return -22;
	}
	if (a->state != WUJI_DMA_STATE_EMPTY) {
		return -16;
	}
	size_t tbl_bytes = (size_t)capacity * sizeof(*blocks);
	if ((uintptr_t)cpu_va > UINTPTR_MAX - arena_bytes ||
	    (uintptr_t)blocks > UINTPTR_MAX - tbl_bytes ||
	    (uintptr_t)a > UINTPTR_MAX - sizeof(*a)) {
		return -22;
	}
	if (ranges_overlap((uintptr_t)cpu_va, arena_bytes, (uintptr_t)blocks, tbl_bytes) ||
	    ranges_overlap((uintptr_t)a, sizeof(*a), (uintptr_t)cpu_va, arena_bytes) ||
	    ranges_overlap((uintptr_t)a, sizeof(*a), (uintptr_t)blocks, tbl_bytes)) {
		return -22;
	}

	memset(cpu_va, 0, arena_bytes);
	memset(blocks, 0, tbl_bytes);
	/* Page 0 [0..4095] is permanently reserved as the DesignWare iMSI target sink. */
	blocks[0].offset    = WUJI_WIFI_DMA_MSI_SINK_BYTES;
	blocks[0].bytes     = arena_bytes - WUJI_WIFI_DMA_MSI_SINK_BYTES;
	blocks[0].requested = 0U;
	blocks[0].used      = 0U;

	memset(a, 0, sizeof(*a));
	a->cpu_base    = (uint8_t *)cpu_va;
	a->iova_base   = iova_base;
	a->blocks      = blocks;
	a->state       = WUJI_DMA_STATE_RUNNING;
	a->arena_bytes = arena_bytes;
	a->capacity    = capacity;
	a->block_count = 1U;
	a->live_allocs = 0U;
	a->used_bytes  = WUJI_WIFI_DMA_MSI_SINK_BYTES;
	a->peak_bytes  = WUJI_WIFI_DMA_MSI_SINK_BYTES;
	return 0;
}

int
wuji_wifi_dma_alloc(struct wuji_wifi_dma_arena *a, size_t req_bytes,
                    void **cpu_out, uint64_t *bus_out)
{
	if (cpu_out) *cpu_out = NULL;
	if (bus_out) *bus_out = 0ULL;
	if (!a || !cpu_out || !bus_out) {
		return -22;
	}
	if (a->state != WUJI_DMA_STATE_RUNNING) {
		return -108;
	}
	if (req_bytes == 0U || req_bytes > (size_t)(a->arena_bytes - WUJI_WIFI_DMA_MSI_SINK_BYTES)) {
		return -22;
	}

	/* Enforce strict 4 KiB minimum allocation granularity and power-of-two alignment */
	uint32_t n = ((uint32_t)req_bytes + (WUJI_WIFI_DMA_MIN_ALIGN - 1U)) &
	             ~(WUJI_WIFI_DMA_MIN_ALIGN - 1U);
	uint32_t align = WUJI_WIFI_DMA_MIN_ALIGN;
	while (align < n && align < WUJI_WIFI_DMA_MAX_ALIGN) {
		align <<= 1;
	}

	for (uint32_t i = 0U; i < a->block_count; ++i) {
		struct wuji_wifi_dma_block b = a->blocks[i];
		if (b.used) {
			continue;
		}
		uint32_t start = (b.offset + align - 1U) & ~(align - 1U);
		if (start < b.offset) {
			continue; /* overflow guard */
		}
		uint32_t pad = start - b.offset;
		if (pad > b.bytes || n > b.bytes - pad) {
			continue;
		}
		uint32_t tail  = b.bytes - pad - n;
		uint32_t extra = (pad ? 1U : 0U) + (tail ? 1U : 0U);
		if (extra > a->capacity - a->block_count) {
			continue;
		}
		if (extra > 0U) {
			memmove(&a->blocks[i + extra], &a->blocks[i],
			        (size_t)(a->block_count - i) * sizeof(*a->blocks));
			a->block_count += extra;
		}
		uint32_t at = i;
		if (pad > 0U) {
			a->blocks[at].offset    = b.offset;
			a->blocks[at].bytes     = pad;
			a->blocks[at].requested = 0U;
			a->blocks[at].used      = 0U;
			++at;
		}
		a->blocks[at].offset    = start;
		a->blocks[at].bytes     = n;
		a->blocks[at].requested = (uint32_t)req_bytes;
		a->blocks[at].used      = 1U;
		if (tail > 0U) {
			a->blocks[at + 1U].offset    = start + n;
			a->blocks[at + 1U].bytes     = tail;
			a->blocks[at + 1U].requested = 0U;
			a->blocks[at + 1U].used      = 0U;
		}
		a->used_bytes += n;
		if (a->used_bytes > a->peak_bytes) {
			a->peak_bytes = a->used_bytes;
		}
		a->live_allocs++;
		memset(a->cpu_base + start, 0, n);
		*cpu_out = a->cpu_base + start;
		*bus_out = a->iova_base + (uint64_t)start;
		return 0;
	}
	a->alloc_failures++;
	return -12;
}

static const struct wuji_wifi_dma_block *
find_live_range(const struct wuji_wifi_dma_arena *a, uint64_t offset, size_t bytes)
{
	if (offset < WUJI_WIFI_DMA_MSI_SINK_BYTES || offset >= a->arena_bytes ||
	    bytes == 0U || bytes > (size_t)(a->arena_bytes - offset)) {
		return NULL;
	}
	uint32_t lo = 0U;
	uint32_t hi = a->block_count;
	while (lo < hi) {
		uint32_t mid = lo + ((hi - lo) >> 1);
		const struct wuji_wifi_dma_block *b = &a->blocks[mid];
		if (offset < b->offset) {
			hi = mid;
		} else if (offset >= (uint64_t)b->offset + (uint64_t)b->bytes) {
			lo = mid + 1U;
		} else {
			if (!b->used) {
				return NULL;
			}
			uint64_t rel = offset - b->offset;
			/* Allow mapping within the full page-rounded allocation block (SKB headroom/tailroom) */
			if (rel < b->bytes && bytes <= (size_t)(b->bytes - rel)) {
				return b;
			}
			return NULL;
		}
	}
	return NULL;
}

int
wuji_wifi_dma_free(struct wuji_wifi_dma_arena *a, size_t req_bytes,
                   void *cpu_ptr, uint64_t bus_addr)
{
	if (!a || a->state == WUJI_DMA_STATE_EMPTY || !cpu_ptr) {
		return -22;
	}
	uintptr_t p    = (uintptr_t)cpu_ptr;
	uintptr_t base = (uintptr_t)a->cpu_base;
	if (p < base || p - base >= a->arena_bytes) {
		return -22;
	}
	uint32_t offset = (uint32_t)(p - base);
	if (offset < WUJI_WIFI_DMA_MSI_SINK_BYTES) {
		return -22; /* Page 0 MSI sink cannot be freed */
	}

	uint32_t lo = 0U;
	uint32_t hi = a->block_count;
	while (lo < hi) {
		uint32_t mid = lo + ((hi - lo) >> 1);
		struct wuji_wifi_dma_block *b = &a->blocks[mid];
		if (offset < b->offset) {
			hi = mid;
		} else if (offset > b->offset) {
			lo = mid + 1U;
		} else {
			if (!b->used) {
				return -22; /* double free */
			}
			if ((req_bytes != 0U && req_bytes != b->requested) ||
			    (bus_addr != 0ULL && bus_addr != a->iova_base + (uint64_t)offset)) {
				return -22;
			}
			a->used_bytes -= b->bytes;
			a->live_allocs--;
			b->used      = 0U;
			b->requested = 0U;
			/* Coalesce right neighbor */
			if (mid + 1U < a->block_count && !a->blocks[mid + 1U].used) {
				b->bytes += a->blocks[mid + 1U].bytes;
				memmove(&a->blocks[mid + 1U], &a->blocks[mid + 2U],
				        (size_t)(a->block_count - mid - 2U) * sizeof(*b));
				a->block_count--;
			}
			/* Coalesce left neighbor */
			if (mid > 0U && !a->blocks[mid - 1U].used) {
				a->blocks[mid - 1U].bytes += b->bytes;
				memmove(&a->blocks[mid], &a->blocks[mid + 1U],
				        (size_t)(a->block_count - mid - 1U) * sizeof(*b));
				a->block_count--;
			}
			return 0;
		}
	}
	return -22;
}

int
wuji_wifi_dma_map(const struct wuji_wifi_dma_arena *a,
                  const void *cpu_ptr, size_t bytes, int dir,
                  uint64_t *bus_out)
{
	if (!bus_out) {
		return -22;
	}
	*bus_out = 0ULL;
	if (!a || a->state != WUJI_DMA_STATE_RUNNING || !cpu_ptr) {
		return -22;
	}
	if (dir < WUJI_DMA_BIDIRECTIONAL || dir > WUJI_DMA_FROM_DEVICE) {
		return -22;
	}
	uintptr_t p    = (uintptr_t)cpu_ptr;
	uintptr_t base = (uintptr_t)a->cpu_base;
	if (p < base || p - base >= a->arena_bytes) {
		return -22;
	}
	uint64_t off = (uint64_t)(p - base);
	if (!find_live_range(a, off, bytes)) {
		return -22;
	}
	*bus_out = a->iova_base + off;
	return 0;
}

int
wuji_wifi_dma_bus_valid(const struct wuji_wifi_dma_arena *a,
                        uint64_t bus_addr, size_t bytes, int dir)
{
	if (!a || a->state == WUJI_DMA_STATE_EMPTY) {
		return -22;
	}
	if (dir < WUJI_DMA_BIDIRECTIONAL || dir > WUJI_DMA_FROM_DEVICE) {
		return -22;
	}
	if (bus_addr < a->iova_base || bus_addr - a->iova_base >= a->arena_bytes) {
		return -22;
	}
	return find_live_range(a, bus_addr - a->iova_base, bytes) ? 0 : -22;
}

int
wuji_wifi_dma_stop(struct wuji_wifi_dma_arena *a)
{
	if (!a || a->state == WUJI_DMA_STATE_EMPTY) {
		return -22;
	}
	a->state = WUJI_DMA_STATE_STOPPING;
	return 0;
}

/* ---- DesignWare PCIe0 Group-0 iMSI Controller (INTID 173) ---- */

static int
imsi_write_verify(struct wuji_wifi_imsi *m, uint32_t reg_off, uint32_t val)
{
	m->controls_started = true;
	m->ops.write32(m->ops.ctx, reg_off, val);
	uint32_t rb = m->ops.read32(m->ops.ctx, reg_off);
	return (rb == val) ? 0 : -71;
}

void
wuji_wifi_imsi_isr(void *cookie)
{
	struct wuji_wifi_imsi *m = (struct wuji_wifi_imsi *)cookie;
	if (!m) {
		return;
	}
	/* SEQ_CST closes admission-vs-inflight race against wuji_wifi_imsi_stop() */
	__atomic_add_fetch(&m->irq_calls, 1U, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&m->irq_access, __ATOMIC_SEQ_CST)) {
		goto done;
	}

	uint32_t st = m->ops.read32(m->ops.ctx, WUJI_DW_MSI_STATUS0);
	__atomic_add_fetch(&m->irq_count, 1U, __ATOMIC_RELAXED);

	if (st == 0U) {
		uint32_t empty = __atomic_add_fetch(&m->empty_count, 1U, __ATOMIC_RELAXED);
		if (empty >= WUJI_IMSI_EMPTY_STORM_LIMIT) {
			__atomic_store_n(&m->storm_tripped, 1U, __ATOMIC_RELEASE);
			__atomic_store_n(&m->irq_access, 0U, __ATOMIC_SEQ_CST);
			m->last_error = -5;
			m->ops.write32(m->ops.ctx, WUJI_DW_MSI_MASK0, 0xFFFFFFFFU);
			(void)m->ops.mask_irq(m->ops.ctx, WUJI_PCIE0_MSI_INTID, true);
			m->ops.wake(m->ops.ctx);
		}
		goto done;
	}

	__atomic_store_n(&m->empty_count, 0U, __ATOMIC_RELAXED);
	/* W1C only the observed vector bits so later arrivals remain latched */
	m->ops.write32(m->ops.ctx, WUJI_DW_MSI_STATUS0, st);
	__atomic_fetch_or(&m->pending_bits, st, __ATOMIC_RELEASE);
	__atomic_fetch_or(&m->seen_bits, st, __ATOMIC_RELAXED);
	m->ops.wake(m->ops.ctx);

done:
	__atomic_sub_fetch(&m->irq_calls, 1U, __ATOMIC_SEQ_CST);
}

int
wuji_wifi_imsi_prepare(struct wuji_wifi_imsi *m, uint64_t sink_pa,
                       const struct wuji_wifi_imsi_ops *ops)
{
	if (!m || !ops || !ops->read32 || !ops->write32 || !ops->attach_irq ||
	    !ops->mask_irq || !ops->wake || !ops->delay_us) {
		return -22;
	}
	if (sink_pa == 0ULL || sink_pa > UINT32_MAX || (sink_pa & 4095ULL) != 0ULL) {
		return -22;
	}
	if (m->state != WUJI_IMSI_IDLE && m->state != WUJI_IMSI_STOPPED) {
		return -16;
	}

	memset(m, 0, sizeof(*m));
	m->ops     = *ops;
	m->sink_pa = sink_pa;

	/* Mask & disable group 0, then W1C any stale pending status */
	int rc = imsi_write_verify(m, WUJI_DW_MSI_MASK0, 0xFFFFFFFFU);
	if (rc == 0) rc = imsi_write_verify(m, WUJI_DW_MSI_ENABLE0, 0U);
	if (rc != 0) {
		m->state = WUJI_IMSI_FAULTED;
		m->last_error = rc;
		return rc;
	}

	uint32_t stale = m->ops.read32(m->ops.ctx, WUJI_DW_MSI_STATUS0);
	if (stale != 0U) {
		m->ops.write32(m->ops.ctx, WUJI_DW_MSI_STATUS0, stale);
	}

	/* Program DesignWare group-0 sink physical address (page 0 of 0xB0000000 arena) */
	rc = imsi_write_verify(m, WUJI_DW_MSI_ADDR_LO, (uint32_t)sink_pa);
	if (rc == 0) rc = imsi_write_verify(m, WUJI_DW_MSI_ADDR_HI, 0U);
	if (rc != 0) {
		m->state = WUJI_IMSI_FAULTED;
		m->last_error = rc;
		return rc;
	}

	__atomic_store_n(&m->irq_access, 1U, __ATOMIC_SEQ_CST);
	/* GICv3 INTID 173 (SPI 141) is strictly level-triggered (edge = false) */
	rc = m->ops.attach_irq(m->ops.ctx, WUJI_PCIE0_MSI_INTID, false, wuji_wifi_imsi_isr, m);
	if (rc != 0) {
		__atomic_store_n(&m->irq_access, 0U, __ATOMIC_SEQ_CST);
		m->state = WUJI_IMSI_FAULTED;
		m->last_error = rc;
		return rc;
	}
	m->attached = true;
	(void)m->ops.mask_irq(m->ops.ctx, WUJI_PCIE0_MSI_INTID, true);
	m->state = WUJI_IMSI_PREPARED;
	return 0;
}

int
wuji_wifi_imsi_arm(struct wuji_wifi_imsi *m)
{
	if (!m || m->state != WUJI_IMSI_PREPARED || !m->attached) {
		return -22;
	}
	int rc = imsi_write_verify(m, WUJI_DW_MSI_ENABLE0, 0xFFFFFFFFU);
	if (rc != 0) {
		m->state = WUJI_IMSI_FAULTED;
		m->last_error = rc;
		return rc;
	}
	rc = m->ops.mask_irq(m->ops.ctx, WUJI_PCIE0_MSI_INTID, false);
	if (rc != 0) {
		m->state = WUJI_IMSI_FAULTED;
		m->last_error = rc;
		return rc;
	}
	rc = imsi_write_verify(m, WUJI_DW_MSI_MASK0, 0U);
	if (rc != 0) {
		(void)m->ops.mask_irq(m->ops.ctx, WUJI_PCIE0_MSI_INTID, true);
		m->state = WUJI_IMSI_FAULTED;
		m->last_error = rc;
		return rc;
	}
	m->state = WUJI_IMSI_ARMED;
	return 0;
}

uint32_t
wuji_wifi_imsi_take_pending(struct wuji_wifi_imsi *m)
{
	if (!m) {
		return 0U;
	}
	return __atomic_exchange_n(&m->pending_bits, 0U, __ATOMIC_ACQ_REL);
}

int
wuji_wifi_imsi_stop(struct wuji_wifi_imsi *m)
{
	if (!m || m->state == WUJI_IMSI_IDLE) {
		return 0;
	}
	if (m->state == WUJI_IMSI_STOPPED) {
		return 0;
	}
	__atomic_store_n(&m->irq_access, 0U, __ATOMIC_SEQ_CST);
	if (m->attached) {
		(void)m->ops.mask_irq(m->ops.ctx, WUJI_PCIE0_MSI_INTID, true);
	}
	if (m->controls_started) {
		m->ops.write32(m->ops.ctx, WUJI_DW_MSI_MASK0, 0xFFFFFFFFU);
		m->ops.write32(m->ops.ctx, WUJI_DW_MSI_ENABLE0, 0U);
	}
	/* Quiesce fence: wait for any in-flight ISR invocation to exit */
	for (unsigned wait = 0U; __atomic_load_n(&m->irq_calls, __ATOMIC_SEQ_CST) != 0U; ++wait) {
		if (wait >= 1000U) {
			m->state = WUJI_IMSI_FAULTED;
			m->last_error = -110;
			return -110;
		}
		m->ops.delay_us(m->ops.ctx, 10U);
	}
	m->state = WUJI_IMSI_STOPPED;
	return 0;
}

/* ---- Peach OTP board_id BDF Selector & Stable MAC Derivation ---- */

bool
wuji_wifi_select_bdf_name(uint32_t board_id, char *out, size_t cap)
{
	static const char kHex[] = "0123456789abcdef";
	if (!out || cap < 16U) {
		return false;
	}
	if (board_id == 0U || board_id == 0xFFU) {
		memcpy(out, "bdwlan.elf", 11U);
		return true;
	}
	if (board_id < 0xFFU) {
		memcpy(out, "bdwlan.e", 8U);
		out[8]  = kHex[(board_id >> 4) & 0xFU];
		out[9]  = kHex[board_id & 0xFU];
		out[10] = '\0';
		return true;
	}
	if (board_id <= 0xFFFFU) {
		memcpy(out, "bdwlan", 6U);
		out[6]  = kHex[(board_id >> 12) & 0xFU];
		out[7]  = kHex[(board_id >> 8) & 0xFU];
		out[8]  = '.';
		out[9]  = 'e';
		out[10] = kHex[(board_id >> 4) & 0xFU];
		out[11] = kHex[board_id & 0xFU];
		out[12] = '\0';
		return true;
	}
	return false;
}

void
wuji_wifi_derive_mac(const uint8_t *seed, size_t seed_len, uint8_t mac_out[6])
{
	/* FNV-1a 64-bit hash over Wuji salt + unique-chip-id */
	static const char kSalt[] = "wuji-wcn7860-mac0";
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < sizeof(kSalt) - 1U; ++i) {
		h ^= (uint8_t)kSalt[i];
		h *= 1099511628211ULL;
	}
	if (seed && seed_len > 0U) {
		for (size_t i = 0; i < seed_len; ++i) {
			h ^= seed[i];
			h *= 1099511628211ULL;
		}
	}
	for (unsigned i = 0U; i < 6U; ++i) {
		mac_out[i] = (uint8_t)((h >> (i * 8U)) & 0xFFU);
	}
	/* Locally-administered unicast MAC: clear multicast bit 0, set local bit 1 */
	mac_out[0] = (uint8_t)((mac_out[0] & 0xFEU) | 0x02U);
	/* Guard against degenerate all-zero tail */
	if ((mac_out[1] | mac_out[2] | mac_out[3] | mac_out[4] | mac_out[5]) == 0U) {
		mac_out[5] = 0x01U;
	}
}

/* ---- Direct AP Scan Result Ring (Stage 2a Console Output) ---- */

void
wuji_wifi_scan_ring_reset(struct wuji_wifi_scan_ring *ring)
{
	if (!ring) {
		return;
	}
	uint32_t gen = ring->scan_gen + 1U;
	memset(ring, 0, sizeof(*ring));
	ring->scan_gen = gen;
}

uint8_t
wuji_wifi_parse_ie_security(uint16_t caps, const uint8_t *ie, size_t ie_len)
{
	uint8_t flags = (caps & 0x0010U) ? (uint8_t)WUJI_WIFI_SEC_PRIVACY : 0U;
	if (!ie || ie_len < 2U) {
		return flags;
	}
	for (size_t pos = 0; pos + 2U <= ie_len; ) {
		uint8_t id  = ie[pos];
		uint8_t len = ie[pos + 1U];
		if (pos + 2U + len > ie_len) {
			break;
		}
		if (id == 48U && len >= 10U) {
			/* RSN IE: version(2) + group(4) + pairwise_cnt(2) + pairwise(4*p) + akm_cnt(2) + akm(4*a) */
			const uint8_t *rsn = ie + pos + 2U;
			size_t p_cnt = (size_t)rsn[6] | ((size_t)rsn[7] << 8);
			size_t akm_off = 8U + p_cnt * 4U;
			if (akm_off + 2U <= len) {
				size_t a_cnt = (size_t)rsn[akm_off] | ((size_t)rsn[akm_off + 1U] << 8);
				size_t cur = akm_off + 2U;
				for (size_t k = 0; k < a_cnt && cur + 4U <= len; ++k, cur += 4U) {
					if (rsn[cur] == 0x00U && rsn[cur + 1U] == 0x0FU && rsn[cur + 2U] == 0xACU) {
						uint8_t suite = rsn[cur + 3U];
						if (suite == 2U || suite == 4U || suite == 6U) {
							flags |= (uint8_t)WUJI_WIFI_SEC_WPA2_PSK;
						} else if (suite == 8U || suite == 9U || suite == 24U) {
							flags |= (uint8_t)WUJI_WIFI_SEC_WPA3_SAE;
						} else if (suite == 1U || suite == 3U || suite == 5U) {
							flags |= (uint8_t)WUJI_WIFI_SEC_8021X;
						}
					}
				}
			}
		}
		pos += 2U + len;
	}
	return flags;
}

void
wuji_wifi_scan_ring_upsert(struct wuji_wifi_scan_ring *ring,
                           const uint8_t bssid[6],
                           const uint8_t *ssid, uint8_t ssid_len,
                           uint32_t freq_mhz, int8_t signal_dbm,
                           uint16_t caps, const uint8_t *ie, size_t ie_len)
{
	if (!ring || !bssid) {
		return;
	}
	if (ssid_len > 32U) {
		ssid_len = 32U;
	}
	uint32_t slot = ring->count;
	for (uint32_t i = 0U; i < ring->count; ++i) {
		if (memcmp(ring->entries[i].bssid, bssid, 6U) == 0) {
			slot = i;
			break;
		}
	}
	if (slot == WUJI_WIFI_SCAN_RING_CAP) {
		/* Evict weakest RSSI if the new AP is stronger */
		uint32_t worst = 0U;
		for (uint32_t i = 1U; i < WUJI_WIFI_SCAN_RING_CAP; ++i) {
			if (ring->entries[i].signal_dbm < ring->entries[worst].signal_dbm) {
				worst = i;
			}
		}
		if (signal_dbm <= ring->entries[worst].signal_dbm) {
			return;
		}
		slot = worst;
	} else if (slot == ring->count) {
		ring->count++;
	}

	struct wuji_wifi_scan_entry *e = &ring->entries[slot];
	memcpy(e->bssid, bssid, 6U);
	e->ssid_len = ssid_len;
	memset(e->ssid, 0, sizeof(e->ssid));
	if (ssid && ssid_len > 0U) {
		for (uint8_t i = 0U; i < ssid_len; ++i) {
			uint8_t c = ssid[i];
			e->ssid[i] = (c >= 0x20U && c < 0x7FU) ? (char)c : '?';
		}
	}
	e->freq_mhz   = freq_mhz;
	e->signal_dbm = signal_dbm;
	e->caps       = caps;
	e->sec_flags  = wuji_wifi_parse_ie_security(caps, ie, ie_len);
	e->seen_seq   = ++ring->total_inserts;
}

static size_t
append_str(char *dst, size_t cap, size_t pos, const char *s)
{
	while (*s != '\0' && pos + 1U < cap) {
		dst[pos++] = *s++;
	}
	if (cap > 0U) {
		dst[pos] = '\0';
	}
	return pos;
}

static size_t
append_u32(char *dst, size_t cap, size_t pos, uint32_t v)
{
	char tmp[12];
	size_t n = 0;
	if (v == 0U) {
		tmp[n++] = '0';
	} else {
		while (v > 0U && n < sizeof(tmp)) {
			tmp[n++] = (char)('0' + (v % 10U));
			v /= 10U;
		}
	}
	while (n > 0U && pos + 1U < cap) {
		dst[pos++] = tmp[--n];
	}
	if (cap > 0U) {
		dst[pos] = '\0';
	}
	return pos;
}

static size_t
append_i32(char *dst, size_t cap, size_t pos, int32_t v)
{
	if (v < 0) {
		pos = append_str(dst, cap, pos, "-");
		return append_u32(dst, cap, pos, (uint32_t)(-(int64_t)v));
	}
	return append_u32(dst, cap, pos, (uint32_t)v);
}

static size_t
append_hex2(char *dst, size_t cap, size_t pos, uint8_t b)
{
	static const char kHex[] = "0123456789abcdef";
	if (pos + 2U < cap) {
		dst[pos++] = kHex[b >> 4];
		dst[pos++] = kHex[b & 0xFU];
		dst[pos]   = '\0';
	}
	return pos;
}

size_t
wuji_wifi_scan_ring_format(const struct wuji_wifi_scan_ring *ring,
                           char *buf, size_t buf_cap, uint32_t max_rows)
{
	if (!ring || !buf || buf_cap == 0U) {
		return 0U;
	}
	buf[0] = '\0';
	/* Sort indices by strongest RSSI (descending) without mutating ring */
	uint32_t order[WUJI_WIFI_SCAN_RING_CAP];
	uint32_t n = ring->count < WUJI_WIFI_SCAN_RING_CAP ? ring->count : WUJI_WIFI_SCAN_RING_CAP;
	for (uint32_t i = 0U; i < n; ++i) {
		order[i] = i;
	}
	for (uint32_t i = 1U; i < n; ++i) {
		uint32_t key = order[i];
		int8_t rssi = ring->entries[key].signal_dbm;
		uint32_t j = i;
		while (j > 0U && ring->entries[order[j - 1U]].signal_dbm < rssi) {
			order[j] = order[j - 1U];
			--j;
		}
		order[j] = key;
	}

	size_t pos = 0U;
	pos = append_str(buf, buf_cap, pos, "\r\n[wuji-wifi] scan gen=");
	pos = append_u32(buf, buf_cap, pos, ring->scan_gen);
	pos = append_str(buf, buf_cap, pos, " aps=");
	pos = append_u32(buf, buf_cap, pos, n);
	pos = append_str(buf, buf_cap, pos, "\r\n");

	uint32_t limit = (max_rows == 0U || max_rows > n) ? n : max_rows;
	for (uint32_t i = 0U; i < limit; ++i) {
		const struct wuji_wifi_scan_entry *e = &ring->entries[order[i]];
		pos = append_str(buf, buf_cap, pos, "  ");
		for (unsigned b = 0U; b < 6U; ++b) {
			if (b > 0U) pos = append_str(buf, buf_cap, pos, ":");
			pos = append_hex2(buf, buf_cap, pos, e->bssid[b]);
		}
		pos = append_str(buf, buf_cap, pos, " ");
		pos = append_u32(buf, buf_cap, pos, e->freq_mhz);
		pos = append_str(buf, buf_cap, pos, "MHz ");
		pos = append_i32(buf, buf_cap, pos, (int32_t)e->signal_dbm);
		pos = append_str(buf, buf_cap, pos, "dBm ");
		if ((e->sec_flags & (WUJI_WIFI_SEC_WPA2_PSK | WUJI_WIFI_SEC_WPA3_SAE)) ==
		    (WUJI_WIFI_SEC_WPA2_PSK | WUJI_WIFI_SEC_WPA3_SAE)) {
			pos = append_str(buf, buf_cap, pos, "[WPA2/3]");
		} else if (e->sec_flags & WUJI_WIFI_SEC_WPA3_SAE) {
			pos = append_str(buf, buf_cap, pos, "[WPA3]");
		} else if (e->sec_flags & WUJI_WIFI_SEC_WPA2_PSK) {
			pos = append_str(buf, buf_cap, pos, "[WPA2]");
		} else if (e->sec_flags & WUJI_WIFI_SEC_8021X) {
			pos = append_str(buf, buf_cap, pos, "[8021X]");
		} else if (e->sec_flags & WUJI_WIFI_SEC_PRIVACY) {
			pos = append_str(buf, buf_cap, pos, "[PRIV]");
		} else {
			pos = append_str(buf, buf_cap, pos, "[OPEN]");
		}
		pos = append_str(buf, buf_cap, pos, " ");
		pos = append_str(buf, buf_cap, pos, e->ssid_len > 0U ? e->ssid : "<hidden>");
		pos = append_str(buf, buf_cap, pos, "\r\n");
	}
	return pos;
}
