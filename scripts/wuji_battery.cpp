// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native iPadOS 27 IOPMPowerSource battery driver for Lenovo Legion Y700 Wuji (SM8850).
// Reads live VPH_PWR battery voltage via PMK8850 SPMI ADC5 Gen4 (vadc@9000, ch 0x18e pmh0101_vph_pwr)
// using the exact register handshake disassembled from stock SM8850 qcom-spmi-adc5-gen3.ko.
// Strict safety gates:
//   - Only initiates VADC writes when vadc@9000 APID is HLOS-owned (owner == 0).
//   - Only registers IOPMPowerSource after obtaining a plausible Li-Ion voltage (2800..4600 mV),
//     so an unavailable/SOCCP-owned VADC NEVER reports a bogus 0% critical shutdown!
// Controlled by boot-arg battery=1 (default on; battery=0 disables completely).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include "wuji_hw_probes.h"

extern "C" bool wuji_spmi_find_periph(uint8_t sid, uint8_t pid, int32_t *apid_out, uint8_t *owner_out);
extern "C" bool wuji_spmi_read_bytes(uint8_t sid, uint8_t pid, uint8_t reg_off, uint8_t *buf, size_t len);
extern "C" bool wuji_spmi_write_bytes(uint8_t sid, uint8_t pid, uint8_t reg_off, const uint8_t *buf, size_t len);

namespace {
constexpr uint8_t  kVadcSid        = 0U;    /* PMK8850 */
constexpr uint8_t  kVadcPid        = 0x90U; /* vadc@9000 (SDAM0) */
constexpr uint8_t  kVphTargetSid   = 1U;    /* PMH0101 */
constexpr uint8_t  kVphTargetCh    = 0x8EU; /* pmh0101_vph_pwr (0x18e) */
constexpr uint32_t kPollMs         = 15000U;
constexpr uint32_t kDesignMah      = 7600U; /* Lenovo Legion Y700 TB324ZC nominal dual-cell/1S pack */

volatile int32_t  gBatStage    = 0;     /* 0=off, 1=probing, 2=non-hlos-owner, 3=hs-fail, 4=published */
volatile int32_t  gVadcApid    = -1;
volatile uint32_t gVadcOwner   = 0xFFU;
volatile uint32_t gLastRawCode = 0U;
volatile uint32_t gLastMv      = 0U;
volatile uint32_t gLastPct     = 0U;
volatile uint32_t gReadOk      = 0U;
volatile uint32_t gReadErr     = 0U;
volatile uint32_t gLastHsRegs  = 0U;    /* (r45 << 8) | rE5 diagnostic */
volatile uint32_t gLastFailStep = 0U;   /* 0=ok, 1=find, 2=own, 3=hs, 4=rd4F, 5=wr4F, 6=wrE5, 7=eoc, 8=rd5C, 9=0x8000, 10=rng */
volatile uint32_t gLastEocReg  = 0U;

static bool read_vph_pwr_mv(uint32_t *mv_out, uint16_t *code_out) {
	int32_t apid = -1;
	uint8_t owner = 0xFFU;
	if (!wuji_spmi_find_periph(kVadcSid, kVadcPid, &apid, &owner)) {
		__atomic_store_n(&gVadcApid, -1, __ATOMIC_RELAXED);
		__atomic_store_n(&gVadcOwner, 0xFFU, __ATOMIC_RELAXED);
		__atomic_store_n(&gLastFailStep, 1U, __ATOMIC_RELAXED);
		return false;
	}
	__atomic_store_n(&gVadcApid, apid, __ATOMIC_RELAXED);
	__atomic_store_n(&gVadcOwner, (uint32_t)owner, __ATOMIC_RELAXED);
	if (owner != 0U) {
		__atomic_store_n(&gBatStage, 2, __ATOMIC_RELEASE);
		__atomic_store_n(&gLastFailStep, 2U, __ATOMIC_RELAXED);
		return false;
	}

	/* 1. adc5_gen3_poll_wait_hs: wait until SDAM_READY (0x45)==1 && TRIG_SET (0xE5)==0 (<= 30 ms) */
	uint8_t r45 = 0xFFU, rE5 = 0xFFU;
	bool ready = false;
	for (unsigned i = 0; i < 150U; i++) {
		if (wuji_spmi_read_bytes(kVadcSid, kVadcPid, 0x45U, &r45, 1U) &&
		    wuji_spmi_read_bytes(kVadcSid, kVadcPid, 0xE5U, &rE5, 1U)) {
			if (r45 == 0x01U && rE5 == 0x00U) {
				ready = true;
				break;
			}
		}
		IODelay(200);
	}
	__atomic_store_n(&gLastHsRegs, ((uint32_t)r45 << 8) | (uint32_t)rE5, __ATOMIC_RELAXED);
	if (!ready) {
		__atomic_store_n(&gBatStage, 3, __ATOMIC_RELEASE);
		__atomic_store_n(&gLastFailStep, 3U, __ATOMIC_RELAXED);
		return false;
	}

	/* 2. adc5_gen3_do_conversion (verified bit-exact from stock SM8850 qcom-spmi-adc5-gen3.ko):
	 *   0x4F: (bus_id=0 << 5) | (sid=1 PMH0101) = 0x01
	 *   0x50: 0x80 (enable), 0x51: 0x01 (single channel)
	 *   0x52: (prev & ~0x3C) | (cal_method=2 ABSOLUTE << 4) | (decimation=2 << 2) => | 0x28
	 *   0x53: (prev & 0x78) | (avg=0) | 0x80
	 *   0x54: 0x8E (pmh0101_vph_pwr channel)
	 *   0x55: (prev & 0xF0) | (hw_settle=0) */
	uint8_t cfg[7];
	if (!wuji_spmi_read_bytes(kVadcSid, kVadcPid, 0x4FU, cfg, sizeof(cfg))) {
		__atomic_store_n(&gLastFailStep, 4U, __ATOMIC_RELAXED);
		return false;
	}
	cfg[0] = (uint8_t)(kVphTargetSid & 0x1FU);       /* 0x4F: bus_id=0, SID=1 (PMH0101) */
	cfg[1] = 0x80U;                                  /* 0x50: enable */
	cfg[2] = 0x01U;                                  /* 0x51: single channel */
	cfg[3] = (uint8_t)((cfg[3] & ~0x3CU) | 0x28U);   /* 0x52: cal=2 (ABS), decim=2 (840) */
	cfg[4] = (uint8_t)((cfg[4] & 0x78U) | 0x80U);    /* 0x53: avg=0, bit7=1 */
	cfg[5] = kVphTargetCh;                           /* 0x54: channel 0x8E */
	cfg[6] = (uint8_t)(cfg[6] & 0xF0U);              /* 0x55: hw_settle=0 */

	if (!wuji_spmi_write_bytes(kVadcSid, kVadcPid, 0x4FU, cfg, sizeof(cfg))) {
		__atomic_store_n(&gLastFailStep, 5U, __ATOMIC_RELAXED);
		return false;
	}
	uint8_t trig = 0x01U;
	if (!wuji_spmi_write_bytes(kVadcSid, kVadcPid, 0xE5U, &trig, 1U)) {
		__atomic_store_n(&gLastFailStep, 6U, __ATOMIC_RELAXED);
		return false;
	}

	/* 3. Poll EOC status bit 0 at 0x4A (<= 150 ms) */
	bool done = false;
	uint8_t last_st = 0U;
	for (unsigned i = 0; i < 750U; i++) {
		if (wuji_spmi_read_bytes(kVadcSid, kVadcPid, 0x4AU, &last_st, 1U) && (last_st & 0x01U)) {
			done = true;
			break;
		}
		IODelay(200);
	}
	__atomic_store_n(&gLastEocReg, (uint32_t)last_st, __ATOMIC_RELAXED);

	uint8_t raw[2] = { 0U, 0U };
	bool read_ok = done && wuji_spmi_read_bytes(kVadcSid, kVadcPid, 0x5CU, raw, 2U);

	/* 4. Clear completion flags cleanly (0x4B=1, 0x50=0, 0xE5=1) */
	uint8_t one = 0x01U, zero = 0x00U;
	(void)wuji_spmi_write_bytes(kVadcSid, kVadcPid, 0x4BU, &one, 1U);
	(void)wuji_spmi_write_bytes(kVadcSid, kVadcPid, 0x50U, &zero, 1U);
	(void)wuji_spmi_write_bytes(kVadcSid, kVadcPid, 0xE5U, &one, 1U);

	if (!done) {
		__atomic_store_n(&gLastFailStep, 7U, __ATOMIC_RELAXED);
		return false;
	}
	if (!read_ok) {
		__atomic_store_n(&gLastFailStep, 8U, __ATOMIC_RELAXED);
		return false;
	}
	uint16_t code = (uint16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8));
	uint32_t mv = wuji_adc5_gen4_code_to_vph_mv(code);
	__atomic_store_n(&gLastRawCode, (uint32_t)code, __ATOMIC_RELAXED);
	if (code_out) *code_out = code;
	if (mv_out)   *mv_out   = mv;
	if (code == 0x8000U) {
		__atomic_store_n(&gLastFailStep, 9U, __ATOMIC_RELAXED);
		return false;
	}
	if (mv < 2800U || mv > 4600U) {
		__atomic_store_n(&gLastMv, mv, __ATOMIC_RELAXED);
		__atomic_store_n(&gLastFailStep, 10U, __ATOMIC_RELAXED);
		return false;
	}
	__atomic_store_n(&gLastFailStep, 0U, __ATOMIC_RELAXED);
	return true;
}
} /* namespace */

class WujiBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(WujiBattery)
	IOWorkLoop *loop = nullptr;
	IOTimerEventSource *pollTimer = nullptr;
	bool published = false;
	uint32_t mvHist[8] = {};
	uint32_t mvCount = 0;
	int32_t  lastPubPct = -1;

	void setNumProp(const char *key, uint64_t val) {
		const OSSymbol *sym = OSSymbol::withCString(key);
		OSNumber *n = OSNumber::withNumber(val, 32);
		if (sym && n) setPSProperty(sym, n);
		OSSafeReleaseNULL(n);
		OSSafeReleaseNULL(sym);
	}

	void sampleAndPublish() {
		uint32_t mv = 0U;
		uint16_t code = 0U;
		if (!read_vph_pwr_mv(&mv, &code)) {
			__atomic_fetch_add(&gReadErr, 1U, __ATOMIC_RELAXED);
			return;
		}
		__atomic_fetch_add(&gReadOk, 1U, __ATOMIC_RELAXED);
		__atomic_store_n(&gLastRawCode, (uint32_t)code, __ATOMIC_RELAXED);

		mvHist[mvCount & 7U] = mv;
		mvCount++;
		uint32_t n = (mvCount < 8U) ? mvCount : 8U;
		uint32_t sum = 0U;
		for (uint32_t i = 0; i < n; i++) sum += mvHist[i];
		uint32_t avgMv = sum / n;
		uint8_t rawPct = wuji_vbat_mv_to_percent(avgMv);
		uint8_t pct = rawPct;
		if (lastPubPct >= 0) {
			int32_t diff = (int32_t)rawPct - lastPubPct;
			if (diff > 2)  pct = (uint8_t)(lastPubPct + 2);
			if (diff < -2) pct = (uint8_t)(lastPubPct - 2);
		}
		lastPubPct = (int32_t)pct;

		__atomic_store_n(&gLastMv, avgMv, __ATOMIC_RELEASE);
		__atomic_store_n(&gLastPct, (uint32_t)pct, __ATOMIC_RELEASE);

		setBatteryInstalled(true);
		setExternalConnected(false);
		setExternalChargeCapable(false);
		setIsCharging(false);
		setAtCriticalLevel(false);
		setCurrentCapacity((unsigned)pct);
		setMaxCapacity(100U);
		setVoltage((unsigned)avgMv);
		setAmperage(-500);
		setTimeRemaining(0xFFFF);
		setNumProp("DesignCapacity", kDesignMah);
		setNumProp("AppleRawMaxCapacity", kDesignMah);
		setNumProp("AppleRawCurrentCapacity", ((uint64_t)kDesignMah * pct) / 100ULL);
		setNumProp("Temperature", 3000ULL); /* 30.0 C safe nominal */

		if (!published) {
			published = true;
			registerService();
			__atomic_store_n(&gBatStage, 4, __ATOMIC_RELEASE);
			IOLog("wuji: battery: registered (VPH=%u mV, %u%%, raw=0x%04x)\n",
			    (unsigned)avgMv, (unsigned)pct, (unsigned)code);
		}
		updateStatus();
	}

	static void pollFired(OSObject *owner, IOTimerEventSource *sender) {
		WujiBattery *self = OSDynamicCast(WujiBattery, owner);
		if (!self) return;
		self->sampleAndPublish();
		/* If VADC is owned by SOCCP (stage==2), stop polling aggressively (check once per 60s). */
		uint32_t nextMs = (__atomic_load_n(&gBatStage, __ATOMIC_ACQUIRE) == 2) ? 60000U : kPollMs;
		if (sender) sender->setTimeoutMS(nextMs);
	}

public:
	bool startBattery() {
		loop = IOWorkLoop::workLoop();
		pollTimer = IOTimerEventSource::timerEventSource(this, &WujiBattery::pollFired);
		if (!loop || !pollTimer || loop->addEventSource(pollTimer) != kIOReturnSuccess) {
			return false;
		}
		__atomic_store_n(&gBatStage, 1, __ATOMIC_RELEASE);
		pollTimer->setTimeoutMS(100);
		return true;
	}
};

OSDefineMetaClassAndStructors(WujiBattery, IOPMPowerSource)

extern "C" void
wuji_battery_start(void)
{
	WujiBattery *bat = OSTypeAlloc(WujiBattery);
	IOService *platform = IOService::getPlatform();
	if (!bat || !platform || !bat->init() || !bat->attach(platform) || !bat->startBattery()) {
		if (bat) {
			if (platform) bat->detach(platform);
			bat->release();
		}
		__atomic_store_n(&gBatStage, -1, __ATOMIC_RELEASE);
		return;
	}
	bat->release(); /* platform attachment retains it */
}

extern "C" size_t
wuji_battery_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	int n = snprintf(buf, cap,
	    "HW BAT_SVC: stage=%d apid=%d own=%u hs=0x%04x st=0x%02x fstep=%u mv=%u pct=%u raw=0x%04x ok=%u err=%u",
	    (int)__atomic_load_n(&gBatStage, __ATOMIC_ACQUIRE),
	    (int)__atomic_load_n(&gVadcApid, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gVadcOwner, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastHsRegs, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastEocReg, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastFailStep, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gLastMv, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gLastPct, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gLastRawCode, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gReadOk, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gReadErr, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
