/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) iPadOS 27.0.1 (24A446)
 * Apple80211 wire ABI, scan policy helpers, and en0 / IO80211Interface surface.
 *
 * Pure-C wire structs & helpers are host-tested in tests/test_wuji_wifi_stage2.c;
 * the IOKit + BSD ifnet runtime is implemented in scripts/wuji_wifi_net.cpp.
 */
#ifndef WUJI_WIFI_NET_H
#define WUJI_WIFI_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 24A446 Apple80211 Ioctl & Wire Layout Constants ---- */
#define WUJI_SIOCSA80211                0x802869C8UL /* _IOW('i', 200, struct wuji_apple80211req) */
#define WUJI_SIOCGA80211                0xC02869C9UL /* _IOWR('i', 201, struct wuji_apple80211req) */

#define WUJI_WIFI_CAPS_BYTES            12U
#define WUJI_WIFI_CAP_NAMED_SCAN        22U
#define WUJI_WIFI_CAP_SCAN_DONE_EVENT   46U

#define WUJI_WIFI_SCAN_RESULT_BYTES     0x8E8U
#define WUJI_WIFI_SCAN_ELEMENTS_OFF     0x8CU
#define WUJI_WIFI_SCAN_ELEMENTS_BYTES   2048U
#define WUJI_WIFI_SCAN_TIMESTAMP_OFF    0x8D0U

#define WUJI_WIFI_SCAN_SSID_COUNT_OFF   0x08U
#define WUJI_WIFI_SCAN_SSIDS_OFF        0x0CU
#define WUJI_WIFI_SCAN_SSID_ENTRY_BYTES 40U
#define WUJI_WIFI_SCAN_SSID_MAX         10U
#define WUJI_WIFI_SCAN_TYPE_OFF         0x200U
#define WUJI_WIFI_SCAN_TYPE_CACHED      3U

#define WUJI_WIFI_SCAN_ONE_CH_CNT_OFF   0x44U
#define WUJI_WIFI_SCAN_ONE_CH_OFF       0x48U
#define WUJI_WIFI_SCAN_MUL_CH_CNT_OFF   0x210U
#define WUJI_WIFI_SCAN_MUL_CH_OFF       0x214U
#define WUJI_WIFI_SCAN_CH_ENTRY_BYTES   12U
#define WUJI_WIFI_SCAN_CH_READ_MAX      64U
#define WUJI_WIFI_SCAN_FREQUENCIES_MAX  32U

#define WUJI_WIFI_HELD_STALE_MS         60000U
#define WUJI_WIFI_LINK_SETTLE_MS        20000U
#define WUJI_WIFI_RESCAN_COOLDOWN_MS    15000U
#define WUJI_WIFI_AIR_CHANNELS_CAP      64U

#define WUJI_WIFI_UC_INLINE_SMALL       0x3C00U
#define WUJI_WIFI_UC_INLINE_LARGE       0x3C000U
#define WUJI_WIFI_UC_RING_SIZE          32768U

struct wuji_apple80211req {
	char     req_if_name[16];
	int32_t  req_type;
	int32_t  req_val;
	uint32_t req_len;
	uint32_t req_kernel; /* nonzero => req_data is a kernel VA (IO80211APIUserClient) */
	uint64_t req_data;   /* user_addr_t / kernel pointer */
};

struct wuji_apple80211_uc_hdr {
	uint32_t ioctl_cmd;  /* WUJI_SIOCGA80211 or WUJI_SIOCSA80211 */
	uint32_t data_len;
};

struct wuji_apple80211_ring_hdr {
	uint64_t ts_sec;
	uint64_t ts_usec;
	uint16_t seq;
	uint16_t reserved0;
	uint32_t flags;
	uint16_t payload_len;
	uint16_t reserved1;
	uint32_t event_code;
	char     ifname[16];
};

struct wuji_wifi_channel {
	uint32_t version;
	uint32_t channel;
	uint32_t flags;
};

struct wuji_wifi_channels_list {
	uint32_t                 version;
	uint32_t                 count;
	struct wuji_wifi_channel list[401];
	uint32_t                 unused;
};

struct wuji_wifi_scan_result {
	uint32_t                 version;
	struct wuji_wifi_channel ch;
	uint16_t                 noise_known;
	int16_t                  noise;
	int16_t                  snr;
	int16_t                  rssi;
	uint16_t                 beacon_interval;
	uint16_t                 capability;
	uint8_t                  bssid[6];
	uint8_t                  rate_count;
	uint8_t                  unused0;
	uint32_t                 rates[15];
	uint8_t                  ssid_length;
	uint8_t                  ssid[32];
	uint8_t                  unused1[3];
	uint32_t                 age_ms;
	uint8_t                  flags;
	uint8_t                  unused2;
	uint16_t                 elements_length;
	uint8_t                  elements[WUJI_WIFI_SCAN_ELEMENTS_BYTES];
	uint8_t                  unused3[68];
	uint64_t                 timestamp;
	uint8_t                  unused4[16];
};

struct wuji_wifi_assoc_params {
	uint32_t ssid_length;
	uint8_t  ssid[32];
	uint8_t  bssid[6];
	uint8_t  unused[2];
	uint32_t key_version;
	uint32_t key_length;
	uint32_t key_cipher;
	uint16_t key_flags;
	uint16_t key_index;
	uint8_t  key[64];
};

/* Legacy 592-byte association request */
struct wuji_wifi_assoc_req {
	uint32_t                      version;
	uint16_t                      mode;
	uint16_t                      auth_lower;
	uint16_t                      auth_upper;
	uint16_t                      unused;
	struct wuji_wifi_assoc_params network;
	uint8_t                       rest[0x250U - 0x88U];
};

/* iPadOS 27.0.1 (24A446) 656-byte association request */
struct wuji_wifi_assoc_req27 {
	uint32_t                      version;
	uint16_t                      mode;
	uint16_t                      unused;
	uint32_t                      auth_lower;
	uint32_t                      auth_upper;
	struct wuji_wifi_assoc_params network;
	uint8_t                       rest[0x290U - 0x8CU];
};

/* iPadOS 27.0.1 (24A446) 540-byte KEV_IEEE80211_CLASS association completion event */
struct wuji_wifi_assoc_event27 {
	uint8_t  attempts[10][52];
	uint32_t reserved[2];
	uint32_t reason;
	uint32_t result;
	uint32_t has_result;
};

struct wuji_wifi_link_event {
	uint8_t  down;
	uint8_t  unused0[3];
	int32_t  rssi;
	uint16_t snr;
	uint16_t noise;
	uint8_t  unused1[4];
	uint8_t  involuntary;
	uint8_t  unused2[3];
	uint32_t reason;
	uint32_t subreason;
	uint8_t  unused3[4];
};

struct wuji_wifi_scan_multiple {
	uint32_t named;
	uint32_t wildcard;
	uint32_t scan_type;
	uint8_t  length[WUJI_WIFI_SCAN_SSID_MAX];
	uint8_t  ssid[WUJI_WIFI_SCAN_SSID_MAX][32];
};

struct wuji_wifi_air_state {
	uint64_t every_ms;
	uint32_t mhz[WUJI_WIFI_AIR_CHANNELS_CAP];
	uint64_t at_ms[WUJI_WIFI_AIR_CHANNELS_CAP];
};

enum wuji_wifi_link_phase {
	WUJI_WIFI_LINK_NONE    = 0,
	WUJI_WIFI_LINK_JOINING = 1,
	WUJI_WIFI_LINK_UP      = 2,
};

/* ---- Pure-C Inline Helpers (shared by kernel WifiNet & host tests) ---- */

static inline uint32_t wuji_wifi_rd_u32(const uint8_t *p) {
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void wuji_wifi_caps_fill(uint8_t caps[WUJI_WIFI_CAPS_BYTES]) {
	static const uint8_t kBits[] = {
		2, 3, 6, 9, 10, 14, 17, 19,
		WUJI_WIFI_CAP_NAMED_SCAN,
		WUJI_WIFI_CAP_SCAN_DONE_EVENT
	};
	memset(caps, 0, WUJI_WIFI_CAPS_BYTES);
	for (size_t i = 0; i < sizeof(kBits); ++i) {
		caps[kBits[i] / 8U] |= (uint8_t)(1U << (kBits[i] % 8U));
	}
}

static inline int wuji_wifi_scan_multiple_parse(const uint8_t *req, size_t size,
                                                struct wuji_wifi_scan_multiple *out) {
	memset(out, 0, sizeof(*out));
	if (!req || size < WUJI_WIFI_SCAN_TYPE_OFF + 4U) return -1;
	uint32_t count = wuji_wifi_rd_u32(req + WUJI_WIFI_SCAN_SSID_COUNT_OFF);
	if (count > WUJI_WIFI_SCAN_SSID_MAX) return -1;
	for (uint32_t i = 0; i < count; ++i) {
		const uint8_t *ent = req + WUJI_WIFI_SCAN_SSIDS_OFF + i * WUJI_WIFI_SCAN_SSID_ENTRY_BYTES;
		uint32_t len = wuji_wifi_rd_u32(ent + 4U);
		if (len > 32U) return -1;
		if (len == 0U) {
			out->wildcard = 1U;
			continue;
		}
		out->length[out->named] = (uint8_t)len;
		memcpy(out->ssid[out->named], ent + 8U, len);
		out->named++;
	}
	out->scan_type = wuji_wifi_rd_u32(req + WUJI_WIFI_SCAN_TYPE_OFF);
	return 0;
}

static inline void wuji_wifi_scan_multiple_target(const struct wuji_wifi_scan_multiple *s,
                                                  const uint8_t **ssid, uint32_t *len) {
	if (s->named == 1U && !s->wildcard) {
		*ssid = s->ssid[0];
		*len  = s->length[0];
		return;
	}
	*ssid = NULL;
	*len  = 0U;
}

static inline uint32_t wuji_wifi_channel_to_mhz(uint32_t ch, uint32_t flags) {
	if (flags & 0x08U) {
		if (ch >= 1U && ch <= 13U) return 2407U + ch * 5U;
		if (ch == 14U) return 2484U;
		return 0U;
	}
	if (flags & 0x10U) {
		if (ch >= 36U && ch <= 177U) return 5000U + ch * 5U;
		return 0U;
	}
	if (ch >= 1U && ch <= 13U) return 2407U + ch * 5U;
	if (ch == 14U) return 2484U;
	if (ch >= 36U && ch <= 177U) return 5000U + ch * 5U;
	return 0U;
}

static inline uint32_t wuji_wifi_scan_parse_freqs(const uint8_t *req, size_t size,
                                                  size_t cnt_off, size_t list_off,
                                                  uint32_t out_mhz[WUJI_WIFI_SCAN_FREQUENCIES_MAX]) {
	if (!req || size < cnt_off + 4U) return 0U;
	uint32_t count = wuji_wifi_rd_u32(req + cnt_off);
	if (count == 0U || count > WUJI_WIFI_SCAN_CH_READ_MAX) return 0U;
	uint32_t n = 0U;
	for (uint32_t i = 0U; i < count; ++i) {
		size_t off = list_off + (size_t)i * WUJI_WIFI_SCAN_CH_ENTRY_BYTES;
		if (off + WUJI_WIFI_SCAN_CH_ENTRY_BYTES > size) break;
		uint32_t ch    = wuji_wifi_rd_u32(req + off + 4U);
		uint32_t flags = wuji_wifi_rd_u32(req + off + 8U);
		uint32_t mhz   = wuji_wifi_channel_to_mhz(ch, flags);
		if (mhz == 0U) continue;
		bool dup = false;
		for (uint32_t j = 0U; j < n; ++j) {
			if (out_mhz[j] == mhz) { dup = true; break; }
		}
		if (!dup) {
			if (n == WUJI_WIFI_SCAN_FREQUENCIES_MAX) return 0U; /* too many -> full 2.4/5 GHz scan */
			out_mhz[n++] = mhz;
		}
	}
	return n;
}

static inline void wuji_wifi_scan_result_stamp(struct wuji_wifi_scan_result *r,
                                               const uint8_t *ie, size_t ie_len,
                                               uint32_t age_ms, uint64_t now_ns,
                                               uint32_t request_bytes) {
	uint32_t room = 0U;
	if (request_bytes > WUJI_WIFI_SCAN_ELEMENTS_OFF) {
		room = request_bytes - WUJI_WIFI_SCAN_ELEMENTS_OFF;
		if (room > WUJI_WIFI_SCAN_ELEMENTS_BYTES) room = WUJI_WIFI_SCAN_ELEMENTS_BYTES;
	}
	uint64_t age_ns = (uint64_t)age_ms * 1000000ULL;
	r->age_ms          = age_ms;
	r->timestamp       = now_ns > age_ns ? now_ns - age_ns : 0ULL;
	r->elements_length = (uint16_t)(ie_len < room ? ie_len : room);
	if (ie && r->elements_length > 0U) {
		memcpy(r->elements, ie, r->elements_length);
	}
}

static inline void wuji_wifi_air_mark(struct wuji_wifi_air_state *air,
                                      const uint32_t *mhz, size_t count, uint64_t now_ms) {
	if (count == 0U) {
		air->every_ms = now_ms;
		return;
	}
	for (size_t i = 0U; i < count; ++i) {
		size_t place = 0U;
		for (size_t slot = 0U; slot < WUJI_WIFI_AIR_CHANNELS_CAP; ++slot) {
			if (air->mhz[slot] == mhz[i]) { place = slot; break; }
			if (air->at_ms[slot] < air->at_ms[place]) place = slot;
		}
		air->mhz[place]   = mhz[i];
		air->at_ms[place] = now_ms;
	}
}

static inline bool wuji_wifi_air_recent(uint64_t at_ms, uint64_t now_ms) {
	return at_ms != 0ULL && now_ms >= at_ms && (now_ms - at_ms) < WUJI_WIFI_RESCAN_COOLDOWN_MS;
}

static inline bool wuji_wifi_scan_on_air(const struct wuji_wifi_air_state *air,
                                         enum wuji_wifi_link_phase link, uint64_t link_ms,
                                         bool held, const uint32_t *mhz, size_t count,
                                         uint64_t now_ms) {
	if (link == WUJI_WIFI_LINK_NONE || !held) return true;
	if (link == WUJI_WIFI_LINK_JOINING || link_ms < WUJI_WIFI_LINK_SETTLE_MS) return false;
	if (wuji_wifi_air_recent(air->every_ms, now_ms)) return false;
	if (count == 0U) return true;
	for (size_t i = 0U; i < count; ++i) {
		size_t slot = 0U;
		while (slot < WUJI_WIFI_AIR_CHANNELS_CAP && air->mhz[slot] != mhz[i]) ++slot;
		if (slot == WUJI_WIFI_AIR_CHANNELS_CAP || !wuji_wifi_air_recent(air->at_ms[slot], now_ms)) {
			return true;
		}
	}
	return false;
}

/* ---- Kernel Runtime Entry Points (wuji_wifi_net.cpp, late-init object) ---- */
void   wuji_wifi_net_start(const uint8_t mac[6]);
void   wuji_wifi_net_stop(void);
size_t wuji_wifi_net_format_status(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_WIFI_NET_H */
