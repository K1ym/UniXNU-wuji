/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) iPadOS 27.0.1 (24A446) Wi-Fi Network Stack:
 *   - BSD en0 interface (ifnet_allocate_extended, IFNET_SUBFAMILY_WIFI, BPF, batched RX, zero-copy TX)
 *   - Native IOKit registry: IONetworkStack + IONetworkStackUserClient,
 *     IO80211Controller (WujiWLANController), IONetworkInterface,
 *     IO80211Interface : IONetworkInterface (WujiWLAN, NativeSandboxGrantAll=true),
 *     IO80211APIUserClient (external methods 0, 1, 2, 3, 5, 6, 7 + shared event ring)
 *   - Full 24A446 Apple80211 ioctl surface (592 B legacy & 656 B 24A446 assoc req,
 *     0x8e8 B scan results with continuous-clock timestamp, 540 B KEV_IEEE80211_CLASS
 *     association event + KEV_DL_LINK_ON/OFF DHCP trigger).
 *
 * Compiled as a late-init object (wuji_wifi_net.late.o, __GLOBAL__sub_I_wuji_wifi_net.cpp
 * invoked once by wuji_wifi_stage2.cpp before wuji_wifi_net_start()).
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>

#include "wuji_wifi_net.h"
#include "wuji_wifi_stage2.h"

static_assert(sizeof(wuji_apple80211req) == 40U &&
              __builtin_offsetof(wuji_apple80211req, req_data) == 32U,
              "apple80211req ABI");
static_assert(sizeof(wuji_wifi_scan_result) == WUJI_WIFI_SCAN_RESULT_BYTES &&
              __builtin_offsetof(wuji_wifi_scan_result, ssid_length) == 0x60U &&
              __builtin_offsetof(wuji_wifi_scan_result, age_ms) == 0x84U &&
              __builtin_offsetof(wuji_wifi_scan_result, elements) == WUJI_WIFI_SCAN_ELEMENTS_OFF &&
              __builtin_offsetof(wuji_wifi_scan_result, timestamp) == WUJI_WIFI_SCAN_TIMESTAMP_OFF,
              "scan_result 24A446 ABI");
static_assert(sizeof(wuji_wifi_assoc_params) == 0x7CU &&
              __builtin_offsetof(wuji_wifi_assoc_params, key_length) == 0x30U &&
              __builtin_offsetof(wuji_wifi_assoc_params, key_cipher) == 0x34U &&
              __builtin_offsetof(wuji_wifi_assoc_params, key) == 0x3CU,
              "assoc_params ABI");
static_assert(sizeof(wuji_wifi_assoc_req) == 592U &&
              __builtin_offsetof(wuji_wifi_assoc_req, network) == 0x0CU,
              "assoc_req legacy ABI");
static_assert(sizeof(wuji_wifi_assoc_req27) == 656U &&
              __builtin_offsetof(wuji_wifi_assoc_req27, network) == 0x10U,
              "assoc_req 24A446 ABI");
static_assert(sizeof(wuji_wifi_assoc_event27) == 540U &&
              __builtin_offsetof(wuji_wifi_assoc_event27, result) == 0x214U &&
              __builtin_offsetof(wuji_wifi_assoc_event27, has_result) == 0x218U,
              "assoc_event 24A446 ABI");
static_assert(sizeof(wuji_wifi_channels_list) == 4824U, "channels_list ABI");
static_assert(sizeof(wuji_wifi_link_event) == 32U, "link_event ABI");
static_assert(sizeof(wuji_apple80211_uc_hdr) == 8U, "uc_hdr ABI");
static_assert(sizeof(wuji_apple80211_ring_hdr) == 0x30U &&
              __builtin_offsetof(wuji_apple80211_ring_hdr, payload_len) == 0x18U &&
              __builtin_offsetof(wuji_apple80211_ring_hdr, event_code) == 0x1CU &&
              __builtin_offsetof(wuji_apple80211_ring_hdr, ifname) == 0x20U,
              "ring_hdr ABI");

extern "C" int wuji_kev_post(struct kev_msg *) __asm__("_kev_post_msg");

namespace {

/* Apple80211 ioctl request codes (iPadOS 27.0.1 24A446) */
enum {
	kSsid                = 1,
	kAuthType            = 2,
	kCipherKey           = 3,
	kChannel             = 4,
	kPowerSave           = 5,
	kTxPower             = 7,
	kRate                = 8,
	kBssid               = 9,
	kScanReq             = 10,
	kScanResult          = 11,
	kCardCaps            = 12,
	kState               = 13,
	kPhyMode             = 14,
	kOpMode              = 15,
	kRssi                = 16,
	kNoise               = 17,
	kPower               = 19,
	kAssociate           = 20,
	kAssociateResult     = 21,
	kDisassociate        = 22,
	kSupportedChannels   = 27,
	kLocale              = 28,
	kDeauth              = 29,
	kDriverVersion       = 43,
	kHardwareVersion     = 44,
	kRsnIe               = 46,
	kCountryCode         = 51,
	kRadioInfo           = 54,
	kScanReqMultiple     = 86,
	kScanCacheClear      = 90,
	kCurrentNetwork      = 103,
	kChannelsInfo        = 207,
	kHwSupportedChannels = 254,
	kAbortScan           = 382,
};

enum {
	kEvPowerChanged = 1,
	kEvSsidChanged  = 2,
	kEvBssidChanged = 3,
	kEvLinkChanged  = 4,
	kEvAssocDone    = 9,
	kEvScanDone     = 10,
};

enum {
	kAssocPending = 0,
	kAssocOk      = 1,
	kAssocFailed  = 2,
	kAssocTimeout = 9,
	kAssocBadKey  = 21,
};

struct RingMeta {
	uint32_t write_idx;
	uint32_t read_idx;
	uint32_t dropped;
	uint32_t version;
};

static constexpr unsigned kMaxUcClients = 16U;

ifnet_t              gIf = nullptr;
uint8_t              gMac[6];
lck_grp_t           *gLockGrp = nullptr;
lck_mtx_t           *gNetLock = nullptr;
bool                 gStarted = false;
bool                 gPower = true;
bool                 gLinkSuppressed = false;
bool                 gKeyed = false;
bool                 gAssocModern = true;
bool                 gJoinPending = false;
int                  gAssocResult = kAssocPending;
uint32_t             gScanCursor = 0U;
volatile uint32_t    gScanning = 0U;
wuji_wifi_air_state  gAir;
uint64_t             gLinkUpMs = 0ULL;
thread_call_t        gCachedScanCall = nullptr;

/* Batched RX mbuf chain + spare pool */
mbuf_t   gRxHead = nullptr;
mbuf_t   gRxTail = nullptr;
mbuf_t   gRxSpare = nullptr;
uint32_t gRxPendingPkts = 0U;
uint32_t gRxPendingBytes = 0U;
uint32_t gRxFrames = 0U;
uint32_t gRxErrors = 0U;
uint32_t gRxNoBuffer = 0U;
uint32_t gTxFrames = 0U;
uint32_t gTxRefused = 0U;
uint32_t gLoggedMask[8];

/* Forward declaration for IO80211APIUserClient registry */
void pushUcEvent(uint32_t code, const void *payload, uint16_t len);
errno_t ifIoctl(ifnet_t ifp, unsigned long cmd, void *data);

const ifnet_t kKernelRequest = reinterpret_cast<ifnet_t>(static_cast<uintptr_t>(1));

uint64_t continuousNs() {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return ns;
}

uint64_t continuousMs() {
	return continuousNs() / 1000000ULL;
}

void netLog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void netLog(int level, const char *fmt, ...) {
	char line[192];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wuji_wifi_stage2_logf(level, "wifi-net: %s", line);
}

/* ---- Kernel Events (540 B KEV_IEEE80211_CLASS + KEV_DL_LINK_ON/OFF) ---- */

void postEvent(uint32_t code, const void *payload, size_t length) {
	char ifname[16] = "en0";
	struct kev_msg msg;
	memset(&msg, 0, sizeof(msg));
	msg.vendor_code      = KEV_VENDOR_APPLE;
	msg.kev_class        = KEV_IEEE80211_CLASS;
	msg.kev_subclass     = 1;
	msg.event_code       = code;
	msg.dv[0].data_length = sizeof(ifname);
	msg.dv[0].data_ptr    = ifname;
	msg.dv[1].data_length = static_cast<uint32_t>(length);
	msg.dv[1].data_ptr    = const_cast<void *>(payload);
	int rc = wuji_kev_post(&msg);
	if (code != kEvScanDone || rc != 0) {
		netLog(6, "event %u len=%u -> %d", code, static_cast<unsigned>(length), rc);
	}
	if (length <= 1024U) {
		pushUcEvent(code, payload, static_cast<uint16_t>(length));
	}
}

void postLink(bool up) {
	gLinkUpMs = up ? continuousMs() : 0ULL;
	if (!gIf) return;
	ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
	struct {
		struct net_event_data data;
	} payload;
	memset(&payload, 0, sizeof(payload));
	payload.data.if_family = IFNET_FAMILY_ETHERNET;
	payload.data.if_unit   = 0;
	snprintf(payload.data.if_name, sizeof(payload.data.if_name), "en");

	struct kev_msg msg;
	memset(&msg, 0, sizeof(msg));
	msg.vendor_code       = KEV_VENDOR_APPLE;
	msg.kev_class         = KEV_NETWORK_CLASS;
	msg.kev_subclass      = KEV_DL_SUBCLASS;
	msg.event_code        = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
	msg.dv[0].data_length = sizeof(payload);
	msg.dv[0].data_ptr    = &payload;
	(void)wuji_kev_post(&msg);
}

void postLinkDown(bool involuntary, int reason) {
	postLink(false);
	wuji_wifi_link_event ev{};
	ev.down        = 1U;
	ev.involuntary = involuntary ? 1U : 0U;
	ev.reason      = static_cast<uint32_t>(reason);
	postEvent(kEvLinkChanged, &ev, sizeof(ev));
	postEvent(kEvSsidChanged, nullptr, 0U);
	postEvent(kEvBssidChanged, nullptr, 0U);
}

void postAssocResult() {
	if (gAssocModern) {
		wuji_wifi_assoc_event27 ev{};
		ev.result     = static_cast<uint32_t>(gAssocResult);
		ev.has_result = 1U;
		nw_wifi_status cur{};
		nw_wifi_status_get(&cur);
		memcpy(ev.attempts[0], cur.bssid, 6U);
		postEvent(kEvAssocDone, &ev, sizeof(ev));
	} else {
		postEvent(kEvAssocDone, nullptr, 0U);
	}
}

void disconnectUser() {
	bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
	gLinkSuppressed = true;
	gAssocResult    = kAssocFailed;
	nw_wifi_disconnect();
	wuji_wifi_stage2_wake();
	postLinkDown(false, 0);
	if (pending) postAssocResult();
}

int drainDisconnect() {
	disconnectUser();
	for (unsigned waited = 0U; waited < 2000U; waited += 10U) {
		nw_wifi_status cur{};
		nw_wifi_status_get(&cur);
		if (cur.state < NW_STA_AUTH) return 0;
		IOSleep(10);
	}
	netLog(4, "disconnect drain timeout");
	return ETIMEDOUT;
}

void visibleStatus(nw_wifi_status &st) {
	nw_wifi_status_get(&st);
	if (!gPower || gLinkSuppressed) {
		st.state      = NW_STA_IDLE;
		st.ssid_len   = 0U;
		st.freq_mhz   = 0U;
		st.signal_dbm = 0;
		memset(st.ssid, 0, sizeof(st.ssid));
		memset(st.bssid, 0, sizeof(st.bssid));
	}
}

/* ---- Station Callbacks From Ath12kWifi Worker ---- */

void onScanDone() {
	__atomic_store_n(&gScanning, 0U, __ATOMIC_RELEASE);
	gScanCursor = 0U;
	postEvent(kEvScanDone, nullptr, 0U);
}

void cachedScanDoneCb(thread_call_param_t, thread_call_param_t) {
	onScanDone();
}

void onConnectDone(int result) {
	if (!gPower || gLinkSuppressed) return;
	nw_wifi_status snap{};
	nw_wifi_status_get(&snap);
	if (result == NW_RES_OK && snap.state != NW_STA_UP) {
		result = NW_RES_FAILED;
	}
	switch (result) {
	case NW_RES_OK:      gAssocResult = kAssocOk;      break;
	case NW_RES_TIMEOUT: gAssocResult = kAssocTimeout; break;
	case NW_RES_BAD_KEY: gAssocResult = kAssocBadKey;  break;
	default:             gAssocResult = kAssocFailed;  break;
	}
	__atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
	netLog(6, "join result=%d (a80211=%d) state=%u", result, gAssocResult, snap.state);
	if (result == NW_RES_OK) {
		postLink(true);
		wuji_wifi_link_event lev{};
		lev.down  = 0U;
		lev.rssi  = snap.signal_dbm;
		lev.noise = static_cast<uint16_t>(-95);
		lev.snr   = static_cast<uint16_t>(snap.signal_dbm > -95 ? snap.signal_dbm + 95 : 0);
		postEvent(kEvLinkChanged, &lev, sizeof(lev));
		postEvent(kEvSsidChanged, nullptr, 0U);
		postEvent(kEvBssidChanged, nullptr, 0U);
	}
	postAssocResult();
}

void onLinkLost(int reason) {
	if (gLinkSuppressed) return;
	netLog(6, "link lost reason=%d", reason);
	bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
	gAssocResult = kAssocFailed;
	postLinkDown(true, reason);
	if (pending) postAssocResult();
}

/* ---- Batched RX & Zero-Copy TX ---- */

void freeMbufChain(mbuf_t m) {
	while (m) {
		mbuf_t next = mbuf_nextpkt(m);
		mbuf_setnextpkt(m, nullptr);
		mbuf_freem(m);
		m = next;
	}
}

void flushRx() {
	if (!gRxHead || !gIf) return;
	mbuf_t pkts = gRxHead;
	uint32_t count = gRxPendingPkts;
	uint32_t bytes = gRxPendingBytes;
	gRxHead = gRxTail = nullptr;
	gRxPendingPkts  = 0U;
	gRxPendingBytes = 0U;

	struct ifnet_stat_increment_param inc{};
	inc.packets_in = count;
	inc.bytes_in   = bytes;
	errno_t err = ifnet_input(gIf, pkts, &inc);
	if (err != 0) {
		gRxErrors += count;
	} else {
		gRxFrames += count;
	}
}

mbuf_t allocRxMbuf(size_t len) {
	if (len <= 2048U) {
		if (!gRxSpare) {
			unsigned chunks = 1U;
			(void)mbuf_allocpacket_list(16U, MBUF_DONTWAIT, 2048U, &chunks, &gRxSpare);
		}
		if (gRxSpare) {
			mbuf_t m = gRxSpare;
			gRxSpare = mbuf_nextpkt(m);
			mbuf_setnextpkt(m, nullptr);
			return m;
		}
	}
	mbuf_t m = nullptr;
	if (mbuf_allocpacket(MBUF_DONTWAIT, len, nullptr, &m) != 0) return nullptr;
	return m;
}

void onRxPacket(void *ctx, size_t length, nw_packet_reader reader) {
	if (!gIf || length < 14U) return;
	constexpr size_t kAlign = 2U;
	mbuf_t m = allocRxMbuf(length + kAlign);
	if (!m && gRxHead) {
		flushRx();
		m = allocRxMbuf(length + kAlign);
	}
	if (!m) {
		gRxNoBuffer++;
		return;
	}

	/* Shift first segment by 2 bytes so IP header after 14-byte Ethernet header is 4-byte aligned */
	(void)mbuf_adj(m, static_cast<int>(kAlign));
	size_t off = 0U;
	mbuf_t seg = m;
	while (seg && off < length) {
		size_t avail = mbuf_maxlen(seg) - (seg == m ? kAlign : 0U);
		size_t take  = (length - off) < avail ? (length - off) : avail;
		if (reader(ctx, off, mbuf_data(seg), take) != 0) {
			mbuf_freem(m);
			return;
		}
		mbuf_setlen(seg, take);
		off += take;
		seg = mbuf_next(seg);
	}
	if (off < length) {
		mbuf_freem(m);
		gRxErrors++;
		return;
	}
	mbuf_pkthdr_setlen(m, length);
	mbuf_pkthdr_setrcvif(m, gIf);
	mbuf_setnextpkt(m, nullptr);

	if (gRxTail) {
		mbuf_setnextpkt(gRxTail, m);
		gRxTail = m;
	} else {
		gRxHead = gRxTail = m;
	}
	gRxPendingPkts++;
	gRxPendingBytes += static_cast<uint32_t>(length);
	if (gRxPendingPkts >= 64U) {
		flushRx();
	}
}

int linearReader(void *ctx, size_t off, void *dst, size_t len) {
	memcpy(dst, static_cast<const uint8_t *>(ctx) + off, len);
	return 0;
}

void onRxLinear(const uint8_t *eth, size_t len) {
	onRxPacket(const_cast<uint8_t *>(eth), len, linearReader);
}

int mbufReadCb(void *ctx, size_t offset, void *dst, size_t len) {
	return mbuf_copydata(static_cast<mbuf_t>(ctx), offset, len, dst);
}

void mbufReleaseCb(void *ctx) {
	mbuf_freem(static_cast<mbuf_t>(ctx));
}

errno_t ifOutput(ifnet_t, mbuf_t m) {
	size_t len = mbuf_pkthdr_len(m);
	if (len >= 14U && len <= 2000U) {
		if (nw_wifi_tx_packet(m, len, mbufReadCb, mbufReleaseCb) == 0) {
			gTxFrames++;
			if (gIf) ifnet_stat_increment_out(gIf, 1U, static_cast<uint32_t>(len), 0U);
			wuji_wifi_stage2_wake();
			return 0;
		}
		gTxRefused++;
	}
	mbuf_freem(m);
	return 0;
}

void ifEventStub(ifnet_t, const struct kev_msg *) {}

/* ---- Apple80211 Ioctl Helpers & Wire Dispatch ---- */

void fillChannel(wuji_wifi_channel &c, uint32_t mhz) {
	c.version = 1U;
	if (mhz >= 4900U) {
		c.channel = (mhz - 5000U) / 5U;
		c.flags   = 0x02U | 0x10U;
	} else {
		c.channel = (mhz == 2484U) ? 14U : (mhz >= 2407U ? (mhz - 2407U) / 5U : 0U);
		c.flags   = 0x02U | 0x08U;
	}
}

void fillScanResult(wuji_wifi_scan_result &r, const nw_bss_info &b, uint32_t reqBytes) {
	memset(&r, 0, sizeof(r));
	r.version         = 1U;
	fillChannel(r.ch, b.freq_mhz);
	r.noise_known     = 1U;
	r.noise           = -95;
	r.rssi            = b.signal_dbm;
	r.snr             = static_cast<int16_t>(b.signal_dbm + 95);
	r.beacon_interval = b.beacon_int;
	r.capability      = b.caps;
	memcpy(r.bssid, b.bssid, 6U);
	r.ssid_length     = b.ssid_len;
	memcpy(r.ssid, b.ssid, 32U);
	wuji_wifi_scan_result_stamp(&r, b.ie, b.ie_len, b.age_ms, continuousNs(), reqBytes);
}

int copyOut(const wuji_apple80211req &rq, const void *src, size_t size) {
	if (rq.req_len == 0U || rq.req_data == 0ULL) return EINVAL;
	size_t n = rq.req_len < size ? rq.req_len : size;
	if (rq.req_kernel != 0U) {
		memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(rq.req_data)), src, n);
		return 0;
	}
	return copyout(src, static_cast<user_addr_t>(rq.req_data), n);
}

int answerValue(wuji_apple80211req &rq, uint32_t val) {
	if (rq.req_len == 0U || rq.req_data == 0ULL) {
		rq.req_val = static_cast<int32_t>(val);
		return 0;
	}
	const uint32_t w[2] = { 1U, val };
	return copyOut(rq, w, sizeof(w));
}

int answerBytes(wuji_apple80211req &rq, const void *src, uint32_t size) {
	if (rq.req_data == 0ULL) return EINVAL;
	uint32_t n = rq.req_len < size ? rq.req_len : size;
	rq.req_len = size;
	if (rq.req_kernel != 0U) {
		memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(rq.req_data)), src, n);
		return 0;
	}
	return copyout(src, static_cast<user_addr_t>(rq.req_data), n);
}

int copyIn(const wuji_apple80211req &rq, void *dst, size_t size) {
	if (rq.req_data == 0ULL) return EINVAL;
	memset(dst, 0, size);
	size_t n = rq.req_len < size ? rq.req_len : size;
	if (rq.req_kernel != 0U) {
		memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(rq.req_data)), n);
		return 0;
	}
	return copyin(static_cast<user_addr_t>(rq.req_data), dst, n);
}

int copyAssoc(const wuji_apple80211req &rq, wuji_wifi_assoc_params &out) {
	if (rq.req_len != sizeof(wuji_wifi_assoc_req) &&
	    rq.req_len != sizeof(wuji_wifi_assoc_req27)) {
		netLog(4, "unsupported assoc layout %u B", rq.req_len);
		return EINVAL;
	}
	union {
		wuji_wifi_assoc_req   legacy;
		wuji_wifi_assoc_req27 modern;
	} wire;
	int err = copyIn(rq, &wire, sizeof(wire));
	if (err == 0) {
		if (rq.req_len == sizeof(wuji_wifi_assoc_req27)) {
			if (wire.modern.version != 1U) err = EINVAL;
			else out = wire.modern.network;
		} else {
			if (wire.legacy.version != 1U) err = EINVAL;
			else out = wire.legacy.network;
		}
	}
	memset(&wire, 0, sizeof(wire));
	return err;
}

void detectCountry(char cc[3]) {
	cc[0] = 'X'; cc[1] = 'X'; cc[2] = '\0';
	int best = -200;
	nw_bss_info b{};
	int n = nw_wifi_bss_count();
	for (int i = 0; i < n; ++i) {
		if (nw_wifi_bss_get(i, &b) != 0 || b.signal_dbm <= best) continue;
		for (unsigned o = 0U; o + 2U <= b.ie_len && o + 2U + b.ie[o + 1U] <= b.ie_len;
		     o += 2U + b.ie[o + 1U]) {
			if (b.ie[o] == 7U && b.ie[o + 1U] >= 2U &&
			    b.ie[o + 2U] >= 'A' && b.ie[o + 2U] <= 'Z' &&
			    b.ie[o + 3U] >= 'A' && b.ie[o + 3U] <= 'Z') {
				cc[0] = static_cast<char>(b.ie[o + 2U]);
				cc[1] = static_cast<char>(b.ie[o + 3U]);
				best  = b.signal_dbm;
				break;
			}
		}
	}
}

uint32_t mapState(uint32_t s) {
	switch (s) {
	case NW_STA_SCANNING: return 1U;
	case NW_STA_AUTH:     return 2U;
	case NW_STA_ASSOC:
	case NW_STA_KEYS:     return 3U;
	case NW_STA_UP:       return 4U;
	default:              return 0U;
	}
}

int handleApple80211(bool isSet, wuji_apple80211req &rq) {
	nw_wifi_status st{};
	visibleStatus(st);
	const int type = rq.req_type;

	union OutBuf {
		uint8_t                 raw[5120];
		wuji_wifi_channels_list chans;
		wuji_wifi_scan_result   res;
	};
	OutBuf *outp = static_cast<OutBuf *>(IOMallocData(sizeof(OutBuf)));
	if (!outp) return ENOMEM;
	memset(outp, 0, sizeof(OutBuf));
	struct AutoFree {
		OutBuf *p;
		~AutoFree() { IOFreeData(p, sizeof(OutBuf)); }
	} guard{ outp };
	OutBuf &out = *outp;
	uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);

	if (isSet) {
		switch (type) {
		case kPower: {
			uint32_t in[6];
			if (copyIn(rq, in, sizeof(in)) != 0) return EFAULT;
			gPower = (in[2] != 0U);
			netLog(6, "power set %u", in[2]);
			if (!gPower) disconnectUser();
			nw_wifi_power(gPower ? 1 : 0);
			wuji_wifi_stage2_wake();
			postEvent(kEvPowerChanged, nullptr, 0U);
			return 0;
		}
		case kScanReq:
		case kScanReqMultiple: {
			if (!gPower) return ENETDOWN;
			if (gLinkSuppressed) {
				nw_wifi_status cur{};
				nw_wifi_status_get(&cur);
				if (cur.state >= NW_STA_AUTH) return EBUSY;
			}
			uint32_t ssidLen = 0U, scanType = 0U, freqCount = 0U;
			uint32_t mhz[WUJI_WIFI_SCAN_FREQUENCIES_MAX];
			const uint8_t *ssid = nullptr;

			if (type == kScanReq) {
				const uint32_t need = WUJI_WIFI_SCAN_ONE_CH_OFF +
				                      WUJI_WIFI_SCAN_CH_READ_MAX * WUJI_WIFI_SCAN_CH_ENTRY_BYTES;
				if (copyIn(rq, out.raw, need) != 0) return EFAULT;
				memcpy(&ssidLen, out.raw + 16U, 4U);
				ssid = out.raw + 20U;
				memcpy(&scanType, out.raw + 0x34U, 4U);
				uint32_t held = rq.req_len < need ? rq.req_len : need;
				freqCount = wuji_wifi_scan_parse_freqs(out.raw, held,
				    WUJI_WIFI_SCAN_ONE_CH_CNT_OFF, WUJI_WIFI_SCAN_ONE_CH_OFF, mhz);
			} else {
				const uint32_t need = WUJI_WIFI_SCAN_MUL_CH_OFF +
				                      WUJI_WIFI_SCAN_CH_READ_MAX * WUJI_WIFI_SCAN_CH_ENTRY_BYTES;
				if (copyIn(rq, out.raw, need) != 0) return EFAULT;
				uint32_t held = rq.req_len < need ? rq.req_len : need;
				wuji_wifi_scan_multiple names{};
				if (wuji_wifi_scan_multiple_parse(out.raw, held, &names) != 0) return EINVAL;
				freqCount = wuji_wifi_scan_parse_freqs(out.raw, held,
				    WUJI_WIFI_SCAN_MUL_CH_CNT_OFF, WUJI_WIFI_SCAN_MUL_CH_OFF, mhz);
				scanType = names.scan_type;
				wuji_wifi_scan_multiple_target(&names, &ssid, &ssidLen);
			}

			if (scanType == WUJI_WIFI_SCAN_TYPE_CACHED && nw_wifi_bss_count() > 0) {
				gScanCursor = 0U;
				return 0;
			}
			uint64_t now = continuousMs();
			if (st.state != NW_STA_UP) gLinkUpMs = 0ULL;
			else if (gLinkUpMs == 0ULL) gLinkUpMs = now;
			wuji_wifi_link_phase lp = (st.state == NW_STA_UP) ? WUJI_WIFI_LINK_UP
			    : (st.state >= NW_STA_AUTH ? WUJI_WIFI_LINK_JOINING : WUJI_WIFI_LINK_NONE);
			if (!wuji_wifi_scan_on_air(&gAir, lp, now - gLinkUpMs, nw_wifi_bss_count() > 0,
			                           mhz, freqCount, now)) {
				if (!gCachedScanCall) {
					gCachedScanCall = thread_call_allocate(cachedScanDoneCb, nullptr);
				}
				__atomic_store_n(&gScanning, 1U, __ATOMIC_RELEASE);
				gScanCursor = 0U;
				uint64_t dl = 0;
				clock_interval_to_deadline(1500U, kMillisecondScale, &dl);
				if (gCachedScanCall) thread_call_enter_delayed(gCachedScanCall, dl);
				return 0;
			}
			bool merged = (__atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0U);
			__atomic_store_n(&gScanning, 1U, __ATOMIC_RELEASE);
			gScanCursor = 0U;
			const uint8_t *useSsid = (ssid && ssidLen > 0U && ssidLen <= 32U) ? ssid : nullptr;
			size_t useLen = useSsid ? ssidLen : 0U;
			int rc = nw_wifi_scan_frequencies(useSsid, useLen,
			                                  freqCount ? mhz : nullptr, freqCount);
			if (rc != 0) {
				__atomic_store_n(&gScanning, 0U, __ATOMIC_RELEASE);
				return ENETDOWN;
			}
			if (!merged) wuji_wifi_air_mark(&gAir, mhz, freqCount, now);
			wuji_wifi_stage2_wake();
			return 0;
		}
		case kAssociate: {
			wuji_wifi_assoc_params a{};
			struct ClearParams {
				wuji_wifi_assoc_params &p;
				~ClearParams() { memset(&p, 0, sizeof(p)); }
			} clearParams{ a };

			int err = copyAssoc(rq, a);
			if (err != 0) return err;
			if (a.ssid_length == 0U || a.ssid_length > 32U || a.key_length > 64U) return EINVAL;
			if (a.key_length != 0U &&
			    !((a.key_cipher == 6U && a.key_length == 32U) ||
			      (a.key_cipher == 10U && a.key_length >= 8U && a.key_length <= 63U))) {
				return EINVAL;
			}
			if (!gPower) return ENETDOWN;

			nw_wifi_status cur{};
			nw_wifi_status_get(&cur);
			if (cur.state >= NW_STA_AUTH) {
				err = drainDisconnect();
				if (err != 0) return err;
				if (!gPower) return ENETDOWN;
			}

			bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] |
			                 a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0U;
			bool hasKey = a.key_length > 0U;
			char pass[65];
			memset(pass, 0, sizeof(pass));
			size_t passLen = a.key_length;
			if (hasKey) {
				if (a.key_cipher == 6U && a.key_length == 32U) {
					static const char kHex[] = "0123456789abcdef";
					for (unsigned i = 0U; i < 32U; ++i) {
						pass[2U * i]      = kHex[a.key[i] >> 4];
						pass[2U * i + 1U] = kHex[a.key[i] & 0xFU];
					}
					passLen = 64U;
				} else {
					memcpy(pass, a.key, a.key_length);
				}
			}

			gAssocResult    = kAssocPending;
			gAssocModern    = (rq.req_len == sizeof(wuji_wifi_assoc_req27));
			gLinkSuppressed = false;
			gKeyed          = hasKey;
			__atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);

			netLog(6, "join layout=%u ssid_len=%u bssid=%d key_len=%u cipher=%u",
			       rq.req_len, a.ssid_length, hasBssid ? 1 : 0, a.key_length, a.key_cipher);
			int r = nw_wifi_connect(a.ssid, a.ssid_length,
			                        hasBssid ? a.bssid : nullptr,
			                        hasKey ? pass : nullptr, hasKey ? passLen : 0U);
			memset(pass, 0, sizeof(pass));
			if (r == 0) {
				wuji_wifi_stage2_wake();
				return 0;
			}
			gAssocResult = kAssocFailed;
			__atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
			return EINVAL;
		}
		case kDisassociate:
		case kDeauth:
			netLog(6, "disconnect");
			disconnectUser();
			return 0;
		case kScanCacheClear:
		case kLocale:
		case kCountryCode:
		case kPowerSave:
		case kAuthType:
		case kCipherKey:
		case kAbortScan:
			return 0;
		default:
			return EOPNOTSUPP;
		}
	}

	/* GET requests */
	switch (type) {
	case kPower:
		w[0] = 1U; w[1] = 1U; w[2] = (gPower && st.state != NW_STA_OFF) ? 1U : 0U;
		return copyOut(rq, w, 24U);
	case kState:
		return answerValue(rq, gPower ? mapState(st.state) : 0U);
	case kOpMode:
		return answerValue(rq, 1U);
	case kAuthType:
		w[0] = 1U; w[1] = 1U; w[2] = gKeyed ? 0x10U : 0U; w[3] = 0U;
		return copyOut(rq, w, 16U);
	case kPowerSave:
		return answerValue(rq, 0U);
	case kCardCaps:
		wuji_wifi_caps_fill(out.raw);
		return answerBytes(rq, out.raw, WUJI_WIFI_CAPS_BYTES);
	case kPhyMode:
		w[0] = 1U;
		w[1] = 0x7FU; /* a/b/g/n/ac/ax/be */
		w[2] = (st.state == NW_STA_UP) ? 0x08U : 0U;
		return copyOut(rq, w, 12U);
	case kSsid:
		if (st.state < NW_STA_ASSOC) return ENOENT;
		return answerBytes(rq, st.ssid, st.ssid_len);
	case kBssid:
		if (st.state < NW_STA_ASSOC) return ENOENT;
		return answerBytes(rq, st.bssid, 6U);
	case kChannel:
		if (st.state < NW_STA_AUTH) return ENOENT;
		w[0] = 1U;
		fillChannel(*reinterpret_cast<wuji_wifi_channel *>(out.raw + 4U), st.freq_mhz);
		return copyOut(rq, w, 16U);
	case kRssi:
	case kNoise: {
		if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
		uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
		w[0] = 1U; w[1] = 1U; w[2] = 0U;
		for (unsigned i = 3U; i < 13U; ++i) w[i] = v;
		return copyOut(rq, w, 13U * 4U);
	}
	case kRate:
		return answerValue(rq, st.state == NW_STA_UP ? st.tx_rate_100kbps / 10U : 0U);
	case kTxPower:
		return answerValue(rq, 15U);
	case kDriverVersion:
	case kHardwareVersion: {
		const char *s = (type == kDriverVersion) ? "wuji-ath12k-peach 1" : "WCN7860";
		strlcpy(reinterpret_cast<char *>(out.raw), s, 256U);
		return copyOut(rq, out.raw, 256U);
	}
	case kCountryCode: {
		char cc[3];
		detectCountry(cc);
		return answerBytes(rq, cc, 3U);
	}
	case kLocale:
		return answerValue(rq, 0U);
	case kRadioInfo:
		w[0] = 1U; w[1] = 1U;
		return copyOut(rq, w, 16U);
	case kRsnIe: {
		if (st.state < NW_STA_ASSOC) return ENOENT;
		nw_bss_info b{};
		int n = nw_wifi_bss_count();
		for (int i = 0; i < n; ++i) {
			if (nw_wifi_bss_get(i, &b) == 0 && memcmp(b.bssid, st.bssid, 6U) == 0) {
				for (unsigned o = 0U; o + 2U <= b.ie_len && o + 2U + b.ie[o + 1U] <= b.ie_len;
				     o += 2U + b.ie[o + 1U]) {
					if (b.ie[o] == 48U) {
						return answerBytes(rq, b.ie + o, static_cast<uint32_t>(2U + b.ie[o + 1U]));
					}
				}
			}
		}
		return ENOENT;
	}
	case kAssociateResult:
		return answerValue(rq, static_cast<uint32_t>(gAssocResult));
	case kSupportedChannels:
	case kHwSupportedChannels:
	case kChannelsInfo: {
		static const uint16_t kFreqs[] = {
			2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462,
			5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825
		};
		out.chans.version = 1U;
		uint32_t n = 0U;
		for (size_t i = 0U; i < sizeof(kFreqs) / sizeof(kFreqs[0]); ++i) {
			fillChannel(out.chans.list[n], kFreqs[i]);
			out.chans.list[n].flags |= 0x80U;
			++n;
		}
		out.chans.count = n;
		return copyOut(rq, &out.chans, sizeof(out.chans));
	}
	case kScanResult: {
		nw_bss_info b{};
		int count = nw_wifi_bss_count();
		do {
			if (gScanCursor >= static_cast<uint32_t>(count) ||
			    nw_wifi_bss_get(static_cast<int>(gScanCursor), &b) != 0) {
				gScanCursor = 0U;
				return EIO;
			}
			gScanCursor++;
		} while (b.age_ms > WUJI_WIFI_HELD_STALE_MS);
		fillScanResult(out.res, b, rq.req_len);
		return copyOut(rq, &out.res, sizeof(out.res));
	}
	case kCurrentNetwork: {
		if (st.state < NW_STA_ASSOC) return ENOENT;
		nw_bss_info b{};
		int count = nw_wifi_bss_count();
		for (int i = 0; i < count; ++i) {
			if (nw_wifi_bss_get(i, &b) == 0 && memcmp(b.bssid, st.bssid, 6U) == 0) {
				fillScanResult(out.res, b, rq.req_len);
				out.res.rssi = st.signal_dbm;
				out.res.snr  = static_cast<int16_t>(st.signal_dbm > -95 && st.signal_dbm < 0
				                                    ? st.signal_dbm + 95 : 0);
				return copyOut(rq, &out.res, sizeof(out.res));
			}
		}
		return ENOENT;
	}
	default:
		return EOPNOTSUPP;
	}
}

errno_t ifIoctl(ifnet_t ifp, unsigned long cmd, void *data) {
	switch (cmd) {
	case WUJI_SIOCGA80211:
	case WUJI_SIOCSA80211: {
		auto *rq = static_cast<wuji_apple80211req *>(data);
		if (ifp != kKernelRequest) rq->req_kernel = 0U;
		int e = handleApple80211(cmd == WUJI_SIOCSA80211, *rq);
		int t = rq->req_type;
		if (t >= 0 && t < 256 && !(gLoggedMask[t / 32] & (1U << (t % 32)))) {
			gLoggedMask[t / 32] |= (1U << (t % 32));
			netLog(6, "%s type=%d %c len=%u -> %d",
			       ifp == kKernelRequest ? "uc" : "ioctl", t,
			       cmd == WUJI_SIOCSA80211 ? 'S' : 'G', rq->req_len, e);
		}
		return e;
	}
	case SIOCGIFMEDIA: {
		auto *m = static_cast<struct ifmediareq *>(data);
		nw_wifi_status st{};
		visibleStatus(st);
		m->ifm_current = IFM_IEEE80211 | IFM_AUTO;
		m->ifm_mask    = 0;
		m->ifm_status  = IFM_AVALID | (st.state == NW_STA_UP ? IFM_ACTIVE : 0);
		m->ifm_active  = IFM_IEEE80211 | IFM_AUTO;
		m->ifm_count   = 1;
		return 0;
	}
	case SIOCGIFDEVMTU: {
		auto *ifr = static_cast<struct ifreq *>(data);
		ifr->ifr_devmtu.ifdm_current = 1500;
		ifr->ifr_devmtu.ifdm_min     = 68;
		ifr->ifr_devmtu.ifdm_max     = 1500;
		return 0;
	}
	case SIOCSIFFLAGS:
	case SIOCSIFMTU:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
	case SIOCSIFADDR:
	case SIOCDIFADDR:
	case SIOCSIFMEDIA:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

const struct nw_wifi_events kNetEvents = {
	onScanDone,
	onConnectDone,
	onLinkLost,
	onRxLinear,
	flushRx,
	onRxPacket,
	nullptr,
};

}  // namespace

/* ---- Native IOKit Classes (Late-Init Registered via __GLOBAL__sub_I_wuji_wifi_net.cpp) ---- */

class IO80211APIUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IO80211APIUserClient);

private:
	bool                      ringArmed_;
	bool                      hasAsyncRef_;
	uint16_t                  seq_;
	IOBufferMemoryDescriptor *ringMem_;
	IOBufferMemoryDescriptor *metaMem_;
	OSAsyncReference64        asyncRef_;

	void detachClient();
	static IOReturn writeOut(IOExternalMethodArguments *args, const void *src, uint32_t len);
	IOReturn handleIoctl(IOExternalMethodArguments *args, bool isLarge);

public:
	bool initWithTask(task_t task, void *security, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	                             IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	                        IOExternalMethodDispatch *dispatch, OSObject *target,
	                        void *reference) APPLE_KEXT_OVERRIDE;
	void pushEventLocked(uint32_t code, const void *payload, uint16_t len,
	                     uint64_t tsSec, uint64_t tsUsec);
};
OSDefineMetaClassAndStructors(IO80211APIUserClient, IOUserClient);

namespace {
IO80211APIUserClient *gUcClients[kMaxUcClients];

void pushUcEvent(uint32_t code, const void *payload, uint16_t len) {
	if (!gNetLock) return;
	clock_sec_t sec = 0;
	clock_usec_t usec = 0;
	clock_get_calendar_microtime(&sec, &usec);
	lck_mtx_lock(gNetLock);
	for (unsigned i = 0U; i < kMaxUcClients; ++i) {
		if (gUcClients[i]) {
			gUcClients[i]->pushEventLocked(code, payload, len,
			                               static_cast<uint64_t>(sec),
			                               static_cast<uint64_t>(usec));
		}
	}
	lck_mtx_unlock(gNetLock);
}
}  // namespace

bool IO80211APIUserClient::initWithTask(task_t task, void *security, UInt32 type) {
	if (!IOUserClient::initWithTask(task, security, type)) return false;
	ringArmed_   = false;
	hasAsyncRef_ = false;
	seq_         = 0U;
	ringMem_     = nullptr;
	metaMem_     = nullptr;
	memset(asyncRef_, 0, sizeof(asyncRef_));
	return true;
}

bool IO80211APIUserClient::start(IOService *provider) {
	if (!IOUserClient::start(provider)) return false;
	setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
	IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
	                    static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
	ringMem_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts,
	                                                       WUJI_WIFI_UC_RING_SIZE, page_size);
	metaMem_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts,
	                                                       page_size, page_size);
	if (!ringMem_ || !metaMem_ || !ringMem_->getBytesNoCopy() || !metaMem_->getBytesNoCopy()) {
		OSSafeReleaseNULL(ringMem_);
		OSSafeReleaseNULL(metaMem_);
		return false;
	}
	memset(ringMem_->getBytesNoCopy(), 0, WUJI_WIFI_UC_RING_SIZE);
	memset(metaMem_->getBytesNoCopy(), 0, page_size);
	if (gNetLock) {
		lck_mtx_lock(gNetLock);
		for (unsigned i = 0U; i < kMaxUcClients; ++i) {
			if (!gUcClients[i]) { gUcClients[i] = this; break; }
		}
		lck_mtx_unlock(gNetLock);
	}
	return true;
}

void IO80211APIUserClient::detachClient() {
	OSAsyncReference64 oldRef{};
	bool releaseRef = false;
	if (gNetLock) lck_mtx_lock(gNetLock);
	for (unsigned i = 0U; i < kMaxUcClients; ++i) {
		if (gUcClients[i] == this) gUcClients[i] = nullptr;
	}
	ringArmed_ = false;
	if (hasAsyncRef_) {
		memcpy(oldRef, asyncRef_, sizeof(oldRef));
		memset(asyncRef_, 0, sizeof(asyncRef_));
		hasAsyncRef_ = false;
		releaseRef   = true;
	}
	if (gNetLock) lck_mtx_unlock(gNetLock);
	if (releaseRef) releaseAsyncReference64(oldRef);
}

void IO80211APIUserClient::stop(IOService *provider) {
	detachClient();
	IOUserClient::stop(provider);
}

IOReturn IO80211APIUserClient::clientClose() {
	detachClient();
	terminate();
	return kIOReturnSuccess;
}

void IO80211APIUserClient::free() {
	detachClient();
	OSSafeReleaseNULL(ringMem_);
	OSSafeReleaseNULL(metaMem_);
	IOUserClient::free();
}

IOReturn IO80211APIUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                   IOMemoryDescriptor **memory) {
	if (!memory) return kIOReturnBadArgument;
	IOBufferMemoryDescriptor *m = nullptr;
	if (type == 1U) {
		m = ringMem_;
		if (options) *options = kIOMapReadOnly;
	} else if (type == 2U) {
		m = metaMem_;
		if (options) *options = 0;
	} else {
		return kIOReturnBadArgument;
	}
	if (!m) return kIOReturnNoMemory;
	m->retain();
	*memory = m;
	return kIOReturnSuccess;
}

void IO80211APIUserClient::pushEventLocked(uint32_t code, const void *payload, uint16_t len,
                                           uint64_t tsSec, uint64_t tsUsec) {
	if (!ringArmed_ || !ringMem_ || !metaMem_) return;
	uint8_t *ring  = static_cast<uint8_t *>(ringMem_->getBytesNoCopy());
	auto    *meta  = static_cast<RingMeta *>(metaMem_->getBytesNoCopy());
	if (!ring || !meta) return;

	uint32_t recSize = static_cast<uint32_t>((sizeof(wuji_apple80211_ring_hdr) + len + 7U) & ~7U);
	if (recSize > WUJI_WIFI_UC_RING_SIZE / 2U) {
		meta->dropped++;
		return;
	}
	uint32_t wr = meta->write_idx % WUJI_WIFI_UC_RING_SIZE;
	if (wr + recSize > WUJI_WIFI_UC_RING_SIZE) {
		wr = 0U;
	}
	wuji_apple80211_ring_hdr hdr{};
	hdr.ts_sec      = tsSec;
	hdr.ts_usec     = tsUsec;
	hdr.seq         = ++seq_;
	hdr.payload_len = len;
	hdr.event_code  = code;
	strlcpy(hdr.ifname, "en0", sizeof(hdr.ifname));
	memcpy(ring + wr, &hdr, sizeof(hdr));
	if (payload && len > 0U) {
		memcpy(ring + wr + sizeof(hdr), payload, len);
	}
	__atomic_store_n(&meta->write_idx, wr + recSize, __ATOMIC_RELEASE);
	if (hasAsyncRef_) {
		(void)sendAsyncResult64WithOptions(asyncRef_, kIOReturnSuccess, nullptr, 0U,
		                                   kIOUserNotifyOptionCanDrop);
	}
}

IOReturn IO80211APIUserClient::writeOut(IOExternalMethodArguments *args, const void *src, uint32_t len) {
	if (args->structureOutputDescriptor) {
		uint32_t cap = static_cast<uint32_t>(args->structureOutputDescriptor->getLength());
		uint32_t n   = len < cap ? len : cap;
		IOReturn pr  = args->structureOutputDescriptor->prepare(kIODirectionIn);
		if (pr != kIOReturnSuccess) return pr;
		IOByteCount put = n ? args->structureOutputDescriptor->writeBytes(0, src, n) : 0;
		args->structureOutputDescriptor->complete(kIODirectionIn);
		if (put < n) return kIOReturnError;
		args->structureOutputDescriptorSize = n;
		return kIOReturnSuccess;
	}
	if (args->structureOutput) {
		uint32_t n = len < args->structureOutputSize ? len : args->structureOutputSize;
		if (n) memcpy(args->structureOutput, src, n);
		args->structureOutputSize = n;
	}
	return kIOReturnSuccess;
}

IOReturn IO80211APIUserClient::handleIoctl(IOExternalMethodArguments *args, bool isLarge) {
	const uint32_t maxInline = isLarge ? WUJI_WIFI_UC_INLINE_LARGE : WUJI_WIFI_UC_INLINE_SMALL;
	const uint32_t reqOff    = static_cast<uint32_t>(sizeof(wuji_apple80211_uc_hdr)) + maxInline;
	const uint32_t minInLen  = reqOff + static_cast<uint32_t>(sizeof(wuji_apple80211req));

	IOMemoryDescriptor *inDesc = args->structureInputDescriptor;
	const uint8_t *inPtr = static_cast<const uint8_t *>(args->structureInput);
	bool descPrepared = false;
	struct AutoComplete {
		IOMemoryDescriptor *d;
		bool *prep;
		~AutoComplete() { if (d && *prep) d->complete(kIODirectionOut); }
	} completeGuard{ inDesc, &descPrepared };

	if (inDesc) {
		if (inDesc->getLength() < minInLen) return kIOReturnBadArgument;
		IOReturn pr = inDesc->prepare(kIODirectionOut);
		if (pr != kIOReturnSuccess) return pr;
		descPrepared = true;
	} else if (!inPtr || args->structureInputSize < minInLen) {
		return kIOReturnBadArgument;
	}

	auto readIn = [inDesc, inPtr](uint32_t off, void *dst, uint32_t len) -> bool {
		if (len == 0U) return true;
		if (inDesc) return inDesc->readBytes(off, dst, len) == len;
		memcpy(dst, inPtr + off, len);
		return true;
	};

	wuji_apple80211_uc_hdr hdr{};
	wuji_apple80211req rq{};
	if (!readIn(0U, &hdr, sizeof(hdr)) || !readIn(reqOff, &rq, sizeof(rq))) {
		return kIOReturnBadArgument;
	}
	if (hdr.ioctl_cmd != WUJI_SIOCGA80211 && hdr.ioctl_cmd != WUJI_SIOCSA80211) {
		return kIOReturnBadArgument;
	}
	bool isSet = (hdr.ioctl_cmd == WUJI_SIOCSA80211);
	uint32_t outCap = args->structureOutputDescriptor
	    ? static_cast<uint32_t>(args->structureOutputDescriptor->getLength())
	    : args->structureOutputSize;

	rq.req_kernel = 1U;
	bool isScalarGet = (!isSet) && (hdr.data_len == 0U) && (rq.req_len == 0U) && (outCap == 4U);
	uint32_t eff = 0U;
	if (!isScalarGet) {
		eff = isSet ? (rq.req_len ? rq.req_len : hdr.data_len)
		            : (rq.req_len ? rq.req_len : (hdr.data_len ? hdr.data_len : outCap));
		if (eff > maxInline) eff = maxInline;
	}

	uint8_t *buf = nullptr;
	struct AutoFree {
		uint8_t *p;
		uint32_t sz;
		~AutoFree() { if (p && sz) IOFreeData(p, sz); }
	} bufGuard{ nullptr, 0U };

	if (eff > 0U) {
		buf = static_cast<uint8_t *>(IOMallocData(eff));
		if (!buf) return kIOReturnNoMemory;
		bufGuard.p  = buf;
		bufGuard.sz = eff;
		memset(buf, 0, eff);
		uint32_t copyLen = isSet ? eff : (hdr.data_len < eff ? hdr.data_len : eff);
		if (copyLen > 0U && !readIn(static_cast<uint32_t>(sizeof(hdr)), buf, copyLen)) {
			return kIOReturnBadArgument;
		}
		rq.req_len  = eff;
		rq.req_data = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(buf));
	} else {
		rq.req_len  = 0U;
		rq.req_data = 0ULL;
	}

	if (descPrepared) {
		inDesc->complete(kIODirectionOut);
		descPrepared = false;
	}

	int e = ifIoctl(kKernelRequest, hdr.ioctl_cmd, &rq);
	if (e != 0) return static_cast<IOReturn>(e);
	if (isScalarGet) {
		int32_t v = rq.req_val;
		return writeOut(args, &v, sizeof(v));
	}
	if (outCap > 0U && buf && eff > 0U) {
		uint32_t n = rq.req_len ? rq.req_len : outCap;
		if (n > eff) n = eff;
		if (n > outCap) n = outCap;
		return writeOut(args, buf, n);
	}
	return kIOReturnSuccess;
}

IOReturn IO80211APIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *, OSObject *, void *) {
	if (!args) return kIOReturnBadArgument;
	switch (selector) {
	case 0U:
		return handleIoctl(args, false);
	case 1U: {
		const uint8_t one = 1U;
		return writeOut(args, &one, sizeof(one));
	}
	case 2U: {
		if (args->asyncWakePort == MACH_PORT_NULL || !args->asyncReference || args->asyncReferenceCount < 1U) {
			return kIOReturnBadArgument;
		}
		OSAsyncReference64 oldRef{};
		bool releaseOld = false;
		if (gNetLock) lck_mtx_lock(gNetLock);
		if (hasAsyncRef_) {
			memcpy(oldRef, asyncRef_, sizeof(oldRef));
			releaseOld = true;
		}
		memset(asyncRef_, 0, sizeof(asyncRef_));
		uint32_t cnt = args->asyncReferenceCount < kOSAsyncRef64Count
		    ? args->asyncReferenceCount : kOSAsyncRef64Count;
		memcpy(asyncRef_, args->asyncReference, cnt * sizeof(io_user_reference_t));
		hasAsyncRef_ = true;
		ringArmed_   = true;
		if (gNetLock) lck_mtx_unlock(gNetLock);
		if (releaseOld) releaseAsyncReference64(oldRef);
		return kIOReturnSuccess;
	}
	case 3U:
		if (gNetLock) lck_mtx_lock(gNetLock);
		ringArmed_ = true;
		if (gNetLock) lck_mtx_unlock(gNetLock);
		return kIOReturnSuccess;
	case 5U: {
		const uint8_t one = 1U;
		return writeOut(args, &one, sizeof(one));
	}
	case 6U:
		return handleIoctl(args, true);
	case 7U: {
		const uint8_t zero = 0U;
		return writeOut(args, &zero, sizeof(zero));
	}
	default:
		return kIOReturnUnsupported;
	}
}

class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);

class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface); };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class IO80211Interface : public IONetworkInterface {
	OSDeclareDefaultStructors(IO80211Interface);
public:
	IOReturn newUserClient(task_t task, void *security, UInt32 type,
	                       OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
		if (!handler) return kIOReturnBadArgument;
		IO80211APIUserClient *client = OSTypeAlloc(IO80211APIUserClient);
		if (!client || !client->initWithTask(task, security, type)) {
			OSSafeReleaseNULL(client);
			return kIOReturnNoMemory;
		}
		if (!client->attach(this)) { client->release(); return kIOReturnError; }
		if (!client->start(this))  { client->detach(this); client->release(); return kIOReturnError; }
		*handler = client;
		return kIOReturnSuccess;
	}
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

class IONetworkStackUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IONetworkStackUserClient);
public:
	IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
	IOReturn clientClose() APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

class IONetworkStack : public IOService {
	OSDeclareDefaultStructors(IONetworkStack);
public:
	IOReturn newUserClient(task_t task, void *security, UInt32 type,
	                       OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
		if (!handler) return kIOReturnBadArgument;
		IONetworkStackUserClient *client = OSTypeAlloc(IONetworkStackUserClient);
		if (!client || !client->initWithTask(task, security, type)) {
			OSSafeReleaseNULL(client);
			return kIOReturnNoMemory;
		}
		if (!client->attach(this)) { client->release(); return kIOReturnError; }
		if (!client->start(this))  { client->detach(this); client->release(); return kIOReturnError; }
		*handler = client;
		return kIOReturnSuccess;
	}
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

namespace {

IOService *publishService(IOService *svc, IOService *provider, const char *name) {
	if (!svc || !provider || !svc->attach(provider)) {
		OSSafeReleaseNULL(svc);
		return nullptr;
	}
	svc->setName(name);
	if (!svc->start(provider)) {
		svc->detach(provider);
		svc->release();
		return nullptr;
	}
	svc->registerService();
	return svc;
}

void publishRegistry(const char *ifname) {
	IOService *platform = IOService::getPlatform();
	if (!platform) return;

	if (IONetworkStack *stack = OSTypeAlloc(IONetworkStack)) {
		if (!stack->init() || !publishService(stack, platform, "IONetworkStack")) {
			netLog(3, "IONetworkStack failed to start");
		} else {
			stack->release();
		}
	}

	IO80211Controller *ctrl = OSTypeAlloc(IO80211Controller);
	IO80211Interface  *wlan = OSTypeAlloc(IO80211Interface);
	if (!ctrl || !wlan || !ctrl->init() || !wlan->init()) {
		OSSafeReleaseNULL(ctrl);
		OSSafeReleaseNULL(wlan);
		netLog(3, "failed to allocate IO80211 registry objects");
		return;
	}

	if (OSData *macData = OSData::withBytes(gMac, 6U)) {
		ctrl->setProperty("IOMACAddress", macData);
		wlan->setProperty("IOMACAddress", macData);
		macData->release();
	}
	ctrl->setProperty("IOBuiltin", kOSBooleanTrue);
	ctrl = static_cast<IO80211Controller *>(publishService(ctrl, platform, "WujiWLANController"));
	if (!ctrl) {
		wlan->release();
		netLog(3, "WujiWLANController failed to start");
		return;
	}

	wlan->setProperty("IOInterfaceName", ifname);
	wlan->setProperty("BSD Name", ifname);
	wlan->setProperty("IOInterfaceNamePrefix", "en");
	if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32U)) {
		wlan->setProperty("IOInterfaceType", n);
		n->release();
	}
	if (OSNumber *n = OSNumber::withNumber(0ULL, 32U)) {
		wlan->setProperty("IOInterfaceUnit", n);
		n->release();
	}
	wlan->setProperty("IOBuiltin", kOSBooleanTrue);
	wlan->setProperty("IOPrimaryInterface", kOSBooleanTrue);
	wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
	wlan->setProperty("IOUserClientClass", "IO80211APIUserClient");
	wlan->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);

	if (!publishService(wlan, ctrl, "WujiWLAN")) {
		netLog(3, "WujiWLAN failed to start");
	} else {
		wlan->release();
	}
	ctrl->release();
}

}  // namespace

extern "C" {

void wuji_wifi_net_start(const uint8_t mac[6]) {
	if (gStarted || !mac) return;
	memcpy(gMac, mac, 6U);
	if (!gLockGrp) gLockGrp = lck_grp_alloc_init("wuji-wifi-net", LCK_GRP_ATTR_NULL);
	if (!gNetLock && gLockGrp) gNetLock = lck_mtx_alloc_init(gLockGrp, LCK_ATTR_NULL);
	if (gIf != nullptr) {
		ifnet_set_lladdr(gIf, gMac, 6U);
		ifnet_set_flags(gIf, IFF_UP, IFF_UP);
		nw_wifi_set_events(&kNetEvents);
		gStarted = true;
		netLog(6, "en0 resumed MAC=%02x:%02x:%02x:%02x:%02x:%02x",
		       gMac[0], gMac[1], gMac[2], gMac[3], gMac[4], gMac[5]);
		return;
	}

	struct ifnet_init_eparams p;
	memset(&p, 0, sizeof(p));
	p.ver        = IFNET_INIT_CURRENT_VERSION;
	p.len        = sizeof(p);
	p.flags      = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
	p.name       = "en";
	p.unit       = 0;
	p.family     = IFNET_FAMILY_ETHERNET;
	p.subfamily  = IFNET_SUBFAMILY_WIFI;
	p.type       = IFT_ETHER;
	p.output     = ifOutput;
	p.demux      = ether_demux;
	p.add_proto  = ether_add_proto;
	p.del_proto  = ether_del_proto;
	p.check_multi = ether_check_multi;
	p.framer     = ether_frameout;
	p.ioctl      = ifIoctl;
	p.event      = ifEventStub;
	static const uint8_t kBcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	p.broadcast_addr = kBcast;
	p.broadcast_len  = 6U;

	ifnet_t ifp = nullptr;
	errno_t e = ifnet_allocate_extended(&p, &ifp);
	if (e != 0 || !ifp) {
		netLog(3, "ifnet_allocate_extended failed: %d", e);
		return;
	}
	ifnet_set_mtu(ifp, 1500U);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xFFFF);
	ifnet_set_baudrate(ifp, 2400000000ULL);
	ifnet_set_hdrlen(ifp, 14U);
	ifnet_set_addrlen(ifp, 6U);
	ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);

	e = ifnet_attach(ifp, nullptr);
	if (e != 0) {
		netLog(3, "ifnet_attach failed: %d", e);
		ifnet_release(ifp);
		return;
	}
	ifnet_set_lladdr(ifp, gMac, 6U);
	(void)bpf_attach(ifp, DLT_EN10MB, 14U, nullptr, nullptr);
	gIf = ifp;
	ifnet_set_flags(ifp, IFF_UP, IFF_UP);

	nw_wifi_set_events(&kNetEvents);
	publishRegistry("en0");
	gStarted = true;
	netLog(6, "en0 up MAC=%02x:%02x:%02x:%02x:%02x:%02x",
	       gMac[0], gMac[1], gMac[2], gMac[3], gMac[4], gMac[5]);
}

void wuji_wifi_net_stop(void) {
	if (!gStarted) return;
	gStarted = false;
	if (gCachedScanCall) {
		thread_call_cancel(gCachedScanCall);
	}
	postLink(false);
	freeMbufChain(gRxHead);
	gRxHead = gRxTail = nullptr;
	freeMbufChain(gRxSpare);
	gRxSpare = nullptr;
}

size_t wuji_wifi_net_format_status(char *buf, size_t len) {
	if (!buf || len == 0U) return 0U;
	nw_wifi_status st{};
	visibleStatus(st);
	int r = snprintf(buf, len,
	    "\r\n[wuji-wifi-net] up=%d state=%u rssi=%d freq=%u rx=%u(err=%u,nobuf=%u) tx=%u(drop=%u)\r\n",
	    gStarted ? 1 : 0, st.state, st.signal_dbm, st.freq_mhz,
	    gRxFrames, gRxErrors, gRxNoBuffer, gTxFrames, gTxRefused);
	return (r > 0) ? (static_cast<size_t>(r) < len ? static_cast<size_t>(r) : len - 1U) : 0U;
}

}  // extern "C"
