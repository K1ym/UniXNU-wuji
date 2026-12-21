// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850 / TB324ZC) Goodix GT9976N SPI touch + physical button hardware driver (r30).
// Every physical address, offset, and bitmask verified against stock TB324ZC Canoe v2 DTB #8, DTBO #35,
// cmd-db.ko, qcom_rpmh.ko (RSC v3), spmi-pmic-arb.ko (PMIC Arbiter v8/v7), and pinctrl-spmi-gpio.ko (LV/MV).
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include "wuji_goodix_proto.h"
#include "wuji_gcc_arbiter.h"
#include "wuji_wcn_power.h"
#include "wuji_accel_service.h"
#include "wuji_haptics.h"
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
#include "wuji_usb_cdc_proto.h"
extern "C" {
#include "GeniSpi.h"
}

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void wuji_hid_input_static_init(void) __asm__("__GLOBAL__sub_I_wuji_hid_input.cpp");
extern "C" IOService *wuji_hid_input_allocate(void);
extern "C" IOService *wuji_hid_buttons_allocate(void);
extern "C" IOReturn wuji_hid_input_send_touch(IOService *svc, const uint8_t report[WUJI_HID_TOUCH_RPT_LEN]);
extern "C" IOReturn wuji_hid_input_send_touch_ts(IOService *svc, const uint8_t report[WUJI_HID_TOUCH_RPT_LEN], uint64_t timeStamp);
extern "C" IOReturn wuji_hid_input_send_buttons(IOService *svc, const uint8_t report[WUJI_HID_BUTTON_RPT_LEN]);
extern "C" { volatile uint32_t pagani_input_touch_events = 0; }
extern "C" volatile uint32_t pagani_screen_state;
extern "C" bool wuji_dpu_vsync_irq_active(void);
extern "C" void wuji_cpufreq_kick_touch(void);
extern "C" void wuji_hid_get_edge_stats(uint32_t *calls, uint32_t *marked);
extern "C" uint32_t wuji_hid_get_last_edge_px(void);
extern "C" void wuji_hid_get_edge_install(uint32_t *outcome, uint32_t *copied, uint32_t *bad_slot);
extern "C" void wuji_hid_dispatch_edge_hook(void *, void *, uint32_t);
extern "C" void wuji_hid_input_try_edge_install(IOService *svc);
extern "C" void wuji_hid_input_get_diag(IOService *svc, uint32_t *desc_cnt, uint32_t *open_cnt, uint32_t *rep_ok, int32_t *rep_err, char *drv_buf, size_t drv_len);

/* --- Verified TB324ZC / SM8850 (Canoe v2 DTB #8 + DTBO #35) Physical Hardware Map --- */
static constexpr uint64_t kTlmmBase         = 0x0F100000ULL; /* Live-verified; NEVER touch 0x0F000000! */
static constexpr uint64_t kTlmmSize         = 0x00102000ULL;
static constexpr uint32_t kTlmmPinStride    = 0x1000U;

static constexpr uint32_t kGpioTouchRst     = 7U;
static constexpr uint32_t kGpioPanelTe      = 86U;
static constexpr uint32_t kGpioSpiMiso      = 48U;
static constexpr uint32_t kGpioSpiMosi      = 49U;
static constexpr uint32_t kGpioSpiClk       = 50U;
static constexpr uint32_t kGpioSpiCs        = 51U;
static constexpr uint32_t kGpioVolUp        = 101U; /* Active-low */
static constexpr uint32_t kGpioTouchIrq     = 158U; /* Falling-edge / active-low */

/* QUPv3 Wrapper 4 & SE19 (spi@1a80000) + GCC QUP4 clocks (verified from gcc-canoe.ko & canoe_v2.dts) */
static constexpr uint64_t kGccBase          = 0x00100000ULL;
static constexpr uint64_t kGccMapSize       = 0x000B0000ULL; /* Covers 0x23548..0xA9020 */
static constexpr uint32_t kGccQup4VoteReg   = 0x00052018U;   /* GCC_APCS_CLOCK_BRANCH_ENA_VOTE_3 */
static constexpr uint32_t kGccGpllVoteReg   = 0x00052020U;   /* GCC_APCS_GPLL_ENA_VOTE (bit 0 = GPLL0 600 MHz) */
static constexpr uint32_t kGccQup4VoteMask  = 0x07C00000U;   /* bits 22..26: m_ahb,s_ahb,core,core_2x,s0 */
static constexpr uint32_t kGccQup4CbcrMAhb  = 0x00023548U;
static constexpr uint32_t kGccQup4CbcrSAhb  = 0x0002354CU;
static constexpr uint32_t kGccQup4CbcrCore  = 0x00023550U;
static constexpr uint32_t kGccQup4CbcrC2x   = 0x00023564U;
static constexpr uint32_t kGccQup4CbcrS0    = 0x000A9004U;
static constexpr uint32_t kGccQup4S0CmdRcgr = 0x000A9014U;
static constexpr uint32_t kGccQup4S0CfgRcgr = 0x000A9018U;
static constexpr uint32_t kGccQup4S0CmdDfsr = 0x000A9028U;   /* cmd_rcgr + 0x14 (bit 0 = DFS_EN) */
static constexpr uint32_t kGccQup4S0PerfCfg = 0x000A9030U;   /* cmd_rcgr + 0x1C + 4*n (n=0..7) */
static constexpr uint32_t kGccQup4S0PerfM   = 0x000A9070U;   /* cmd_rcgr + 0x5C + 4*n (n=0..7) */
static constexpr uint32_t kGccQup4S0PerfN   = 0x000A90B0U;   /* cmd_rcgr + 0x9C + 4*n (n=0..7) */
static constexpr uint64_t kQup4WrapBase     = 0x01AC0000ULL;
static constexpr uint64_t kQup4WrapSize     = 0x00002000ULL;
static constexpr uint64_t kQupSe19Base      = 0x01A80000ULL;
static constexpr uint64_t kQupSe19Size      = 0x00004000ULL;
/* SM8850 apps-smmu@15000000 & QUP4 wrapper stream ID 0x523 (canoe_v2.dts iommus = <0x23 0x523 0x00>) */
static constexpr uint64_t kAppsSmmuBase     = 0x15000000ULL;
static constexpr uint64_t kAppsSmmuSize     = 0x00100000ULL;
static constexpr uint32_t kQup4SmmuSid      = 0x00000523U;
static constexpr size_t   kGeniDmaBufSize   = 16384U; /* Fits 3,410..8,208 B single-burst THP4 frames */

/* aop_cmd_db_region@81c60000 (no-map DRAM) & apps_rsc@18900000 drv-2 (tcs-offset 0xd00, RSC v3) */
static constexpr uint64_t kCmdDbBase        = 0x81C60000ULL;
static constexpr uint64_t kCmdDbSize        = 0x00020000ULL;
static constexpr uint64_t kAppsRscDrv2Base  = 0x18920000ULL;
static constexpr uint64_t kAppsRscDrv2Size  = 0x00010000ULL;
static constexpr uint32_t kAppsRscTcsOff    = 0x0D00U;

/* arbiter@c400000 (qcom,canoe-spmi-pmic-arb, PMIC Arbiter v8, qcom,ee=0) & spmi@c426000 (spmi0) */
static constexpr uint64_t kSpmiCoreBase     = 0x0C400000ULL;
static constexpr uint64_t kSpmiCoreSize     = 0x00003000ULL;
static constexpr uint64_t kSpmiChnlMapBase  = 0x0C403000ULL;
static constexpr uint64_t kSpmiChnlMapSize  = 0x00008000ULL;
static constexpr uint64_t kSpmi0OwnerBase   = 0x0C42A000ULL;
static constexpr uint64_t kSpmi0OwnerSize   = 0x00008000ULL;
static constexpr uint64_t kSpmiObsrvrBase   = 0x0C4C0000ULL;
static constexpr uint32_t kSpmiObsrvrSize   = 0x00400000U;
static constexpr uint64_t kSpmiChnlsBase    = 0x0C900000ULL;
static constexpr uint32_t kSpmiChnlsSize    = 0x00400000U;
static constexpr uint8_t  kSpmiAppsEe       = 0U;

static constexpr uint8_t  kPmk8850Sid       = 0U;
static constexpr uint8_t  kPonHlosPid       = 0x13U;
static constexpr uint8_t  kPmh0110Sid       = 8U;
static constexpr uint8_t  kPmh0110Gpio8Pid  = 0x8FU; /* pmh0110@8 pinctrl@8800 + 7*0x100 */
static constexpr uint8_t  kPmh0101Sid       = 1U;
static constexpr uint8_t  kPmh0101Ldo4Pid   = 0xC4U; /* pmh0101@1 L4B (periph-1c4-supply in DTBO #35) */

enum WujiBusMode {
	kBusNone = 0,
	kBusGeniFifo = 1,
	kBusGpioSpi = 2,
	kBusGeniDma = 3,
};

struct WujiInputState {
	IOMemoryMap *tlmmMap;
	volatile uint8_t *tlmm;
	IOMemoryMap *wrap4Map;
	volatile uint8_t *wrap4;
	IOMemoryMap *se19Map;
	volatile uint8_t *se19;
	IOMemoryMap *ponObsMap;
	volatile uint8_t *ponObs; /* Slot VA inside page-aligned ponObsMap; published with __ATOMIC_RELEASE */

	uint32_t spmiVer;
	uint32_t spmiBus0Apids;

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
	struct wuji_cmd_db_info cmdDbInfo;

	IOService *hidSvc;    /* Touch-only IOHIDDevice, published with __ATOMIC_RELEASE in S1 */
	IOService *btnHidSvc; /* Buttons-only IOHIDDevice, published with __ATOMIC_RELEASE in S1 */
	thread_call_t pollCall;
	uint32_t pollWake;
	uint32_t pollThreadStarted;
	uint32_t spiMaxHz;
	uint64_t lastThpNowNs;
	uint16_t scanTime;
	uint8_t prevTouchCnt;
	bool hadTouch;
	/* r60: Bottom Home-Bar swipe-up -> Consumer Menu (0x40) virtual Home / App Switcher */
	uint8_t lastPhysBtn;
	uint64_t rotComboStartNs;
	bool rotComboFired;
	bool homeSwipeArmed;
	bool homeSwipeFired;
	bool homeDoubleClick;
	uint8_t homePulseStep;
	uint16_t homeStartX;
	uint16_t homeStartY;
	uint64_t homeStartNs;
	uint64_t homeHighNs;
	uint64_t homePulseNextNs;
	volatile uint32_t homeSwipeCount;
	uint32_t teCfg;
	uint32_t teHz;
	uint32_t teHighUs;
	uint32_t teEdges;
	uint64_t teAnchorAbs;
	uint64_t tePeriodAbs;
	uint32_t tePeriodUs;
	volatile uint32_t teLockCount;
	thread_call_t teRelockCall;

	uint8_t spiTx[8208];
	uint8_t spiRx[8208];
	uint8_t thpBuf[8192];
	int16_t thpGridBuf[WUJI_THP_MAX_DIM * WUJI_THP_MAX_DIM];
	uint16_t lastThpSeq;
	uint16_t knownThpLen;
	bool hasThpSeq;
	bool hasScanTime;
	bool prevIrqLow;
	uint8_t irqHighStreak;
	volatile uint32_t irqEdgeCount;
	struct wuji_touch_frame lastSentFrame;
	/* r35/r36 THP4 calibration & integrity telemetry (printed once in wuji: tch-cal:) */
	struct wuji_thp_frame_meta lastMeta;
	struct wuji_thp_frame_meta failMeta;
	volatile uint32_t thpOkFrames;
	volatile uint32_t thpTornDrops;
	volatile uint32_t thpDupDrops;
	volatile uint32_t lastReadUs;
	uint64_t lastHidSendNs;
	uint64_t activeTailUntilNs;
	uint64_t lastValidFrameNs;
	uint16_t prevSlotMask;
	/* r38 GENI SE_DMA physically contiguous buffers (16 KiB each) */
	IOBufferMemoryDescriptor *dmaTxDesc;
	IOBufferMemoryDescriptor *dmaRxDesc;
	uint8_t  *dmaTxVirt;
	uint8_t  *dmaRxVirt;
	uint64_t  dmaTxPhys;
	uint64_t  dmaRxPhys;

	/* r37/r38 S5b persistent diagnostics (printed in wuji: in-spi: at hb t=15s) */
	uint8_t  s5bRc;        /* 0=ok, 1=gcc_cbcr, 2=geni_init, 3=link_fail, 4=smmu_fail, 5=dma_alloc */
	uint8_t  s5bCbcrFail;  /* 5-bit mask of CBCRs still halted */
	uint8_t  s5bLinkRb;    /* link test readback byte on GENI */
	int16_t  smmuSlot;
	int16_t  smmuBank;
	uint8_t  dfsEn;        /* 1 if SE_CMD_DFSR.DFS_EN == 1 (hardware DFS table active) */
	uint8_t  dfsSel;       /* selected SE_GENI_CLK_SEL index (0..7) */
	uint8_t  geniDiv;      /* active GENI_SER_M_CLK_CFG divider */
	uint32_t dfsHz[WUJI_GCC_DFS_SLOTS];
	uint32_t seClkHz;      /* active GCC SE clock (from DFS slot or non-DFS RCG2) */
	uint32_t geniHwVer;
	uint32_t geniFwRev;
	uint32_t geniIfDis;
	uint32_t geniDmaEn;
	uint32_t geniGsiEn;
	uint32_t geniIrqEn;
	int32_t  geniInitRc;
	volatile int32_t lastGeniRc;
	uint32_t geniSpeedHz;

	volatile uint32_t tchFrames;
	volatile uint32_t tchActive;
	volatile uint32_t btnEvents;
	volatile uint32_t tchPolls;
	volatile uint32_t started;

	/* Cached S2..S6 summary fields (re-printed at hb t=15s so never scrolled off) */
	uint8_t  s2Link, s2Rb;
	uint32_t s3Addr;
	uint8_t  s3Ok;
	int32_t  s4Apid;
	uint8_t  s4Own, s4Ok;
	uint8_t  s5Link, s5Rb;
	int32_t  s6Apid;
	uint8_t  s6Rt, s6Ok;
	uint32_t pollTicks;
	/* Hardware readback evidence (printed once in wuji: in-hw: at hb t=15s) */
	int32_t  l4bApid;
	uint8_t  l4bStatus, l4bEn, l4bMode;
	uint16_t l4bMv;
	uint8_t  avddSubtype, avddStatus, avddDrv;
	uint8_t  avddRegs[5]; /* +0x40, +0x41, +0x42, +0x44, +0x46 */
	uint32_t cfgRst, cfg48, cfg49, cfg50, cfg51;
	int8_t   misoLvl;
	uint8_t  rawVer4[4];
	uint8_t  firstPkt8[8];
	volatile uint8_t summaryReady;
};

static WujiInputState *volatile gInPtr = nullptr;
#define gIn (*gInPtr)

static WujiInputState *
wuji_input_ensure_state(void)
{
	WujiInputState *s = __atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE);
	if (s) return s;
	s = static_cast<WujiInputState *>(IOMallocZeroData(sizeof(WujiInputState)));
	if (!s) return nullptr;
	WujiInputState *expected = nullptr;
	if (!__atomic_compare_exchange_n(&gInPtr, &expected, s, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOFreeData(s, sizeof(WujiInputState));
		return expected;
	}
	return s;
}

/* --- MMIO & Page-Aligned Physical Mapping Helpers --- */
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

/* Map a 4 KiB page containing (phys) and return the slot pointer at (page_va + (phys & 0xFFF)). */
static IOMemoryMap *
map_phys_slot_nc(uint64_t phys, uint32_t slot_size, volatile uint8_t **slot_va_out)
{
	uint64_t page_phys = phys & ~0xFFFULL;
	uint32_t page_off  = (uint32_t)(phys & 0xFFFU);
	uint64_t map_sz    = ((uint64_t)page_off + slot_size <= 0x1000ULL) ? 0x1000ULL : 0x2000ULL;
	volatile uint8_t *page_va = nullptr;
	IOMemoryMap *m = map_phys_nc(page_phys, map_sz, &page_va);
	if (!m) return nullptr;
	*slot_va_out = page_va + page_off;
	return m;
}

/* --- TLMM GPIO helpers (0x0F100000, stride 0x1000) --- */
static void
tlmm_config_gpio(uint32_t pin, bool output, uint32_t pull, uint32_t drv_str)
{
	if (!gIn.tlmm || pin >= 256U) return;
	uint32_t old_cfg = mmio_rd32(gIn.tlmm, pin * kTlmmPinStride + 0x0U);
	uint32_t cfg = wuji_tlmm_build_gpio_cfg(old_cfg, output, pull, drv_str);
	mmio_wr32(gIn.tlmm, pin * kTlmmPinStride + 0x0U, cfg);
}

static void
tlmm_config_func(uint32_t pin, uint32_t func, uint32_t pull, uint32_t drv_str)
{
	if (!gIn.tlmm || pin >= 256U) return;
	uint32_t old_cfg = mmio_rd32(gIn.tlmm, pin * kTlmmPinStride + 0x0U);
	uint32_t cfg = wuji_tlmm_build_func_cfg(old_cfg, func, pull, drv_str);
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

/* --- Stock cmd-db.ko (0x81C60000 no-map DRAM, aligned 32-bit reads) --- */
static bool
cmd_db_lookup_mmio(const char *res_name, struct wuji_cmd_db_info *out)
{
	if (!out || !res_name) return false;
	memset(out, 0, sizeof(*out));
	volatile uint8_t *db = nullptr;
	IOMemoryMap *map = map_phys_dram_nc(kCmdDbBase, kCmdDbSize, &db);
	if (!map) return false;

	out->version = mmio_rd32(db, 0x00U);
	out->magic   = mmio_rd32(db, 0x04U);
	if (out->magic != WUJI_CMD_DB_MAGIC) {
		map->release();
		return false;
	}

	char key[8];
	memset(key, 0, sizeof(key));
	for (size_t i = 0; i < 8U && res_name[i] != '\0'; i++) {
		key[i] = res_name[i];
	}

	bool found = false;
	for (uint32_t r = 0; r < 8U; r++) {
		uint32_t rh_off = WUJI_CMD_DB_RSC_HDR_OFF + r * WUJI_CMD_DB_RSC_HDR_STRIDE;
		uint32_t w0 = mmio_rd32(db, rh_off + 0x00U);
		uint32_t w1 = mmio_rd32(db, rh_off + 0x04U);
		uint16_t slv_id  = (uint16_t)(w0 & 0xFFFFU);
		uint16_t hdr_off = (uint16_t)((w0 >> 16) & 0xFFFFU);
		uint16_t cnt     = (uint16_t)((w1 >> 16) & 0xFFFFU);
		if (slv_id == 0U) break;
		if (slv_id == WUJI_CMD_DB_SLV_VRM) {
			out->vrm_count += cnt;
		}
		if (cnt == 0U || cnt > 1024U) continue;

		uint32_t base = WUJI_CMD_DB_DATA_OFF + (uint32_t)hdr_off;
		for (uint32_t e = 0; e < cnt; e++) {
			uint32_t e_off = base + e * WUJI_CMD_DB_ENTRY_STRIDE;
			if (e_off + WUJI_CMD_DB_ENTRY_STRIDE > kCmdDbSize) break;
			uint32_t nw0 = mmio_rd32(db, e_off + 0x00U);
			uint32_t nw1 = mmio_rd32(db, e_off + 0x04U);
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

			if (slv_id == WUJI_CMD_DB_SLV_VRM && out->l_sample_count < 8U &&
			    (name[0] == 'L' || name[0] == 'l')) {
				char *dst = out->l_samples[out->l_sample_count++];
				for (size_t k = 0; k < 8U; k++) {
					uint8_t ch = (uint8_t)name[k];
					dst[k] = (ch >= 0x20U && ch < 0x7FU) ? (char)ch : '\0';
				}
				dst[8] = '\0';
			}
			if (!found && memcmp(name, key, 8U) == 0) {
				out->found_addr   = mmio_rd32(db, e_off + WUJI_CMD_DB_ENTRY_ADDR_OFF);
				out->found_slv_id = slv_id;
				found = (out->found_addr != 0U);
			}
		}
	}
	map->release();
	return found;
}

/* --- Stock qcom_rpmh.ko (apps_rsc@18900000 drv-2 @ 0x18920000, RSC v3 / v2.7 auto-detect) --- */
static bool
rpmh_vote_vrm(uint32_t vrm_addr, uint32_t mv, uint32_t enable, uint32_t mode)
{
	if (!vrm_addr) return false;
	volatile uint8_t *rsc = nullptr;
	IOMemoryMap *map = map_phys_nc(kAppsRscDrv2Base, kAppsRscDrv2Size, &rsc);
	if (!map) return false;

	/* Stock qcom_rpmh.ko reads RSC_DRV_ID (+0x00) major version bits [23:16]; SM8850 is RSC v3 */
	uint32_t rsc_ver = mmio_rd32(rsc, 0x00U);
	uint32_t ver_major = (rsc_ver >> 16) & 0xFFU;
	bool is_v3 = (ver_major == 0U || ver_major >= 3U);

	const uint32_t tcs        = kAppsRscTcsOff;
	const uint32_t off_irqclr = 0x08U;
	const uint32_t off_ctrl   = is_v3 ? 0x24U : 0x14U;
	const uint32_t off_stat   = is_v3 ? 0x28U : 0x18U;
	const uint32_t off_enable = is_v3 ? 0x2CU : 0x1CU;
	const uint32_t off_msgid  = is_v3 ? 0x34U : 0x30U;
	const uint32_t off_addr   = is_v3 ? 0x38U : 0x34U;
	const uint32_t off_data   = is_v3 ? 0x3CU : 0x38U;
	const uint32_t cmd_stride = is_v3 ? 0x18U : 0x14U;

	bool ok = false;
	for (unsigned i = 0; i < 2000U; i++) {
		if (mmio_rd32(rsc, tcs + off_stat) & 1U) { ok = true; break; }
		IODelay(1);
	}
	if (ok) {
		const uint32_t addrs[3] = { vrm_addr + 0x0U, vrm_addr + 0x4U, vrm_addr + 0x8U };
		const uint32_t datas[3] = { mv, enable, mode };
		mmio_wr32(rsc, tcs + off_irqclr, 1U);
		for (uint32_t i = 0; i < 3U; i++) {
			/* Stock __tcs_buffer_write: MSGID = write(1<<16) | resp_req(1<<8) | len(8) = 0x00010108 */
			mmio_wr32(rsc, tcs + off_msgid + i * cmd_stride, 0x00010108U);
			mmio_wr32(rsc, tcs + off_addr  + i * cmd_stride, addrs[i]);
			mmio_wr32(rsc, tcs + off_data  + i * cmd_stride, datas[i]);
		}
		mmio_wr32(rsc, tcs + off_enable, 0x7U);

		/* Stock __tcs_set_trigger sequence: clear bit 24 -> clear 24|16 -> set 16 -> set 24|16 */
		uint32_t ctrl = mmio_rd32(rsc, tcs + off_ctrl);
		mmio_wr32(rsc, tcs + off_ctrl, ctrl & ~0x01000000U);
		mmio_wr32(rsc, tcs + off_ctrl, ctrl & ~0x01010000U);
		mmio_wr32(rsc, tcs + off_ctrl, 0x00010000U);
		mmio_wr32(rsc, tcs + off_ctrl, 0x01010000U);

		ok = false;
		for (unsigned i = 0; i < 5000U; i++) {
			if (mmio_rd32(rsc, tcs + off_stat) & 1U) { ok = true; break; }
			IODelay(1);
		}
	}
	map->release();
	return ok;
}

/* --- Stock spmi-pmic-arb.ko v8/v7 helpers (arbiter@c400000, spmi@c426000, qcom,ee=0) --- */
static bool
spmi_init_info(void)
{
	if (gIn.spmiVer != 0U) {
		return gIn.spmiBus0Apids > 0U;
	}
	volatile uint8_t *core = nullptr;
	IOMemoryMap *m = map_phys_nc(kSpmiCoreBase, kSpmiCoreSize, &core);
	if (!m) return false;

	uint32_t ver = mmio_rd32(core, 0x00U);
	uint32_t bus0_raw = mmio_rd32(core, 0x04U);
	uint32_t max_apids = wuji_spmi_arb_is_v8(ver) ? (bus0_raw & 0x1FFFU) : (bus0_raw & 0x7FFU);
	/* Bound against chnl_map/chnl_owner reg size (0x8000 / 4 = 8192 entries) */
	if (max_apids > (kSpmiChnlMapSize / 4U)) {
		max_apids = (uint32_t)(kSpmiChnlMapSize / 4U);
	}
	gIn.spmiVer = ver;
	gIn.spmiBus0Apids = max_apids;
	m->release();
	return max_apids > 0U;
}

static int32_t
spmi_find_apid(uint8_t sid, uint8_t pid, uint8_t *owner_out)
{
	if (owner_out) *owner_out = 0xFFU;
	if (!spmi_init_info()) return -1;

	bool is_v8 = wuji_spmi_arb_is_v8(gIn.spmiVer);
	uint64_t map_phys = is_v8 ? kSpmiChnlMapBase : (kSpmiCoreBase + 0x2000ULL);
	uint64_t map_sz   = is_v8 ? kSpmiChnlMapSize : 0x1000ULL;

	volatile uint8_t *cmap = nullptr;
	volatile uint8_t *own  = nullptr;
	IOMemoryMap *mMap = map_phys_nc(map_phys, map_sz, &cmap);
	if (!mMap) return -1;
	IOMemoryMap *oMap = map_phys_nc(kSpmi0OwnerBase, kSpmi0OwnerSize, &own);

	uint32_t limit = gIn.spmiBus0Apids;
	if (limit > (uint32_t)(map_sz / 4U)) limit = (uint32_t)(map_sz / 4U);
	if (limit > (uint32_t)(kSpmi0OwnerSize / 4U)) limit = (uint32_t)(kSpmi0OwnerSize / 4U);

	uint16_t target_ppid = (uint16_t)(((uint16_t)(sid & 0x0FU) << 8) | (uint16_t)pid);
	int32_t fallback_apid = -1;
	uint8_t fallback_owner = 0xFFU;

	for (uint32_t apid = 0; apid < limit; apid++) {
		uint32_t w = mmio_rd32(cmap, apid * 4U);
		if (w == 0U) continue;
		if (wuji_spmi_arb_extract_ppid(gIn.spmiVer, w) != target_ppid) continue;

		uint8_t own_ee = oMap ? (uint8_t)(mmio_rd32(own, apid * 4U) & 0x7U) : 0xFFU;
		if (own_ee == kSpmiAppsEe) {
			if (owner_out) *owner_out = own_ee;
			if (oMap) oMap->release();
			mMap->release();
			return (int32_t)apid;
		}
		if (fallback_apid < 0) {
			fallback_apid = (int32_t)apid;
			fallback_owner = own_ee;
		}
	}
	if (oMap) oMap->release();
	mMap->release();
	if (owner_out) *owner_out = fallback_owner;
	return fallback_apid;
}

static bool
spmi_obs_read1(volatile uint8_t *slot_va, uint8_t reg_off, uint8_t *val_out)
{
	if (!slot_va || !val_out) return false;
	/* stock pmic_arb_fmt_cmd_v2: (opcode << 27) | ((reg_off & 0xFF) << 4) | ((len-1) & 0x7) */
	uint32_t cmd = (1U << 27) | ((uint32_t)reg_off << 4) | 0U; /* EXT_REG_READL, 1 byte */
	mmio_wr32(slot_va, 0x00U, cmd);
	for (unsigned i = 0; i < 2000U; i++) {
		uint32_t st = mmio_rd32(slot_va, 0x08U);
		if (st & 1U) {
			/* stock pmic_arb_wait_for_done: bits 1=FAILURE, 2=DENIED, 3=DROPPED */
			if ((st & 0x0EU) != 0U) return false;
			*val_out = (uint8_t)(mmio_rd32(slot_va, 0x18U) & 0xFFU);
			return true;
		}
		IODelay(1);
	}
	return false;
}

static bool
spmi_chnl_write1(volatile uint8_t *slot_va, uint8_t reg_off, uint8_t val)
{
	if (!slot_va) return false;
	mmio_wr32(slot_va, 0x10U, (uint32_t)val);
	uint32_t cmd = (0U << 27) | ((uint32_t)reg_off << 4) | 0U; /* EXT_REG_WRITEL, 1 byte */
	mmio_wr32(slot_va, 0x00U, cmd);
	for (unsigned i = 0; i < 2000U; i++) {
		uint32_t st = mmio_rd32(slot_va, 0x08U);
		if (st & 1U) {
			return (st & 0x0EU) == 0U;
		}
		IODelay(1);
	}
	return false;
}

static bool
pmic_enable_touch_avdd(int32_t *apid_out, uint8_t *owner_out)
{
	uint8_t owner = 0xFFU;
	int32_t apid = spmi_find_apid(kPmh0110Sid, kPmh0110Gpio8Pid, &owner);
	if (apid_out)  *apid_out  = apid;
	if (owner_out) *owner_out = owner;
	if (apid < 0 || owner != kSpmiAppsEe) {
		return false;
	}
	uint32_t slot_off = 0;
	if (!wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)apid, kSpmiAppsEe,
	                               false /* chnls */, owner, kSpmiChnlsSize, &slot_off)) {
		return false;
	}
	uint32_t slot_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x200U : 0x1000U;
	volatile uint8_t *va = nullptr;
	IOMemoryMap *m = map_phys_slot_nc(kSpmiChnlsBase + (uint64_t)slot_off, slot_sz, &va);
	if (!m) return false;

	/* Stock pinctrl-spmi-gpio.ko LV/MV GPIO (PMH0110 GPIO8, touch_avdd_active):
	 * DIG_VIN_CTL(+0x41)=0x01 (power-source 1), DIG_PULL_CTL(+0x42)=0x05 (no pull),
	 * DIG_OUT_DRV_CTL(+0x45)=0x01 (CMOS push-pull 0<<4 | HIGH drive 1),
	 * MODE_CTL(+0x40)=0x01 (LV/MV digital output!), DIG_OUT_SRC_CTL(+0x44)=0x80 (high, func 0),
	 * EN_CTL(+0x46)=0x80 (enable). */
	bool ok = spmi_chnl_write1(va, 0x41U, 0x01U) &&
	          spmi_chnl_write1(va, 0x42U, 0x05U) &&
	          spmi_chnl_write1(va, 0x45U, 0x01U) &&
	          spmi_chnl_write1(va, 0x40U, 0x01U) &&
	          spmi_chnl_write1(va, 0x44U, 0x80U) &&
	          spmi_chnl_write1(va, 0x46U, 0x80U);
	m->release();
	return ok;
}

static void
snapshot_spmi_rails_obsrvr(void)
{
	/* 1. Read-only obsrvr electrical readback of pmh0101@1 LDO4 (L4B_E0, SID=1, PID=0xC4) */
	uint8_t l4b_own = 0xFFU;
	int32_t l4b_ap = spmi_find_apid(kPmh0101Sid, kPmh0101Ldo4Pid, &l4b_own);
	gIn.l4bApid = l4b_ap;
	if (l4b_ap >= 0) {
		uint32_t obs_off = 0;
		if (wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)l4b_ap, kSpmiAppsEe,
		                              true /* obsrvr */, l4b_own, kSpmiObsrvrSize, &obs_off)) {
			uint32_t obs_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x20U : 0x1000U;
			volatile uint8_t *ova = nullptr;
			IOMemoryMap *om = map_phys_slot_nc(kSpmiObsrvrBase + (uint64_t)obs_off, obs_sz, &ova);
			if (om) {
				uint8_t vlb = 0, vub = 0;
				(void)spmi_obs_read1(ova, 0x08U, &gIn.l4bStatus);
				(void)spmi_obs_read1(ova, 0x40U, &vlb);
				(void)spmi_obs_read1(ova, 0x41U, &vub);
				(void)spmi_obs_read1(ova, 0x45U, &gIn.l4bMode);
				(void)spmi_obs_read1(ova, 0x46U, &gIn.l4bEn);
				gIn.l4bMv = (uint16_t)(((uint16_t)vub << 8) | (uint16_t)vlb);
				om->release();
			}
		}
	}

	/* 2. Read-only obsrvr electrical readback of pmh0110@8 GPIO8 (avdd, SID=8, PID=0x8F) */
	uint8_t av_own = 0xFFU;
	int32_t av_ap = spmi_find_apid(kPmh0110Sid, kPmh0110Gpio8Pid, &av_own);
	if (av_ap >= 0) {
		uint32_t obs_off = 0;
		if (wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)av_ap, kSpmiAppsEe,
		                              true /* obsrvr */, av_own, kSpmiObsrvrSize, &obs_off)) {
			uint32_t obs_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x20U : 0x1000U;
			volatile uint8_t *ova = nullptr;
			IOMemoryMap *om = map_phys_slot_nc(kSpmiObsrvrBase + (uint64_t)obs_off, obs_sz, &ova);
			if (om) {
				(void)spmi_obs_read1(ova, 0x05U, &gIn.avddSubtype);
				(void)spmi_obs_read1(ova, 0x08U, &gIn.avddStatus);
				(void)spmi_obs_read1(ova, 0x45U, &gIn.avddDrv);
				static const uint8_t kOffs[5] = { 0x40U, 0x41U, 0x42U, 0x44U, 0x46U };
				for (unsigned k = 0; k < 5U; k++) {
					(void)spmi_obs_read1(ova, kOffs[k], &gIn.avddRegs[k]);
				}
				om->release();
			}
		}
	}
}

/* --- QcomGeniSpi FIFO callbacks & safe SM8850 GCC QUP4 clock enable --- */
static uint32_t se19_rd(void *ctx, uint32_t off) { return mmio_rd32(static_cast<volatile uint8_t *>(ctx), off); }
static void     se19_wr(void *ctx, uint32_t off, uint32_t v) { mmio_wr32(static_cast<volatile uint8_t *>(ctx), off, v); }

static bool
gcc_rcg2_set(volatile uint8_t *gcc, uint32_t cfg_val)
{
	/* Pure integer divider (M=N=D=0, MODE=0 bypass) */
	mmio_wr32(gcc, kGccQup4S0CfgRcgr, cfg_val);
	mmio_wr32(gcc, kGccQup4S0CmdRcgr, mmio_rd32(gcc, kGccQup4S0CmdRcgr) | 1U);
	for (unsigned i = 0; i < 2000U; i++) {
		if ((mmio_rd32(gcc, kGccQup4S0CmdRcgr) & 1U) == 0U) return true;
		IODelay(1);
	}
	return false;
}

static bool
gcc_enable_qup4_se19_clocks(void)
{
	printf("wuji: in: S5b gcc-qup4\n");
	volatile uint8_t *gcc = nullptr;
	IOMemoryMap *map = map_phys_nc(kGccBase, kGccMapSize, &gcc);
	if (!map) {
		gIn.s5bCbcrFail = 0x1FU;
		printf("wuji: in: S5b gcc map failed\n");
		return false;
	}

	/* Vote GPLL0 (600 MHz, GCC_APCS_GPLL_ENA_VOTE 0x52020 bit 0) + all 5 QUP4 SE19 CBCRs (0x52018 bits 22..26) via 3-way CAS arbiter */
	uint32_t gpll_vote = mmio_rd32(gcc, kGccGpllVoteReg);
	mmio_wr32(gcc, kGccGpllVoteReg, gpll_vote | 1U);
	(void)wuji_gcc_52018_mmio_rmw(
	    reinterpret_cast<volatile uint32_t *>(gcc + kGccQup4VoteReg),
	    WUJI_GCC_OWNER_TOUCH, kGccQup4VoteMask, 0U, nullptr, nullptr);

	static const uint32_t kCbcrs[5] = {
		kGccQup4CbcrMAhb, kGccQup4CbcrSAhb, kGccQup4CbcrCore, kGccQup4CbcrC2x, kGccQup4CbcrS0
	};
	uint32_t vals[5] = { 0, 0, 0, 0, 0 };
	uint8_t fail_mask = 0x1FU;
	bool all_on = false;

	for (unsigned i = 0; i < WUJI_GCC_DFS_SLOTS; i++) gIn.dfsHz[i] = 0U;
	uint32_t dfsr = mmio_rd32(gcc, kGccQup4S0CmdDfsr);
	gIn.dfsEn = (dfsr & 1U) ? 1U : 0U;

	if (gIn.dfsEn) {
		/* Verified from gcc-canoe.ko (gcc_dfs_clocks): QUP4 SE0 (0xA9014) runs in hardware DFS mode!
		 * CFG_RCGR/CMD_RCGR writes are ignored; SE_GENI_CLK_SEL (0x7C) selects SE_PERF_DFSR[0..7]. */
		for (unsigned i = 0; i < WUJI_GCC_DFS_SLOTS; i++) {
			uint32_t pcfg = mmio_rd32(gcc, kGccQup4S0PerfCfg + 4U * i);
			uint32_t pm   = mmio_rd32(gcc, kGccQup4S0PerfM   + 4U * i);
			uint32_t pn   = mmio_rd32(gcc, kGccQup4S0PerfN   + 4U * i);
			gIn.dfsHz[i] = wuji_gcc_rcg2_dfs_calc_hz(pcfg, pm, pn);
		}
		for (unsigned t = 0; t < 2000U; t++) {
			fail_mask = 0U;
			for (unsigned k = 0; k < 5U; k++) {
				vals[k] = mmio_rd32(gcc, kCbcrs[k]);
				if ((vals[k] & (1U << 31)) != 0U) fail_mask |= (uint8_t)(1U << k);
			}
			if (fail_mask == 0U) {
				all_on = true;
				gIn.seClkHz = gIn.dfsHz[0] ? gIn.dfsHz[0] : 19200000U;
				break;
			}
			IODelay(1);
		}
		printf("wuji: in: S5b gcc dfs=1 tbl=%u,%u,%u,%u,%u,%u,%u,%u MHz ok=%d\n",
		    gIn.dfsHz[0] / 1000000U, gIn.dfsHz[1] / 1000000U,
		    gIn.dfsHz[2] / 1000000U, gIn.dfsHz[3] / 1000000U,
		    gIn.dfsHz[4] / 1000000U, gIn.dfsHz[5] / 1000000U,
		    gIn.dfsHz[6] / 1000000U, gIn.dfsHz[7] / 1000000U, all_on ? 1 : 0);
	} else {
		/* Non-DFS fallback: 60 MHz (GPLL0_OUT_EVEN/5), 100 MHz (GPLL0/6), or 19.2 MHz (bi_tcxo) */
		static const struct { uint32_t cfg; uint32_t hz; } kRates[3] = {
			{ 0x00000609U,  60000000U },
			{ 0x0000010BU, 100000000U },
			{ 0x00000000U,  19200000U },
		};
		for (unsigned ri = 0; ri < 3U && !all_on; ri++) {
			if (!gcc_rcg2_set(gcc, kRates[ri].cfg)) continue;
			for (unsigned t = 0; t < 2000U; t++) {
				fail_mask = 0U;
				for (unsigned k = 0; k < 5U; k++) {
					vals[k] = mmio_rd32(gcc, kCbcrs[k]);
					if ((vals[k] & (1U << 31)) != 0U) fail_mask |= (uint8_t)(1U << k);
				}
				if (fail_mask == 0U) {
					all_on = true;
					gIn.seClkHz = kRates[ri].hz;
					gIn.dfsHz[0] = kRates[ri].hz;
					break;
				}
				IODelay(1);
			}
		}
	}
	map->release();
	gIn.s5bCbcrFail = fail_mask;
	printf("wuji: in: S5b gcc dfs=%u se=%u cbcr=%08x,%08x,%08x,%08x,%08x fm=0x%x ok=%d\n",
	    (unsigned)gIn.dfsEn, gIn.seClkHz, vals[0], vals[1], vals[2], vals[3], vals[4], (unsigned)fail_mask, all_on ? 1 : 0);
	return all_on;
}

/* --- ARM64 cache maintenance for GENI SE_DMA buffers --- */
static void
geni_dma_clean(void *, void *virt, size_t len)
{
	uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
	uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
	for (; a < end; a += 64U) {
		__asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
geni_dma_clean_inval(void *, void *virt, size_t len)
{
	uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
	uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
	for (; a < end; a += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* --- SM8850 apps-smmu@15000000 pure bypass for QUP4 SID 0x523 (mirrors proven wuji_ufs_smmu_bypass) --- */
static bool
smmu_bypass_qup4_sid(uint32_t sid, int16_t *slot_out, int16_t *bank_out)
{
	if (slot_out) *slot_out = -1;
	if (bank_out) *bank_out = -1;
	volatile uint8_t *smmu = nullptr;
	IOMemoryMap *map = map_phys_nc(kAppsSmmuBase, kAppsSmmuSize, &smmu);
	if (!map || !smmu) return false;
	if (wuji_apps_smmu_lock() != 0) {
		map->release();
		return false;
	}

	uint32_t idr0 = mmio_rd32(smmu, 0x20U);
	uint32_t idr1 = mmio_rd32(smmu, 0x24U);
	uint32_t idr2 = mmio_rd32(smmu, 0x28U);
	uint32_t count = idr0 & 0xFFU;
	uint32_t banks = idr1 & 0xFFU;
	uint32_t pages = 1U << (((idr1 >> 28) & 7U) + 1U);
	bool ok = false;

	if ((idr0 & (1U << 30)) && (idr2 & (1U << 12)) && !(idr1 >> 31) &&
	    count > 0U && pages <= 128U && banks >= 2U && banks <= 128U &&
	    (uint64_t)(pages + banks) * 4096ULL <= kAppsSmmuSize) {
		if (count > 128U) count = 128U;
		for (uint32_t attempt = 0; attempt < 16U && attempt < banks - 1U; attempt++) {
			uint32_t bank = banks - 1U - attempt;
			uint32_t slot = 0xFFFFFFFFU;
			bool reuse = false, bad = false;
			uint32_t matches = 0;
			for (uint32_t i = 0; i < count; i++) {
				uint32_t smr = mmio_rd32(smmu, 0x800U + 4U * i);
				if (!(smr & 0x80000000U)) {
					if (slot == 0xFFFFFFFFU) slot = i;
					continue;
				}
				uint32_t s2cr = mmio_rd32(smmu, 0xC00U + 4U * i);
				uint32_t mask = (smr >> 16) & 0x7FFFU;
				bool match = (((smr ^ sid) & 0xFFFFU & ~mask) == 0U);
				bool our_bank = (((s2cr >> 16) & 3U) == 0U && (s2cr & 0xFFU) == bank);
				if (match) {
					matches++;
					if (matches > 1U || mask != 0U || !our_bank) { bad = true; break; }
					reuse = true;
					slot = i;
				} else if (our_bank) {
					bad = true; break;
				}
			}
			if (bad || slot == 0xFFFFFFFFU) continue;

			uint32_t cb = (pages + bank) * 4096U;
			uint32_t sctlr = mmio_rd32(smmu, cb);
			if ((sctlr & 1U) != 0U) continue;
			if (reuse && (sctlr != 0U || mmio_rd32(smmu, 0x1000U + 4U * bank) != 0x10000U ||
			              (mmio_rd32(smmu, 0x1800U + 4U * bank) & ~1U) != 0U)) {
				continue;
			}
			if (!reuse) mmio_wr32(smmu, cb, 0U);
			if (mmio_rd32(smmu, cb) != 0U) continue;
			if (mmio_rd32(smmu, 0x1800U + 4U * bank) != 1U) mmio_wr32(smmu, 0x1800U + 4U * bank, 1U);
			if (!reuse) mmio_wr32(smmu, 0x1000U + 4U * bank, 0x10000U);
			if (mmio_rd32(smmu, 0x1800U + 4U * bank) != 1U ||
			    mmio_rd32(smmu, 0x1000U + 4U * bank) != 0x10000U ||
			    mmio_rd32(smmu, cb) != 0U) {
				continue;
			}
			if (!reuse) {
				mmio_wr32(smmu, 0xC00U + 4U * slot, bank);
				if (mmio_rd32(smmu, 0xC00U + 4U * slot) != bank) continue;
				mmio_wr32(smmu, 0x800U + 4U * slot, 0x80000000U | (sid & 0xFFFFU));
				if (mmio_rd32(smmu, 0x800U + 4U * slot) != (0x80000000U | (sid & 0xFFFFU))) continue;
			}
			if (slot_out) *slot_out = (int16_t)slot;
			if (bank_out) *bank_out = (int16_t)bank;
			ok = true;
			break;
		}
	}
	wuji_apps_smmu_unlock();
	map->release();
	printf("wuji: in: S5b smmu sid=0x%x slot=%d bank=%d ok=%d\n",
	    sid, slot_out ? (int)*slot_out : -1, bank_out ? (int)*bank_out : -1, ok ? 1 : 0);
	return ok;
}

static bool
alloc_geni_dma_buffers(void)
{
	if (gIn.dmaTxVirt && gIn.dmaRxVirt) return true;
	gIn.dmaTxDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    kGeniDmaBufSize, 0xFFFFFFFFFFFFF000ULL);
	gIn.dmaRxDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    kGeniDmaBufSize, 0xFFFFFFFFFFFFF000ULL);
	if (!gIn.dmaTxDesc || !gIn.dmaRxDesc) return false;
	if (gIn.dmaTxDesc->prepare(kIODirectionInOut) != kIOReturnSuccess ||
	    gIn.dmaRxDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		return false;
	}
	IOByteCount tx_seg = 0, rx_seg = 0;
	uint64_t tx_pa = gIn.dmaTxDesc->getPhysicalSegment(0, &tx_seg);
	uint64_t rx_pa = gIn.dmaRxDesc->getPhysicalSegment(0, &rx_seg);
	if (!tx_pa || !rx_pa || tx_seg < kGeniDmaBufSize || rx_seg < kGeniDmaBufSize) {
		return false;
	}
	gIn.dmaTxVirt = reinterpret_cast<uint8_t *>(gIn.dmaTxDesc->getBytesNoCopy());
	gIn.dmaRxVirt = reinterpret_cast<uint8_t *>(gIn.dmaRxDesc->getBytesNoCopy());
	gIn.dmaTxPhys = tx_pa;
	gIn.dmaRxPhys = rx_pa;
	return (gIn.dmaTxVirt != nullptr && gIn.dmaRxVirt != nullptr);
}

/* --- Default TLMM 4-wire Bit-Bang SPI Mode 0 (CPOL=0, CPHA=0, MSB-first, always clocked) --- */
static void
gpio_spi_init_pins(void)
{
	/* GPIO 48=MISO (in), GPIO 49=MOSI (out), GPIO 50=CLK (out, idle low), GPIO 51=CS (out, idle high) */
	tlmm_config_gpio(kGpioSpiMiso, false, 0U, 5U);
	tlmm_config_gpio(kGpioSpiMosi, true,  0U, 5U);
	tlmm_config_gpio(kGpioSpiClk,  true,  0U, 5U);
	tlmm_config_gpio(kGpioSpiCs,   true,  0U, 5U);
	tlmm_set_out(kGpioSpiClk,  false);
	tlmm_set_out(kGpioSpiMosi, false);
	tlmm_set_out(kGpioSpiCs,   true);
	IODelay(10);
}

static inline void
gpio_spi_half_cycle(void)
{
	__asm__ volatile("nop; nop" ::: "memory");
}

static int
gpio_spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
	if (!gIn.tlmm) return -1;
	volatile uint32_t *mosi_reg = reinterpret_cast<volatile uint32_t *>(gIn.tlmm + kGpioSpiMosi * kTlmmPinStride + 0x4U);
	volatile uint32_t *clk_reg  = reinterpret_cast<volatile uint32_t *>(gIn.tlmm + kGpioSpiClk  * kTlmmPinStride + 0x4U);
	volatile uint32_t *miso_reg = reinterpret_cast<volatile uint32_t *>(gIn.tlmm + kGpioSpiMiso * kTlmmPinStride + 0x4U);
	volatile uint32_t *cs_reg   = reinterpret_cast<volatile uint32_t *>(gIn.tlmm + kGpioSpiCs   * kTlmmPinStride + 0x4U);

	*clk_reg = 0U;
	*cs_reg  = 0U;
	__asm__ volatile("dsb sy" ::: "memory");
	IODelay(1);

	uint32_t prev_mosi = 0xFFFFFFFFU;
	for (size_t i = 0; i < len; i++) {
		uint8_t outb = tx ? tx[i] : 0xFFU;
		uint8_t inb = 0;
		for (int b = 7; b >= 0; b--) {
			uint32_t mbit = ((outb >> b) & 1U) ? 2U : 0U;
			if (mbit != prev_mosi) {
				*mosi_reg = mbit;
				prev_mosi = mbit;
			}
			gpio_spi_half_cycle();
			*clk_reg = 2U;
			gpio_spi_half_cycle();
			if ((*miso_reg & 1U) != 0U) {
				inb |= (uint8_t)(1U << b);
			}
			*clk_reg = 0U;
			gpio_spi_half_cycle();
		}
		if (rx) rx[i] = inb;
	}

	__asm__ volatile("dsb sy" ::: "memory");
	IODelay(1);
	*cs_reg = 2U;
	__asm__ volatile("dsb sy" ::: "memory");
	return 0;
}

static int
spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
	if (gIn.busMode == kBusGeniFifo || gIn.busMode == kBusGeniDma) {
		/* Drive GPIO 51 (CS) manually in software so Goodix [0xF1,addr,dummy,payload] stays in
		 * one glitch-free CS-low window even when GENI SE_SPI_TRANS_CFG.CS_TOGGLE == 0. */
		tlmm_set_out(kGpioSpiCs, false);
		IODelay(1);
		int rc = geni_spi_transfer(&gIn.geni, tx, rx, len, 0);
		IODelay(1);
		tlmm_set_out(kGpioSpiCs, true);
		__atomic_store_n(&gIn.lastGeniRc, rc, __ATOMIC_RELAXED);
		return rc;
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
gt_reset_chip(uint32_t high_ms)
{
	tlmm_config_gpio(kGpioTouchRst, true, 0U, 5U);
	tlmm_set_out(kGpioTouchRst, false);
	IOSleep(10);
	tlmm_set_out(kGpioTouchRst, true);
	IOSleep(high_ms);
}

/* --- Sample physical buttons (TLMM GPIO 101 Vol+ + S6-verified PMK8850 PON obsrvr Power/Vol-) --- */
static uint8_t
sample_raw_buttons(void)
{
	uint8_t mask = 0;
	if (gIn.tlmm && !tlmm_get_in(kGpioVolUp)) {
		mask |= WUJI_BTN_VOL_UP;
	}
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


/* --- r62/fix22: Low-overhead 120 Hz hardware TE re-locker & phase delay calculator --- */
static void
wuji_te_relock_cb(thread_call_param_t, thread_call_param_t)
{
	bool screen_off = ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
	bool skip_spin  = screen_off || wuji_dpu_vsync_irq_active();
	if (!skip_spin && gIn.tlmm && __atomic_load_n(&gIn.tePeriodAbs, __ATOMIC_ACQUIRE) != 0ULL) {
		uint64_t t0 = mach_absolute_time(), l_ns = 0;
		bool prev = tlmm_get_in(kGpioPanelTe);
		while (l_ns < 10000000ULL) {
			bool cur = tlmm_get_in(kGpioPanelTe);
			if (cur && !prev) {
				__atomic_store_n(&gIn.teAnchorAbs, mach_absolute_time(), __ATOMIC_RELEASE);
				__atomic_fetch_add(&gIn.teLockCount, 1U, __ATOMIC_RELAXED);
				break;
			}
			prev = cur;
			IODelay(20);
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &l_ns);
		}
	}
	if (gIn.teRelockCall) {
		uint64_t dl = 0;
		uint32_t next_ms = skip_spin ? 1000U : 500U;
		clock_interval_to_deadline(next_ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gIn.teRelockCall, dl);
	}
}

extern "C" uint32_t
wuji_te_delay_us_for_phase(uint32_t phase_us, uint32_t window_us)
{
	if (!__atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE)) return 0U;
	uint64_t period_abs = __atomic_load_n(&gIn.tePeriodAbs, __ATOMIC_ACQUIRE);
	uint64_t anchor_abs = __atomic_load_n(&gIn.teAnchorAbs, __ATOMIC_ACQUIRE);
	uint32_t period_us  = gIn.tePeriodUs;
	if (!period_abs || !anchor_abs || period_us < 4000U || phase_us >= 20000U) {
		return 0U;
	}
	uint64_t now = mach_absolute_time();
	if (now < anchor_abs) {
		return 0U;
	}
	uint64_t rem_abs = (now - anchor_abs) % period_abs;
	uint64_t rem_ns = 0;
	absolutetime_to_nanoseconds(rem_abs, &rem_ns);
	uint32_t cur_us = (uint32_t)(rem_ns / 1000ULL);
	if (cur_us >= period_us) cur_us %= period_us;
	uint32_t tgt_us = phase_us % period_us;
	uint32_t dist_us = (tgt_us >= cur_us) ? (tgt_us - cur_us) : (period_us - cur_us + tgt_us);
	/* If already inside [tgt_us, tgt_us + window_us] (wrapped), fire immediately */
	uint32_t since_tgt = (cur_us >= tgt_us) ? (cur_us - tgt_us) : (period_us - tgt_us + cur_us);
	if (since_tgt <= window_us) {
		return 0U;
	}
	/* Cap delay to one TE period minus 200us */
	if (dist_us > period_us) dist_us = 0U;
	return dist_us;
}

extern "C" void
wuji_te_get_diag(uint32_t *hz, uint32_t *period_us, uint32_t *locks)
{
	if (!__atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE)) {
		if (hz) *hz = 0U;
		if (period_us) *period_us = 0U;
		if (locks) *locks = 0U;
		return;
	}
	if (hz)        *hz        = gIn.teHz;
	if (period_us) *period_us = gIn.tePeriodUs;
	if (locks)     *locks     = __atomic_load_n(&gIn.teLockCount, __ATOMIC_RELAXED);
}

/* --- Poll touch + buttons and publish Apple HID reports --- */
/* Returns next sleep interval in microseconds (250 us active / 2 ms idle / 50 ms screen-off). */
static uint32_t
wuji_input_poll_once(void)
{
	IOService *hid    = __atomic_load_n(&gIn.hidSvc, __ATOMIC_ACQUIRE);
	IOService *btnHid = __atomic_load_n(&gIn.btnHidSvc, __ATOMIC_ACQUIRE);

	uint64_t poll_now_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &poll_now_ns);
	uint8_t btn_out = 0;
	if (wuji_btn_debouncer_update(&gIn.btnDeb, sample_raw_buttons(), &btn_out)) {
		gIn.lastPhysBtn = btn_out;
		__atomic_fetch_add(&gIn.btnEvents, 1U, __ATOMIC_RELAXED);
		if (btnHid) {
			uint8_t rpt[WUJI_HID_BUTTON_RPT_LEN];
			uint8_t vmask = btn_out | ((gIn.homePulseStep == 1U || gIn.homePulseStep == 3U) ? WUJI_BTN_HOME : 0U);
			wuji_hid_encode_button_report(vmask, rpt);
			(void)wuji_hid_input_send_buttons(btnHid, rpt);
		}
	}
	/* VolUp + VolDown simultaneous hold (>= 600 ms) cycles orientation without needing USB console */
	{
		const uint8_t rotMask = WUJI_BTN_VOL_UP | WUJI_BTN_VOL_DOWN;
		if ((gIn.lastPhysBtn & rotMask) == rotMask) {
			if (gIn.rotComboStartNs == 0ULL) {
				gIn.rotComboStartNs = poll_now_ns;
				gIn.rotComboFired   = false;
			} else if (!gIn.rotComboFired && (poll_now_ns - gIn.rotComboStartNs) >= 600000000ULL) {
				gIn.rotComboFired = true;
				int nextOri = wuji_accel_cycle_orientation();
				(void)wuji_haptics_trigger_pattern(WUJI_HAPTIC_SELECTION, 0);
				wuji_boot_log("wuji: btn VolUp+VolDown hold -> rot %d (%s)\r\n",
				              nextOri, wuji_accel_orient_name(nextOri));
			}
		} else {
			gIn.rotComboStartNs = 0ULL;
			gIn.rotComboFired   = false;
		}
	}
	/* Drive non-blocking virtual Home (Consumer Menu 0x40) single/double click state machine */
	if (gIn.homePulseStep != 0U && poll_now_ns >= gIn.homePulseNextNs) {
		uint8_t send_home = 0U;
		if (gIn.homePulseStep == 1U) {
			if (gIn.homeDoubleClick) {
				gIn.homePulseStep = 2U;
				gIn.homePulseNextNs = poll_now_ns + 70000000ULL;
			} else {
				gIn.homePulseStep = 0U;
			}
		} else if (gIn.homePulseStep == 2U) {
			send_home = WUJI_BTN_HOME;
			gIn.homePulseStep = 3U;
			gIn.homePulseNextNs = poll_now_ns + 55000000ULL;
		} else {
			gIn.homePulseStep = 0U;
		}
		if (btnHid) {
			uint8_t rpt[WUJI_HID_BUTTON_RPT_LEN];
			wuji_hid_encode_button_report(gIn.lastPhysBtn | send_home, rpt);
			(void)wuji_hid_input_send_buttons(btnHid, rpt);
		}
	}

	bool screen_off = ((__atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
	gIn.pollTicks++;

	/* fix21/fix22: While screen_off is true, skip Goodix SPI DMA polling completely (leave GT9976N
	 * untouched so wake is instant, cleanly lift any active contact once, and poll physical buttons
	 * only at 20 Hz / 50 ms). While screen is ON, synchronize DMA reads to GPIO 158 falling edges
	 * and use a ~30 us 16-byte header probe on held-low / fallback polls. */
	bool fast_bus = (gIn.busMode == kBusGeniDma || gIn.busMode == kBusGeniFifo);
	bool irq_low = false;
	bool poll_now = false;
	bool probe_hdr_first = false;
	uint64_t edge_abs_ts = 0ULL;
	if (screen_off) {
		gIn.activeTailUntilNs = 0ULL;
		gIn.prevIrqLow = false;
		if (gIn.hadTouch && hid) {
			struct wuji_touch_frame empty_frame;
			memset(&empty_frame, 0, sizeof(empty_frame));
			uint16_t st = (uint16_t)((poll_now_ns / 100000ULL) & 0xFFFFU);
			if (gIn.hasScanTime && st == gIn.scanTime) {
				st = (uint16_t)(st + 1U);
			}
			gIn.scanTime = st;
			gIn.hasScanTime = true;
			gIn.lastHidSendNs = poll_now_ns;
			uint8_t rpt[WUJI_HID_TOUCH_RPT_LEN];
			wuji_hid_encode_touch_report_ex(&empty_frame, &gIn.lastSentFrame, gIn.scanTime, rpt);
			(void)wuji_hid_input_send_touch(hid, rpt);
			__atomic_fetch_add(&gIn.tchFrames, 1U, __ATOMIC_RELAXED);
			__atomic_store_n(&gIn.tchActive, 0U, __ATOMIC_RELAXED);
			gIn.lastSentFrame = empty_frame;
			gIn.prevSlotMask = 0U;
			gIn.hadTouch = false;
			gIn.prevTouchCnt = 0U;
			gIn.homeSwipeArmed = false;
		}
	} else {
		irq_low = gIn.tlmm && !tlmm_get_in(kGpioTouchIrq);
		bool irq_falling = (irq_low && !gIn.prevIrqLow);
		if (irq_falling) {
			/* Latch exact mach_absolute_time() on GPIO 158 falling edge BEFORE SPI DMA read! */
			edge_abs_ts = mach_absolute_time();
			__atomic_fetch_add(&gIn.irqEdgeCount, 1U, __ATOMIC_RELAXED);
		}
		gIn.prevIrqLow = irq_low;
		bool active_tail = (poll_now_ns < gIn.activeTailUntilNs);
		if (fast_bus) {
			uint64_t since_valid_ns = (gIn.lastValidFrameNs != 0ULL && poll_now_ns >= gIn.lastValidFrameNs)
			    ? (poll_now_ns - gIn.lastValidFrameNs) : 100000000ULL;
			if (irq_falling) {
				gIn.irqHighStreak = 0U;
				poll_now = true;
			} else if (irq_low && since_valid_ns >= 4000000ULL) {
				/* fix25: Tighten held-low fallback 7000 -> 4000 us (matches GT9976N 120/240 Hz
				 * scan cadence) and skip the extra 16 B header probe round-trip once knownThpLen
				 * is learned so the single-shot SPI DMA read completes before the next SRAM write. */
				gIn.irqHighStreak = 0U;
				poll_now = true;
				probe_hdr_first = !(gIn.thpMode && gIn.knownThpLen >= GT9976_THP_HDR_LEN + 6U);
			} else {
				uint64_t fb_ns = (gIn.hadTouch || active_tail) ? 4000000ULL : 16000000ULL;
				if (since_valid_ns >= fb_ns) {
					gIn.irqHighStreak = 0U;
					poll_now = true;
					probe_hdr_first = (gIn.thpMode && gIn.knownThpLen >= GT9976_THP_HDR_LEN + 6U);
				}
			}
		} else {
			poll_now = irq_low || gIn.hadTouch || ((gIn.pollTicks & 1U) == 0U);
		}
	}

	if (__atomic_load_n(&gIn.chipReady, __ATOMIC_ACQUIRE) && hid && poll_now) {
		if (edge_abs_ts == 0ULL) {
			edge_abs_ts = mach_absolute_time();
		}
		__atomic_fetch_add(&gIn.tchPolls, 1U, __ATOMIC_RELAXED);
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
			/* Issue ONE single-shot DMA transfer on IRQ falling edge once knownThpLen (3,402 B) is learned;
			 * on fallback/held-low polls, probe 16 B header (~30 us) first to skip unready SRAM cleanly. */
			uint16_t flen = 0;
			bool have_frame = false;
			uint64_t t0 = mach_absolute_time();
			size_t read_cap = 0;
			if (!probe_hdr_first && gIn.knownThpLen >= GT9976_THP_HDR_LEN + 6U && gIn.knownThpLen <= sizeof(gIn.thpBuf)) {
				if (gt_spi_read(gIn.ic.frame_addr, gIn.thpBuf, gIn.knownThpLen)) {
					read_cap = gIn.knownThpLen;
					if (wuji_goodix_check_thp_hdr(gIn.thpBuf, &flen)) {
						if (flen <= gIn.knownThpLen) {
							have_frame = true;
						} else if (flen <= sizeof(gIn.thpBuf)) {
							gIn.knownThpLen = flen;
							t0 = mach_absolute_time();
							have_frame = gt_spi_read(gIn.ic.frame_addr, gIn.thpBuf, flen);
							read_cap = flen;
						}
					}
				}
			} else {
				uint8_t hdr[GT9976_THP_HDR_LEN];
				if (gt_spi_read(gIn.ic.frame_addr, hdr, GT9976_THP_HDR_LEN) &&
				    wuji_goodix_check_thp_hdr(hdr, &flen) &&
				    flen <= sizeof(gIn.thpBuf)) {
					uint16_t hseq = (uint16_t)hdr[1] | ((uint16_t)hdr[2] << 8);
					if (!gIn.hasThpSeq || hseq != gIn.lastThpSeq) {
						if (flen > gIn.knownThpLen) gIn.knownThpLen = flen;
						t0 = mach_absolute_time();
						have_frame = gt_spi_read(gIn.ic.frame_addr, gIn.thpBuf, flen);
						read_cap = flen;
					}
				}
			}
			if (have_frame) {
				uint64_t ns = 0;
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
				__atomic_store_n(&gIn.lastReadUs, (uint32_t)(ns / 1000ULL), __ATOMIC_RELAXED);
				/* Clear sync byte (matches goodix_poll_rawdata 0x10830) so GPIO 158 releases HIGH */
				uint8_t zero = 0;
				(void)gt_spi_write(gIn.ic.frame_addr, &zero, 1U);

				struct wuji_thp_frame_meta meta;
				uint8_t tx_cnt = gIn.thp.cols ? gIn.thp.cols : 28U;
				uint8_t rx_cnt = gIn.thp.rows ? gIn.thp.rows : 44U;
				const int16_t *raw_grid = wuji_goodix_extract_thp_mutual_ex(
				    gIn.thpBuf, read_cap, tx_cnt, rx_cnt, &meta);
				if (!raw_grid) {
					/* Torn/invalid frame: preserve current active contacts (rc stays -1 -> NO bogus lift-up!) */
					if (meta.fail_reason == WUJI_THP_FAIL_SEQ) {
						__atomic_fetch_add(&gIn.thpTornDrops, 1U, __ATOMIC_RELAXED);
					}
					if (gIn.failMeta.fail_reason == 0U) {
						gIn.failMeta = meta;
					}
					if (__atomic_load_n(&gIn.thpOkFrames, __ATOMIC_RELAXED) == 0U) {
						gIn.lastMeta = meta;
					}
				} else {
					bool is_new = !gIn.hasThpSeq || (meta.head_seq != gIn.lastThpSeq);
					if (!is_new) {
						/* r40 stopgap: skip duplicate head_seq frames cleanly so warmup & backboardd never flood */
						__atomic_fetch_add(&gIn.thpDupDrops, 1U, __ATOMIC_RELAXED);
					} else {
						gIn.lastThpSeq = meta.head_seq;
						gIn.hasThpSeq = true;
						gIn.lastValidFrameNs = poll_now_ns;
						gIn.lastMeta = meta;
						__atomic_fetch_add(&gIn.thpOkFrames, 1U, __ATOMIC_RELAXED);
						wuji_goodix_transpose_thp_tx_major(raw_grid, gIn.thpGridBuf, tx_cnt, rx_cnt);
						uint32_t now_ms = (uint32_t)(poll_now_ns / 1000000ULL);
						uint32_t dt_us = 8333U;
						if (gIn.lastThpNowNs != 0ULL && poll_now_ns > gIn.lastThpNowNs) {
							uint64_t diff_us = (poll_now_ns - gIn.lastThpNowNs) / 1000ULL;
							if (diff_us >= 1000ULL && diff_us <= 100000ULL) {
								dt_us = (uint32_t)diff_us;
							}
						}
						gIn.lastThpNowNs = poll_now_ns;
						rc = wuji_thp_tracker_process_ex(&gIn.thp, gIn.thpGridBuf, WUJI_THP_PRESS_PEAK, now_ms, dt_us, &frame);
						if (rc > 0 && (gIn.swapXy || gIn.invertX || gIn.invertY)) {
							for (uint8_t i = 0; i < frame.count; i++) {
								uint16_t sx = frame.pts[i].x_sub, sy = frame.pts[i].y_sub;
								wuji_touch_map_coords_subpx(sx, sy, WUJI_TOUCH_SUBPX_MAX_X, WUJI_TOUCH_SUBPX_MAX_Y,
								    gIn.swapXy, gIn.invertX, gIn.invertY,
								    &frame.pts[i].x_sub, &frame.pts[i].y_sub);
								frame.pts[i].x = (uint16_t)(((uint32_t)frame.pts[i].x_sub + 5U) / 10U);
								frame.pts[i].y = (uint16_t)(((uint32_t)frame.pts[i].y_sub + 5U) / 10U);
							}
						}
						if (!screen_off) {
							bool any_pending = false;
							for (uint8_t s = 0; s < WUJI_TOUCH_MAX_CONTACTS; s++) {
								if (gIn.thp.slots[s].state != 0U) { any_pending = true; break; }
							}
							if (rc > 0 || any_pending || gIn.hadTouch) {
								gIn.activeTailUntilNs = poll_now_ns + 2500000000ULL;
							}
						}
					}
				}
			}
		}

		if (rc >= 0) {
			uint16_t cur_mask = 0U;
			for (uint8_t i = 0; i < frame.count && i < WUJI_TOUCH_MAX_CONTACTS; i++) {
				if (frame.pts[i].valid && frame.pts[i].id < WUJI_TOUCH_MAX_CONTACTS) {
					cur_mask |= (uint16_t)(1U << frame.pts[i].id);
				}
			}
			if (!screen_off && (frame.count > 0U || gIn.hadTouch)) {
				gIn.activeTailUntilNs = poll_now_ns + 2500000000ULL;
			}
			/* Never throttle ANY contact Down/Up or simultaneous slot-swap transition! */
			bool transition = (cur_mask != gIn.prevSlotMask) || (frame.count != gIn.prevTouchCnt);
			if (frame.count > 0U || gIn.hadTouch) {
				uint64_t now_ns = 0;
				absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
				/* fix6/fix21: Deliver full native 120 Hz THP stream (head_seq deduplicates frames;
				 * 2 ms guard never throttles Down/Up/slot transitions). */
				bool allow = transition || (now_ns - gIn.lastHidSendNs >= 2000000ULL);
				if (allow) {
					uint16_t st = (uint16_t)((now_ns / 100000ULL) & 0xFFFFU);
					if (gIn.hasScanTime && st == gIn.scanTime) {
						st = (uint16_t)(st + 1U);
					}
					gIn.scanTime = st;
					gIn.hasScanTime = true;
					gIn.lastHidSendNs = now_ns;

					/* fix13: Removed legacy r63 y>=2440->2560 clamp; portrait Dock taps land at y=2464..2507 and
					 * clamping frame 0 to 2560 caused false FromEdgeTip + 70px jump -> SBDeckSwitcher soft cancel.
					 * Genuine bottom-edge swipes naturally start at y>=2550 (within gEdgeYBottomPx=10). */
					uint8_t rpt[WUJI_HID_TOUCH_RPT_LEN];
					wuji_hid_encode_touch_report_ex(&frame, &gIn.lastSentFrame, gIn.scanTime, rpt);
					(void)wuji_hid_input_send_touch_ts(hid, rpt, edge_abs_ts);
					if (frame.count > 0U) {
						__atomic_fetch_add(&pagani_input_touch_events, 1U, __ATOMIC_RELEASE);
						if (!gIn.hadTouch) {
							wuji_cpufreq_kick_touch();
						}
					}
					/* r60: Bottom Home-Bar swipe-up recognizer:
					 * - Quick swipe up from bottom edge (y>=2420, dy>=150) -> 1x Menu(0x40) (Home / Unlock)
					 * - Swipe up & hold >=420ms -> 2x Menu(0x40) (App Switcher) */
					if (frame.count == 1U && !gIn.hadTouch) {
						uint16_t sx = frame.pts[0].x, sy = frame.pts[0].y;
						if (false && sy >= 2420U && sx >= 220U && sx <= 1380U) { /* r61: native FromEdgeTip (0x800) active */
							gIn.homeSwipeArmed = true;
							gIn.homeSwipeFired = false;
							gIn.homeStartX = sx;
							gIn.homeStartY = sy;
							gIn.homeStartNs = now_ns;
							gIn.homeHighNs = 0ULL;
						} else {
							gIn.homeSwipeArmed = false;
						}
					} else if (frame.count > 1U) {
						gIn.homeSwipeArmed = false;
					} else if (frame.count == 1U && gIn.homeSwipeArmed && !gIn.homeSwipeFired) {
						int32_t dy = (int32_t)gIn.homeStartY - (int32_t)frame.pts[0].y;
						int32_t dx = (int32_t)frame.pts[0].x - (int32_t)gIn.homeStartX;
						if (dx < 0) dx = -dx;
						if (dy >= 150 && dy > dx * 2) {
							if (gIn.homeHighNs == 0ULL) gIn.homeHighNs = now_ns;
							if (now_ns - gIn.homeHighNs >= 420000000ULL && gIn.homePulseStep == 0U) {
								gIn.homeSwipeFired = true;
								gIn.homeDoubleClick = true;
								gIn.homePulseStep = 1U;
								gIn.homePulseNextNs = now_ns + 55000000ULL;
								__atomic_fetch_add(&gIn.homeSwipeCount, 1U, __ATOMIC_RELAXED);
								uint8_t brpt[WUJI_HID_BUTTON_RPT_LEN];
								wuji_hid_encode_button_report(gIn.lastPhysBtn | WUJI_BTN_HOME, brpt);
								if (btnHid) (void)wuji_hid_input_send_buttons(btnHid, brpt);
							}
						}
					} else if (frame.count == 0U && gIn.homeSwipeArmed) {
						if (!gIn.homeSwipeFired && gIn.homeHighNs != 0ULL &&
						    now_ns - gIn.homeStartNs <= 750000000ULL && gIn.homePulseStep == 0U) {
							gIn.homeSwipeFired = true;
							gIn.homeDoubleClick = false;
							gIn.homePulseStep = 1U;
							gIn.homePulseNextNs = now_ns + 55000000ULL;
							__atomic_fetch_add(&gIn.homeSwipeCount, 1U, __ATOMIC_RELAXED);
							uint8_t brpt[WUJI_HID_BUTTON_RPT_LEN];
							wuji_hid_encode_button_report(gIn.lastPhysBtn | WUJI_BTN_HOME, brpt);
							if (btnHid) (void)wuji_hid_input_send_buttons(btnHid, brpt);
						}
						gIn.homeSwipeArmed = false;
					}
					__atomic_fetch_add(&gIn.tchFrames, 1U, __ATOMIC_RELAXED);
					__atomic_store_n(&gIn.tchActive, frame.count, __ATOMIC_RELAXED);
					gIn.lastSentFrame = frame;
					gIn.prevSlotMask = cur_mask;
					gIn.hadTouch = (frame.count > 0U);
					gIn.prevTouchCnt = frame.count;
				}
			}
		}
	}

	/* Dedicated polling thread cadence (TLMM summary GIC INTID 240 remains MASKED!):
	 * - Screen OFF: 50 ms (physical buttons only, zero SPI DMA)
	 * - Active / tail / warmup (fast bus): 250 us GPIO 158 falling-edge poll
	 * - Screen ON idle (fast bus): 2 ms */
	bool keep_fast = (!screen_off && (gIn.hadTouch || poll_now_ns < gIn.activeTailUntilNs ||
	                  (gIn.thpMode && !gIn.thp.base_ready)));
	if (screen_off) return 50000U;
	if (fast_bus && keep_fast) return 250U;
	if (fast_bus) return 2000U;
	return (gIn.hadTouch || irq_low) ? 8000U : 16000U;
}

static void
wuji_input_poll_cb(thread_call_param_t, thread_call_param_t)
{
	uint32_t sleep_us = wuji_input_poll_once();
	if (gIn.pollCall && !__atomic_load_n(&gIn.pollThreadStarted, __ATOMIC_ACQUIRE)) {
		uint64_t dl = 0;
		clock_interval_to_deadline(sleep_us, NSEC_PER_USEC, &dl);
		thread_call_enter_delayed(gIn.pollCall, dl);
	}
}

static void
wuji_input_poll_thread(void *, wait_result_t)
{
	thread_set_thread_name(current_thread(), "wuji-touch");
	/* Dedicated GPIO 158 polling loop; SM8850 TLMM summary INTID 240 stays MASKED. */
	for (;;) {
		uint32_t sleep_us = wuji_input_poll_once();
		assert_wait_timeout(reinterpret_cast<event_t>(&gIn.pollWake),
		                    THREAD_UNINT, sleep_us, NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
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
		/* r61: Read-only 120ms hardware TE (TLMM GPIO86) frequency & pulse-width probe */
		volatile uint32_t *te_cfg_reg = (volatile uint32_t *)((volatile uint8_t *)gIn.tlmm + kGpioPanelTe * kTlmmPinStride);
		gIn.teCfg = *te_cfg_reg;
		uint64_t t0 = mach_absolute_time(), t_now = t0, elapsed_ns = 0;
		bool prev_hi = tlmm_get_in(kGpioPanelTe);
		uint32_t edges = 0, hi_samples = 0, total_samples = 0;
		while (elapsed_ns < 120000000ULL) {
			bool hi = tlmm_get_in(kGpioPanelTe);
			if (hi && !prev_hi) edges++;
			if (hi) hi_samples++;
			total_samples++;
			prev_hi = hi;
			IODelay(10);
			t_now = mach_absolute_time();
			absolutetime_to_nanoseconds(t_now - t0, &elapsed_ns);
		}
		gIn.teEdges = edges;
		gIn.teHz = (elapsed_ns > 0) ? (uint32_t)(((uint64_t)edges * 1000000000ULL + (elapsed_ns / 2ULL)) / elapsed_ns) : 0U;
		gIn.teHighUs = (edges > 0 && total_samples > 0) ? (uint32_t)(((uint64_t)hi_samples * (elapsed_ns / 1000ULL)) / ((uint64_t)total_samples * edges)) : 0U;
		/* r62: Initialize hardware TE clock anchor & period for 120 Hz tear-free present pacing */
		if (gIn.teHz >= 50U && gIn.teHz <= 175U) {
			/* Snap to standard refresh rate if within 5 Hz (117 Hz measured over 120ms -> 120 Hz exact) */
			uint32_t nom_hz = (gIn.teHz >= 112U && gIn.teHz <= 128U) ? 120U :
			                  (gIn.teHz >= 55U && gIn.teHz <= 65U)   ? 60U  : gIn.teHz;
			uint32_t p_us = 1000000U / nom_hz;
			uint64_t p_abs = 0;
			nanoseconds_to_absolutetime((uint64_t)p_us * 1000ULL, &p_abs);
			gIn.tePeriodUs = p_us;
			__atomic_store_n(&gIn.tePeriodAbs, p_abs, __ATOMIC_RELEASE);
			/* Capture one crisp rising edge for initial anchor */
			uint64_t lt0 = mach_absolute_time(), l_ns = 0;
			bool lp = tlmm_get_in(kGpioPanelTe);
			while (l_ns < 12000000ULL) {
				bool cur = tlmm_get_in(kGpioPanelTe);
				if (cur && !lp) {
					__atomic_store_n(&gIn.teAnchorAbs, mach_absolute_time(), __ATOMIC_RELEASE);
					__atomic_fetch_add(&gIn.teLockCount, 1U, __ATOMIC_RELAXED);
					break;
				}
				lp = cur;
				IODelay(15);
				absolutetime_to_nanoseconds(mach_absolute_time() - lt0, &l_ns);
			}
		}
		/* Keep wuji_hid_dispatch_edge_hook strongly referenced */
		volatile uintptr_t keep_edge_hook = (uintptr_t)&wuji_hid_dispatch_edge_hook;
		(void)keep_edge_hook;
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
					printf("wuji: hid: touch started (Transport=FIFO, 10-touch %ux%u, 24A446 FromEdgeTip ready)\n",
					    WUJI_DISP_WIDTH, WUJI_DISP_HEIGHT);
				} else {
					printf("wuji: hid: touch WujiHidInput start failed\n");
					if (svc) { svc->detach(provider); svc->release(); }
				}
				IOService *bsvc = wuji_hid_buttons_allocate();
				if (bsvc && bsvc->init() && bsvc->attach(provider) && bsvc->start(provider)) {
					__atomic_store_n(&gIn.btnHidSvc, bsvc, __ATOMIC_RELEASE);
					printf("wuji: hid: buttons started (Transport=Virtual, vol+/vol-/pwr/home)\n");
				} else {
					printf("wuji: hid: buttons WujiHidInput start failed\n");
					if (bsvc) { bsvc->detach(provider); bsvc->release(); }
				}
			} else {
				printf("wuji: hid: postModLoad failed rc=0x%x\n", pmrc);
			}
		}
	}

	if (__atomic_load_n(&gIn.tePeriodAbs, __ATOMIC_ACQUIRE) != 0ULL && !gIn.teRelockCall) {
		gIn.teRelockCall = thread_call_allocate(wuji_te_relock_cb, nullptr);
		if (gIn.teRelockCall) {
			uint64_t te_dl = 0;
			clock_interval_to_deadline(500U, NSEC_PER_MSEC, &te_dl);
			thread_call_enter_delayed(gIn.teRelockCall, te_dl);
		}
	}
	thread_t poll_th = nullptr;
	if (kernel_thread_start(wuji_input_poll_thread, nullptr, &poll_th) == KERN_SUCCESS) {
		__atomic_store_n(&gIn.pollThreadStarted, 1U, __ATOMIC_RELEASE);
		thread_deallocate(poll_th);
		printf("wuji: in: dedicated touch poll thread started (250us/2ms, INTID240 masked)\n");
	} else {
		/* Safe fallback if kernel_thread_start fails */
		gIn.pollCall = thread_call_allocate(wuji_input_poll_cb, nullptr);
		if (gIn.pollCall) {
			uint64_t dl = 0;
			clock_interval_to_deadline(50U, NSEC_PER_MSEC, &dl);
			thread_call_enter_delayed(gIn.pollCall, dl);
		}
	}
}

static bool __attribute__((noinline))
stage_s3_cmddb_rsc(void)
{
	printf("wuji: in: S3 cmddb+rsc\n");
	static const char *const kNames[3] = { "L4B_E0", "ldob4", "L4B" };
	uint32_t l4b_addr = 0;
	for (unsigned i = 0; i < 3U; i++) {
		if (cmd_db_lookup_mmio(kNames[i], &gIn.cmdDbInfo)) {
			l4b_addr = gIn.cmdDbInfo.found_addr;
			break;
		}
	}
	printf("wuji: in: S3 hdr=0x%08x ver=0x%08x vrm=%u\n",
	    gIn.cmdDbInfo.magic, gIn.cmdDbInfo.version, gIn.cmdDbInfo.vrm_count);
	if (!l4b_addr && gIn.cmdDbInfo.l_sample_count > 0U) {
		printf("wuji: in: S3 vrm-L:");
		for (uint8_t i = 0; i < gIn.cmdDbInfo.l_sample_count; i++) {
			printf(" %s", gIn.cmdDbInfo.l_samples[i]);
		}
		printf("\n");
	}
	bool iovdd_ok = l4b_addr ? rpmh_vote_vrm(l4b_addr, 1800U, 1U, 7U /* PMIC7 LDO HPM/FAST */) : false;
	gIn.s3Addr = l4b_addr;
	gIn.s3Ok   = iovdd_ok ? 1U : 0U;
	printf("wuji: in: S3 done l4b=0x%x ok=%d\n", l4b_addr, iovdd_ok ? 1 : 0);
	return iovdd_ok;
}

static bool __attribute__((noinline))
stage_s4_spmi_avdd(void)
{
	printf("wuji: in: S4 spmi-avdd\n");
	int32_t apid = -1;
	uint8_t owner = 0xFFU;
	bool avdd_ok = pmic_enable_touch_avdd(&apid, &owner);
	gIn.s4Apid = apid;
	gIn.s4Own  = owner;
	gIn.s4Ok   = avdd_ok ? 1U : 0U;
	printf("wuji: in: S4 ver=0x%08x apid=%d owner=%u ok=%d\n",
	    gIn.spmiVer, (int)apid, (unsigned)owner, avdd_ok ? 1 : 0);
	return avdd_ok;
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
			memset(thp_hdr, 0, sizeof(thp_hdr));
			bool thp_ok = gt_spi_read(gIn.ic.frame_addr, thp_hdr, sizeof(thp_hdr)) &&
			              wuji_goodix_check_thp_hdr(thp_hdr, &flen);
			if (!thp_ok) {
				uint8_t zero = 0;
				(void)gt_spi_write(gIn.ic.frame_addr, &zero, 1U);
				IOSleep(25);
				thp_ok = gt_spi_read(gIn.ic.frame_addr, thp_hdr, sizeof(thp_hdr)) &&
				         wuji_goodix_check_thp_hdr(thp_hdr, &flen);
			}
			memcpy(gIn.firstPkt8, thp_hdr, sizeof(gIn.firstPkt8));
			if (thp_ok) {
				gIn.thpMode = true;
				gIn.knownThpLen = flen;
				/* TB324ZC mutual matrix: sen_num(44) rows (Y) x drv_num(28) cols (X) */
				wuji_thp_tracker_init(&gIn.thp,
				                      gIn.ic.sen_num ? gIn.ic.sen_num : 44U,
				                      gIn.ic.drv_num ? gIn.ic.drv_num : 28U);
			}
		} else {
			(void)gt_spi_read(gIn.ic.touch_data_addr, gIn.firstPkt8, sizeof(gIn.firstPkt8));
		}
		__atomic_store_n(&gIn.chipReady, 1U, __ATOMIC_RELEASE);
	}

	const char *bus_str = (gIn.busMode == kBusGeniDma)  ? "dma"  :
	                      (gIn.busMode == kBusGeniFifo) ? "fifo" :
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
	uint8_t owner = 0xFFU;
	int32_t apid = spmi_find_apid(kPmk8850Sid, kPonHlosPid, &owner);
	uint8_t rt = 0xFFU;
	bool pon_ok = false;
	uint32_t slot_off = 0;
	if (apid >= 0 &&
	    wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)apid, kSpmiAppsEe,
	                              true /* obsrvr (read-only safe across all EEs) */,
	                              owner, kSpmiObsrvrSize, &slot_off)) {
		uint32_t slot_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x20U : 0x1000U;
		volatile uint8_t *va = nullptr;
		IOMemoryMap *m = map_phys_slot_nc(kSpmiObsrvrBase + (uint64_t)slot_off, slot_sz, &va);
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
	gIn.s6Apid = apid;
	gIn.s6Rt   = rt;
	gIn.s6Ok   = pon_ok ? 1U : 0U;
	__atomic_store_n(&gIn.summaryReady, 1U, __ATOMIC_RELEASE);
	printf("wuji: in: S6 apid=%d rt=0x%02x ok=%d\n", (int)apid, (unsigned)rt, pon_ok ? 1 : 0);
}

extern "C" {

void
wuji_input_get_stats(uint32_t *tch_frames, uint32_t *tch_active, uint32_t *btn_events)
{
	if (!__atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE)) {
		if (tch_frames) *tch_frames = 0U;
		if (tch_active) *tch_active = 0U;
		if (btn_events) *btn_events = 0U;
		return;
	}
	if (tch_frames) *tch_frames = __atomic_load_n(&gIn.tchFrames, __ATOMIC_RELAXED);
	if (tch_active) *tch_active = __atomic_load_n(&gIn.tchActive, __ATOMIC_RELAXED);
	if (btn_events) *btn_events = __atomic_load_n(&gIn.btnEvents, __ATOMIC_RELAXED);
}

void
wuji_input_dump_summary(void)
{
	if (!__atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE)) return;
	int irq_lvl = gIn.tlmm ? (tlmm_get_in(kGpioTouchIrq) ? 1 : 0) : -1;
	uint32_t polls = __atomic_load_n(&gIn.tchPolls, __ATOMIC_RELAXED);
	uint32_t h_desc = 0, h_open = 0, h_rep = 0;
	uint32_t b_desc = 0, b_open = 0, b_rep = 0;
	int32_t h_err = 0, b_err = 0;
	char h_drv[96], b_drv[96];
	h_drv[0] = '\0';
	b_drv[0] = '\0';
	IOService *hid = __atomic_load_n(&gIn.hidSvc, __ATOMIC_ACQUIRE);
	wuji_hid_input_get_diag(hid, &h_desc, &h_open, &h_rep, &h_err, h_drv, sizeof(h_drv));
	IOService *bhid = __atomic_load_n(&gIn.btnHidSvc, __ATOMIC_ACQUIRE);
	wuji_hid_input_get_diag(bhid, &b_desc, &b_open, &b_rep, &b_err, b_drv, sizeof(b_drv));

	printf("wuji: in-summary: ready=%u S2(%u,0x%02x) S3(0x%08x,%u,0x%x,%u) S4(0x%08x,%d,%u,%u) S5(%u,0x%02x) touch(%s,%s/%s,ic=%u,d=0x%x,irq=%d,p=%u) S6(%d,0x%02x,%u) hid(desc=%u,open=%u,rep=%u/0x%x,drv=%s) btn(open=%u,rep=%u,drv=%s)\n",
	    (unsigned)__atomic_load_n(&gIn.summaryReady, __ATOMIC_ACQUIRE),
	    (unsigned)gIn.s2Link, (unsigned)gIn.s2Rb,
	    gIn.cmdDbInfo.magic, gIn.cmdDbInfo.vrm_count, gIn.s3Addr, (unsigned)gIn.s3Ok,
	    gIn.spmiVer, (int)gIn.s4Apid, (unsigned)gIn.s4Own, (unsigned)gIn.s4Ok,
	    (unsigned)gIn.s5Link, (unsigned)gIn.s5Rb,
	    gIn.thpMode ? "thp" : "coord",
	    gIn.ver.valid ? gIn.ver.rom_pid : "?",
	    gIn.ver.valid ? gIn.ver.patch_pid : "?",
	    (unsigned)gIn.ic.length,
	    gIn.thpMode ? gIn.ic.frame_addr : gIn.ic.touch_data_addr,
	    irq_lvl, (unsigned)polls,
	    (int)gIn.s6Apid, (unsigned)gIn.s6Rt, (unsigned)gIn.s6Ok,
	    (unsigned)h_desc, (unsigned)h_open, (unsigned)h_rep, (unsigned)h_err, h_drv,
	    (unsigned)b_open, (unsigned)b_rep, b_drv);
	printf("wuji: in-hw: l4b(ap=%d st=%02x en=%02x md=%02x mv=%u) avdd(st=%02x rt=%02x drv=%02x 40=%02x.%02x.%02x.%02x.%02x) cfg(7=%x 48=%x 49=%x 50=%x 51=%x miso=%d) r14=%02x%02x%02x%02x ic(tx=%u rx=%u cmd=0x%x f=0x%x c=0x%x) pkt=%02x%02x%02x%02x%02x%02x%02x%02x\n",
	    (int)gIn.l4bApid, (unsigned)gIn.l4bStatus, (unsigned)gIn.l4bEn,
	    (unsigned)gIn.l4bMode, (unsigned)gIn.l4bMv,
	    (unsigned)gIn.avddSubtype, (unsigned)gIn.avddStatus, (unsigned)gIn.avddDrv,
	    (unsigned)gIn.avddRegs[0], (unsigned)gIn.avddRegs[1], (unsigned)gIn.avddRegs[2],
	    (unsigned)gIn.avddRegs[3], (unsigned)gIn.avddRegs[4],
	    gIn.cfgRst, gIn.cfg48, gIn.cfg49, gIn.cfg50, gIn.cfg51, (int)gIn.misoLvl,
	    (unsigned)gIn.rawVer4[0], (unsigned)gIn.rawVer4[1],
		(unsigned)gIn.rawVer4[2], (unsigned)gIn.rawVer4[3],
	    (unsigned)gIn.ic.drv_num, (unsigned)gIn.ic.sen_num,
	    gIn.ic.cmd_addr, gIn.ic.frame_addr, gIn.ic.touch_data_addr,
	    (unsigned)gIn.firstPkt8[0], (unsigned)gIn.firstPkt8[1],
	    (unsigned)gIn.firstPkt8[2], (unsigned)gIn.firstPkt8[3],
	    (unsigned)gIn.firstPkt8[4], (unsigned)gIn.firstPkt8[5],
	    (unsigned)gIn.firstPkt8[6], (unsigned)gIn.firstPkt8[7]);
	printf("wuji: in-spi: s5b=%u cbcr=0x%x smmu=%d/%d dfs=%u/%u div=%u se=%uM ifd=0x%x dma=0x%x rc=%d tin=%u rin=%u rb=0x%02x khz=%u\n",
	    (unsigned)gIn.s5bRc, (unsigned)gIn.s5bCbcrFail,
	    (int)gIn.smmuSlot, (int)gIn.smmuBank,
	    (unsigned)gIn.dfsEn, (unsigned)gIn.dfsSel, (unsigned)gIn.geniDiv,
	    (unsigned)(gIn.seClkHz / 1000000U),
	    gIn.geniIfDis, gIn.geniDmaEn,
	    (gIn.geniInitRc != 0) ? (int)gIn.geniInitRc : (int)__atomic_load_n(&gIn.lastGeniRc, __ATOMIC_RELAXED),
	    gIn.geni.last_tx_in, gIn.geni.last_rx_in,
	    (unsigned)gIn.s5bLinkRb, (unsigned)(gIn.geniSpeedHz / 1000U));
	const char *cal_bus = (gIn.busMode == kBusGeniDma)  ? "dma"  :
	                      (gIn.busMode == kBusGeniFifo) ? "fifo" :
	                      (gIn.busMode == kBusGpioSpi)  ? "gpio" : "none";
	uint32_t _ec = 0U, _em = 0U, _est = 0U, _ecop = 0U, _ebad = 0U;
	wuji_hid_get_edge_stats(&_ec, &_em);
	wuji_hid_get_edge_install(&_est, &_ecop, &_ebad);
	printf("wuji: tch-cal: bus=%s flen=%u sub=%u type=0x%x mlen=%u base=%d min=%d max=%d idle_maxd=%d last=(%u,%u) ok=%u dup=%u torn=%u fail=%u hseq=0x%x tseq=0x%x us=%u pkd=%d ent=%d/%d edge=%u cm=%d rebal=%u palm=%u etip=%u/%u(st=%u,%u,%u) te(0x%x,%uHz,%uus)\n",
	    cal_bus,
	    (unsigned)gIn.lastMeta.frame_len, (unsigned)gIn.lastMeta.sub_cnt,
	    (unsigned)gIn.lastMeta.pkg_type, (unsigned)gIn.lastMeta.mutual_len,
	    (int)gIn.thp.last_base_avg, (int)gIn.thp.last_min, (int)gIn.thp.last_max,
	    (int)gIn.thp.last_idle_maxd,
	    (unsigned)gIn.thp.last_touch_x, (unsigned)gIn.thp.last_touch_y,
	    (unsigned)__atomic_load_n(&gIn.thpOkFrames, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gIn.thpDupDrops, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gIn.thpTornDrops, __ATOMIC_RELAXED),
	    (unsigned)gIn.failMeta.fail_reason,
	    (unsigned)gIn.failMeta.head_seq,
	    (unsigned)gIn.failMeta.tail_seq,
	    (unsigned)__atomic_load_n(&gIn.lastReadUs, __ATOMIC_RELAXED),
	    (int)gIn.thp.max_peak_diff,
	    (int)(gIn.thp.last_press_peak ? gIn.thp.last_press_peak : WUJI_THP_PRESS_PEAK),
	    (int)(gIn.thp.last_release_peak ? gIn.thp.last_release_peak : WUJI_THP_RELEASE_PEAK),
	    (unsigned)__atomic_load_n(&gIn.irqEdgeCount, __ATOMIC_RELAXED),
	    (int)gIn.thp.last_cm_offset,
	    (unsigned)gIn.thp.rebal_count,
	    (unsigned)gIn.thp.palm_drops,
	    (unsigned)_em, (unsigned)_ec, (unsigned)_est, (unsigned)_ecop, (unsigned)_ebad,
	    (unsigned)gIn.teCfg, (unsigned)gIn.teHz, (unsigned)gIn.teHighUs);
	if (gIn.s3Addr == 0U && gIn.cmdDbInfo.l_sample_count > 0U) {
		printf("wuji: in-summary-vrm:");
		uint8_t lim = gIn.cmdDbInfo.l_sample_count > 6U ? 6U : gIn.cmdDbInfo.l_sample_count;
		for (uint8_t i = 0; i < lim; i++) {
			printf(" %s", gIn.cmdDbInfo.l_samples[i]);
		}
		printf("\n");
	}
}

void
wuji_input_probe(void)
{
	if (!wuji_input_ensure_state()) return;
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
	unsigned use_geni = 1; /* r36: enable GCC-clocked QUP4 SE19 hardware SPI by default (wuji-touch-geni=0 forces GPIO-SPI) */
	(void)PE_parse_boot_argn("wuji-touch-geni", &use_geni, sizeof(use_geni));
	unsigned spi_mhz = 20; /* safe default: 20 MHz */
	(void)PE_parse_boot_argn("wuji-touch-spi-mhz", &spi_mhz, sizeof(spi_mhz));
	if (spi_mhz < 1U) spi_mhz = 1U;
	if (spi_mhz > 40U) spi_mhz = 40U;
	gIn.spiMaxHz = spi_mhz * 1000000U;

	wuji_btn_debouncer_init(&gIn.btnDeb, 2U);
	gIn.l4bApid = -1; gIn.s4Apid = -1; gIn.s4Own = 0xFFU; gIn.s6Apid = -1; gIn.s6Rt = 0xFFU;

	/* S1: Zero-risk TLMM (0x0F100000) + Vol+ (GPIO 101) + WujiHidInput + poll start */
	stage_s1_tlmm_hid();

	/* S2: Pure TLMM 4-wire GPIO-SPI probe FIRST (zero QUP/RPMh/SPMI MMIO risk!) */
	uint8_t rb0 = 0xFFU;
	bool iovdd_ok = false;
	bool avdd_ok = false;
	if (gIn.tlmm) {
		printf("wuji: in: S2 gpio-spi-probe\n");
		gt_reset_chip(20U);
		gpio_spi_init_pins();
		gIn.busMode = kBusGpioSpi;
		gIn.linkOk = gt_link_test(&rb0);
		gIn.s2Link = gIn.linkOk ? 1U : 0U; gIn.s2Rb = rb0;
		printf("wuji: in: S2 done link=%d rb=0x%02x\n", gIn.linkOk ? 1 : 0, (unsigned)rb0);
	}

	/* S3..S5: Hold Reset LOW before powering rails (matches stock goodix_thp_power_on!) */
	if (!gIn.linkOk && gIn.tlmm) {
		tlmm_config_gpio(kGpioTouchRst, true, 0U, 5U);
		tlmm_set_out(kGpioTouchRst, false);
		IOSleep(5);

		iovdd_ok = stage_s3_cmddb_rsc();
		IOSleep(1);
		avdd_ok = stage_s4_spmi_avdd();
		IOSleep(20);

		printf("wuji: in: S5 gpio-spi-retry\n");
		/* Release Reset HIGH and wait 250 ms (quiet boot has zero vc-text printf delay, and
		 * GT9976N internal MCU needs ~200-250 ms post-reset to populate 0x10070 ic_info checksum) */
		tlmm_set_out(kGpioTouchRst, true);
		IOSleep(250);
		gpio_spi_init_pins();
		gIn.busMode = kBusGpioSpi;
		gIn.linkOk = gt_link_test(&rb0);
		gIn.s5Link = gIn.linkOk ? 1U : 0U; gIn.s5Rb = rb0;
		printf("wuji: in: S5 done link=%d rb=0x%02x\n", gIn.linkOk ? 1 : 0, (unsigned)rb0);
	}

	/* S5b: Upgrade to hardware QUP4 SE19 SPI (up to 20 MHz -> ~1.36 ms per 3,402 B THP4 frame!)
	 * ONLY after enabling & verifying all 5 GCC QUP4 CBCRs (CLK_OFF == 0). Keeps GPIO 51 (CS) in
	 * software GPIO mode so Goodix CS timing is 100% glitch-free. Falls back cleanly to GPIO-SPI. */
	/* Wait until GT9976N MCU finishes populating 0x10070 ic_info checksum before S5b DMA speed test
	 * (prevents quiet-boot race where SPI SRAM responds 0xAA at 100 ms while ic_info is still booting). */
	if (gIn.linkOk && gIn.tlmm) {
		uint8_t ic_pre[GT9976_IC_INFO_MAX_LEN];
		struct wuji_goodix_ic_info pre_ic;
		for (int w = 0; w < 12; w++) {
			if (gt_spi_read(GT9976_ADDR_IC_INFO, ic_pre, sizeof(ic_pre)) &&
			    wuji_goodix_parse_ic_info(ic_pre, sizeof(ic_pre), &pre_ic)) {
				break;
			}
			IOSleep(25);
		}
	}

	gIn.s5bRc = 1U;
	gIn.s5bLinkRb = 0xFFU;
	if (gIn.linkOk && use_geni && gIn.tlmm) {
		if (!gcc_enable_qup4_se19_clocks()) {
			gIn.s5bRc = 1U; /* gcc_cbcr */
		} else {
			printf("wuji: in: S5b geni-probe\n");
			gIn.wrap4Map = map_phys_nc(kQup4WrapBase, kQup4WrapSize, &gIn.wrap4);
			gIn.se19Map  = map_phys_nc(kQupSe19Base,  kQupSe19Size,  &gIn.se19);
			bool geni_ok = false;
			gIn.s5bRc = 2U; /* geni_init */
			if (gIn.wrap4 && gIn.se19) {
				uint32_t se_rev = mmio_rd32(gIn.se19, GENI_FW_REVISION_RO);
				uint32_t if_dis = mmio_rd32(gIn.se19, GENI_IF_DISABLE_RO);
				uint32_t dma_en = mmio_rd32(gIn.se19, SE_GENI_DMA_MODE_EN);
				uint32_t gsi_en = mmio_rd32(gIn.se19, SE_GSI_EVENT_EN);
				uint32_t irq_en = mmio_rd32(gIn.se19, SE_IRQ_EN);
				uint32_t q_ver  = mmio_rd32(gIn.wrap4, QUPV3_HW_VER_REG);
				gIn.geniHwVer = q_ver;
				gIn.geniFwRev = se_rev;
				gIn.geniIfDis = if_dis;
				gIn.geniDmaEn = dma_en;
				gIn.geniGsiEn = gsi_en;
				gIn.geniIrqEn = irq_en;
				gIn.smmuSlot  = -1;
				gIn.smmuBank  = -1;
				printf("wuji: in: S5b se fw=0x%08x ifd=0x%x dma=0x%x gsi=0x%x irq=0x%x ver=0x%08x\n",
				    se_rev, if_dis, dma_en, gsi_en, irq_en, q_ver);
				uint32_t proto = (se_rev >> GENI_FW_PROTO_SHIFT) & 0xFFU;
				if (proto == GENI_PROTO_SPI) {
					bool want_dma = ((if_dis & GENI_FIFO_IF_DISABLE) != 0U) || (dma_en != 0U);
					bool dma_ready = false;
					if (want_dma) {
						if (!smmu_bypass_qup4_sid(kQup4SmmuSid, &gIn.smmuSlot, &gIn.smmuBank)) {
							gIn.s5bRc = 4U; /* smmu_fail: NEVER DMA without SMMU bypass! */
						} else if (!alloc_geni_dma_buffers()) {
							gIn.s5bRc = 5U; /* dma_alloc */
						} else {
							dma_ready = true;
						}
					}
					if (!want_dma || dma_ready) {
						/* Mux ONLY GPIO 48..50 (MISO/MOSI/CLK) -> func 1 (qup4_se0_l0..l2, 6 mA, preserving EGPIO bit 12).
						 * Keep GPIO 51 (CS) as manual software GPIO output HIGH idle! */
						tlmm_config_func(kGpioSpiMiso, 1U, 0U, 2U);
						tlmm_config_func(kGpioSpiMosi, 1U, 0U, 2U);
						tlmm_config_func(kGpioSpiClk,  1U, 0U, 2U);
						tlmm_config_gpio(kGpioSpiCs,   true, 0U, 5U);
						tlmm_set_out(kGpioSpiCs, true);
						IODelay(20);

						memset(&gIn.geni, 0, sizeof(gIn.geni));
						gIn.geni.se.ctx              = const_cast<uint8_t *>(gIn.se19);
						gIn.geni.se.rd               = se19_rd;
						gIn.geni.se.wr               = se19_wr;
						gIn.geni.se.delay_us         = nullptr; /* Pure spin-poll for wire-speed transfers */
						gIn.geni.wrapper.ctx         = const_cast<uint8_t *>(gIn.wrap4);
						gIn.geni.wrapper.rd          = se19_rd;
						gIn.geni.wrapper.wr          = se19_wr;
						gIn.geni.poll_limit          = 5000000U;
						/* poll_only=2 keeps SE_IRQ_EN enabled (GIC IRQ 856 is masked in GICD) so DMA status bits latch cleanly */
						gIn.geni.poll_only           = 2;
						gIn.geni.allow_fifo_disabled = 1;
						if (dma_ready) {
							gIn.geni.use_dma         = 1;
							gIn.geni.dma.tx_virt     = gIn.dmaTxVirt;
							gIn.geni.dma.rx_virt     = gIn.dmaRxVirt;
							gIn.geni.dma.tx_phys     = gIn.dmaTxPhys;
							gIn.geni.dma.rx_phys     = gIn.dmaRxPhys;
							gIn.geni.dma.size        = kGeniDmaBufSize;
							gIn.geni.dma.clean       = geni_dma_clean;
							gIn.geni.dma.clean_inval = geni_dma_clean_inval;
							gIn.geni.dma.inval       = geni_dma_clean_inval;
						}
						int irc = geni_spi_init(&gIn.geni);
						gIn.geniInitRc = irc;
						if (irc == 0 && geni_spi_setup(&gIn.geni, 0U, 0U) == 0) {
							mmio_wr32(gIn.se19, 0x278U /* SE_SPI_PRE_POST_CMD_DLY */, 0U);
							gIn.s5bRc = 3U; /* link_fail unless one speed passes */
							struct wuji_spi_clk_cand cands[WUJI_SPI_CAND_MAX];
							/* Boot-arg wuji-touch-spi-mhz (safe default 20 MHz: sel=5 se=100M div=5). */
							uint32_t max_hz = gIn.spiMaxHz ? gIn.spiMaxHz : 20000000U;
							size_t ncands = wuji_gcc_rcg2_build_spi_plan(gIn.dfsHz, max_hz, cands, WUJI_SPI_CAND_MAX);
							if (ncands == 0U) {
								cands[0].clk_sel = 0U; cands[0].div = 1U;
								cands[0].se_hz = gIn.seClkHz ? gIn.seClkHz : 19200000U;
								cands[0].req_hz = cands[0].se_hz; cands[0].actual_hz = cands[0].se_hz;
								ncands = 1U;
							}
							for (size_t si = 0; si < ncands && !geni_ok; si++) {
								if (geni_spi_set_clock(&gIn.geni, cands[si].req_hz, cands[si].se_hz, cands[si].clk_sel) == 0) {
									gIn.busMode = dma_ready ? kBusGeniDma : kBusGeniFifo;
									uint8_t rb_g = 0xFFU;
									bool lk = gt_link_test(&rb_g);
									gIn.s5bLinkRb = rb_g;
									if (lk) {
										/* Verify 256B multi-word DMA/FIFO integrity via ic_info checksum + measure speed */
										uint8_t ic_chk[GT9976_IC_INFO_MAX_LEN];
										struct wuji_goodix_ic_info tmp_ic;
										uint64_t pt0 = mach_absolute_time();
										bool ic_ok = gt_spi_read(GT9976_ADDR_IC_INFO, ic_chk, sizeof(ic_chk)) &&
										             wuji_goodix_parse_ic_info(ic_chk, sizeof(ic_chk), &tmp_ic);
										uint64_t pt_ns = 0;
										absolutetime_to_nanoseconds(mach_absolute_time() - pt0, &pt_ns);
										if (ic_ok && cands[si].actual_hz > 20000000U) {
											struct wuji_goodix_ic_info tmp_ic2;
											ic_ok = gt_spi_read(GT9976_ADDR_IC_INFO, ic_chk, sizeof(ic_chk)) &&
											        wuji_goodix_parse_ic_info(ic_chk, sizeof(ic_chk), &tmp_ic2) &&
											        tmp_ic2.length == tmp_ic.length;
										}
										if (ic_ok) {
											gIn.dfsSel      = cands[si].clk_sel;
											gIn.geniDiv     = cands[si].div;
											gIn.seClkHz     = cands[si].se_hz;
											gIn.geniSpeedHz = cands[si].actual_hz;
											rb0 = rb_g;
											gIn.s5bRc = 0U;
											geni_ok = true;
											printf("wuji: in: S5b geni-%s-ok sel=%u se=%u div=%u hz=%u p256=%uus rb=0x%02x ic=%u\n",
											    dma_ready ? "dma" : "fifo",
											    (unsigned)cands[si].clk_sel, cands[si].se_hz,
											    (unsigned)cands[si].div, cands[si].actual_hz,
											    (unsigned)(pt_ns / 1000ULL),
											    (unsigned)rb_g, (unsigned)tmp_ic.length);
										}
									}
								}
							}
						} else {
							printf("wuji: in: S5b geni_init err=%d\n", irc);
						}
					}
				}
			}
			if (!geni_ok) {
				printf("wuji: in: S5b geni fallback->gpio rc=%u\n", (unsigned)gIn.s5bRc);
				gpio_spi_init_pins();
				gIn.busMode = kBusGpioSpi;
			}
		}
	}

	/* Always snapshot SPMI rails (read-only obsrvr) + TLMM CFG + MISO + raw 4B @ 0x10014 */
	snapshot_spmi_rails_obsrvr();
	if (gIn.tlmm) {
		gIn.cfgRst  = mmio_rd32(gIn.tlmm, kGpioTouchRst * kTlmmPinStride);
		gIn.cfg48   = mmio_rd32(gIn.tlmm, kGpioSpiMiso  * kTlmmPinStride);
		gIn.cfg49   = mmio_rd32(gIn.tlmm, kGpioSpiMosi  * kTlmmPinStride);
		gIn.cfg50   = mmio_rd32(gIn.tlmm, kGpioSpiClk   * kTlmmPinStride);
		gIn.cfg51   = mmio_rd32(gIn.tlmm, kGpioSpiCs    * kTlmmPinStride);
		gIn.misoLvl = tlmm_get_in(kGpioSpiMiso) ? 1 : 0;
		(void)gt_spi_read(GT9976_ADDR_VERSION, gIn.rawVer4, 4U);
	}

	/* Handshake (version @0x10014, ic_info @0x10070) and publish chipReady */
	stage_goodix_handshake(iovdd_ok, avdd_ok, rb0);

	/* S6: Safe read-only obsrvr test-read of PMK8850 PON_HLOS before arming Power/Vol- polling */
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
	(void)wuji_input_ensure_state();
	unsigned delay_ms = 15000U; /* 15s: let UFS, APFS root, launchd & SpringBoard boot cleanly first */
	(void)PE_parse_boot_argn("wuji-input-delay", &delay_ms, sizeof(delay_ms));
	gProbeCall = thread_call_allocate(wuji_input_probe_thread, nullptr);
	if (gProbeCall) {
		uint64_t dl = 0;
		clock_interval_to_deadline(delay_ms, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gProbeCall, dl);
	}
}

/* --- r41 Live COM4 Touch Tuning, Matrix Top-5 Diagnostic, and PMK8850 SDAM2 Reboot Helper --- */
void
wuji_input_set_thresholds(int16_t press_peak, int16_t release_peak,
                          int16_t *eff_press_out, int16_t *eff_rel_out)
{
	if (!wuji_input_ensure_state()) return;
	wuji_thp_tracker_set_thresholds(&gIn.thp, press_peak, release_peak);
	if (eff_press_out) *eff_press_out = gIn.thp.press_peak_cfg ? gIn.thp.press_peak_cfg : (int16_t)WUJI_THP_PRESS_PEAK;
	if (eff_rel_out)   *eff_rel_out   = gIn.thp.release_peak_cfg ? gIn.thp.release_peak_cfg : (int16_t)WUJI_THP_RELEASE_PEAK;
}

void
wuji_input_set_axes(bool swap_xy, bool inv_x, bool inv_y)
{
	if (!wuji_input_ensure_state()) return;
	gIn.swapXy  = swap_xy;
	gIn.invertX = inv_x;
	gIn.invertY = inv_y;
}

void
wuji_input_trigger_recal(void)
{
	if (!__atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE)) return;
	wuji_thp_tracker_recal(&gIn.thp, true);
}

size_t
wuji_input_format_matrix_diag(char *buf, size_t cap)
{
	if (!buf || cap == 0U || !__atomic_load_n(&gInPtr, __ATOMIC_ACQUIRE)) return 0U;
	const char *cal_bus = (gIn.busMode == kBusGeniDma)  ? "dma"  :
	                      (gIn.busMode == kBusGeniFifo) ? "fifo" :
	                      (gIn.busMode == kBusGpioSpi)  ? "gpio" : "none";
	uint32_t _ec = 0U, _em = 0U, _est = 0U, _ecop = 0U, _ebad = 0U;
	wuji_hid_get_edge_stats(&_ec, &_em);
	wuji_hid_get_edge_install(&_est, &_ecop, &_ebad);
	uint32_t _le = wuji_hid_get_last_edge_px();
	int n = snprintf(buf, cap,
	    "\r\nwuji: tch-cal: bus=%s flen=%u sub=%u type=0x%x mlen=%u base=%d min=%d max=%d idle_maxd=%d last=(%u,%u) le=(%u,%u) etip=%u/%u(st=%u,%u,%u) ok=%u dup=%u torn=%u fail=%u hseq=0x%x tseq=0x%x us=%u pkd=%d ent=%d/%d edge=%u cm=%d rebal=%u palm=%u axes=%u/%u/%u\r\n",
	    cal_bus,
	    (unsigned)gIn.lastMeta.frame_len, (unsigned)gIn.lastMeta.sub_cnt,
	    (unsigned)gIn.lastMeta.pkg_type, (unsigned)gIn.lastMeta.mutual_len,
	    (int)gIn.thp.last_base_avg, (int)gIn.thp.last_min, (int)gIn.thp.last_max,
	    (int)gIn.thp.last_idle_maxd,
	    (unsigned)gIn.thp.last_touch_x, (unsigned)gIn.thp.last_touch_y,
	    (unsigned)(_le >> 16), (unsigned)(_le & 0xFFFFU),
	    _em, _ec, _est, _ecop, _ebad,
	    (unsigned)__atomic_load_n(&gIn.thpOkFrames, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gIn.thpDupDrops, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gIn.thpTornDrops, __ATOMIC_RELAXED),
	    (unsigned)gIn.failMeta.fail_reason,
	    (unsigned)gIn.failMeta.head_seq, (unsigned)gIn.failMeta.tail_seq,
	    (unsigned)__atomic_load_n(&gIn.lastReadUs, __ATOMIC_RELAXED),
	    (int)gIn.thp.max_peak_diff,
	    (int)(gIn.thp.last_press_peak ? gIn.thp.last_press_peak : WUJI_THP_PRESS_PEAK),
	    (int)(gIn.thp.last_release_peak ? gIn.thp.last_release_peak : WUJI_THP_RELEASE_PEAK),
	    (unsigned)__atomic_load_n(&gIn.irqEdgeCount, __ATOMIC_RELAXED),
	    (int)gIn.thp.last_cm_offset,
	    (unsigned)gIn.thp.rebal_count,
	    (unsigned)gIn.thp.palm_drops,
	    gIn.swapXy ? 1U : 0U, gIn.invertX ? 1U : 0U, gIn.invertY ? 1U : 0U);
	size_t used = (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
	uint8_t tc = gIn.thp.top5_cnt > 5U ? 5U : gIn.thp.top5_cnt;
	int m = snprintf(buf + used, cap - used, "[wuji-mat] top5:");
	if (m > 0 && used + (size_t)m < cap) used += (size_t)m;
	for (uint8_t i = 0; i < tc; i++) {
		const struct wuji_thp_top_cell *c = &gIn.thp.top5[i];
		m = snprintf(buf + used, cap - used, " (%u,%u raw=%d ref=%d net=%d)",
		    (unsigned)c->c /* tx */, (unsigned)c->r /* rx */, (int)c->raw, (int)c->ref, (int)c->net);
		if (m > 0 && used + (size_t)m < cap) used += (size_t)m;
	}
	m = snprintf(buf + used, cap - used, "\r\n[wuji-mat] active=%u:", (unsigned)gIn.lastSentFrame.count);
	if (m > 0 && used + (size_t)m < cap) used += (size_t)m;
	for (uint8_t i = 0; i < gIn.lastSentFrame.count && i < WUJI_TOUCH_MAX_CONTACTS; i++) {
		const struct wuji_touch_point *pt = &gIn.lastSentFrame.pts[i];
		m = snprintf(buf + used, cap - used, " id%u=(%u,%u,w=%u)",
		    (unsigned)pt->id, (unsigned)pt->x, (unsigned)pt->y, (unsigned)pt->w);
		if (m > 0 && used + (size_t)m < cap) used += (size_t)m;
	}
	m = snprintf(buf + used, cap - used, "\r\n");
	if (m > 0 && used + (size_t)m < cap) used += (size_t)m;
	return used;
}

/* Verified from TB324ZC dtbo_a_03..07 & qcom-reboot-reason.ko:
 * PMK8850@0 (SID=0), sdam@7100 (PID=0x71), restart@48 (REG=0x48, bits=<1,7>):
 * "bootloader" = 0x02 -> bits[7:1] = (0x02 << 1) = 0x04, preserving bit 0 via RMW!
 * Mandatory readback verify: returns true ONLY if write succeeded AND obsrvr readback == new_val! */
bool
wuji_spmi_write_reboot_reason(uint8_t reason, uint8_t *old_out, uint8_t *new_out, uint8_t *rb_out,
                              int32_t *apid_out, uint8_t *own_out)
{
	if (old_out)  *old_out  = 0xFFU;
	if (new_out)  *new_out  = 0xFFU;
	if (rb_out)   *rb_out   = 0xFFU;
	if (apid_out) *apid_out = -1;
	if (own_out)  *own_out  = 0xFFU;

	uint8_t own = 0xFFU;
	int32_t apid = spmi_find_apid(WUJI_PMK8850_SID, WUJI_PMK8850_SDAM2_PID, &own);
	if (apid_out) *apid_out = apid;
	if (own_out)  *own_out  = own;
	if (apid < 0 || own != kSpmiAppsEe) {
		return false;
	}
	uint32_t obs_off = 0U, chnl_off = 0U;
	if (!wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)apid, kSpmiAppsEe,
	                               true /* obsrvr */, own, kSpmiObsrvrSize, &obs_off) ||
	    !wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)apid, kSpmiAppsEe,
	                               false /* chnls */, own, kSpmiChnlsSize, &chnl_off)) {
		return false;
	}
	uint32_t obs_sz  = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x20U  : 0x1000U;
	uint32_t chnl_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x200U : 0x1000U;
	volatile uint8_t *ova = nullptr, *cva = nullptr;
	IOMemoryMap *omap = map_phys_slot_nc(kSpmiObsrvrBase + (uint64_t)obs_off, obs_sz, &ova);
	IOMemoryMap *cmap = map_phys_slot_nc(kSpmiChnlsBase  + (uint64_t)chnl_off, chnl_sz, &cva);
	bool ok = false;
	if (omap && cmap && ova && cva) {
		uint8_t old_v = 0U, rb_v = 0xFFU;
		if (spmi_obs_read1(ova, WUJI_PMK8850_RESTART_REG, &old_v)) {
			uint8_t want_v = wuji_pmk8850_reboot_rmw(old_v, reason);
			if (old_out) *old_out = old_v;
			if (new_out) *new_out = want_v;
			if (spmi_chnl_write1(cva, WUJI_PMK8850_RESTART_REG, want_v)) {
				IODelay(100);
				if (spmi_obs_read1(ova, WUJI_PMK8850_RESTART_REG, &rb_v)) {
					if (rb_out) *rb_out = rb_v;
					ok = wuji_pmk8850_reboot_verify(want_v, rb_v, reason);
				}
			}
		}
	}
	if (cmap) cmap->release();
	if (omap) omap->release();
	return ok;
}

bool
wuji_spmi_write_reboot_bootloader(uint8_t *old_out, uint8_t *new_out, uint8_t *rb_out,
                                  int32_t *apid_out, uint8_t *own_out)
{
	return wuji_spmi_write_reboot_reason(WUJI_PMK8850_REASON_BOOTLOADER, old_out, new_out, rb_out, apid_out, own_out);
}

/* Exported safe SPMI Arbiter v8/v7 helpers for WujiBattery (PMK8850 vadc@9000) and COM4 probes. */
bool
wuji_spmi_find_periph(uint8_t sid, uint8_t pid, int32_t *apid_out, uint8_t *owner_out)
{
	uint8_t own = 0xFFU;
	int32_t apid = spmi_find_apid(sid, pid, &own);
	if (apid_out)  *apid_out  = apid;
	if (owner_out) *owner_out = own;
	return apid >= 0;
}

bool
wuji_spmi_read_bytes(uint8_t sid, uint8_t pid, uint8_t reg_off, uint8_t *buf, size_t len)
{
	if (!buf || len == 0U || len > 32U) return false;
	uint8_t own = 0xFFU;
	int32_t apid = spmi_find_apid(sid, pid, &own);
	if (apid < 0) return false;
	uint32_t obs_off = 0U;
	if (!wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)apid, kSpmiAppsEe,
	                               true /* obsrvr */, own, kSpmiObsrvrSize, &obs_off)) {
		return false;
	}
	uint32_t obs_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x20U : 0x1000U;
	volatile uint8_t *ova = nullptr;
	IOMemoryMap *omap = map_phys_slot_nc(kSpmiObsrvrBase + (uint64_t)obs_off, obs_sz, &ova);
	if (!omap || !ova) {
		if (omap) omap->release();
		return false;
	}
	bool ok = true;
	for (size_t i = 0; i < len; i++) {
		if (!spmi_obs_read1(ova, (uint8_t)(reg_off + (uint8_t)i), &buf[i])) {
			ok = false;
			break;
		}
	}
	omap->release();
	return ok;
}

bool
wuji_spmi_write_bytes(uint8_t sid, uint8_t pid, uint8_t reg_off, const uint8_t *buf, size_t len)
{
	if (!buf || len == 0U || len > 32U) return false;
	uint8_t own = 0xFFU;
	int32_t apid = spmi_find_apid(sid, pid, &own);
	if (apid < 0 || own != kSpmiAppsEe) return false;
	uint32_t chnl_off = 0U;
	if (!wuji_spmi_arb_slot_offset(gIn.spmiVer, (uint32_t)apid, kSpmiAppsEe,
	                               false /* chnls */, own, kSpmiChnlsSize, &chnl_off)) {
		return false;
	}
	uint32_t chnl_sz = wuji_spmi_arb_is_v8(gIn.spmiVer) ? 0x200U : 0x1000U;
	volatile uint8_t *cva = nullptr;
	IOMemoryMap *cmap = map_phys_slot_nc(kSpmiChnlsBase + (uint64_t)chnl_off, chnl_sz, &cva);
	if (!cmap || !cva) {
		if (cmap) cmap->release();
		return false;
	}
	bool ok = true;
	for (size_t i = 0; i < len; i++) {
		if (!spmi_chnl_write1(cva, (uint8_t)(reg_off + (uint8_t)i), buf[i])) {
			ok = false;
			break;
		}
	}
	cmap->release();
	return ok;
}

}
