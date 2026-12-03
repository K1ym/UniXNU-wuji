/* SPDX-License-Identifier: MIT */
/* Lenovo Legion Y700 Wuji (TB324ZC, SM8850 qcom,canoe v2, Adreno 840v2 gen8-2-1)
 * GPU board glue, live COM4 trace sink, and incremental S0..S8 bring-up runner.
 *
 * Boot safety: does NOT auto-start GPU during early boot unless wuji-gpu-auto=1 is passed.
 * By default, COM4 commands 'g0'..'g8' step S0..S8 interactively on a worker thread while
 * streaming every stage begin/end, MMIO trace, and SMC status back to COM4! */

#include "wuji_gpu_board.h"
#include "Adreno830Board.h"
#include "Adreno830Start.h"
#include "Adreno830Status.h"
#include "NativeAdrenoFirmware.h"
#include "WujiGpuInputs.h"

#include <kern/thread.h>
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoPublish.h"
extern "C" {
struct NativeAdrenoOpenRecord {char name[20]; uint32_t type, macf, res, attach, foreign;};
struct NativeAdrenoMetalDiagView {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status, inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
extern struct NativeAdrenoMetalDiagView native_adreno_metal_diag;
extern volatile uint32_t native_adreno_view_diag[6];
extern volatile uint32_t native_adreno_ngp_stats[5];
struct NativeAdrenoClientTextView { char name[20]; char text[64]; };
extern struct NativeAdrenoClientTextView native_adreno_client_text[32];
struct NativeAdrenoProbRecordView { char name[20]; uint32_t part; char text[89]; };
extern struct NativeAdrenoProbRecordView native_adreno_prob_log[16];
extern volatile uint32_t native_adreno_prob_log_count;
extern struct NativeAdrenoOpenRecord native_adreno_open_log[8];
extern volatile uint32_t native_adreno_open_log_count;
extern struct NativeAdrenoClientRecord native_adreno_client_log[64];
}
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>
extern "C" uint64_t gPhysBase, gPhysSize;
#include <libkern/libkern.h>
#include <string.h>

extern "C" int snprintf(char *, size_t, const char *, ...);
extern "C" {
extern const uint8_t  native_adreno_firmware_image[];
extern const uint64_t native_adreno_firmware_image_size;
extern const uint8_t  native_adreno_sqe_firmware_image[];
extern const uint64_t native_adreno_sqe_firmware_image_size;
extern const uint8_t  native_adreno_aqe_firmware_image[];
extern const uint64_t native_adreno_aqe_firmware_image_size;
extern const uint8_t  native_adreno_zap_image[];
extern const uint64_t native_adreno_zap_image_size;
}

namespace {

/* Lock-free single-producer/single-consumer style ring buffer (with atomic spin) for live
 * bring-up trace lines from boot_progress_trace(). 32 KiB holds ~400-500 trace lines. */
constexpr size_t kTraceCap = 32768u;
char     gTraceBuf[kTraceCap];
uint32_t gTraceHead = 0; /* write cursor (monotonic) */
uint32_t gTraceTail = 0; /* read cursor (monotonic) */
uint32_t gTraceLines = 0;
uint32_t gTraceDropped = 0;
volatile uint32_t gTraceLock = 0;

static void traceLockAcquire()
{
    while (__atomic_exchange_n(&gTraceLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static void traceLockRelease()
{
    __atomic_store_n(&gTraceLock, 0u, __ATOMIC_RELEASE);
}

static void traceAppend(const char *s)
{
    if (!s || !*s) return;
    const size_t n = strlen(s);
    const size_t need = n + 2u; /* + "
" */
    traceLockAcquire();
    gTraceLines++;
    const uint32_t used = gTraceHead - gTraceTail;
    if (used + need > kTraceCap) {
        /* Advance tail to keep the newest trace lines (never drop the failure tail!). */
        const uint32_t drop = uint32_t((used + need) - kTraceCap);
        gTraceTail += drop;
        gTraceDropped++;
    }
    for (size_t i = 0; i < n; ++i) {
        gTraceBuf[gTraceHead % kTraceCap] = s[i];
        gTraceHead++;
    }
    gTraceBuf[gTraceHead % kTraceCap] = '\r'; gTraceHead++;
    gTraceBuf[gTraceHead % kTraceCap] = '\n'; gTraceHead++;
    traceLockRelease();
}

Adreno830Board gBoard{};
bool           gBoardInit = false;
uint32_t       gProfileOverride = A830ProfileAnnibale;
volatile uint32_t gWorkerBusy = 0;
volatile uint8_t  gWorkerTarget = 0;
volatile int32_t  gLastResult = 0;
volatile uint32_t gRunCount = 0;

const Adreno830Level *const kBinLevels[WUJI_GPU_BIN_COUNT] = {
    wujiGpuBin0, wujiGpuBin1, wujiGpuBin2, wujiGpuBin3
};
const uint32_t kBinCounts[WUJI_GPU_BIN_COUNT] = {
    WUJI_GPU_BIN0_COUNT, WUJI_GPU_BIN1_COUNT, WUJI_GPU_BIN2_COUNT, WUJI_GPU_BIN3_COUNT
};

Adreno830Firmware makeFw(const uint8_t *bytes, uint64_t length, const uint8_t (&pin)[32])
{
    Adreno830Firmware fw = {bytes, length, {}};
    for (unsigned i = 0; i < 32u; ++i) fw.sha256[i] = pin[i];
    return fw;
}

bool bootArgGetter(void *, const char *name, uint32_t *value)
{
    return PE_parse_boot_argn(name, value, sizeof(*value)) != 0;
}

void initBoardOnce()
{
    if (gBoardInit) return;
    gBoard = {};
    gBoard.magic   = Adreno830BoardMagic;
    gBoard.version = Adreno830BoardVersion;

    gBoard.gpu         = WUJI_GPU_WINDOW_GPU;
    gBoard.rscc        = WUJI_GPU_WINDOW_RSCC;
    gBoard.cx_dbgc     = WUJI_GPU_WINDOW_CX_DBGC;
    gBoard.cx_misc     = WUJI_GPU_WINDOW_CX_MISC;
    gBoard.gmu         = WUJI_GPU_WINDOW_GMU;
    gBoard.gmu_ao      = WUJI_GPU_WINDOW_GMU_AO;
    gBoard.gpucc       = WUJI_GPU_WINDOW_GPUCC;
    gBoard.gcc         = WUJI_GPU_WINDOW_GCC;
    gBoard.smmu        = WUJI_GPU_WINDOW_SMMU;
    gBoard.cmd_db      = WUJI_GPU_WINDOW_CMD_DB;
    gBoard.smem        = WUJI_GPU_WINDOW_SMEM;
    gBoard.zap         = WUJI_GPU_WINDOW_ZAP;
    gBoard.qfprom      = WUJI_GPU_WINDOW_QFPROM;
    gBoard.rsc_drv2    = WUJI_GPU_WINDOW_RSC_DRV2;
    gBoard.aoss_msgram = WUJI_GPU_WINDOW_AOSS_MSGRAM;
    gBoard.ipcc        = WUJI_GPU_WINDOW_IPCC;
    gBoard.tsens_tm    = WUJI_GPU_WINDOW_TSENS_TM;

    const Adreno830Window llcc[Adreno830LlccWindows] = WUJI_GPU_WINDOW_LLCC;
    for (unsigned i = 0; i < Adreno830LlccWindows; ++i) gBoard.llcc[i] = llcc[i];

    gBoard.chip_id = WUJI_GPU_CHIP_ID;
    gBoard.soc_id  = WUJI_GPU_SOC_ID;

    gBoard.irq_gpu         = WUJI_GPU_IRQ_GPU;
    gBoard.irq_cx_host     = WUJI_GPU_IRQ_CX_HOST;
    gBoard.irq_hfi         = WUJI_GPU_IRQ_HFI;
    gBoard.irq_gmu         = WUJI_GPU_IRQ_GMU;
    gBoard.irq_smmu_global = WUJI_GPU_IRQ_SMMU_GLOBAL;
    const uint32_t cbs[4]  = WUJI_GPU_IRQ_SMMU_CB;
    for (unsigned i = 0; i < 4u; ++i) gBoard.irq_smmu_cb[i] = cbs[i];
    gBoard.irq_scm_waitq   = WUJI_GPU_IRQ_SCM_WAITQ;

    gBoard.sid_gpu  = WUJI_GPU_SID_GPU;
    gBoard.sid_lpac = WUJI_GPU_SID_LPAC;
    gBoard.sid_gmu  = WUJI_GPU_SID_GMU;
    gBoard.slot_gpu = 0u;
    gBoard.slot_lpac = 3u;
    gBoard.slot_gmu = 1u;
    gBoard.cb_gpu   = 0u;
    gBoard.cb_gmu   = 2u;
    gBoard.smmu_actlr = 0x303u;
    gBoard.pool_mib   = 1024u; /* r63: 1024 MiB BO pool (6 GiB DRAM window, overrideable via pagani-gpu-pool) */

    gBoard.qfprom_speedbin_offset = WUJI_GPU_QFPROM_SPEEDBIN_OFFSET;
    gBoard.speedbin_shift         = WUJI_GPU_SPEEDBIN_BIT_OFFSET;
    gBoard.speedbin_bits          = WUJI_GPU_SPEEDBIN_BITS;

    const uint32_t speed[WUJI_GPU_BIN_COUNT]   = WUJI_GPU_BIN_SPEED;
    const uint32_t initial[WUJI_GPU_BIN_COUNT] = WUJI_GPU_BIN_INITIAL;
    const uint32_t skuCnt[WUJI_GPU_BIN_COUNT]  = WUJI_GPU_BIN_SKU_COUNT;
    const uint32_t sku[WUJI_GPU_BIN_COUNT][4]  = WUJI_GPU_BIN_SKU;
    for (unsigned i = 0; i < WUJI_GPU_BIN_COUNT; ++i) {
        gBoard.levels[i]        = kBinLevels[i];
        gBoard.level_count[i]   = kBinCounts[i];
        gBoard.initial_level[i] = uint8_t(initial[i]);
        gBoard.bin_speed[i]     = speed[i];
        gBoard.bin_sku_count[i] = skuCnt[i];
        for (unsigned k = 0; k < Adreno830BinSkus; ++k) gBoard.bin_sku[i][k] = sku[i][k];
    }
    gBoard.common_level_count = WUJI_GPU_COMMON_LEVEL_COUNT;

    gBoard.ddr_kbps   = wujiGpuDdrKbps;
    gBoard.ddr_levels = uint8_t(WUJI_GPU_DDR_KBPS_COUNT);
    const uint32_t cnoc[2] = WUJI_GPU_CNOC_LEVELS;
    gBoard.cnoc_levels[0] = cnoc[0];
    gBoard.cnoc_levels[1] = cnoc[1];

    gBoard.gmu_count = WUJI_GPU_GMU_COUNT;
    const uint32_t gmuKhz[WUJI_GPU_GMU_COUNT]  = WUJI_GPU_GMU_KHZ;
    const uint32_t gmuVlvl[WUJI_GPU_GMU_COUNT] = WUJI_GPU_GMU_VLVL;
    for (unsigned i = 0; i < WUJI_GPU_GMU_COUNT; ++i) {
        gBoard.gmu_khz[i]  = gmuKhz[i];
        gBoard.gmu_vlvl[i] = gmuVlvl[i];
    }

    gBoard.ubwc_mode         = WUJI_GPU_UBWC_MODE;
    gBoard.min_access_length = WUJI_GPU_MIN_ACCESS_LENGTH;
    gBoard.highest_bank_bit  = WUJI_GPU_HIGHEST_BANK_BIT;

    gBoard.gmu_fw = makeFw(native_adreno_firmware_image, native_adreno_firmware_image_size, WUJI_GPU_FW_GMU_SHA256);
    gBoard.sqe_fw = makeFw(native_adreno_sqe_firmware_image, native_adreno_sqe_firmware_image_size, WUJI_GPU_FW_SQE_SHA256);
    gBoard.aqe_fw = makeFw(native_adreno_aqe_firmware_image, native_adreno_aqe_firmware_image_size, WUJI_GPU_FW_AQE_SHA256);
    gBoard.zap_fw = makeFw(native_adreno_zap_image, native_adreno_zap_image_size, WUJI_GPU_FW_ZAP_SHA256);

    Adreno830ParseKnobs(&gBoard, bootArgGetter, nullptr);
    gBoard.knobs.profile = gProfileOverride;
    if (!(gBoard.flags & (1u << Adreno830KnobMaxLevel))) {
        gBoard.knobs.maxlevel = 16u; /* Unlock full SM8850 OPP table under Auto DCVS (up to 726 MHz safe / 1.05+ GHz w/ ACD) */
    }
    if (!(gBoard.flags & (1u << Adreno830KnobIrq))) {
        gBoard.knobs.irq = 1u; /* Attach GPU IRQ 332 for interrupt-driven fence wakeups */
    }
    gBoard.knobs.trace   = 1u; /* Capture compact stage+register+SMC trace into COM4 ring */
    gBoard.knobs.status   = 3u;
    gBoard.knobs.cohtest  = 1u;
    gBoard.knobs.coherent = 2u;
    gBoard.flags         |= (1u << Adreno830KnobCoherent);
    gBoardInit = true;
}

void gpuStepWorker(void *, wait_result_t)
{
    const uint8_t target = __atomic_load_n(&gWorkerTarget, __ATOMIC_ACQUIRE);
    initBoardOnce();
    const IOReturn rc = adreno830_step_to(&gBoard, target);
    __atomic_store_n(&gLastResult, int32_t(rc), __ATOMIC_RELEASE);
    __atomic_add_fetch(&gRunCount, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gWorkerBusy, 0u, __ATOMIC_RELEASE);
}

} /* namespace */

/* Strong overrides for Adreno830Status.cpp's weak BootProgress trace hooks */
extern "C" { extern char wuji_crash_ring[16][96]; extern volatile uint32_t wuji_crash_ring_count;
  void wuji_te_present_stats(uint32_t *imm, uint32_t *def, uint32_t *phase_us);
  void wuji_te_get_diag(uint32_t *hz, uint32_t *period_us, uint32_t *locks);
  size_t wuji_perf_format_diag(char *buf, size_t cap);
  size_t wuji_cpufreq_format_diag(char *buf, size_t cap); }
extern "C" int boot_progress_trace_enabled(void)
{
    return 1;
}

extern "C" void boot_progress_trace(const char *text)
{
    traceAppend(text);
}

extern "C" int wuji_gpu_set_profile(uint32_t profile)
{
    if (profile > 1u) return -2;
    if (adreno830_completed_stages() > 0u || __atomic_load_n(&gWorkerBusy, __ATOMIC_ACQUIRE)) return -1;
    gProfileOverride = profile;
    if (gBoardInit) gBoard.knobs.profile = profile;
    return 0;
}

extern "C" int wuji_gpu_trigger_stage(uint8_t target_stage)
{
    if (target_stage > 10u) return -2;
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gWorkerBusy, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return -1;
    __atomic_store_n(&gWorkerTarget, target_stage, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(gpuStepWorker, nullptr, &th) != KERN_SUCCESS) {
        __atomic_store_n(&gWorkerBusy, 0u, __ATOMIC_RELEASE);
        return -3;
    }
    thread_deallocate(th);
    return 0;
}

extern "C" size_t wuji_gpu_drain_trace(char *out, size_t max_len)
{
    if (!out || max_len < 2u) return 0u;
    size_t written = 0u;
    traceLockAcquire();
    while (gTraceTail != gTraceHead && written + 1u < max_len) {
        out[written++] = gTraceBuf[gTraceTail % kTraceCap];
        gTraceTail++;
    }
    traceLockRelease();
    out[written] = '\0';
    return written;
}

extern "C" void wuji_gpu_trace_counts(uint32_t *lines, uint32_t *dropped)
{
    traceLockAcquire();
    if (lines) *lines = gTraceLines;
    if (dropped) *dropped = gTraceDropped;
    traceLockRelease();
}

extern "C" size_t wuji_gpu_format_status(char *out, size_t max_len)
{
    if (!out || max_len < 64u) return 0u;
    const Adreno830Status &st = adreno830_status;
    const uint32_t busy = __atomic_load_n(&gWorkerBusy, __ATOMIC_ACQUIRE);
    const int32_t  lastRc = __atomic_load_n(&gLastResult, __ATOMIC_ACQUIRE);
    const uint8_t  done = adreno830_completed_stages();
    uint32_t tl = 0, td = 0;
    wuji_gpu_trace_counts(&tl, &td);

    size_t n = 0u;
    int r = snprintf(out + n, max_len - n,
        "\r\n[wuji-gpu] A840v2(0x%08x) prof=%u done=%u/11 busy=%u target=S%u rc=0x%08x state=%u stage=S%u step=%u reason=%u\r\n"
        "  soc=%u feat=0x%x sbin=0x%x fw=(gmu=%llu sqe=%llu aqe=%llu zap=%llu) trace=%u/%u\r\n",
        WUJI_GPU_CHIP_ID, (unsigned)gProfileOverride, (unsigned)done, (unsigned)busy,
        (unsigned)__atomic_load_n(&gWorkerTarget, __ATOMIC_RELAXED),
        (unsigned)lastRc, (unsigned)st.state, (unsigned)st.stage, (unsigned)st.step, (unsigned)st.reason,
        (unsigned)st.soc_id, (unsigned)st.feature_code, (unsigned)st.speed_bin,
        (unsigned long long)native_adreno_firmware_image_size,
        (unsigned long long)native_adreno_sqe_firmware_image_size,
        (unsigned long long)native_adreno_aqe_firmware_image_size,
        (unsigned long long)native_adreno_zap_image_size,
        (unsigned)tl, (unsigned)td);
    if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);

    if (st.state == A830Failed || st.ioreturn != 0) {
        r = snprintf(out + n, max_len - n,
            "  FAIL: ior=0x%08x reg=0x%llx val=0x%llx exp=0x%llx\r\n"
            "  aux: %016llx %016llx %016llx %016llx %016llx %016llx\r\n",
            (unsigned)st.ioreturn, (unsigned long long)st.reg,
            (unsigned long long)st.value, (unsigned long long)st.expect,
            (unsigned long long)st.aux[0], (unsigned long long)st.aux[1],
            (unsigned long long)st.aux[2], (unsigned long long)st.aux[3],
            (unsigned long long)st.aux[4], (unsigned long long)st.aux[5]);
        if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
    }

    /* Stage timings S0..S10 */
    r = snprintf(out + n, max_len - n,
        "  us: S0=%u S1=%u S2=%u S3=%u S4=%u S5=%u S6=%u S7=%u S8=%u S9=%u S10=%u\r\n",
        (unsigned)st.stage_us[0], (unsigned)st.stage_us[1], (unsigned)st.stage_us[2],
        (unsigned)st.stage_us[3], (unsigned)st.stage_us[4], (unsigned)st.stage_us[5],
        (unsigned)st.stage_us[6], (unsigned)st.stage_us[7], (unsigned)st.stage_us[8],
        (unsigned)st.stage_us[9], (unsigned)st.stage_us[10]);
    if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);

    /* Include formatted status rows from adreno830_status */
    for (unsigned i = 0; i < Adreno830StatusRows && n + 80u < max_len; ++i) {
        if (st.rows[i][0]) {
            r = snprintf(out + n, max_len - n, "  | %s\r\n", st.rows[i]);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
    }
    /* Include live Metal plugin report rows + client/open telemetry */
    char mrows[3][68] = {};
    if (native_adreno_report_rows(mrows) > 0u) {
        for (unsigned i = 0; i < 3u && n + 80u < max_len; ++i) {
            if (mrows[i][0]) {
                r = snprintf(out + n, max_len - n, "  M%u: %s\r\n", i, mrows[i]);
                if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
            }
        }
    }
    if (n + 80u < max_len) {
        uint32_t pm = 0, um = 0, imp = 0;
        NativeAdrenoMemory::usage(&pm, &um, &imp);
        r = snprintf(out + n, max_len - n,
            "  MEM pool=%uM used=%uM imp=%u coh=%u maxlvl=%u irq=%u\r\n",
            (unsigned)pm, (unsigned)um, (unsigned)imp,
            (unsigned)gBoard.knobs.coherent, (unsigned)gBoard.knobs.maxlevel, (unsigned)gBoard.knobs.irq);
        if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
    }
    if (n + 80u < max_len) {
        uint32_t imm = 0, def = 0, ph = 0, hz = 0, pus = 0, lck = 0;
        wuji_te_present_stats(&imm, &def, &ph);
        wuji_te_get_diag(&hz, &pus, &lck);
        r = snprintf(out + n, max_len - n,
            "  TE hz=%u period=%uus locks=%u phase=%uus imm=%u def=%u\r\n",
            (unsigned)hz, (unsigned)pus, (unsigned)lck, (unsigned)ph, (unsigned)imm, (unsigned)def);
        if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
    }
    if (n + 260u < max_len) {
        n += wuji_perf_format_diag(out + n, max_len - n);
    }
    if (n + 140u < max_len) {
        n += wuji_cpufreq_format_diag(out + n, max_len - n);
    }
    /* Live Metal plugin markers, IOCTL/view/NGP telemetry, and per-client failure text */
    if (n + 160u < max_len) {
        const auto &md = native_adreno_metal_diag;
        r = snprintf(out + n, max_len - n,
            "  DIAG m=%u last=%u/0x%x ext=%u/0x%x(%u/%u) tun=%u vw=%u/%u/%u/%u/0x%x ngp=%u/%u/%u/%u/0x%x\r\n",
            (unsigned)md.marks_total, (unsigned)md.last_selector, (unsigned)md.last_status,
            (unsigned)md.ext_selector, (unsigned)md.ext_status, (unsigned)md.ext_in, (unsigned)md.ext_out,
            (unsigned)md.tunnel_calls,
            (unsigned)native_adreno_view_diag[0], (unsigned)native_adreno_view_diag[1],
            (unsigned)native_adreno_view_diag[2], (unsigned)native_adreno_view_diag[3],
            (unsigned)native_adreno_view_diag[4],
            (unsigned)native_adreno_ngp_stats[0], (unsigned)native_adreno_ngp_stats[1],
            (unsigned)native_adreno_ngp_stats[2], (unsigned)native_adreno_ngp_stats[3],
            (unsigned)native_adreno_ngp_stats[4]);
        if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        if (md.marks_total > 0u && n + 140u < max_len) {
            const uint32_t mcnt = md.marks_total < 16u ? md.marks_total : 16u;
            const uint32_t mstart = md.marks_total - mcnt;
            r = snprintf(out + n, max_len - n, "  MARKS:");
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
            for (uint32_t k = 0; k < mcnt && n + 12u < max_len; ++k) {
                r = snprintf(out + n, max_len - n, " %x", (unsigned)md.marks[(mstart + k) & 15u]);
                if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
            }
            r = snprintf(out + n, max_len - n, "\r\n");
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
        if (md.report[0] && n + 80u < max_len) {
            r = snprintf(out + n, max_len - n, "  RPT: %.63s\r\n", md.report);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
        if (md.report2[0] && n + 80u < max_len) {
            r = snprintf(out + n, max_len - n, "  RPT2: %.63s\r\n", md.report2);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
        for (unsigned i = 0; i < 32u && n + 96u < max_len; ++i) {
            const auto &ct = native_adreno_client_text[i];
            if (!ct.name[0] || !ct.text[0]) continue;
            r = snprintf(out + n, max_len - n, "  CTXT %s: %.63s\r\n", ct.name, ct.text);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
    }
    const uint32_t pcnt = native_adreno_prob_log_count;
    if (pcnt > 0u && n + 120u < max_len) {
        const uint32_t pshow = pcnt < 12u ? pcnt : 12u;
        const uint32_t pstart = pcnt - pshow;
        for (uint32_t k = 0; k < pshow && n + 120u < max_len; ++k) {
            const auto &pr = native_adreno_prob_log[(pstart + k) & 15u];
            r = snprintf(out + n, max_len - n, "  PROB[%u] %s[%u]: %.88s\r\n",
                (unsigned)(pstart + k), pr.name, (unsigned)pr.part, pr.text);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
    }
    const uint32_t ocnt = native_adreno_open_log_count;
    if (ocnt > 0u && n + 80u < max_len) {
        const uint32_t show = ocnt < 8u ? ocnt : 8u;
        const uint32_t start = ocnt - show;
        for (uint32_t k = 0; k < show && n + 80u < max_len; ++k) {
            const NativeAdrenoOpenRecord &rec = native_adreno_open_log[(start + k) & 7u];
            r = snprintf(out + n, max_len - n,
                "  OPEN[%u] %s t=0x%x macf=%u res=0x%x att=%u fgn=%u\r\n",
                (unsigned)(start + k), rec.name, (unsigned)rec.type,
                (unsigned)rec.macf, (unsigned)rec.res, (unsigned)rec.attach, (unsigned)rec.foreign);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
    }
    for (unsigned i = 0; i < 64u && n + 80u < max_len; ++i) {
        const NativeAdrenoClientRecord &c = native_adreno_client_log[i];
        if (!c.name[0]) continue;
        r = snprintf(out + n, max_len - n,
            "  CL %s o=%u ref=%u cl=%u sl=%u pk=%uM lref=0x%x h=%u\r\n",
            c.name, (unsigned)c.opens, (unsigned)c.refused, (unsigned)c.closes,
            (unsigned)c.slot, (unsigned)c.peak_mib, (unsigned)c.last_refusal, (unsigned)c.hangs);
        if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
    }
    const uint32_t ecnt = __atomic_load_n(&wuji_crash_ring_count, __ATOMIC_RELAXED);
    if (ecnt > 0u && n + 100u < max_len) {
        const uint32_t eshow = ecnt < 8u ? ecnt : 8u;
        const uint32_t estart = ecnt - eshow;
        for (uint32_t k = 0; k < eshow && n + 100u < max_len; ++k) {
            r = snprintf(out + n, max_len - n, "  EXC[%u] %.90s\r\n",
                (unsigned)(estart + k), wuji_crash_ring[(estart + k) & 15u]);
            if (r > 0) n += (size_t)r < (max_len - n) ? (size_t)r : (max_len - n - 1u);
        }
    }
    return n;
}

/* Provide /chosen/memory-map/GpuAddon to kern_exec.c native_gpu_addon_install()
 * (exact match to UniXNU/drivers/RamBlock/NativeRamBlock.cpp when RamBlock is not linked). */
extern "C" int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes)
{
    if (!data || !bytes) return 0;
    *data = nullptr;
    *bytes = 0;
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!map) return 0;
    OSData *range = OSDynamicCast(OSData, map->getProperty("GpuAddon"));
    uint64_t physical = 0, size = 0;
    if (range && range->getLength() == 16) {
        memcpy(&physical, range->getBytesNoCopy(), 8);
        memcpy(&size, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
    }
    map->release();
    if (!size || size > (UINT64_C(64) << 20) || (physical & 4095) ||
        physical < gPhysBase || size > gPhysSize || physical - gPhysBase > gPhysSize - size) {
        return 0;
    }
    *data = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(physical));
    if (!*data) return 0;
    *bytes = size;
    return 1;
}

extern "C" void wuji_gpu_boot_autostart(void)
{
    uint32_t auto_en = 0;
    if (!PE_parse_boot_argn("wuji-gpu-auto", &auto_en, sizeof(auto_en)) || auto_en != 1u) {
        return;
    }
    uint32_t prof = 1u; /* annibale safe 3-OPP profile (live-verified 11/11 in 195 ms) */
    if (PE_parse_boot_argn("wuji-gpu-profile", &prof, sizeof(prof)) && prof <= 1u) {
        gProfileOverride = prof;
    } else {
        gProfileOverride = 1u;
    }
    initBoardOnce();
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gWorkerBusy, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    __atomic_store_n(&gWorkerTarget, 10u, __ATOMIC_RELEASE);
    const IOReturn rc = adreno830_step_to(&gBoard, 10u);
    __atomic_store_n(&gLastResult, (int32_t)rc, __ATOMIC_RELEASE);
    __atomic_store_n(&gWorkerBusy, 0u, __ATOMIC_RELEASE);
    uint32_t pool_m = 0, used_m = 0, imp = 0;
    NativeAdrenoMemory::usage(&pool_m, &used_m, &imp);
    kprintf("wuji: gpu-auto: prof=%u done=%u/11 rc=0x%08x state=%u pool=%uM\n",
            (unsigned)gProfileOverride, (unsigned)adreno830_completed_stages(),
            (unsigned)rc, (unsigned)adreno830_status.state, (unsigned)pool_m);
}
