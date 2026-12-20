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

/* Apple80211 PHY mode bitmask (APPLE80211_MODE_*) */
#define WUJI_APPLE80211_MODE_AUTO       0x0001U
#define WUJI_APPLE80211_MODE_11A        0x0002U
#define WUJI_APPLE80211_MODE_11B        0x0004U
#define WUJI_APPLE80211_MODE_11G        0x0008U
#define WUJI_APPLE80211_MODE_11N        0x0010U
#define WUJI_APPLE80211_MODE_11AC       0x0080U
#define WUJI_APPLE80211_MODE_11AX       0x0100U
#define WUJI_APPLE80211_MODE_11BE       0x0200U
#define WUJI_APPLE80211_SUPPORTED_MODES 0x039FU

/* Apple80211 channel flags (APPLE80211_C_FLAG_*) */
#define WUJI_APPLE80211_C_FLAG_20MHZ    0x0002U
#define WUJI_APPLE80211_C_FLAG_40MHZ    0x0004U
#define WUJI_APPLE80211_C_FLAG_2GHZ     0x0008U
#define WUJI_APPLE80211_C_FLAG_5GHZ     0x0010U
#define WUJI_APPLE80211_C_FLAG_ACTIVE   0x0080U
#define WUJI_APPLE80211_C_FLAG_80MHZ    0x0400U
#define WUJI_APPLE80211_C_FLAG_160MHZ   0x0800U
#define WUJI_APPLE80211_C_FLAG_6GHZ     0x2000U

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

#define WUJI_WIFI_HELD_STALE_MS           60000U
#define WUJI_WIFI_LINK_SETTLE_MS          20000U
#define WUJI_WIFI_RESCAN_COOLDOWN_MS      15000U
#define WUJI_WIFI_CACHED_SCAN_FAST_MS     50U
#define WUJI_WIFI_CACHED_SCAN_COOLDOWN_MS 1500U
#define WUJI_WIFI_SCAN_WATCHDOG_MS        15000U
#define WUJI_WIFI_AIR_CHANNELS_CAP        64U

/* iPadOS 27.0.1 (24A446) APPLE80211_IOC_RSSI_BOUNDS (ioctl 106, 16 B) */
#define WUJI_WIFI_IOC_RSSI_BOUNDS         106
#define WUJI_WIFI_RSSI_MIN_DBM            (-100)
#define WUJI_WIFI_RSSI_MAX_DBM            (-20)
#define WUJI_WIFI_RSSI_THRESHOLD_DBM      (-80)

/* iPadOS 27.0.1 (24A446) APPLE80211_M_RSSI_CHANGED (event 39) requires >= 592 B */
#define WUJI_WIFI_RSSI_EVENT27_BYTES      592U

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

/* iPadOS 27.0.1 (24A446) APPLE80211_IOC_RSSI_BOUNDS (16 B) */
struct wuji_wifi_rssi_bounds {
	uint32_t version;
	int32_t  rssi_min;
	int32_t  rssi_max;
	int32_t  rssi_threshold;
};

/* iPadOS 27.0.1 (24A446) APPLE80211_M_RSSI_CHANGED (event 39, 592 B) */
struct wuji_wifi_rssi_event27 {
	uint8_t rssi_valid;
	uint8_t reserved[3];
	int32_t rssi;
	uint8_t optional_measurements[584];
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
		1, 2, 3, 6, 9, 10, 13, 14, 17, 18, 19,
		WUJI_WIFI_CAP_NAMED_SCAN,
		WUJI_WIFI_CAP_SCAN_DONE_EVENT,
		48, 49, 75, 76
	};
	memset(caps, 0, WUJI_WIFI_CAPS_BYTES);
	for (size_t i = 0; i < sizeof(kBits); ++i) {
		caps[kBits[i] / 8U] |= (uint8_t)(1U << (kBits[i] % 8U));
	}
}

static inline uint32_t wuji_wifi_apple_phy_mode(uint8_t phy_mode, uint16_t freq_mhz) {
	switch (phy_mode) {
	case 1U: return WUJI_APPLE80211_MODE_11A;  /* NW_PHY_11A  */
	case 2U: return WUJI_APPLE80211_MODE_11B;  /* NW_PHY_11B  */
	case 3U: return WUJI_APPLE80211_MODE_11G;  /* NW_PHY_11G  */
	case 4U: return WUJI_APPLE80211_MODE_11N;  /* NW_PHY_11N  */
	case 5U: return WUJI_APPLE80211_MODE_11AC; /* NW_PHY_11AC */
	case 6U: return WUJI_APPLE80211_MODE_11AX; /* NW_PHY_11AX */
	case 7U: return WUJI_APPLE80211_MODE_11BE; /* NW_PHY_11BE */
	default: break;
	}
	if (freq_mhz >= 5935U) return WUJI_APPLE80211_MODE_11AX;
	if (freq_mhz >= 4900U) return WUJI_APPLE80211_MODE_11A;
	if (freq_mhz >= 2400U) return WUJI_APPLE80211_MODE_11G;
	return 0U;
}

static inline uint32_t wuji_wifi_channel_number(uint16_t mhz) {
	if (mhz == 2484U) return 14U;
	if (mhz >= 2412U && mhz <= 2472U) return (uint32_t)(mhz - 2407U) / 5U;
	if (mhz >= 5005U && mhz < 5935U) return (uint32_t)(mhz - 5000U) / 5U;
	if (mhz == 5935U) return 2U;
	if (mhz >= 5955U && mhz <= 7115U) return (uint32_t)(mhz - 5950U) / 5U;
	return 0U;
}

static inline uint32_t wuji_wifi_channel_flags(uint16_t mhz, uint8_t bw_code) {
	uint32_t band = 0U;
	if (mhz >= 5935U) band = WUJI_APPLE80211_C_FLAG_6GHZ;
	else if (mhz >= 4900U) band = WUJI_APPLE80211_C_FLAG_5GHZ;
	else if (mhz >= 2400U) band = WUJI_APPLE80211_C_FLAG_2GHZ;
	else return 0U;

	uint32_t bw = WUJI_APPLE80211_C_FLAG_20MHZ;
	switch (bw_code) {
	case 1U: bw = WUJI_APPLE80211_C_FLAG_20MHZ;  break; /* NW_BW_20  */
	case 2U: bw = WUJI_APPLE80211_C_FLAG_40MHZ;  break; /* NW_BW_40  */
	case 3U: bw = WUJI_APPLE80211_C_FLAG_80MHZ;  break; /* NW_BW_80  */
	case 4U: bw = WUJI_APPLE80211_C_FLAG_160MHZ; break; /* NW_BW_160 */
	case 5U: bw = WUJI_APPLE80211_C_FLAG_160MHZ; break; /* NW_BW_320 */
	default: break;
	}
	return band | bw;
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
	if (flags & WUJI_APPLE80211_C_FLAG_6GHZ) {
		if (ch == 2U) return 5935U;
		if (ch >= 1U && ch <= 233U) return 5950U + ch * 5U;
		return 0U;
	}
	if (flags & WUJI_APPLE80211_C_FLAG_2GHZ) {
		if (ch >= 1U && ch <= 13U) return 2407U + ch * 5U;
		if (ch == 14U) return 2484U;
		return 0U;
	}
	if (flags & WUJI_APPLE80211_C_FLAG_5GHZ) {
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

static inline void wuji_wifi_fill_rssi_bounds(struct wuji_wifi_rssi_bounds *out) {
	if (!out) return;
	out->version        = 1U;
	out->rssi_min       = WUJI_WIFI_RSSI_MIN_DBM;
	out->rssi_max       = WUJI_WIFI_RSSI_MAX_DBM;
	out->rssi_threshold = WUJI_WIFI_RSSI_THRESHOLD_DBM;
}

static inline void wuji_wifi_fill_rssi_event27(struct wuji_wifi_rssi_event27 *ev, int32_t rssi_dbm) {
	if (!ev) return;
	memset(ev, 0, sizeof(*ev));
	ev->rssi_valid = 1U;
	ev->rssi       = rssi_dbm;
}

enum wuji_wifi_scan_mode {
	WUJI_SCAN_MODE_ON_AIR          = 0,
	WUJI_SCAN_MODE_CACHED_FAST     = 1,
	WUJI_SCAN_MODE_CACHED_COOLDOWN = 2,
};

static inline enum wuji_wifi_scan_mode
wuji_wifi_scan_plan(uint32_t scan_type, const struct wuji_wifi_air_state *air,
                    enum wuji_wifi_link_phase link, uint64_t link_ms,
                    bool has_fresh, const uint32_t *mhz, size_t count,
                    uint64_t now_ms, uint32_t *delay_ms_out) {
	if (scan_type == WUJI_WIFI_SCAN_TYPE_CACHED && has_fresh) {
		if (delay_ms_out) *delay_ms_out = WUJI_WIFI_CACHED_SCAN_FAST_MS;
		return WUJI_SCAN_MODE_CACHED_FAST;
	}
	if (!wuji_wifi_scan_on_air(air, link, link_ms, has_fresh, mhz, count, now_ms)) {
		if (delay_ms_out) *delay_ms_out = WUJI_WIFI_CACHED_SCAN_COOLDOWN_MS;
		return WUJI_SCAN_MODE_CACHED_COOLDOWN;
	}
	if (delay_ms_out) *delay_ms_out = 0U;
	return WUJI_SCAN_MODE_ON_AIR;
}

static inline bool
wuji_wifi_scan_watchdog_expired(bool scanning, uint64_t start_ms, uint64_t now_ms,
                                uint32_t timeout_ms) {
	if (!scanning || start_ms == 0ULL || now_ms < start_ms) return false;
	return (now_ms - start_ms) >= (uint64_t)timeout_ms;
}

/* ---- Lightweight Ethernet Frame Classification (DHCP / ARP / EAPOL / IPv4 / IPv6) ---- */
enum wuji_wifi_pkt_kind {
	WUJI_PKT_OTHER = 0,
	WUJI_PKT_ARP   = 1,
	WUJI_PKT_EAPOL = 2,
	WUJI_PKT_IP4   = 3,
	WUJI_PKT_DHCP  = 4,
	WUJI_PKT_IP6   = 5,
};

struct wuji_wifi_pkt_stats {
	uint32_t arp;
	uint32_t dhcp;
	uint32_t eapol;
	uint32_t ip4;
	uint32_t ip6;
	uint32_t other;
};

struct wuji_wifi_pkt_info {
	enum wuji_wifi_pkt_kind kind;
	uint16_t ethertype;
	uint8_t  arp_op;        /* 1 = ARP request, 2 = ARP reply */
	uint8_t  dhcp_msg_type; /* DHCP option 53: 1=DISCOVER, 2=OFFER, 3=REQUEST, 5=ACK, 6=NAK */
	uint8_t  ip_src[4];     /* ARP sender IP or DHCP yiaddr */
	uint8_t  ip_dst[4];     /* ARP target IP */
	uint8_t  dhcp_xid[4];
	uint8_t  dhcp_flags[2];
};

static inline enum wuji_wifi_pkt_kind
wuji_wifi_classify_eth(const uint8_t *eth, size_t len, struct wuji_wifi_pkt_info *info_out) {
	struct wuji_wifi_pkt_info local;
	memset(&local, 0, sizeof(local));
	if (!eth || len < 14U) {
		if (info_out) *info_out = local;
		return WUJI_PKT_OTHER;
	}
	uint16_t etype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);
	local.ethertype = etype;

	if (etype == 0x0806U) {
		local.kind = WUJI_PKT_ARP;
		if (len >= 42U) {
			local.arp_op = eth[21];
			memcpy(local.ip_src, eth + 28, 4U);
			memcpy(local.ip_dst, eth + 38, 4U);
		}
		if (info_out) *info_out = local;
		return WUJI_PKT_ARP;
	}
	if (etype == 0x888EU) {
		local.kind = WUJI_PKT_EAPOL;
		if (info_out) *info_out = local;
		return WUJI_PKT_EAPOL;
	}
	if (etype == 0x86DDU) {
		local.kind = WUJI_PKT_IP6;
		if (info_out) *info_out = local;
		return WUJI_PKT_IP6;
	}
	if (etype != 0x0800U || len < 34U) {
		local.kind = WUJI_PKT_OTHER;
		if (info_out) *info_out = local;
		return WUJI_PKT_OTHER;
	}

	const uint8_t *ip = eth + 14;
	if ((ip[0] >> 4) != 4U) {
		local.kind = WUJI_PKT_OTHER;
		if (info_out) *info_out = local;
		return WUJI_PKT_OTHER;
	}
	size_t ihl = (size_t)(ip[0] & 0x0FU) * 4U;
	local.kind = WUJI_PKT_IP4;
	if (ihl < 20U || ip[9] != 17U || len < 14U + ihl + 8U) {
		if (info_out) *info_out = local;
		return WUJI_PKT_IP4;
	}

	const uint8_t *udp = ip + ihl;
	uint16_t sp = (uint16_t)(((uint16_t)udp[0] << 8) | udp[1]);
	uint16_t dp = (uint16_t)(((uint16_t)udp[2] << 8) | udp[3]);
	if (!((sp == 67U || sp == 68U) && (dp == 67U || dp == 68U))) {
		if (info_out) *info_out = local;
		return WUJI_PKT_IP4;
	}

	local.kind = WUJI_PKT_DHCP;
	const uint8_t *bootp = udp + 8;
	size_t bl = len - (14U + ihl + 8U);
	if (bl >= 240U) {
		memcpy(local.dhcp_xid, bootp + 4, 4U);
		memcpy(local.dhcp_flags, bootp + 10, 2U);
		memcpy(local.ip_src, bootp + 16, 4U); /* yiaddr */
		if (bootp[236] == 99U && bootp[237] == 130U &&
		    bootp[238] == 83U && bootp[239] == 99U) {
			for (size_t o = 240U; o < bl; ) {
				uint8_t opt = bootp[o];
				if (opt == 255U) break;
				if (opt == 0U) { o++; continue; }
				if (o + 2U > bl) break;
				uint8_t olen = bootp[o + 1U];
				if (o + 2U + olen > bl) break;
				if (opt == 53U && olen >= 1U) {
					local.dhcp_msg_type = bootp[o + 2U];
					break;
				}
				o += 2U + (size_t)olen;
			}
		}
	}
	if (info_out) *info_out = local;
	return WUJI_PKT_DHCP;
}

static inline void
wuji_wifi_pkt_stats_add(struct wuji_wifi_pkt_stats *st, enum wuji_wifi_pkt_kind kind) {
	if (!st) return;
	switch (kind) {
	case WUJI_PKT_ARP:   st->arp++; break;
	case WUJI_PKT_EAPOL: st->eapol++; break;
	case WUJI_PKT_IP4:   st->ip4++; break;
	case WUJI_PKT_DHCP:  st->ip4++; st->dhcp++; break;
	case WUJI_PKT_IP6:   st->ip6++; break;
	default:             st->other++; break;
	}
}

/* ---- Kernel Runtime Entry Points (wuji_wifi_net.cpp, late-init object) ---- */
void   wuji_wifi_net_start(const uint8_t mac[6]);
void   wuji_wifi_net_stop(void);
void   wuji_wifi_net_poll(void);
size_t wuji_wifi_net_format_status(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_WIFI_NET_H */
