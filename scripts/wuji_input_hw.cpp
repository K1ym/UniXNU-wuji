// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850 / TB324ZC) Goodix GT9976N SPI touch + physical button hardware driver (r29 zero-lockup).
// All physical addresses, GPIO numbers, and power rails verified from stock TB324ZC Canoe v2 DTB + DTBO[35].
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include "wuji_goodix_proto.h"
extern "C" {
#include "GeniSpi.h"
}

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void wuji_hid_input_static_init(void) __asm__("__GLOBAL__sub_I_wuji_hid_input.cpp");
extern "C" IOService *wuji_hid_input_allocate(void);
extern "C" IOReturn wuji_hid_input_send_touch(IOService *svc, const uint8_t report[WUJI_HID_TOUCH_RPT_LEN]);
extern "C" IOReturn wuji_hid_input_send_buttons(IOService *svc, const uint8_t report[WUJI_HID_BUTTON_RPT_LEN]);

/* --- Verified TB324ZC / SM8850 (Canoe v2 DTB #8 + DTBO #35) Physical Hardware Map --- */
static constexpr uint64_t kTlmmBase         = 0x0F100000ULL; /* Live-verified; NEVER touch 0x0F000000! */
static constexpr uint64_t kTlmmSize         = 0x00102000ULL;
static constexpr uint32_t kTlmmPinStride    = 0x1000U;

static constexpr uint32_t kGpioTouchRst     = 7U;
static constexpr uint32_t kGpioSpiMiso      = 48U;
static constexpr uint32_t kGpioSpiMosi      = 49U;
static constexpr uint32_t kGpioSpiClk       = 50U;
static constexpr uint32_t kGpioSpiCs        = 51U;
static constexpr uint32_t kGpioVolUp        = 101U; /* Active-low */
static constexpr uint32_t kGpioTouchIrq     = 158U; /* Falling-edge / active-low */

/* QUPv3 SE19 (opt-in ONLY via boot-arg wuji-touch-geni=1; unclocked access hangs SM8850 NoC!) */
static constexpr uint64_t kQupSe19Base      = 0x01A80000ULL;
static constexpr uint64_t kQupSe19Size      = 0x00004000ULL;

/* aop_cmd_db_region@81c60000 (no-map DRAM) & apps_rsc@18900000 drv-2 (tcs-offset 0xd00, distance 0x2a0) */
static constexpr uint64_t kCmdDbBase        = 0x81C60000ULL;
static constexpr uint64_t kCmdDbSize        = 0x00020000ULL;
static constexpr uint64_t kAppsRscDrv2Base  = 0x18920000ULL;
static constexpr uint64_t kAppsRscDrv2Size  = 0x00010000ULL;
static constexpr uint32_t kAppsRscTcsOff    = 0x0D00U;

/* arbiter@c400000 (qcom,canoe-spmi-pmic-arb, qcom,ee=0) & spmi@c426000 (spmi0) */
static constexpr uint64_t kSpmiChnlMapBase  = 0x0C403000ULL;
static constexpr uint64_t kSpmiChnlMapSize  = 0x00008000ULL;
static constexpr uint64_t kSpmi0OwnerBase   = 0x0C42A000ULL;
static constexpr uint64_t kSpmi0OwnerSize   = 0x00008000ULL;
static constexpr uint64_t kSpmiObsrvrBase   = 0x0C4C0000ULL;
static constexpr uint64_t kSpmiChnlsBase    = 0x0C900000ULL;
static constexpr uint32_t kSpmiMaxChannels  = 1024U; /* 1024 * 0x1000 == 0x400000 (DTB reg size) */

static constexpr uint8_t  kPmk8850Sid       = 0U;
static constexpr uint8_t  kPonHlosPid       = 0x13U;
static constexpr uint8_t  kPmh0110Sid       = 8U;
static constexpr uint8_t  kPmh0110Gpio8Pid  = 0x8FU; /* pmh0110@8 pinctrl@8800 + 7*0x100 */

enum WujiBusMode {
	kBusNone = 0,
	kBusGeniFifo = 1,
	kBusGpioSpi = 2,
};

struct WujiInputState {
	IOMemoryMap *tlmmMap;
	volatile uint8_t *tlmm;
	IOMemoryMap *se19Map;
	volatile uint8_t *se19;
	IOMemoryMap *ponObsMap;
	volatile uint8_t *ponObs; /* Published with __ATOMIC_RELEASE only after S6 test read passes */

	WujiBusMode busMode;
	struct geni_spi geni;
	bool linkOk;
	uint8_t chipReady; /* Published with __ATOMIC_RELEASE after handshake completes */
	bool thpMode;
	bool swapXy;
	bool invertX;
	bool invertY;

	struct wuji_goodix_version ver;
	struct wuji_goodix_ic_info ic;
	struct wuji_thp_tracker thp;
	struct wuji_btn_debouncer btnDeb;

	IOService *hidSvc; /* Published with __ATOMIC_RELEASE in S1 */
	thread_call_t pollCall;
	uint16_t scanTime;
	uint8_t prevTouchCnt;
	bool hadTouch;

	uint8_t spiTx[280];
	uint8_t spiRx[280];
	uint8_t thpBuf[4096];

	volatile uint32_t tchFrames;
	volatile uint32_t tchActive;
	volatile uint32_t btnEvents;
	volatile uint32_t started;
};

static WujiInputState gIn;

/* --- MMIO & Physical Mapping Helpers --- */
static inline uint32_t
mmio_rd32(volatile uint8_t *base, uint32_t off)
{
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void
mmio_wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static IOMemoryMap *
map_phys_opts(uint64_t phys, uint64_t size, IOOptionBits opts, volatile uint8_t **out_va)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
	if (!md) return nullptr;
	IOMemoryMap *map = md->map(opts);
	md->release();
	if (!map) return nullptr;
	*out_va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
	return map;
}

static IOMemoryMap *
map_phys_nc(uint64_t phys, uint64_t size, volatile uint8_t **out_va)
{
	return map_phys_opts(phys, size, kIOMapAnywhere | kIOMapInhibitCache, out_va);
}

static IOMemoryMap *
map_phys_dram_nc(uint64_t phys, uint64_t size, volatile uint8_t **out_va)
{
	return map_phys_opts(phys, size, kIOMapAnywhere | kIOMapWriteCombineCache, out_va);
}

/* --- TLMM GPIO helpers (0x0F100000, stride 0x1000) --- */
static void
tlmm_config_gpio(uint32_t pin, bool output, uint32_t pull, uint32_t drv_str)
{
	if (!gIn.tlmm || pin >= 256U) return;
	uint32_t cfg = (pull & 3U) | ((drv_str & 7U) << 6) | (output ? (1U << 9) : 0U);
	mmio_wr32(gIn.tlmm, pin * kTlmmPinStride + 0x0U, cfg);
}

static inline void
tlmm_set_out(uint32_t pin, bool high)
{
	if (!gIn.tlmm || pin >= 256U) return;
	mmio_wr32(gIn.tlmm, pin * kTlmmPinStride + 0x4U, high ? 2U : 0U);
}

static inline bool
tlmm_get_in(uint32_t pin)
{
	if (!gIn.tlmm || pin >= 256U) return true;
	return (mmio_rd32(gIn.tlmm, pin * kTlmmPinStride + 0x4U) & 1U) != 0U;
}

/* --- RPMh cmd-db (0x81C60000 no-map DRAM, aligned 32-bit reads) + apps_rsc DRV2 (0x18920000) --- */
static uint32_t
cmd_db_find_vrm(const char *res_name)
{
	volatile uint8_t *db = nullptr;
	IOMemoryMap *map = map_phys_dram_nc(kCmdDbBase, kCmdDbSize, &db);
	if (!map) return 0;

	uint32_t found = 0;
	uint32_t magic = mmio_rd32(db, 4U);
	if (magic == 0x0C0330DBU) {
		for (uint32_t r = 0; r < 8U && !found; r++) {
			uint32_t r_off = 16U + r * 24U;
			uint32_t w0 = mmio_rd32(db, r_off);
			uint32_t w1 = mmio_rd32(db, r_off + 4U);
			uint16_t slv_id = (uint16_t)(w0 & 0xFFFFU);
			uint16_t hdr_off = (uint16_t)((w0 >> 16) & 0xFFFFU);
			uint16_t cnt = (uint16_t)((w1 >> 16) & 0xFFFFU);
			if (slv_id != 3U || cnt == 0U || cnt > 256U) continue;
			uint32_t base = 16U + 8U * 24U + hdr_off;
			for (uint32_t e = 0; e < cnt; e++) {
				uint32_t e_off = base + e * 24U;
				if (e_off + 24U > kCmdDbSize) break;
				uint32_t nw0 = mmio_rd32(db, e_off);
				uint32_t nw1 = mmio_rd32(db, e_off + 4U);
				char name[9];
				name[0] = (char)(nw0 & 0xFFU);
				name[1] = (char)((nw0 >> 8) & 0xFFU);
				name[2] = (char)((nw0 >> 16) & 0xFFU);
				name[3] = (char)((nw0 >> 24) & 0xFFU);
				name[4] = (char)(nw1 & 0xFFU);
				name[5] = (char)((nw1 >> 8) & 0xFFU);
				name[6] = (char)((nw1 >> 16) & 0xFFU);
				name[7] = (char)((nw1 >> 24) & 0xFFU);
				name[8] = '\0';
				if (strcmp(name, res_name) == 0) {
					found = mmio_rd32(db, e_off + 12U);
					break;
				}
			}
		}
	}
	map->release();
	return found;
}

static bool
rpmh_vote_vrm(uint32_t vrm_addr, uint32_t mv, uint32_t enable, uint32_t mode)
{
	if (!vrm_addr) return false;
	volatile uint8_t *rsc = nullptr;
	IOMemoryMap *map = map_phys_nc(kAppsRscDrv2Base, kAppsRscDrv2Size, &rsc);
	if (!map) return false;

	bool ok = false;
	/* RPMh RSC v3 (qcom,tcs-offset=0xd00, Active TCS 0):
	 * +0x08 IRQ_CLEAR, +0x14 CONTROL, +0x18 STATUS (bit 0 = idle), +0x1C CMD_ENABLE, +0x30+i*0x14 CMDn */
	uint32_t tcs = kAppsRscTcsOff;
	for (unsigned i = 0; i < 2000U; i++) {
		if (mmio_rd32(rsc, tcs + 0x18U) & 1U) { ok = true; break; }
		IODelay(1);
	}
	if (ok) {
		const uint32_t addrs[3] = { vrm_addr + 0x0U, vrm_addr + 0x4U, vrm_addr + 0x8U };
		const uint32_t datas[3] = { mv, enable, mode };
		mmio_wr32(rsc, tcs + 0x08U, 1U); /* IRQ clear for TCS 0 */
		for (uint32_t i = 0; i < 3U; i++) {
			mmio_wr32(rsc, tcs + 0x30U + i * 0x14U, 0x01010008U); /* write + resp, len 8 */
			mmio_wr32(rsc, tcs + 0x34U + i * 0x14U, addrs[i]);
			mmio_wr32(rsc, tcs + 0x38U + i * 0x14U, datas[i]);
		}
		mmio_wr32(rsc, tcs + 0x1CU, 0x7U); /* enable cmds 0..2 */
		uint32_t ctrl = mmio_rd32(rsc, tcs + 0x14U) | (1U << 16);
		mmio_wr32(rsc, tcs + 0x14U, ctrl);
		mmio_wr32(rsc, tcs + 0x14U, ctrl | (1U << 24)); /* trigger */
		ok = false;
		for (unsigned i = 0; i < 5000U; i++) {
			if (mmio_rd32(rsc, tcs + 0x18U) & 1U) { ok = true; break; }
			IODelay(1);
		}
	}
	map->release();
	return ok;
}

/* --- SPMI0 PMIC Arbiter v7 helpers (arbiter@c400000, spmi@c426000, qcom,ee=0) --- */
static int
spmi_find_channel(uint8_t sid, uint8_t pid, uint32_t *owner_out)
{
	volatile uint8_t *cmap = nullptr;
	volatile uint8_t *own = nullptr;
	IOMemoryMap *mMap = map_phys_nc(kSpmiChnlMapBase, kSpmiChnlMapSize, &cmap);
	if (!mMap) return -1;
	IOMemoryMap *oMap = map_phys_nc(kSpmi0OwnerBase, kSpmi0OwnerSize, &own);

	int found = -1;
	uint32_t target_v7 = ((uint32_t)sid << 16) | ((uint32_t)pid << 8);
	uint32_t target_v5 = ((uint32_t)sid << 8) | (uint32_t)pid;
	for (uint32_t ch = 0; ch < kSpmiMaxChannels; ch++) {
		uint32_t v = mmio_rd32(cmap, ch * 4U);
		if ((v & 0x000FFF00U) == target_v7 || (v & 0x0000FFFFU) == target_v5) {
			if (owner_out) {
				*owner_out = oMap ? (mmio_rd32(own, ch * 4U) & 0x7U) : 0xFFU;
			}
			found = (int)ch;
			break;
		}
	}
	if (oMap) oMap->release();
	mMap->release();
	return found;
}

static bool
spmi_obs_read1(volatile uint8_t *ch_va, uint8_t reg_off, uint8_t *val_out)
{
	if (!ch_va || !val_out) return false;
	uint32_t cmd = (1U << 27) | ((uint32_t)reg_off << 4) | 0U; /* EXT_REG_READL, 1 byte */
	mmio_wr32(ch_va, 0x00U, cmd);
	for (unsigned i = 0; i < 2000U; i++) {
		uint32_t st = mmio_rd32(ch_va, 0x08U);
		if (st & 1U) {
			if ((st & 0xFF00U) != 0U) return false;
			*val_out = (uint8_t)(mmio_rd32(ch_va, 0x18U) & 0xFFU);
			return true;
		}
		IODelay(1);
	}
	return false;
}

static bool
spmi_chnl_write1(volatile uint8_t *ch_va, uint8_t reg_off, uint8_t val)
{
	if (!ch_va) return false;
	mmio_wr32(ch_va, 0x10U, (uint32_t)val);
	uint32_t cmd = (0U << 27) | ((uint32_t)reg_off << 4) | 0U; /* EXT_REG_WRITEL, 1 byte */
	mmio_wr32(ch_va, 0x00U, cmd);
	for (unsigned i = 0; i < 2000U; i++) {
		uint32_t st = mmio_rd32(ch_va, 0x08U);
		if (st & 1U) {
			return (st & 0xFF00U) == 0U;
		}
		IODelay(1);
	}
	return false;
}

static bool
pmic_enable_touch_avdd(void)
{
	uint32_t owner = 0xFFU;
	int ch = spmi_find_channel(kPmh0110Sid, kPmh0110Gpio8Pid, &owner);
	if (ch < 0 || (uint32_t)ch >= kSpmiMaxChannels || owner != 0U) {
		return false;
	}
	volatile uint8_t *va = nullptr;
	IOMemoryMap *m = map_phys_nc(kSpmiChnlsBase + (uint64_t)ch * 0x1000ULL, 0x1000ULL, &va);
	if (!m) return false;
	/* PMIC7 GPIO: MODE_CTL(+0x40)=0x10 (digital output), DIG_VIN_CTL(+0x41)=0x01 (power-source 1),
	 * DIG_PULL_CTL(+0x42)=0x05 (no pull), DIG_OUT_SRC_CTL(+0x44)=0x80 (high), EN_CTL(+0x46)=0x80 (enable). */
	bool ok = spmi_chnl_write1(va, 0x41U, 0x01U) &&
	          spmi_chnl_write1(va, 0x42U, 0x05U) &&
	          spmi_chnl_write1(va, 0x40U, 0x10U) &&
	          spmi_chnl_write1(va, 0x44U, 0x80U) &&
	          spmi_chnl_write1(va, 0x46U, 0x80U);
	m->release();
	return ok;
}

/* --- Opt-in QcomGeniSpi callbacks (only used when wuji-touch-geni=1) --- */
static uint32_t se19_rd(void *ctx, uint32_t off) { return mmio_rd32(static_cast<volatile uint8_t *>(ctx), off); }
static void     se19_wr(void *ctx, uint32_t off, uint32_t v) { mmio_wr32(static_cast<volatile uint8_t *>(ctx), off, v); }
static void     se19_delay(void *, unsigned us) { IODelay(us); }

/* --- Default TLMM 4-wire Bit-Bang SPI Mode 0 (CPOL=0, CPHA=0, MSB-first, always clocked) --- */
static void
gpio_spi_init_pins(void)
{
	/* GPIO 48=MISO (in), GPIO 49=MOSI (out), GPIO 50=CLK (out, idle low), GPIO 51=CS (out, idle high) */
	tlmm_config_gpio(kGpioSpiMiso, false, 0U, 2U);
	tlmm_config_gpio(kGpioSpiMosi, true,  0U, 2U);
	tlmm_config_gpio(kGpioSpiClk,  true,  0U, 2U);
	tlmm_config_gpio(kGpioSpiCs,   true,  0U, 2U);
	tlmm_set_out(kGpioSpiClk,  false);
	tlmm_set_out(kGpioSpiMosi, false);
	tlmm_set_out(kGpioSpiCs,   true);
	IODelay(10);
}

static inline void
gpio_spi_half_cycle(void)
{
	for (int k = 0; k < 6; k++) {
		__asm__ volatile("nop" ::: "memory");
	}
}

static int
gpio_spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
	if (!gIn.tlmm) return -1;
	tlmm_set_out(kGpioSpiClk, false);
	tlmm_set_out(kGpioSpiCs,  false);
	IODelay(1);

	for (size_t i = 0; i < len; i++) {
		uint8_t outb = tx ? tx[i] : 0xFFU;
		uint8_t inb = 0;
		for (int b = 7; b >= 0; b--) {
			tlmm_set_out(kGpioSpiMosi, ((outb >> b) & 1U) != 0U);
			gpio_spi_half_cycle();
			tlmm_set_out(kGpioSpiClk, true);
			gpio_spi_half_cycle();
			if (tlmm_get_in(kGpioSpiMiso)) {
				inb |= (uint8_t)(1U << b);
			}
			tlmm_set_out(kGpioSpiClk, false);
			gpio_spi_half_cycle();
		}
		if (rx) rx[i] = inb;
	}

	IODelay(1);
	tlmm_set_out(kGpioSpiCs, true);
	return 0;
}

static int
spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
	if (gIn.busMode == kBusGeniFifo) {
		return geni_spi_transfer(&gIn.geni, tx, rx, len, 0);
	}
	if (gIn.busMode == kBusGpioSpi) {
		return gpio_spi_xfer(tx, rx, len);
	}
	return -1;
}

static bool
gt_spi_read(uint32_t addr, uint8_t *dst, size_t len)
{
	if (len == 0 || len + GT9976_SPI_RD_PREFIX > sizeof(gIn.spiTx)) return false;
	size_t n = wuji_goodix_build_read_tx(addr, len, gIn.spiTx, sizeof(gIn.spiTx));
	if (!n) return false;
	if (spi_xfer(gIn.spiTx, gIn.spiRx, n) != 0) return false;
	memcpy(dst, gIn.spiRx + GT9976_SPI_RD_PREFIX, len);
	return true;
}

static bool
gt_spi_write(uint32_t addr, const uint8_t *src, size_t len)
{
	if (len + GT9976_SPI_WR_PREFIX > sizeof(gIn.spiTx)) return false;
	size_t n = wuji_goodix_build_write_tx(addr, src, len, gIn.spiTx, sizeof(gIn.spiTx));
	if (!n) return false;
	return spi_xfer(gIn.spiTx, gIn.spiRx, n) == 0;
}

static bool
gt_link_test(uint8_t *rb0_out)
{
	static const uint8_t pat[5] = { 0xAA, 0xAA, 0xAA, 0xAA, 0xAA };
	uint8_t rb[5] = { 0 };
	for (unsigned tries = 0; tries < 3U; tries++) {
		if (gt_spi_write(GT9976_ADDR_LINK_TEST, pat, 5U) &&
		    gt_spi_read(GT9976_ADDR_LINK_TEST, rb, 5U)) {
			if (rb0_out) *rb0_out = rb[0];
			if (memcmp(pat, rb, 5U) == 0) {
				return true;
			}
		}
		IOSleep(5);
	}
	return false;
}

static void
gt_reset_chip(void)
{
	tlmm_config_gpio(kGpioTouchRst, true, 0U, 2U);
	tlmm_set_out(kGpioTouchRst, false);
	IOSleep(10);
	tlmm_set_out(kGpioTouchRst, true);
	IOSleep(5);
}

/* --- Sample physical buttons (TLMM GPIO 101 Vol+ + optional S6-verified PMK8850 PON Power/Vol-) --- */
static uint8_t
sample_raw_buttons(void)
{
	uint8_t mask = 0;
	/* TLMM GPIO 101: Volume Up, active-low */
	if (gIn.tlmm && !tlmm_get_in(kGpioVolUp)) {
		mask |= WUJI_BTN_VOL_UP;
	}
	/* PMK8850 PON_HLOS INT_RT_STS (offset 0x10): bit 7 = KPDPWR_N, bit 6 = RESIN_N (Vol-) */
	volatile uint8_t *pon = __atomic_load_n(&gIn.ponObs, __ATOMIC_ACQUIRE);
	if (pon) {
		uint8_t rt = 0;
		if (spmi_obs_read1(pon, 0x10U, &rt)) {
			if (rt & (1U << 7)) mask |= WUJI_BTN_POWER;
			if (rt & (1U << 6)) mask |= WUJI_BTN_VOL_DOWN;
		}
	}
	return mask;
}

/* --- Poll touch + buttons and publish Apple HID reports --- */
static void
wuji_input_poll_cb(thread_call_param_t, thread_call_param_t)
{
	IOService *hid = __atomic_load_n(&gIn.hidSvc, __ATOMIC_ACQUIRE);

	/* 1. Buttons (always active right after S1, even if touch chip didn't handshake!) */
	uint8_t btn_out = 0;
	if (wuji_btn_debouncer_update(&gIn.btnDeb, sample_raw_buttons(), &btn_out)) {
		__atomic_fetch_add(&gIn.btnEvents, 1U, __ATOMIC_RELAXED);
		if (hid) {
			uint8_t rpt[WUJI_HID_BUTTON_RPT_LEN];
			wuji_hid_encode_button_report(btn_out, rpt);
			(void)wuji_hid_input_send_buttons(hid, rpt);
		}
	}

	/* 2. Touch (only after chipReady is published with release semantics) */
	bool irq_low = gIn.tlmm && !tlmm_get_in(kGpioTouchIrq);
	if (__atomic_load_n(&gIn.chipReady, __ATOMIC_ACQUIRE) && hid && (irq_low || gIn.hadTouch)) {
		struct wuji_touch_frame frame;
		int rc = -1;
		if (!gIn.thpMode) {
			uint8_t pkt[GT9976_COORD_HDR_LEN + WUJI_TOUCH_MAX_CONTACTS * GT9976_COORD_PT_LEN + 2U];
			if (gt_spi_read(gIn.ic.touch_data_addr, pkt, GT9976_COORD_HDR_LEN)) {
				if (pkt[0] & 0x80U) {
					uint8_t npts = pkt[2] & 0x0FU;
					size_t extra = (npts > 0U && npts <= WUJI_TOUCH_MAX_CONTACTS)
					    ? ((size_t)npts * GT9976_COORD_PT_LEN + 2U) : 0U;
					bool ok = (extra == 0U) ||
					    gt_spi_read(gIn.ic.touch_data_addr + GT9976_COORD_HDR_LEN,
					                pkt + GT9976_COORD_HDR_LEN, extra);
					if (ok) {
						rc = wuji_goodix_parse_coord_packet(
						    pkt, GT9976_COORD_HDR_LEN + extra,
						    gIn.ic.max_x, gIn.ic.max_y,
						    gIn.swapXy, gIn.invertX, gIn.invertY, &frame);
					}
					uint8_t zero = 0;
					(void)gt_spi_write(gIn.ic.touch_data_addr, &zero, 1U);
				}
			}
		} else if (gIn.ic.frame_addr != 0U) {
			uint8_t hdr[GT9976_THP_HDR_LEN];
			uint16_t flen = 0;
			if (gt_spi_read(gIn.ic.frame_addr, hdr, GT9976_THP_HDR_LEN) &&
			    wuji_goodix_check_thp_hdr(hdr, &flen) &&
			    flen <= sizeof(gIn.thpBuf)) {
				bool ok = true;
				size_t off = 0;
				while (off < flen && ok) {
					size_t chunk = flen - off;
					if (chunk > 256U) chunk = 256U;
					ok = gt_spi_read(gIn.ic.frame_addr + (uint32_t)off, gIn.thpBuf + off, chunk);
					off += chunk;
				}
				size_t need_grid = (size_t)gIn.thp.rows * (size_t)gIn.thp.cols * 2U;
				if (ok && flen >= GT9976_THP_HDR_LEN + need_grid) {
					rc = wuji_thp_tracker_process(
					    &gIn.thp,
					    reinterpret_cast<const int16_t *>(gIn.thpBuf + GT9976_THP_HDR_LEN),
					    120, &frame);
				}
			}
		}

		if (rc >= 0) {
			if (frame.count > 0U || gIn.hadTouch) {
				gIn.scanTime = (uint16_t)(gIn.scanTime + 80U);
				uint8_t rpt[WUJI_HID_TOUCH_RPT_LEN];
				wuji_hid_encode_touch_report(&frame, gIn.scanTime, rpt);
				(void)wuji_hid_input_send_touch(hid, rpt);
				__atomic_fetch_add(&gIn.tchFrames, 1U, __ATOMIC_RELAXED);
				__atomic_store_n(&gIn.tchActive, frame.count, __ATOMIC_RELAXED);
				gIn.hadTouch = (frame.count > 0U);
				gIn.prevTouchCnt = frame.count;
			}
		}
	}

	/* Re-arm poll: 8 ms when touching/active, 16 ms idle */
	if (gIn.pollCall) {
		uint64_t dl = 0;
		uint32_t ms = (gIn.hadTouch || irq_low) ? 8U : 16U;
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gIn.pollCall, dl);
	}
}

/* --- Staged Zero-Lockup Helpers (each prints a breadcrumb BEFORE touching any new MMIO block) --- */
static void __attribute__((noinline))
stage_s1_tlmm_hid(void)
{
	printf("wuji: in: S1 tlmm+hid\n");

	gIn.tlmmMap = map_phys_nc(kTlmmBase, kTlmmSize, &gIn.tlmm);
	if (gIn.tlmm) {
		tlmm_config_gpio(kGpioVolUp,    false, 3U /* pull-up */, 0U);
		tlmm_config_gpio(kGpioTouchIrq, false, 3U /* pull-up */, 0U);
	}

	IOService *provider = IOService::getResourceService();
	if (provider) {
		void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
		if (handle) {
			wuji_hid_input_static_init();
			IOReturn pmrc = OSMetaClass::postModLoad(handle);
			if (pmrc == kIOReturnSuccess) {
				IOService *svc = wuji_hid_input_allocate();
				if (svc && svc->init() && svc->attach(provider) && svc->start(provider)) {
					__atomic_store_n(&gIn.hidSvc, svc, __ATOMIC_RELEASE);
					printf("wuji: hid: started (Transport=FIFO, 10-touch %ux%u + buttons vol+/vol-/pwr/home)\n",
					    WUJI_DISP_WIDTH, WUJI_DISP_HEIGHT);
				} else {
					printf("wuji: hid: WujiHidInput start failed\n");
					if (svc) { svc->detach(provider); svc->release(); }
				}
			} else {
				printf("wuji: hid: postModLoad failed rc=0x%x\n", pmrc);
			}
		}
	}

	/* Arm poll right after S1 so Vol+ and WujiHidInput are immediately live */
	gIn.pollCall = thread_call_allocate(wuji_input_poll_cb, nullptr);
	if (gIn.pollCall) {
		uint64_t dl = 0;
		clock_interval_to_deadline(50U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gIn.pollCall, dl);
	}
}

static void __attribute__((noinline))
stage_goodix_handshake(bool iovdd_ok, bool avdd_ok, uint8_t rb0)
{
	gIn.ic.touch_data_addr = GT9976_ADDR_COORD_DEF;
	gIn.ic.cmd_addr        = GT9976_ADDR_CMD_DEF;
	gIn.ic.max_x           = WUJI_RAW_MAX_X_DEFAULT;
	gIn.ic.max_y           = WUJI_RAW_MAX_Y_DEFAULT;

	if (gIn.linkOk) {
		IOSleep(100);
		uint8_t vbuf[GT9976_VERSION_LEN];
		for (unsigned t = 0; t < 5U; t++) {
			if (gt_spi_read(GT9976_ADDR_VERSION, vbuf, sizeof(vbuf)) &&
			    wuji_goodix_parse_version(vbuf, &gIn.ver)) {
				break;
			}
			IOSleep(10);
		}
		uint8_t ibuf[GT9976_IC_INFO_MAX_LEN];
		if (gt_spi_read(GT9976_ADDR_IC_INFO, ibuf, sizeof(ibuf))) {
			(void)wuji_goodix_parse_ic_info(ibuf, sizeof(ibuf), &gIn.ic);
		}
		if (gIn.ic.frame_addr != 0U) {
			uint8_t thp_hdr[GT9976_THP_HDR_LEN];
			uint16_t flen = 0;
			if (gt_spi_read(gIn.ic.frame_addr, thp_hdr, sizeof(thp_hdr)) &&
			    wuji_goodix_check_thp_hdr(thp_hdr, &flen)) {
				gIn.thpMode = true;
				wuji_thp_tracker_init(&gIn.thp, gIn.ic.sen_num ? gIn.ic.sen_num : 38U,
				                      gIn.ic.drv_num ? gIn.ic.drv_num : 24U);
			}
		}
		__atomic_store_n(&gIn.chipReady, 1U, __ATOMIC_RELEASE);
	}

	const char *bus_str = (gIn.busMode == kBusGeniFifo) ? "fifo" :
	                      (gIn.busMode == kBusGpioSpi)  ? "gpio" : "none";
	int irq_lvl = gIn.tlmm ? (tlmm_get_in(kGpioTouchIrq) ? 1 : 0) : -1;
	printf("wuji: touch: bus=%s link=%s rb=0x%02x mode=%s ver=%s/%s ic=%u data=0x%x cmd=0x%x max=%ux%u pwr=%d/%d irq=%d\n",
	    bus_str, gIn.linkOk ? "ok" : "err", (unsigned)rb0, gIn.thpMode ? "thp" : "coord",
	    gIn.ver.valid ? gIn.ver.rom_pid : "?",
	    gIn.ver.valid ? gIn.ver.patch_pid : "?",
	    (unsigned)gIn.ic.length,
	    gIn.thpMode ? gIn.ic.frame_addr : gIn.ic.touch_data_addr,
	    gIn.ic.cmd_addr,
	    (unsigned)gIn.ic.max_x, (unsigned)gIn.ic.max_y,
	    iovdd_ok ? 1 : 0, avdd_ok ? 1 : 0, irq_lvl);
}

static void __attribute__((noinline))
stage_s6_spmi_pon(void)
{
	printf("wuji: in: S6 spmi-pon\n");
	int pon_ch = spmi_find_channel(kPmk8850Sid, kPonHlosPid, nullptr);
	uint8_t rt = 0xFFU;
	bool pon_ok = false;
	if (pon_ch >= 0 && (uint32_t)pon_ch < kSpmiMaxChannels) {
		volatile uint8_t *va = nullptr;
		IOMemoryMap *m = map_phys_nc(kSpmiObsrvrBase + (uint64_t)pon_ch * 0x1000ULL, 0x1000ULL, &va);
		if (m) {
			if (spmi_obs_read1(va, 0x10U, &rt)) {
				gIn.ponObsMap = m;
				__atomic_store_n(&gIn.ponObs, va, __ATOMIC_RELEASE);
				pon_ok = true;
			} else {
				m->release();
			}
		}
	}
	printf("wuji: in: S6 done pon=%d ok=%d rt=0x%02x\n", pon_ch, pon_ok ? 1 : 0, (unsigned)rt);
}

extern "C" {

void
wuji_input_get_stats(uint32_t *tch_frames, uint32_t *tch_active, uint32_t *btn_events)
{
	if (tch_frames) *tch_frames = __atomic_load_n(&gIn.tchFrames, __ATOMIC_RELAXED);
	if (tch_active) *tch_active = __atomic_load_n(&gIn.tchActive, __ATOMIC_RELAXED);
	if (btn_events) *btn_events = __atomic_load_n(&gIn.btnEvents, __ATOMIC_RELAXED);
}

void
wuji_input_probe(void)
{
	if (__atomic_exchange_n(&gIn.started, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}

	unsigned v = 1;
	if (PE_parse_boot_argn("wuji-input", &v, sizeof(v)) && v == 0U) {
		printf("wuji: in: disabled by boot-arg\n");
		return;
	}
	v = 0; if (PE_parse_boot_argn("touch-swap-xy", &v, sizeof(v)) && v) gIn.swapXy = true;
	v = 0; if (PE_parse_boot_argn("touch-inv-x", &v, sizeof(v)) && v) gIn.invertX = true;
	v = 0; if (PE_parse_boot_argn("touch-inv-y", &v, sizeof(v)) && v) gIn.invertY = true;
	unsigned use_geni = 0;
	(void)PE_parse_boot_argn("wuji-touch-geni", &use_geni, sizeof(use_geni));

	wuji_btn_debouncer_init(&gIn.btnDeb, 2U);

	/* S1: Zero-risk TLMM (0x0F100000) + Vol+ (GPIO 101) + WujiHidInput + poll start */
	stage_s1_tlmm_hid();

	/* S2: Pure TLMM 4-wire GPIO-SPI probe FIRST (zero QUP/RPMh/SPMI MMIO risk!) */
	uint8_t rb0 = 0xFFU;
	bool iovdd_ok = false;
	bool avdd_ok = false;
	if (gIn.tlmm) {
		printf("wuji: in: S2 gpio-spi-probe\n");
		gt_reset_chip();
		gpio_spi_init_pins();
		gIn.busMode = kBusGpioSpi;
		gIn.linkOk = gt_link_test(&rb0);
		printf("wuji: in: S2 done link=%d rb=0x%02x\n", gIn.linkOk ? 1 : 0, (unsigned)rb0);
	}

	/* S3..S5: Only touch RPMh cmd-db/apps_rsc & SPMI avdd if S2 readback failed (rails off) */
	if (!gIn.linkOk && gIn.tlmm) {
		printf("wuji: in: S3 cmddb+rsc\n");
		uint32_t l4b_addr = cmd_db_find_vrm("L4B_E0");
		if (!l4b_addr) l4b_addr = cmd_db_find_vrm("ldob4");
		iovdd_ok = l4b_addr ? rpmh_vote_vrm(l4b_addr, 1800U, 1U, 3U) : false;
		printf("wuji: in: S3 done l4b=0x%x ok=%d\n", l4b_addr, iovdd_ok ? 1 : 0);
		IODelay(500);

		printf("wuji: in: S4 spmi-avdd\n");
		avdd_ok = pmic_enable_touch_avdd();
		printf("wuji: in: S4 done ok=%d\n", avdd_ok ? 1 : 0);
		IOSleep(avdd_ok ? 100U : 15U); /* DTBO[35] goodix,power-on-delay-us = 100000 */

		printf("wuji: in: S5 gpio-spi-retry\n");
		gt_reset_chip();
		gpio_spi_init_pins();
		gIn.busMode = kBusGpioSpi;
		gIn.linkOk = gt_link_test(&rb0);
		printf("wuji: in: S5 done link=%d rb=0x%02x\n", gIn.linkOk ? 1 : 0, (unsigned)rb0);
	}

	/* Opt-in GENI SE19 FIFO ONLY when explicitly requested via wuji-touch-geni=1 */
	if (!gIn.linkOk && use_geni) {
		printf("wuji: in: S5b geni-se19\n");
		gIn.se19Map = map_phys_nc(kQupSe19Base, kQupSe19Size, &gIn.se19);
		if (gIn.se19) {
			uint32_t se_rev = mmio_rd32(gIn.se19, GENI_FW_REVISION_RO);
			if (((se_rev >> GENI_FW_PROTO_SHIFT) & 0xFFU) == GENI_PROTO_SPI) {
				memset(&gIn.geni, 0, sizeof(gIn.geni));
				gIn.geni.se.ctx              = const_cast<uint8_t *>(gIn.se19);
				gIn.geni.se.rd               = se19_rd;
				gIn.geni.se.wr               = se19_wr;
				gIn.geni.se.delay_us         = se19_delay;
				gIn.geni.poll_limit          = 200000U;
				gIn.geni.poll_only           = 1;
				gIn.geni.allow_fifo_disabled = 1;
				if (geni_spi_init(&gIn.geni) == 0 &&
				    geni_spi_setup(&gIn.geni, 0U, 0U) == 0 &&
				    geni_spi_set_clock(&gIn.geni, 1000000U, 19200000U, 0U) == 0) {
					gIn.busMode = kBusGeniFifo;
					gIn.linkOk = gt_link_test(&rb0);
				}
			}
		}
	}

	/* Handshake (version @0x10014, ic_info @0x10070) and publish chipReady */
	stage_goodix_handshake(iovdd_ok, avdd_ok, rb0);

	/* S6: Last stage — test-read PMK8850 PON_HLOS once before enabling Power/Vol- polling */
	stage_s6_spmi_pon();
}

static thread_call_t gProbeCall = nullptr;
static volatile uint32_t gProbeSched = 0;

static void
wuji_input_probe_thread(thread_call_param_t, thread_call_param_t)
{
	wuji_input_probe();
}

void
wuji_input_schedule_probe(void)
{
	if (__atomic_exchange_n(&gProbeSched, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	unsigned delay_ms = 15000U; /* 15s: let UFS, APFS root, launchd & SpringBoard boot cleanly first */
	(void)PE_parse_boot_argn("wuji-input-delay", &delay_ms, sizeof(delay_ms));
	gProbeCall = thread_call_allocate(wuji_input_probe_thread, nullptr);
	if (gProbeCall) {
		uint64_t dl = 0;
		clock_interval_to_deadline(delay_ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gProbeCall, dl);
	}
}

}
