/* SPDX-License-Identifier: MIT */
/* Host ASan+UBSan verification for Lenovo Legion Y700 Wuji (SM8850 Adreno 840v2 gen8-2-1):
 *   - SM8850 constants (chipid 0x44050A01, gmu_chipid 0x08020100, GMEM 18 MiB, UBWC 6.0)
 *   - Binary-extracted A830HwInit.h (gen8_2_0 nonctxt=52, protect=54, GMEM_PROTECT=0x12000000)
 *   - Real pinned gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn} SHA-256 + GMU/ZAP parsing
 *   - SM8850 GPUCC Sm8750GpuPowerOn (PLL0 950/475 MHz, HubRcg 150 MHz @ 0x93f0, hub_aon @ 0x93ec)
 *   - SM8850 QFPROM speed_bin (0x142 bits<3,9>), OPP bins (4 bins, common=16), A830Votes::build (both profiles)
 *   - SM8850 LLCC canoe_data (slice 9 = 5632 KiB, slice 11 = 512 KiB) & TSENS5 (gpuss-0..10)
 *   - COM4 GPU commands (g, g0..g8, g <n>, gl, gp <0|1>) */

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "A830Regs.h"
#include "A830HwInit.h"
#include "Adreno830Board.h"
#include "WujiGpuInputs.h"
#include "A830GmuFirmware.h"
#include "A830Zap.h"
#include "A830Votes.h"
#include "A830Profile.h"
#include "NativeAdrenoFirmware.h"
#include "Sm8750GpuPower.h"
#include "Sm8750SocInfo.h"
#include "Sm8750Rpmh.h"
#include "Sm8750Llcc.h"
#include "Sm8750Tsens.h"
#include "wuji_usb_cdc_proto.h"

static std::vector<uint8_t> loadFile(const char *p) {
    FILE *f = fopen(p, "rb");
    assert(f != nullptr);
    fseek(f, 0, SEEK_END);
    size_t n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> b(n);
    assert(fread(b.data(), 1, n, f) == n);
    fclose(f);
    return b;
}

extern "C" volatile uint32_t adreno830_profile_value = A830ProfileAnnibale;
IOReturn NativeAdrenoMemory::allocate(size_t, unsigned, bool, size_t, bool) { return kIOReturnUnsupported; }
IOReturn NativeAdrenoMemory::makeWriteCombined() { return kIOReturnUnsupported; }
IOReturn NativeAdrenoMemory::release() { return kIOReturnSuccess; }

static Adreno830Firmware mkFw(const std::vector<uint8_t> &v, const uint8_t (&pin)[32]) {
    Adreno830Firmware f{v.data(), v.size(), {}};
    memcpy(f.sha256, pin, 32);
    return f;
}

struct MockPower {
    uint32_t gcc_ahb = 0, gcc_vote = 0, gcc_gemnoc = 0x80000000u, cx_gdscr = 0;
    uint32_t pll_mode = 0, pll_opmode = 0, pll_l = 0, pll_alpha = 0, pll_uctl = 0, pll_uctlu = 0;
    uint32_t pll_c = 0, pll_cu = 0, pll_cu1 = 0, gmu_rcg_cfg = 0, hub_rcg_cfg = 0;
    bool hit_hub_rcg_93f0 = false, hit_hub_aon_93ec = false, hit_probe_93e8 = false;
};

static int mp_rd(void *c, unsigned blk, uint32_t off, uint32_t *val) {
    auto *m = (MockPower *)c;
    *val = 0;
    if (blk == Sm8750GpuGcc) {
        if (off == 0x71004) *val = m->gcc_ahb;
        else if (off == 0x52000) *val = m->gcc_vote;
        else if (off == 0x71010) *val = m->gcc_gemnoc;
        else if (off == 0x0) *val = (1u << 31);
        else if (off == 0x10) *val = 0x1fu;
        else if (off == 0x14) *val = 0x4000u;
    } else {
        if (off == 0x9080) *val = m->cx_gdscr;
        else if (off == 0x9094) *val = (1u << 31);
        else if (off == 0x0) *val = m->pll_mode | ((m->pll_opmode & 1u) ? (1u << 31) : 0u);
        else if (off == 0x4) *val = m->pll_opmode;
        else if (off == 0x10) *val = m->pll_l;
        else if (off == 0x14) *val = m->pll_alpha;
        else if (off == 0x18) *val = m->pll_uctl;
        else if (off == 0x1c) *val = m->pll_uctlu;
        else if (off == 0x931c) *val = m->gmu_rcg_cfg;
        else if (off == 0x93f4) *val = m->hub_rcg_cfg;
    }
    return 0;
}

static int mp_wr(void *c, unsigned blk, uint32_t off, uint32_t val) {
    auto *m = (MockPower *)c;
    if (blk == Sm8750GpuGcc) {
        if (off == 0x71004) m->gcc_ahb = val;
        else if (off == 0x52000) m->gcc_vote = val;
        else if (off == 0x71010) m->gcc_gemnoc = (val & 1u) ? 0x20000001u : 0x80000000u;
    } else {
        if (off == 0x9080) m->cx_gdscr = val;
        else if (off == 0x0) m->pll_mode = val;
        else if (off == 0x4) m->pll_opmode = val;
        else if (off == 0x10) m->pll_l = val;
        else if (off == 0x14) m->pll_alpha = val;
        else if (off == 0x18) m->pll_uctl = val;
        else if (off == 0x1c) m->pll_uctlu = val;
        else if (off == 0x20) m->pll_c = val;
        else if (off == 0x24) m->pll_cu = val;
        else if (off == 0x28) m->pll_cu1 = val;
        else if (off == 0x931c) m->gmu_rcg_cfg = val;
        else if (off == 0x93f4) { m->hub_rcg_cfg = val; m->hit_hub_rcg_93f0 = true; }
        else if (off == 0x93ec) m->hit_hub_aon_93ec = true;
        else if (off == 0x93e8) m->hit_probe_93e8 = true;
    }
    return 0;
}
static int mp_delay(void *, unsigned) { return 0; }

int main() {
    assert(A830_GMU_CHIPID == 0x08020100u);
    assert(A830_GMEM_BYTES == 0x01200000u);
    assert(A830_UBWC_VERSION == 6u);
    assert(A830_RB_CCU_NC_MODE_CNTL_VALUE == 0x00000046u);
    assert(A830_RB_CMP_NC_MODE_CNTL_VALUE == 0x00028000u);
    assert(A830_HWINIT_GMEM_PROTECT_VALUE == 0x12000000u);
    assert(A830_HWINIT_NONCTXT_COUNT == 52u);
    assert(A830_HWINIT_PROTECT_COUNT == 54u);
    assert(Sm8750TsensGpuFirst == 0 && Sm8750TsensGpuLast == 10 && Sm8750TsensGpuSensors == 11);
    assert(Sm8750SmemGlobalEnd == Sm8750SmemTocOffset);
    assert(A830ZapMetadataMax == 0x2000u);

    auto gmu = loadFile("/home/lev/unixnu-work/UniXNU-wuji/.cache/firmware/wuji-gpu/gen80200_gmu.bin");
    auto sqe = loadFile("/home/lev/unixnu-work/UniXNU-wuji/.cache/firmware/wuji-gpu/gen80200_sqe.fw");
    auto aqe = loadFile("/home/lev/unixnu-work/UniXNU-wuji/.cache/firmware/wuji-gpu/gen80200_aqe.fw");
    auto zap = loadFile("/home/lev/unixnu-work/UniXNU-wuji/.cache/firmware/wuji-gpu/gen80200_zap.mbn");

    Adreno830Board b{};
    b.magic = Adreno830BoardMagic; b.version = Adreno830BoardVersion;
    b.gpu = WUJI_GPU_WINDOW_GPU; b.rscc = WUJI_GPU_WINDOW_RSCC; b.cx_dbgc = WUJI_GPU_WINDOW_CX_DBGC;
    b.cx_misc = WUJI_GPU_WINDOW_CX_MISC; b.gmu = WUJI_GPU_WINDOW_GMU; b.gmu_ao = WUJI_GPU_WINDOW_GMU_AO;
    b.gpucc = WUJI_GPU_WINDOW_GPUCC; b.gcc = WUJI_GPU_WINDOW_GCC; b.smmu = WUJI_GPU_WINDOW_SMMU;
    b.cmd_db = WUJI_GPU_WINDOW_CMD_DB; b.smem = WUJI_GPU_WINDOW_SMEM; b.zap = WUJI_GPU_WINDOW_ZAP;
    b.qfprom = WUJI_GPU_WINDOW_QFPROM; b.rsc_drv2 = WUJI_GPU_WINDOW_RSC_DRV2;
    b.aoss_msgram = WUJI_GPU_WINDOW_AOSS_MSGRAM; b.ipcc = WUJI_GPU_WINDOW_IPCC; b.tsens_tm = WUJI_GPU_WINDOW_TSENS_TM;
    const Adreno830Window llcc[Adreno830LlccWindows] = WUJI_GPU_WINDOW_LLCC;
    for (unsigned i = 0; i < Adreno830LlccWindows; ++i) b.llcc[i] = llcc[i];
    b.chip_id = WUJI_GPU_CHIP_ID; b.soc_id = WUJI_GPU_SOC_ID;
    b.irq_gpu = WUJI_GPU_IRQ_GPU; b.irq_cx_host = WUJI_GPU_IRQ_CX_HOST;
    b.irq_hfi = WUJI_GPU_IRQ_HFI; b.irq_gmu = WUJI_GPU_IRQ_GMU;
    b.irq_smmu_global = WUJI_GPU_IRQ_SMMU_GLOBAL;
    const uint32_t cbs[4] = WUJI_GPU_IRQ_SMMU_CB;
    for (unsigned i = 0; i < 4; ++i) b.irq_smmu_cb[i] = cbs[i];
    b.irq_scm_waitq = WUJI_GPU_IRQ_SCM_WAITQ;
    b.sid_gpu = WUJI_GPU_SID_GPU; b.sid_lpac = WUJI_GPU_SID_LPAC; b.sid_gmu = WUJI_GPU_SID_GMU;
    b.slot_gpu = 0; b.slot_lpac = 3; b.slot_gmu = 1; b.cb_gpu = 0; b.cb_gmu = 2;
    b.smmu_actlr = 0x303; b.pool_mib = 128;
    b.qfprom_speedbin_offset = WUJI_GPU_QFPROM_SPEEDBIN_OFFSET;
    b.speedbin_shift = WUJI_GPU_SPEEDBIN_BIT_OFFSET;
    b.speedbin_bits = WUJI_GPU_SPEEDBIN_BITS;
    const Adreno830Level *const binLvls[WUJI_GPU_BIN_COUNT] = {wujiGpuBin0, wujiGpuBin1, wujiGpuBin2, wujiGpuBin3};
    const uint32_t binCnts[WUJI_GPU_BIN_COUNT] = {WUJI_GPU_BIN0_COUNT, WUJI_GPU_BIN1_COUNT, WUJI_GPU_BIN2_COUNT, WUJI_GPU_BIN3_COUNT};
    const uint32_t speed[WUJI_GPU_BIN_COUNT] = WUJI_GPU_BIN_SPEED;
    const uint32_t initL[WUJI_GPU_BIN_COUNT] = WUJI_GPU_BIN_INITIAL;
    const uint32_t skuCnt[WUJI_GPU_BIN_COUNT] = WUJI_GPU_BIN_SKU_COUNT;
    const uint32_t sku[WUJI_GPU_BIN_COUNT][4] = WUJI_GPU_BIN_SKU;
    for (unsigned i = 0; i < WUJI_GPU_BIN_COUNT; ++i) {
        b.levels[i] = binLvls[i]; b.level_count[i] = binCnts[i];
        b.initial_level[i] = (uint8_t)initL[i]; b.bin_speed[i] = speed[i]; b.bin_sku_count[i] = skuCnt[i];
        for (unsigned k = 0; k < 4; ++k) b.bin_sku[i][k] = sku[i][k];
    }
    b.common_level_count = WUJI_GPU_COMMON_LEVEL_COUNT;
    b.ddr_kbps = wujiGpuDdrKbps; b.ddr_levels = WUJI_GPU_DDR_KBPS_COUNT;
    const uint32_t cnoc[2] = WUJI_GPU_CNOC_LEVELS;
    b.cnoc_levels[0] = cnoc[0]; b.cnoc_levels[1] = cnoc[1];
    b.gmu_count = WUJI_GPU_GMU_COUNT;
    const uint32_t gkhz[WUJI_GPU_GMU_COUNT] = WUJI_GPU_GMU_KHZ;
    const uint32_t gvlvl[WUJI_GPU_GMU_COUNT] = WUJI_GPU_GMU_VLVL;
    for (unsigned i = 0; i < WUJI_GPU_GMU_COUNT; ++i) { b.gmu_khz[i] = gkhz[i]; b.gmu_vlvl[i] = gvlvl[i]; }
    b.ubwc_mode = WUJI_GPU_UBWC_MODE; b.min_access_length = WUJI_GPU_MIN_ACCESS_LENGTH; b.highest_bank_bit = WUJI_GPU_HIGHEST_BANK_BIT;
    b.gmu_fw = mkFw(gmu, WUJI_GPU_FW_GMU_SHA256);
    b.sqe_fw = mkFw(sqe, WUJI_GPU_FW_SQE_SHA256);
    b.aqe_fw = mkFw(aqe, WUJI_GPU_FW_AQE_SHA256);
    b.zap_fw = mkFw(zap, WUJI_GPU_FW_ZAP_SHA256);
    Adreno830KnobDefaults(&b.knobs);

    /* Validate all 4 pinned gen80200_* firmwares */
    const Adreno830Firmware *fws[4] = {&b.gmu_fw, &b.sqe_fw, &b.aqe_fw, &b.zap_fw};
    for (unsigned i = 0; i < 4; ++i) {
        NativeAdrenoFirmwareView view{};
        assert(NativeAdrenoFirmware::validatePinned(i, fws[i]->bytes, fws[i]->length, &view) == kIOReturnSuccess);
    }

    /* Validate GMU parse + plan & ZAP MDT parse */
    A830GmuBlocks blk{};
    assert(A830GmuFirmware::parse(gmu.data(), gmu.size(), &blk) == kIOReturnSuccess);
    assert(blk.core == 0x50030030u && blk.pwr == 0x50000124u && blk.hfi == 0x20070001u);
    NativeAdrenoGmuPlan plan{};
    assert(NativeAdrenoGmuPlanRequests(blk.request, blk.requests, 64 * 1024, &plan) == kIOReturnSuccess);

    A830ZapImage zimg{};
    assert(A830Zap::parseMdt(zap.data(), zap.size(), &zimg) == kIOReturnSuccess);
    assert(zimg.metadata_bytes == 0x1094u && zimg.span == 0x1000u);

    /* Validate SM8850 GPUCC Sm8750GpuPowerOn */
    MockPower mp{};
    Sm8750GpuPowerIo pio{&mp, mp_rd, mp_wr, mp_delay};
    Sm8750GpuPowerTrace tr{};
    assert(Sm8750GpuPowerOn(&pio, &tr) == Sm8750GpuPowerOk);
    assert(mp.pll_l == 0x44440031u && mp.pll_alpha == 0x7aaau && mp.gmu_rcg_cfg == 0x201u && mp.hub_rcg_cfg == 0x603u);
    assert(mp.hit_hub_rcg_93f0 && mp.hit_hub_aon_93ec && mp.hit_probe_93e8);

    /* Validate QFPROM speed_bin & OPP + A830Votes::build in BOTH annibale & design profiles */
    Sm8750GpuBin bins[Adreno830BinCount]{};
    unsigned bcnt = A830Votes::boardBins(b, bins);
    assert(bcnt == 4);
    Sm8750GpuLevelTable lvltbl{};
    assert(Sm8750GpuLevelsSelect(bins, bcnt, 0xfcu, 0u, 0, &lvltbl) == Sm8750SocInfoOk);
    assert(lvltbl.count == 16 && lvltbl.bin == 1);

    Sm8750RpmhResources res{};
    const uint16_t vlvls[] = {0, 0x30, 0x32, 0x33, 0x34, 0x36, 0x38, 0x40, 0x50, 0x60, 0x80, 0xc0, 0xe0, 0x100, 0x140, 0x180, 0x1a0, 0x1b0, 0x1c0};
    auto fillArc = [&](Sm8750RpmhArc &a, uint32_t addr) {
        a.present = 1; a.addr = addr; a.count = sizeof(vlvls) / sizeof(vlvls[0]);
        for (unsigned i = 0; i < a.count; ++i) a.vlvl[i] = vlvls[i];
    };
    fillArc(res.gfx, 0x30000); fillArc(res.cx, 0x30010); fillArc(res.mx, 0x30020); fillArc(res.gmxc, 0x30030);
    res.sh0 = {0x50000, 1000, 16, 0, 1, 8}; res.mc0 = {0x50004, 1000, 16, 1, 1, 8};
    res.acv = {0x50008, 1, 1, 2, 1, 8};     res.cn0 = {0x5000c, 0, 0, 3, 1, 0};

    for (uint32_t prof : {uint32_t(A830ProfileAnnibale), uint32_t(A830ProfileDesign)}) {
        adreno830_profile_value = prof;
        A830VoteTables vt{};
        assert(A830Votes::build(res, b, lvltbl, 0, &vt) == kIOReturnSuccess);
        assert(vt.cx_count == 5);
        assert(A830Votes::levelAtOrAbove(vt, b.knobs.dcvs_min_mhz) > 0);
        assert(A830Votes::levelAtOrBelow(vt, b.knobs.dcvs_max_mhz) > 0);
        printf("  [OK] S0 Votes prof=%u: gx=%u cx=%u ddr=%u perf_dwords=%u\n",
               prof, vt.gx_count, vt.cx_count, vt.ddr_levels, vt.perf_dwords);
    }

    /* Validate LLCC canoe_data & COM4 GPU command parser */
    unsigned lcnt = 0;
    const Sm8750LlccSliceConfig *ls = Sm8750LlccGpuSlices(&lcnt);
    assert(lcnt == 2 && ls[0].slice == 9 && ls[0].max_cap_kib == 5632u && ls[0].write_scid_cacheable_en == 0u);
    assert(ls[1].slice == 11 && ls[1].max_cap_kib == 512u);

    struct wuji_usb_cmd_parser cp;
    struct wuji_usb_cmd_result cr;
    wuji_usb_cmd_parser_init(&cp);
    auto feed = [&](const char *s) {
        bool fired = false;
        for (size_t i = 0; s[i]; ++i) if (wuji_usb_cmd_parser_feed(&cp, s[i], &cr)) fired = true;
        return fired;
    };
    assert(feed("g\r") && cr.kind == WUJI_CMD_GPU_STATUS);
    assert(feed("g0\n") && cr.kind == WUJI_CMD_GPU_STEP && cr.arg0 == 0);
    assert(A830_RSCC_SLEEP_DONE == (1u << 30));
    assert(A830_AHB_FENCE_RANGE_KGSL == 0x80C808C0u && A830_AHB_FENCE_RANGE_LINUX == 0x80C808C0u);
    assert(A830_GMU_CORE_FW_VERSION == 0x50030030u && A830_GMU_PWR_FW_VERSION == 0x50000124u && A830_GMU_HFI_VERSION == 0x20070001u);
    assert(A830_ZAP_METADATA_BYTES == 0x00001094u && A830_ZAP_PHYS == 0x9959A000ull);
    assert(feed("g8\r") && cr.kind == WUJI_CMD_GPU_STEP && cr.arg0 == 8);
    assert(feed("g9\n") && cr.kind == WUJI_CMD_GPU_STEP && cr.arg0 == 9);
    assert(feed("g10\r") && cr.kind == WUJI_CMD_GPU_STEP && cr.arg0 == 10);
    assert(feed("g 10\n") && cr.kind == WUJI_CMD_GPU_STEP && cr.arg0 == 10);
    assert(feed("gl\n") && cr.kind == WUJI_CMD_GPU_TRACE);
    assert(feed("gp 0\r") && cr.kind == WUJI_CMD_GPU_PROFILE && cr.arg0 == 0);

    /* fix25: maxlevel=18 unlocks 1200 MHz / b11 (20.8 GB/s DDR) on bin1, safely clamps on bin0 */
    assert(18u <= Adreno830LevelMax);
    assert(WUJI_GPU_BIN1_COUNT == 18u);
    assert(wujiGpuBin1[17].khz == 1200000u && wujiGpuBin1[17].bus == 11u && wujiGpuBin1[17].bus_max == 11u);
    assert(wujiGpuDdrKbps[11] == 20832031u);
    assert(WUJI_GPU_BIN0_COUNT == 16u && wujiGpuBin0[15].khz == 1050000u);
    assert((18u < WUJI_GPU_BIN0_COUNT ? 18u : WUJI_GPU_BIN0_COUNT) == 16u);

    printf("wuji sm8850 adreno 840v2 S0+GPUCC+GMU+ZAP+Votes+LLCC+COM4 tests: ALL PASS\n");
    return 0;
}
