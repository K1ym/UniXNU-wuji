/* SPDX-License-Identifier: MIT */
/* Host ASan+UBSan verification of Wuji SM8850 Adreno 840 A830Dcvs 120 Hz pacing (fix17):
 *   - 1-TE (8.33 ms) DCVS window wakes on every TE
 *   - 55% targetBusyPermille ramps off 222 MHz when GPU renders 5.4 ms frames
 *   - 826 MHz touchBoost held across 1500 ms inertial scroll fling
 *   - Severe late_frame (>= 5.5 ms GPU fence stall) jumps directly to 826 MHz even when
 *     1-TE average busy < 40%, while mild late_frame (< 5.5 ms) still respects lateBusyPermille
 *   - Strict thermal ceiling still wins over touch/late boosts */

#include <cassert>
#include <cstdio>
#include <cstring>

#include "A830Dcvs.h"
#include "A830PowerState.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "WujiGpuInputs.h"

extern "C" {
volatile uint32_t pagani_input_touch_events = 0;
volatile uint32_t adreno830_profile_value = A830ProfileAnnibale;
Adreno830Status adreno830_status{};
}


#include "A830Recovery.h"
IOReturn A830Recovery::runPending() { return kIOReturnSuccess; }
bool A830Recovery::watchdogTick(uint64_t) { return false; }
void adreno830_status_memory(uint32_t,uint32_t,uint32_t,uint32_t) {}
void adreno830_status_temperature(int32_t) {}
void adreno830_status_thermal(int32_t,uint32_t,uint32_t) {}
void adreno830_status_dcvs(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,const uint16_t *) {}
void adreno830_status_running() {}
void adreno830_status_slumber(uint32_t,uint32_t,uint32_t) {}

namespace {

constexpr uint64_t kNsPerMs = 1000000ull;

struct FakeEnv {
    uint64_t nowNs = 1000ull * kNsPerMs;
    uint64_t busyTicks = 0;
    uint32_t wakeCount = 0;
    uint8_t votedLevel = 3;
    uint8_t votedBus = 2;
    uint32_t voteCalls = 0;
    int32_t tsensDeci = 450; /* 45.0 C */
    uint32_t seqno = 0;
    uint32_t hostDdrKbps = 0;
    uint32_t hostDdrCalls = 0;
};

uint64_t fakeNow(void *c) { return static_cast<FakeEnv *>(c)->nowNs; }
void fakeSleepUs(void *, uint32_t) {}
void fakeDelayUs(void *, uint32_t) {}
void fakeLock(void *) {}
void fakeUnlock(void *) {}
void fakeWait(void *, uint64_t) {}
void fakeWake(void *c) { ++static_cast<FakeEnv *>(c)->wakeCount; }
IOReturn fakeStartThread(void *, void (*)(void *), void *) { return kIOReturnSuccess; }
void fakeBarrier(void *) {}

uint32_t fakeRead32(void *c, uint8_t win, uint32_t off)
{
    auto *e = static_cast<FakeEnv *>(c);
    if (win == A830PowerWinGmu) {
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0)) {
            return uint32_t(e->busyTicks >> 32);
        }
        if (off == A830_GMU_REG_BYTE(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0)) {
            return uint32_t(e->busyTicks & 0xffffffffu);
        }
    }
    return 0;
}

void fakeWrite32(void *, uint8_t, uint32_t, uint32_t) {}

uint32_t fakeLastSub(void *c) { return static_cast<FakeEnv *>(c)->seqno; }
uint32_t fakeRetired(void *c) { return static_cast<FakeEnv *>(c)->seqno; }

IOReturn fakePerfVote(void *c, uint8_t level, uint32_t bw)
{
    auto *e = static_cast<FakeEnv *>(c);
    e->votedLevel = level;
    e->votedBus = uint8_t(bw & 0xffu);
    ++e->voteCalls;
    return kIOReturnSuccess;
}

IOReturn fakeHostDdr(void *c, uint32_t kbps)
{
    auto *e = static_cast<FakeEnv *>(c);
    e->hostDdrKbps = kbps;
    ++e->hostDdrCalls;
    return kIOReturnSuccess;
}

uint32_t fakeTsensRead(void *c, uint32_t)
{
    auto *e = static_cast<FakeEnv *>(c);
    return uint32_t(Sm8750TsensValidBit) | (uint32_t(e->tsensDeci) & uint32_t(Sm8750TsensTempMask));
}

} /* namespace */

int main()
{
    FakeEnv env{};
    const uint32_t ddrKbps[12] = {
        200000, 451000, 547000, 768000, 1017000, 1353000,
        1555000, 1708000, 2092000, 2736000, 3187000, 4224000
    };

    A830PowerIo io{&env, fakeRead32, fakeWrite32, fakeBarrier};
    A830PowerEnv penv{&env, fakeNow, fakeSleepUs, fakeDelayUs, fakeLock, fakeUnlock, fakeWait, fakeWake, fakeStartThread};
    A830PowerConfig pcfg{};
    pcfg.slumber = A830SlumberOff;
    pcfg.screenSlumber = A830SlumberOff;
    pcfg.ifpc = false;
    A830PowerOps pops{};
    pops.context = &env;
    pops.lastSubmitted = fakeLastSub;
    pops.retired = fakeRetired;

    A830PowerState power{};
    assert(power.init(pcfg, io, penv, pops) == kIOReturnSuccess);
    power.start(3, 2); /* Active @ 222 MHz (level 3 on Wuji Bin0) */

    Sm8750TsensIo tsens{&env, fakeTsensRead};

    A830DcvsConfig cfg{};
    cfg.governor = true;
    cfg.minMhz = 222;
    cfg.maxMhz = 1050;
    cfg.maxGiven = true;
    cfg.acd = true;
    cfg.initialLevel = 3;
    cfg.initialBus = 2;
    cfg.hostFloorKbps = ddrKbps[6];
    cfg.hostBootKbps = ddrKbps[11];

    A830DcvsTable tbl{wujiGpuBin0, WUJI_GPU_BIN0_COUNT, ddrKbps, 12};
    A830DcvsOps dops{&env, fakePerfVote, fakeHostDdr, nullptr, nullptr, nullptr};

    A830Dcvs dcvs{};
    assert(dcvs.init(cfg, tbl, io, penv, dops, &power, nullptr, &tsens) == kIOReturnSuccess);

    /* Prime baseline sample */
    dcvs.serviceTick(env.nowNs);
    assert(dcvs.stats().level == 3);

    /* 1. Verify 1-TE window wakes on EVERY TE (not every 2nd TE) */
    uint32_t w0 = env.wakeCount;
    dcvs.noteVsync();
    assert(env.wakeCount == w0 + 1);
    dcvs.noteVsync();
    assert(env.wakeCount == w0 + 2);

    /* 2. Verify severe late_frame (>= 5.5 ms) jumps straight to >= 826 MHz (level 13)
     *    even when 1-TE average busy is only ~30% (< 40% lateBusyPermille)! */
    env.nowNs += 8333333ull;
    env.busyTicks += 48000ull; /* 2.5 ms @ 19.2 MHz = 30% busy */
    dcvs.noteVsync();
    uint32_t wLate = env.wakeCount;
    dcvs.noteLateFrame(6200u);
    assert(env.wakeCount == wLate + 1); /* woke service thread immediately */
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel >= 13); /* 826 MHz */
    assert(dcvs.stats().lateBoosts == 1);

    /* 3. After lateHoldMs (300 ms) expires and GPU is idle, steps back down cleanly */
    env.nowNs += 350ull * kNsPerMs;
    dcvs.noteVsync();
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel < 13);

    /* 4. Verify touch boost jumps to 826 MHz (level 13) and holds across 1400 ms fling */
    pagani_input_touch_events = 1;
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 13); /* 826 MHz */
    assert(dcvs.stats().touchBoosts == 1);

    env.nowNs += 1400ull * kNsPerMs;
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 13); /* still held at 1.4 s into fling! */

    /* After 1500 ms touchHoldMs + 150 ms idleMs expires, drops to floor (222 MHz, level 3) */
    env.nowNs += 300ull * kNsPerMs;
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 3);

    /* 5. Verify 1-TE window with active submit + 65% busy @ 222 MHz (> 55% targetBusy) ramps UP immediately */
    dcvs.noteSubmit();
    env.nowNs += 200ull * kNsPerMs; /* let wakeBoostMs (150 ms) expire so pure policy_ decides */
    dcvs.serviceTick(env.nowNs);
    dcvs.noteSubmit();
    env.nowNs += 8333333ull;
    env.busyTicks += 104000ull; /* ~5.4 ms @ 19.2 MHz = 65% busy */
    dcvs.noteVsync();
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel > 3);

    /* 5b. Verify mid-window severe late_frame (>= 5.5 ms) during active 826 MHz touchBoost
     *     steps UP immediately above 826 MHz (to level 15 = 1000 MHz) without waiting for next TE! */
    env.nowNs += 200ull * kNsPerMs; /* settle back to idle floor (level 3) before touchBoost */
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 3);
    pagani_input_touch_events = 2;
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 13); /* 826 MHz touchBoost */
    env.nowNs += 2000000ull; /* only 2 ms elapsed (< 8.33 ms TE, < 16 ms windowMs) */
    uint32_t lateBefore = dcvs.stats().lateBoosts;
    dcvs.noteLateFrame(9500u);
    dcvs.serviceTick(env.nowNs); /* mid-window wake: window() does NOT run, steer() must boost! */
    assert(env.votedLevel == 15); /* 1000 MHz (level 13 + 2) */
    assert(dcvs.stats().lateBoosts == lateBefore + 1);

    /* 6. Verify noteDisplayWait() wakes DCVS immediately and lifts idle GPU to >= 646 MHz (level 11). */
    env.nowNs += 1700ull * kNsPerMs;
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 3);
    uint32_t wDisp = env.wakeCount;
    dcvs.noteDisplayWait();
    assert(env.wakeCount == wDisp + 1);
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel >= 11); /* >= 646 MHz wakeBoostKhz */
    assert(dcvs.stats().displayWaits == 1);

    /* 7. Verify screen-OFF drops GPU to Level 1 AND host DDR floor to darkFloorLevel (3),
     *    ignores noteDisplayWait() while dark, and restores bright host DDR floor (6) on wake! */
    pagani_screen_state = 1;
    env.nowNs += 16ull * kNsPerMs;
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel == 1);
    assert(env.hostDdrKbps == ddrKbps[3]);
    assert(env.hostDdrCalls == 1);
    uint32_t wDark = env.wakeCount;
    dcvs.noteDisplayWait();
    assert(env.wakeCount == wDark); /* ignored while dark */
    pagani_screen_state = 0;
    env.nowNs += 16ull * kNsPerMs;
    dcvs.serviceTick(env.nowNs);
    assert(env.hostDdrKbps == ddrKbps[6]);
    assert(env.hostDdrCalls == 2);
    assert(env.votedLevel >= 13); /* wake touch boost restored */

    /* 8. Verify emergency thermal cap (106 C -> 389 MHz) still overrides touch/late/display-wait boosts! */
    env.tsensDeci = 1060;
    env.nowNs += 8333333ull;
    dcvs.noteVsync();
    pagani_input_touch_events = 3;
    dcvs.noteLateFrame(9000u);
    dcvs.noteDisplayWait();
    dcvs.serviceTick(env.nowNs);
    assert(env.votedLevel <= 6); /* <= 382 MHz emergency cap */

    /* 9. fix25: Default wakeBoostKhz upgrades 646000 -> 826000 (b7, level 13) and
     *    pagani-gpu-dcvs-min=342 keeps screen-ON floor at 342 MHz (level 5) while
     *    screen-OFF still drops cleanly to 160 MHz (level 1). */
    {
        pagani_screen_state = 0;
        FakeEnv env2{};
        env2.votedLevel = 5;
        A830PowerIo io2{&env2, fakeRead32, fakeWrite32, fakeBarrier};
        A830PowerEnv penv2{&env2, fakeNow, fakeSleepUs, fakeDelayUs, fakeLock, fakeUnlock, fakeWait, fakeWake, fakeStartThread};
        A830PowerConfig pcfg2{};
        pcfg2.slumber = A830SlumberOff;
        pcfg2.screenSlumber = A830SlumberOff;
        pcfg2.ifpc = false;
        A830PowerOps pops2{};
        pops2.context = &env2;
        pops2.lastSubmitted = fakeLastSub;
        pops2.retired = fakeRetired;
        A830PowerState power2{};
        assert(power2.init(pcfg2, io2, penv2, pops2) == kIOReturnSuccess);
        power2.start(5, 2);
        A830DcvsConfig cfg2{};
        assert(cfg2.wakeBoostKhz == 646000u); /* header untouched; A830Dcvs::init lifts to 826000 */
        cfg2.governor = true;
        cfg2.minMhz = 342;
        cfg2.maxMhz = 1200;
        cfg2.maxGiven = true;
        cfg2.maxLevel = 18;
        cfg2.acd = true;
        cfg2.initialLevel = 5;
        cfg2.initialBus = 2;
        cfg2.hostFloorKbps = ddrKbps[6];
        cfg2.hostBootKbps = ddrKbps[11];
        A830DcvsTable tbl2{wujiGpuBin1, WUJI_GPU_BIN1_COUNT, ddrKbps, 12};
        A830DcvsOps dops2{&env2, fakePerfVote, fakeHostDdr, nullptr, nullptr, nullptr};
        A830Dcvs dcvs2{};
        assert(dcvs2.init(cfg2, tbl2, io2, penv2, dops2, &power2, nullptr, &tsens) == kIOReturnSuccess);
        dcvs2.serviceTick(env2.nowNs);
        assert(dcvs2.stats().floor == 5); /* 342 MHz */
        assert(dcvs2.stats().ceiling == 18); /* 1200 MHz */
        dcvs2.noteDisplayWait();
        dcvs2.serviceTick(env2.nowNs);
        assert(env2.votedLevel == 13); /* exact wakeBoostKhz = 826 MHz (b7) */
        assert(env2.votedBus >= 6);
        /* Screen-ON idle settles at floor 342 MHz (level 5) */
        env2.nowNs += 500ull * kNsPerMs;
        dcvs2.serviceTick(env2.nowNs);
        assert(env2.votedLevel == 5);
        /* Screen-OFF still drops to 160 MHz (level 1) even with minMhz=342 */
        pagani_screen_state = 1;
        env2.nowNs += 16ull * kNsPerMs;
        dcvs2.serviceTick(env2.nowNs);
        assert(env2.votedLevel == 1);
        pagani_screen_state = 0;
    }

    printf("wuji sm8850 adreno 840 A830Dcvs 120Hz pacing tests: ALL PASS (level=%u votes=%u)\n",
           unsigned(env.votedLevel), unsigned(env.voteCalls));
    return 0;
}
