/* SPDX-License-Identifier: MIT */
/* Host ASan+UBSan verification for NativeAdrenoVm O(M) iova_order_ + scratch_ architecture (fix24):
 *   1. First map (both verifyAndSeed generation>=1 and generation==0 whole-region proof) +
 *      500 interleaved exclusive maps & out-of-order unmaps (including slot-0 low IOVAs below high IOVAs),
 *      verifying EVERY hardware L3 PTE descriptor is written on map and cleared to 0 on unmap.
 *   2. Non-exclusive physical alias conflict detection (different writeback/shareability/privilege),
 *      covering pairwise small-other (<=32), indexed large-other (>32 with alias_scratch),
 *      unconfigured alias_scratch fallback, and same-class sharing allowance.
 *   3. IOVA overlap rejection (kIOReturnBusy), reserved windows, findAddress(), handleAt(), describe(),
 *      mapClient() leaf-budget reserve enforcement, and clean detach() with zero leaks.
 *   4. >262,144 total live spans (307,200 scattered spans = 1.2 GiB) mapped with scratch_capacity=131072
 *      via mapClient() without kIOReturnNoResources (verifying fix for live vmr 0/242 OOM),
 *      plus low-IOVA backboardd churn while 307,200 spans stay mapped above it.
 *   5. Dual-region (lower TTBR0 + upper TTBR1) interleaved map/unmap, findAddress, handleAt,
 *      and cross-region physical alias rejection. */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "NativeAdrenoVm.h"
#include "NativeAdrenoSmmuMemory.h"
#include "NativeAdrenoKopt.h"
#include "NativeAdrenoMeter.h"
#include "A830Smmu.h"
#include "A830Profile.h"
#include "A830Regs.h"

/* ---------- Required globals normally provided by NativeAdrenoMemory.cpp ---------- */
extern "C" {
volatile uint32_t adreno830_profile_value = A830ProfileAnnibale;
volatile uint32_t native_adreno_trace_stage = 0;
volatile uint32_t native_adreno_kopt = NativeAdrenoKoptAll;
volatile uint32_t native_adreno_meter_calls[Adreno830CallKinds]{};
volatile uint32_t native_adreno_meter_waits[Adreno830WaitKinds]{};
volatile uint32_t native_adreno_meter_zero[2]{};
volatile uint32_t native_adreno_meter_contig[3]{};
volatile uint32_t native_adreno_meter_fence = 0;
}

/* ---------- Minimal host NativeAdrenoMemory implementation ---------- */
static uint64_t g_next_phys = 0x100000000ULL; /* starts at 4 GiB, well below 40-bit output limit */

struct HostImportSpec {
    const NativeAdrenoPhysicalSpan *spans;
    size_t count;
    bool read_only;
};

IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *, size_t, bool) { return kIOReturnSuccess; }
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *, size_t, uint32_t *) { return kIOReturnSuccess; }
size_t NativeAdrenoMemory::poolBytes() { return 0; }
size_t NativeAdrenoMemory::poolFreeBytes() { return 0; }
uint64_t NativeAdrenoMemory::poolPhysical() { return 0; }

IOReturn NativeAdrenoMemory::allocate(size_t bytes, unsigned output_bits, bool contiguous, size_t byte_budget, bool pooled)
{
    if (!bytes || (bytes & 4095) || bytes > byte_budget || output_bits < 32 || output_bits > 48)
        return kIOReturnBadArgument;
    if (backed() || quarantined_) return kIOReturnBusy;

    if (contiguous) {
        void *mem = nullptr;
        if (posix_memalign(&mem, 4096, bytes) != 0 || !mem) return kIOReturnNoMemory;
        memset(mem, 0, bytes);
        spans_ = static_cast<NativeAdrenoPhysicalSpan *>(calloc(1, sizeof(NativeAdrenoPhysicalSpan)));
        if (!spans_) { free(mem); return kIOReturnNoMemory; }
        /* Align physical base to 4K (and align to bytes when <= 32 MiB for table pools). */
        uint64_t phys = (g_next_phys + 4095ULL) & ~4095ULL;
        g_next_phys = phys + bytes + 4096ULL;
        spans_[0] = {0, phys, bytes};
        mapping_ = mem;
        span_count_ = 1;
        span_capacity_ = 1;
    } else {
        /* Scattered 4K spans (non-contiguous physical pages, stride 8 KiB to avoid accidental coalescing). */
        const size_t pages = bytes / 4096;
        spans_ = static_cast<NativeAdrenoPhysicalSpan *>(calloc(pages, sizeof(NativeAdrenoPhysicalSpan)));
        if (!spans_) return kIOReturnNoMemory;
        uint64_t phys = (g_next_phys + 4095ULL) & ~4095ULL;
        for (size_t i = 0; i < pages; ++i) {
            spans_[i] = {uint64_t(i) * 4096ULL, phys + uint64_t(i) * 8192ULL, 4096ULL};
        }
        g_next_phys = phys + uint64_t(pages) * 8192ULL + 4096ULL;
        mapping_ = nullptr;
        span_count_ = pages;
        span_capacity_ = pages;
    }

    descriptor_ = reinterpret_cast<IOBufferMemoryDescriptor *>(uintptr_t(1));
    bytes_ = bytes;
    prepared_ = true;
    pooled_ = pooled;
    write_combined_ = pooled;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::importTask(void *task, uint64_t address, size_t bytes, unsigned output_bits, size_t byte_budget)
{
    if (!bytes || (bytes & 4095) || bytes > byte_budget || output_bits < 32 || output_bits > 48)
        return kIOReturnBadArgument;
    if (backed() || quarantined_) return kIOReturnBusy;

    if (task) {
        const auto *spec = static_cast<const HostImportSpec *>(task);
        if (!spec->spans || !spec->count) return kIOReturnBadArgument;
        spans_ = static_cast<NativeAdrenoPhysicalSpan *>(calloc(spec->count, sizeof(NativeAdrenoPhysicalSpan)));
        if (!spans_) return kIOReturnNoMemory;
        memcpy(spans_, spec->spans, spec->count * sizeof(NativeAdrenoPhysicalSpan));
        span_count_ = spec->count;
        span_capacity_ = spec->count;
        read_only_ = spec->read_only;
    } else {
        const size_t pages = bytes / 4096;
        spans_ = static_cast<NativeAdrenoPhysicalSpan *>(calloc(pages, sizeof(NativeAdrenoPhysicalSpan)));
        if (!spans_) return kIOReturnNoMemory;
        for (size_t i = 0; i < pages; ++i) {
            spans_[i] = {uint64_t(i) * 4096ULL, address + uint64_t(i) * 4096ULL, 4096ULL};
        }
        span_count_ = pages;
        span_capacity_ = pages;
        read_only_ = false;
    }
    imported_ = reinterpret_cast<IOMemoryDescriptor *>(uintptr_t(1));
    bytes_ = bytes;
    prepared_ = true;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::makeWriteCombined()
{
    write_combined_ = true;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::holdForDevice()
{
    if (!backed() || quarantined_) return kIOReturnNotReady;
    ++device_references_;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    if (!device_references_) return kIOReturnBadArgument;
    --device_references_;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::publishForDevice(size_t, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t, size_t) { return kIOReturnSuccess; }

IOReturn NativeAdrenoMemory::release()
{
    if (device_references_ || quarantined_) return kIOReturnBusy;
    free(mapping_);
    free(spans_);
    mapping_ = nullptr;
    spans_ = nullptr;
    descriptor_ = nullptr;
    imported_ = nullptr;
    bytes_ = 0;
    span_count_ = 0;
    span_capacity_ = 0;
    prepared_ = false;
    pooled_ = false;
    write_combined_ = false;
    read_only_ = false;
    device_ = false;
    return kIOReturnSuccess;
}

/* ---------- Fake SMMU MMIO + Programmer ---------- */
struct FakeSmmu {
    uint32_t id0 = (1u << 30);          /* S1TS=1 */
    uint32_t id1 = (3u << 28) | 16u;    /* 4K stride (0x1000), 16 pages -> gr1=0x1000, cb0=0x10000 */
    uint32_t id2 = (1u << 12) | (5u << 8) | (2u << 4) | 2u; /* ATF4K=1, UBS=48b(5), OAS=40b(2), IAS=40b(2) */
    uint64_t gr1_offset = 0x1000;
    uint64_t context_offset = 0x10000;
    ArmSmmu4KContextImage image{};
    uint32_t tlbiva_writes = 0;
    uint32_t tlbiasid_writes = 0;
    uint32_t tlbiall_writes = 0;
    uint32_t tlbsync_writes = 0;
    uint32_t verify_calls = 0;
    uint32_t fault_calls = 0;
};

static int smmu_read32(void *cookie, size_t offset, uint32_t *out)
{
    auto *s = static_cast<FakeSmmu *>(cookie);
    *out = 0;
    if (offset == 0x20) *out = s->id0;
    else if (offset == 0x24) *out = s->id1;
    else if (offset == 0x28) *out = s->id2;
    else if (offset == s->gr1_offset) *out = s->image.cbar;
    else if (offset == s->gr1_offset + 0x800) *out = s->image.cba2r;
    else if (offset == s->context_offset) *out = s->image.sctlr;
    else if (offset == s->context_offset + 0x10) *out = s->image.tcr2;
    else if (offset == s->context_offset + 0x30) *out = s->image.tcr;
    else if (offset == s->context_offset + 0x38) *out = s->image.mair0;
    else if (offset == s->context_offset + 0x3c) *out = s->image.mair1;
    else if (offset == s->context_offset + 0x58) *out = 0; /* FSR: no fault */
    else if (offset == s->context_offset + 0x7f4) *out = 0; /* TLBSTATUS: idle/synced */
    return 0;
}
static int smmu_read64(void *cookie, size_t offset, uint64_t *out)
{
    auto *s = static_cast<FakeSmmu *>(cookie);
    *out = 0;
    if (offset == s->context_offset + 0x20) *out = s->image.ttbr0;
    else if (offset == s->context_offset + 0x28) *out = s->image.ttbr1;
    return 0;
}
static int smmu_write32(void *cookie, size_t offset, uint32_t)
{
    auto *s = static_cast<FakeSmmu *>(cookie);
    if (offset == s->context_offset + 0x610) ++s->tlbiasid_writes;
    else if (offset == s->context_offset + 0x618) ++s->tlbiall_writes;
    else if (offset == s->context_offset + 0x7f0) ++s->tlbsync_writes;
    return 0;
}
static int smmu_write64(void *cookie, size_t offset, uint64_t)
{
    auto *s = static_cast<FakeSmmu *>(cookie);
    if (offset == s->context_offset + 0x600 || offset == s->context_offset + 0x620) ++s->tlbiva_writes;
    return 0;
}
static int smmu_barrier(void *) { return 0; }

static IOReturn prog_claim(void *, unsigned, const ArmSmmu4KStream *) { return kIOReturnSuccess; }
static IOReturn prog_program(void *, unsigned, const ArmSmmu4KContextImage *, uint64_t, NativeAdrenoSmmuProgramReport *) { return kIOReturnSuccess; }
static IOReturn prog_route(void *, unsigned, const ArmSmmu4KStream *) { return kIOReturnSuccess; }
static IOReturn prog_verify(void *cookie, unsigned, const ArmSmmu4KStream *, size_t)
{
    ++static_cast<FakeSmmu *>(cookie)->verify_calls;
    return kIOReturnSuccess;
}
static IOReturn prog_fault(void *cookie, unsigned, const ArmSmmu4KStream *, size_t)
{
    ++static_cast<FakeSmmu *>(cookie)->fault_calls;
    return kIOReturnSuccess;
}
static IOReturn prog_disable(void *, unsigned) { return kIOReturnSuccess; }

/* ---------- Independent Hardware Page-Table Walker ---------- */
static uint64_t expectedPte(uint64_t pa, unsigned perms, unsigned wb, unsigned sh)
{
    uint64_t attrs = (1u << 11) | (1u << 10) | 3u | (uint64_t(sh) << 8);
    if (!(perms & ArmSmmu4KExecute)) attrs |= UINT64_C(3) << 53;
    if (!(perms & ArmSmmu4KPrivileged)) attrs |= 1u << 6;
    if (!(perms & ArmSmmu4KWrite)) attrs |= 1u << 7;
    if (wb) attrs |= 1u << 2;
    return pa | attrs;
}

static uint64_t walkHwPte(const NativeAdrenoSmmuTablePool &pool, const ArmSmmu4KLiveArena &arena,
                          const ArmSmmu4KLiveState &state, uint64_t va)
{
    const uint64_t pa_mask = UINT64_C(0x0000fffffffff000);
    volatile uint64_t *table = pool.provider.find(pool.provider.cookie, state.tables.root_physical);
    assert(table != nullptr);
    for (unsigned level = state.tables.start_level; level < 3; ++level) {
        unsigned shift = 39 - 9 * level;
        unsigned width = (level == state.tables.start_level) ? (arena.config.input_bits - shift) : 9;
        size_t slot = size_t((va >> shift) & ((UINT64_C(1) << width) - 1));
        uint64_t desc = table[slot];
        if (!desc) return 0;
        assert((desc & 3u) == 3u);
        table = pool.provider.find(pool.provider.cookie, desc & pa_mask);
        assert(table != nullptr);
    }
    return table[(va >> 12) & 511];
}

static void verifyBoMapped(const NativeAdrenoSmmuTablePool &pool, const ArmSmmu4KLiveArena &arena,
                           const ArmSmmu4KLiveState &state, const NativeAdrenoMemory &bo,
                           uint64_t iova, unsigned perms, unsigned wb, unsigned sh)
{
    for (size_t s = 0; s < bo.spanCount(); ++s) {
        const auto &sp = bo.spans()[s];
        for (uint64_t off = 0; off < sp.bytes; off += 4096) {
            uint64_t va = iova + sp.offset + off;
            uint64_t got = walkHwPte(pool, arena, state, va);
            uint64_t want = expectedPte(sp.physical + off, perms, wb, sh);
            assert(got == want);
        }
    }
}

static void verifyBoUnmapped(const NativeAdrenoSmmuTablePool &pool, const ArmSmmu4KLiveArena &arena,
                             const ArmSmmu4KLiveState &state, const NativeAdrenoMemory &bo, uint64_t iova)
{
    for (size_t s = 0; s < bo.spanCount(); ++s) {
        const auto &sp = bo.spans()[s];
        for (uint64_t off = 0; off < sp.bytes; off += 4096) {
            uint64_t va = iova + sp.offset + off;
            uint64_t got = walkHwPte(pool, arena, state, va);
            assert(got == 0);
        }
    }
}

/* ---------- Helper to set up a single-region 16 GiB VM ---------- */
struct VmFixture {
    NativeAdrenoMemory tables;
    NativeAdrenoSmmuTablePool pool{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility vis{};
    ArmSmmu4KContextConfig ctx{};
    FakeSmmu smmu{};
    ArmSmmu4KIo io{};
    NativeAdrenoSmmuProgrammer prog{};
    ArmSmmu4KStream stream{0, 0};
    std::vector<uint32_t> alias_scratch;
    NativeAdrenoVm vm;

    void init(size_t table_pages, uint64_t aperture_bytes, unsigned input_bits,
              size_t leaf_budget, size_t vm_scratch_cap, bool with_alias_scratch = true)
    {
        assert(tables.allocate(table_pages * 4096, 40, true, table_pages * 4096) == kIOReturnSuccess);
        assert(NativeAdrenoPrepareSmmuMemory(&tables, &pool, input_bits, 40, 0, aperture_bytes, 0,
                                             leaf_budget, &arena, &state, &vis) == kIOReturnSuccess);
        if (with_alias_scratch) {
            alias_scratch.resize(1u << 18);
            arena.alias_scratch = alias_scratch.data();
            arena.alias_scratch_entries = alias_scratch.size();
        }
        ctx = {};
        ctx.lower = &arena.config;
        ctx.lower_tables = &state.tables;
        ctx.id0 = smmu.id0;
        ctx.id2 = smmu.id2;
        ctx.asid = 1;
        ctx.coherent_walk = 1;
        assert(ArmSmmu4KEncodeContext(&ctx, &smmu.image) == ArmSmmu4KSuccess);
        io = {&smmu, 0x40000, smmu_read32, smmu_read64, smmu_write32, smmu_write64, smmu_barrier};
        prog = {&smmu, &io, smmu.id0, smmu.id1, smmu.id2, prog_claim, prog_program, prog_route, prog_verify, prog_fault, prog_disable, false};
        NativeAdrenoSmmuBinding binding{&prog, &ctx, 0, smmu.context_offset, &stream, 1};
        NativeAdrenoVmRegion lower{&tables, &arena, &state};
        assert(vm.attach(binding, &lower, nullptr, vm_scratch_cap, 262144) == kIOReturnSuccess);
        assert(smmu.verify_calls == 1);
    }

    void teardown()
    {
        assert(vm.detach() == kIOReturnSuccess);
        assert(tables.retireAfterQuiescence() == kIOReturnSuccess);
        assert(tables.release() == kIOReturnSuccess);
    }
};

/* ---------- Test 1: First map (generation==0 whole==1 AND normal) + 500 interleaved maps/unmaps ---------- */
static void test_interleaved_maps_and_unmaps()
{
    VmFixture f;
    /* 16 GiB 34-bit aperture, 1024 table pages (enough for plenty of 2 MiB leaf tables). */
    f.init(1024, UINT64_C(0x400000000), 34, size_t(1) << 22, 131072, true);
    assert(f.vm.reserveWindow(0, 0x100000) == kIOReturnSuccess);
    assert(f.vm.reserveWindow(0x4000000, 0x1200000) == kIOReturnSuccess);

    /* 1a. Explicitly test generation == 0 (whole == 1) on the very first map on an empty region! */
    f.state.generation = 0;
    NativeAdrenoMemory firstBo;
    assert(firstBo.allocate(4 * 4096, 40, false, 4 * 4096) == kIOReturnSuccess);
    uint64_t hFirst = 0;
    assert(f.vm.map(&firstBo, 0, 0x100000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &hFirst) == kIOReturnSuccess);
    assert(f.state.generation == 1);
    verifyBoMapped(f.pool, f.arena, f.state, firstBo, 0x100000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2);
    assert(f.vm.handleAt(0x100000) == hFirst);
    assert(f.vm.handleAt(0x103fff) == hFirst);
    assert(f.vm.handleAt(0x104000) == 0);
    assert(f.vm.handleAt(0x0fffff) == 0);

    /* 1b. Map 30 high-IOVA client BOs at 0x80000000..0x3A0000000 (scattered multi-span). */
    struct Live {
        NativeAdrenoMemory *bo;
        uint64_t iova;
        uint64_t handle;
        unsigned perms;
        unsigned wb;
        unsigned sh;
    };
    std::vector<Live> highClients;
    for (size_t i = 0; i < 30; ++i) {
        auto *bo = new NativeAdrenoMemory();
        size_t pages = 4 + (i % 13) * 3; /* 4..40 scattered pages */
        assert(bo->allocate(pages * 4096, 40, (i % 4 == 0), pages * 4096) == kIOReturnSuccess);
        uint64_t iova = 0x80000000ULL + uint64_t(i) * 0x10000000ULL;
        uint64_t h = 0;
        unsigned perms = ArmSmmu4KRead | ArmSmmu4KWrite;
        assert(f.vm.map(bo, 0, iova, perms, 0, 2, &h) == kIOReturnSuccess);
        verifyBoMapped(f.pool, f.arena, f.state, *bo, iova, perms, 0, 2);
        highClients.push_back({bo, iova, h, perms, 0, 2});
    }

    /* 1c. 500 interleaved low-IOVA (0x20000000, backboardd slot 0) & mid-IOVA maps + out-of-order unmaps! */
    std::vector<Live> lowLive;
    uint32_t rng = 0x12345678u;
    auto nextRand = [&]() -> uint32_t {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return rng;
    };
    uint64_t nextLow = 0x20000000ULL;
    for (int step = 0; step < 500; ++step) {
        bool doMap = lowLive.empty() || (lowLive.size() < 40 && (nextRand() & 3) != 0);
        if (doMap) {
            auto *bo = new NativeAdrenoMemory();
            size_t pages = 1 + (nextRand() % 32);
            bool contig = (nextRand() & 1) != 0;
            assert(bo->allocate(pages * 4096, 40, contig, pages * 4096) == kIOReturnSuccess);
            uint64_t iova = nextLow;
            nextLow += uint64_t(pages + 1) * 4096ULL;
            unsigned perms = (nextRand() & 1) ? (ArmSmmu4KRead | ArmSmmu4KWrite) : ArmSmmu4KRead;
            uint64_t h = 0;
            assert(f.vm.map(bo, 0, iova, perms, 0, 2, &h) == kIOReturnSuccess);
            verifyBoMapped(f.pool, f.arena, f.state, *bo, iova, perms, 0, 2);
            uint64_t dIova = 0; size_t dBytes = 0; unsigned dPerms = 0;
            assert(f.vm.describe(h, &dIova, &dBytes, &dPerms) == kIOReturnSuccess);
            assert(dIova == iova && dBytes == pages * 4096 && dPerms == perms);
            assert(f.vm.handleAt(iova) == h);
            assert(f.vm.handleAt(iova + pages * 4096 - 1) == h);
            lowLive.push_back({bo, iova, h, perms, 0, 2});
        } else {
            size_t idx = nextRand() % lowLive.size();
            Live item = lowLive[idx];
            lowLive.erase(lowLive.begin() + ptrdiff_t(idx));
            assert(f.vm.unmap(item.handle) == kIOReturnSuccess);
            verifyBoUnmapped(f.pool, f.arena, f.state, *item.bo, item.iova);
            assert(f.vm.handleAt(item.iova) == 0);
            assert(item.bo->release() == kIOReturnSuccess);
            delete item.bo;
        }
    }

    /* Spot-check all remaining highClients & lowLive PTEs are still intact. */
    for (const auto &c : highClients) {
        verifyBoMapped(f.pool, f.arena, f.state, *c.bo, c.iova, c.perms, c.wb, c.sh);
        assert(f.vm.handleAt(c.iova) == c.handle);
    }
    for (const auto &l : lowLive) {
        verifyBoMapped(f.pool, f.arena, f.state, *l.bo, l.iova, l.perms, l.wb, l.sh);
    }

    /* Clean up everything and verify all PTEs return to 0. */
    for (auto &l : lowLive) {
        assert(f.vm.unmap(l.handle) == kIOReturnSuccess);
        verifyBoUnmapped(f.pool, f.arena, f.state, *l.bo, l.iova);
        assert(l.bo->release() == kIOReturnSuccess);
        delete l.bo;
    }
    for (auto &c : highClients) {
        assert(f.vm.unmap(c.handle) == kIOReturnSuccess);
        verifyBoUnmapped(f.pool, f.arena, f.state, *c.bo, c.iova);
        assert(c.bo->release() == kIOReturnSuccess);
        delete c.bo;
    }
    assert(f.vm.unmap(hFirst) == kIOReturnSuccess);
    verifyBoUnmapped(f.pool, f.arena, f.state, firstBo, 0x100000);
    assert(firstBo.release() == kIOReturnSuccess);
    assert(f.vm.objectCount() == 0 && f.vm.spanCount() == 0 && f.state.tables.leaf_pages == 0);
    assert(f.smmu.fault_calls == 0 && !f.vm.poisoned());
    f.teardown();
    printf("  [OK] Test 1: generation==0 whole proof + 500 interleaved maps/unmaps + full PTE audit\n");
}

/* ---------- Test 2: Non-exclusive physical alias conflict detection (all 3 preflight branches) ---------- */
static void test_alias_conflict_detection(bool with_scratch, size_t filler_spans)
{
    VmFixture f;
    f.init(512, UINT64_C(0x100000000), 32, size_t(1) << 20, 65536, with_scratch);

    /* Optional filler non-cacheable imports to exercise other > 32 (indexed path) vs other <= 32 (pairwise). */
    std::vector<NativeAdrenoMemory *> fillers;
    std::vector<uint64_t> fillerHandles;
    if (filler_spans > 0) {
        auto *fb = new NativeAdrenoMemory();
        uint64_t basePhys = 0x200000000ULL + (with_scratch ? 0ULL : 0x10000000ULL);
        assert(fb->importTask(nullptr, basePhys, filler_spans * 4096, 40, filler_spans * 4096) == kIOReturnSuccess);
        uint64_t fh = 0;
        assert(f.vm.map(fb, 0, 0x10000000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &fh) == kIOReturnSuccess);
        fillers.push_back(fb);
        fillerHandles.push_back(fh);
    }

    /* Map import A at PA 0x300000000..0x300004000 as non-cacheable (wb=0, sh=2). */
    const uint64_t sharedPhys = 0x300000000ULL;
    NativeAdrenoMemory impA;
    assert(impA.importTask(nullptr, sharedPhys, 4 * 4096, 40, 4 * 4096) == kIOReturnSuccess);
    uint64_t hA = 0;
    assert(f.vm.map(&impA, 0, 0x20000000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &hA) == kIOReturnSuccess);

    /* Attempt import B overlapping page 2 of impA (PA 0x300002000) with wb=1, sh=3 -> MUST FAIL! */
    NativeAdrenoPhysicalSpan bSpans[3] = {
        {0x0000, 0x310000000ULL, 4096},
        {0x1000, sharedPhys + 0x2000, 4096}, /* conflicts with impA! */
        {0x2000, 0x310002000ULL, 4096},
    };
    HostImportSpec specB{bSpans, 3, false};
    NativeAdrenoMemory impB;
    assert(impB.importTask(&specB, 0, 3 * 4096, 40, 3 * 4096) == kIOReturnSuccess);
    uint64_t hB = 0;
    assert(f.vm.map(&impB, 0, 0x21000000, ArmSmmu4KRead, 1, 3, &hB) == kIOReturnBadArgument);
    assert(hB == 0 && !f.vm.poisoned());
    verifyBoUnmapped(f.pool, f.arena, f.state, impB, 0x21000000);

    /* Attempt import B with different shareability only (wb=0, sh=3) -> MUST FAIL! */
    assert(f.vm.map(&impB, 0, 0x21000000, ArmSmmu4KRead, 0, 3, &hB) == kIOReturnBadArgument);
    assert(!f.vm.poisoned());

    /* Attempt import B with different privilege class (ArmSmmu4KPrivileged, wb=0, sh=2) -> MUST FAIL! */
    assert(f.vm.map(&impB, 0, 0x21000000, ArmSmmu4KRead | ArmSmmu4KPrivileged, 0, 2, &hB) == kIOReturnBadArgument);
    assert(!f.vm.poisoned());

    /* Same alias class (wb=0, sh=2, unprivileged) sharing PA -> MUST SUCCEED! */
    assert(f.vm.map(&impB, 0, 0x21000000, ArmSmmu4KRead, 0, 2, &hB) == kIOReturnSuccess);
    verifyBoMapped(f.pool, f.arena, f.state, impB, 0x21000000, ArmSmmu4KRead, 0, 2);

    /* Disjoint physical pages with different alias class (wb=1, sh=3) -> MUST SUCCEED! */
    NativeAdrenoMemory impC;
    assert(impC.importTask(nullptr, 0x320000000ULL, 8 * 4096, 40, 8 * 4096) == kIOReturnSuccess);
    uint64_t hC = 0;
    assert(f.vm.map(&impC, 0, 0x22000000, ArmSmmu4KRead, 1, 3, &hC) == kIOReturnSuccess);
    verifyBoMapped(f.pool, f.arena, f.state, impC, 0x22000000, ArmSmmu4KRead, 1, 3);

    /* Verify impA is untouched, then unmap all cleanly. */
    verifyBoMapped(f.pool, f.arena, f.state, impA, 0x20000000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2);
    assert(f.vm.unmap(hC) == kIOReturnSuccess && impC.release() == kIOReturnSuccess);
    assert(f.vm.unmap(hB) == kIOReturnSuccess && impB.release() == kIOReturnSuccess);
    assert(f.vm.unmap(hA) == kIOReturnSuccess && impA.release() == kIOReturnSuccess);
    for (size_t i = 0; i < fillers.size(); ++i) {
        assert(f.vm.unmap(fillerHandles[i]) == kIOReturnSuccess);
        assert(fillers[i]->release() == kIOReturnSuccess);
        delete fillers[i];
    }
    assert(f.vm.objectCount() == 0 && f.vm.spanCount() == 0 && f.state.tables.leaf_pages == 0);
    f.teardown();
    printf("  [OK] Test 2 (scratch=%d filler=%zu): physical alias conflict rejection & same-class sharing\n",
           int(with_scratch), filler_spans);
}

/* ---------- Test 3: IOVA overlap, reserved windows, findAddress, mapClient reserve, detach ---------- */
static void test_overlap_find_reserve_and_detach()
{
    VmFixture f;
    /* 256 MiB aperture (65536 pages) with leaf_budget=65536 to test exact keep_spans leaf-budget reserve enforcement. */
    f.init(128, UINT64_C(0x10000000), 32, 65536, 1024, true);
    assert(f.vm.reserveWindow(0, 0x100000) == kIOReturnSuccess);
    assert(f.vm.reserveWindow(0x4000000, 0x1200000) == kIOReturnSuccess);

    NativeAdrenoMemory bo1, bo2, bo3;
    assert(bo1.allocate(8 * 4096, 40, false, 8 * 4096) == kIOReturnSuccess);
    assert(bo2.allocate(8 * 4096, 40, false, 8 * 4096) == kIOReturnSuccess);
    assert(bo3.allocate(16 * 4096, 40, false, 16 * 4096) == kIOReturnSuccess);

    /* Reserved window rejection */
    uint64_t h = 0;
    assert(f.vm.map(&bo1, 0, 0x0, ArmSmmu4KRead, 0, 2, &h) == kIOReturnBadArgument);
    assert(f.vm.map(&bo1, 0, 0x4000000, ArmSmmu4KRead, 0, 2, &h) == kIOReturnBadArgument);
    assert(f.vm.map(&bo1, 0, 0x3fff000, ArmSmmu4KRead, 0, 2, &h) == kIOReturnBadArgument);

    /* findAddress skips null guard */
    uint64_t found = 0;
    assert(f.vm.findAddress(0, 8 * 4096, 4096, &found) == kIOReturnSuccess);
    assert(found == 0x100000);
    uint64_t h1 = 0;
    assert(f.vm.map(&bo1, 0, found, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &h1) == kIOReturnSuccess);

    /* Overlap rejections: exact, suffix, prefix */
    assert(f.vm.map(&bo2, 0, 0x100000, ArmSmmu4KRead, 0, 2, &h) == kIOReturnBusy);
    assert(f.vm.map(&bo2, 0, 0x107000, ArmSmmu4KRead, 0, 2, &h) == kIOReturnBusy);
    assert(f.vm.map(&bo2, 0, 0x0ff000, ArmSmmu4KRead, 0, 2, &h) == kIOReturnBadArgument); /* hits null guard first */
    assert(f.vm.reserveWindow(0x104000, 0x4000) == kIOReturnBusy);

    /* findAddress with 64 KiB alignment past bo1 [0x100000..0x108000) -> 0x110000 */
    assert(f.vm.findAddress(0, 8 * 4096, 0x10000, &found) == kIOReturnSuccess);
    assert(found == 0x110000);

    /* mapClient reserve check: leaf_budget=65536, used=8 -> avail=65528.
     * Asking 16 pages with keep_spans=65520 needs 65536 > 65528 -> MUST refuse with kIOReturnNoResources! */
    uint32_t beforeRefused = native_adreno_vm_reserve_refused[1];
    assert(f.vm.mapClient(&bo3, 0x200000, ArmSmmu4KRead, 0, 2, &h, 0, 65520) == kIOReturnNoResources);
    assert(native_adreno_vm_reserve_refused[1] == beforeRefused + 1);
    assert(!f.vm.poisoned());
    /* With keep_spans=0 (render server), 16 pages succeeds (used=24 <= 65536). */
    uint64_t h3 = 0;
    assert(f.vm.mapClient(&bo3, 0x200000, ArmSmmu4KRead, 0, 2, &h3, 0, 0) == kIOReturnSuccess);

    /* detach while mappings exist -> kIOReturnBusy */
    assert(f.vm.detach() == kIOReturnBusy);

    /* Unmap and clean detach */
    assert(f.vm.unmap(h3) == kIOReturnSuccess);
    assert(f.vm.unmap(h1) == kIOReturnSuccess);
    assert(bo1.release() == kIOReturnSuccess && bo2.release() == kIOReturnSuccess && bo3.release() == kIOReturnSuccess);
    f.teardown();
    printf("  [OK] Test 3: overlap, reserved windows, findAddress, leaf-budget reserve, detach\n");
}

/* ---------- Test 4: >262,144 total live spans (307,200 spans = 1.2 GiB) without OOM ---------- */
static void test_over_262k_spans_no_oom()
{
    VmFixture f;
    /* Exact 16 GiB production aperture: 8209 table pages (32 MiB), leaf_budget = 4,194,304,
     * per-mapping scratch_capacity = 131,072 (5 MiB). */
    f.init(8209, UINT64_C(0x400000000), 34, size_t(1) << 22, 131072, true);
    assert(f.vm.reserveWindow(0, 0x100000) == kIOReturnSuccess);
    assert(f.vm.reserveWindow(0x4000000, 0x1200000) == kIOReturnSuccess);

    /* Map 75 BOs * 4096 scattered spans = 307,200 live spans (> 262,144 old limit!) via mapClient
     * WITH NativeAdrenoVmRenderReserveObjects / NativeAdrenoVmRenderReserveSpans! */
    const uint32_t refusedBefore = native_adreno_vm_reserve_refused[1];
    std::vector<NativeAdrenoMemory *> bos;
    std::vector<uint64_t> handles;
    std::vector<uint64_t> iovas;
    bos.reserve(75);
    handles.reserve(75);
    iovas.reserve(75);

    for (size_t i = 0; i < 75; ++i) {
        auto *bo = new NativeAdrenoMemory();
        const size_t bytes = 4096ULL * 4096ULL; /* 16 MiB = 4096 scattered spans */
        assert(bo->allocate(bytes, 40, false, bytes) == kIOReturnSuccess);
        uint64_t iova = 0x80000000ULL + uint64_t(i) * 0x02000000ULL; /* 32 MiB stride */
        uint64_t h = 0;
        IOReturn r = f.vm.mapClient(bo, iova, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &h,
                                    NativeAdrenoVmRenderReserveObjects, NativeAdrenoVmRenderReserveSpans);
        assert(r == kIOReturnSuccess);
        bos.push_back(bo);
        handles.push_back(h);
        iovas.push_back(iova);
    }
    assert(f.vm.spanCount() == 307200);
    assert(f.vm.objectCount() == 75);
    assert(f.state.tables.leaf_pages == 307200);
    assert(native_adreno_vm_reserve_refused[1] == refusedBefore);

    /* Simulate 100 backboardd low-IOVA (0x20000000) maps + unmaps WHILE all 307,200 spans stay mapped above it! */
    for (int k = 0; k < 100; ++k) {
        NativeAdrenoMemory bb;
        assert(bb.allocate(64 * 4096, 40, false, 64 * 4096) == kIOReturnSuccess);
        uint64_t h = 0;
        assert(f.vm.mapClient(&bb, 0x20000000ULL, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &h, 0, 0) == kIOReturnSuccess);
        assert(walkHwPte(f.pool, f.arena, f.state, 0x20000000ULL) ==
               expectedPte(bb.spans()[0].physical, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2));
        assert(walkHwPte(f.pool, f.arena, f.state, 0x20000000ULL + 63 * 4096) ==
               expectedPte(bb.spans()[63].physical, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2));
        assert(f.vm.handleAt(0x20000000ULL + 12345) == h);
        assert(f.vm.unmap(h) == kIOReturnSuccess);
        assert(walkHwPte(f.pool, f.arena, f.state, 0x20000000ULL) == 0);
        assert(walkHwPte(f.pool, f.arena, f.state, 0x20000000ULL + 63 * 4096) == 0);
        assert(bb.release() == kIOReturnSuccess);
    }

    /* Spot-check first & last of the 75 high-IOVA BOs, then unmap all. */
    for (size_t idx : {size_t(0), size_t(37), size_t(74)}) {
        assert(walkHwPte(f.pool, f.arena, f.state, iovas[idx]) ==
               expectedPte(bos[idx]->spans()[0].physical, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2));
        assert(walkHwPte(f.pool, f.arena, f.state, iovas[idx] + 4095 * 4096) ==
               expectedPte(bos[idx]->spans()[4095].physical, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2));
    }
    for (size_t i = 0; i < bos.size(); ++i) {
        assert(f.vm.unmap(handles[i]) == kIOReturnSuccess);
        assert(bos[i]->release() == kIOReturnSuccess);
        delete bos[i];
    }
    assert(f.vm.spanCount() == 0 && f.vm.objectCount() == 0 && f.state.tables.leaf_pages == 0);
    assert(!f.vm.poisoned());
    f.teardown();
    printf("  [OK] Test 4: 307,200 live scattered spans (>262,144) + 100 low-IOVA backboardd churns: ZERO OOM\n");
}

/* ---------- Test 5: Dual-region (lower TTBR0 + upper TTBR1) ---------- */
static void test_dual_region()
{
    NativeAdrenoMemory loTables, hiTables;
    NativeAdrenoSmmuTablePool loPool{}, hiPool{};
    ArmSmmu4KLiveArena loArena{}, hiArena{};
    ArmSmmu4KLiveState loState{}, hiState{};
    ArmSmmu4KLiveVisibility loVis{}, hiVis{};
    assert(loTables.allocate(128 * 4096, 40, true, 128 * 4096) == kIOReturnSuccess);
    assert(hiTables.allocate(128 * 4096, 40, true, 128 * 4096) == kIOReturnSuccess);
    assert(NativeAdrenoPrepareSmmuMemory(&loTables, &loPool, 32, 40, 0, UINT64_C(0x10000000), 0,
                                         65536, &loArena, &loState, &loVis) == kIOReturnSuccess);
    const uint64_t hiBase = UINT64_C(0xfffffffff0000000);
    assert(NativeAdrenoPrepareSmmuMemory(&hiTables, &hiPool, 32, 40, hiBase, UINT64_C(0x10000000), 1,
                                         65536, &hiArena, &hiState, &hiVis) == kIOReturnSuccess);
    ArmSmmu4KContextConfig ctx{};
    ctx.lower = &loArena.config;
    ctx.lower_tables = &loState.tables;
    ctx.upper = &hiArena.config;
    ctx.upper_tables = &hiState.tables;
    ctx.asid = 2;
    ctx.coherent_walk = 1;
    FakeSmmu smmu{};
    ctx.id0 = smmu.id0;
    ctx.id2 = smmu.id2;
    assert(ArmSmmu4KEncodeContext(&ctx, &smmu.image) == ArmSmmu4KSuccess);
    ArmSmmu4KIo io{&smmu, 0x40000, smmu_read32, smmu_read64, smmu_write32, smmu_write64, smmu_barrier};
    NativeAdrenoSmmuProgrammer prog{&smmu, &io, smmu.id0, smmu.id1, smmu.id2, prog_claim, prog_program, prog_route, prog_verify, prog_fault, prog_disable, false};
    ArmSmmu4KStream stream{0, 0};
    NativeAdrenoSmmuBinding binding{&prog, &ctx, 0, smmu.context_offset, &stream, 1};
    NativeAdrenoVmRegion lower{&loTables, &loArena, &loState}, upper{&hiTables, &hiArena, &hiState};

    NativeAdrenoVm vm;
    assert(vm.attach(binding, &lower, &upper, 4096, 262144) == kIOReturnSuccess);

    NativeAdrenoMemory loBo, hiBo, aliasBo;
    assert(loBo.importTask(nullptr, 0x400000000ULL, 4 * 4096, 40, 4 * 4096) == kIOReturnSuccess);
    assert(hiBo.importTask(nullptr, 0x400100000ULL, 4 * 4096, 40, 4 * 4096) == kIOReturnSuccess);
    assert(aliasBo.importTask(nullptr, 0x400000000ULL, 4 * 4096, 40, 4 * 4096) == kIOReturnSuccess);

    uint64_t loAddr = 0, hiAddr = 0, hLo = 0, hHi = 0, hAlias = 0;
    assert(vm.findAddress(0, 4 * 4096, 4096, &loAddr) == kIOReturnSuccess && loAddr == 0);
    assert(vm.findAddress(1, 4 * 4096, 4096, &hiAddr) == kIOReturnSuccess && hiAddr == hiBase);
    assert(vm.map(&loBo, 0, loAddr, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &hLo) == kIOReturnSuccess);
    assert(vm.map(&hiBo, 1, hiAddr, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &hHi) == kIOReturnSuccess);
    verifyBoMapped(loPool, loArena, loState, loBo, loAddr, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2);
    verifyBoMapped(hiPool, hiArena, hiState, hiBo, hiAddr, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2);
    assert(vm.handleAt(loAddr) == hLo && vm.handleAt(hiAddr) == hHi);

    /* Cross-region physical alias conflict: upper region trying to map lower region's PA with wb=1, sh=3 -> MUST FAIL! */
    assert(vm.map(&aliasBo, 1, hiBase + 0x10000, ArmSmmu4KRead, 1, 3, &hAlias) == kIOReturnBadArgument);
    assert(!vm.poisoned());

    assert(vm.findAddress(1, 4 * 4096, 4096, &hiAddr) == kIOReturnSuccess && hiAddr == hiBase + 4 * 4096);
    assert(vm.unmap(hHi) == kIOReturnSuccess);
    verifyBoUnmapped(hiPool, hiArena, hiState, hiBo, hiBase);
    assert(vm.unmap(hLo) == kIOReturnSuccess);
    verifyBoUnmapped(loPool, loArena, loState, loBo, 0);
    assert(loBo.release() == kIOReturnSuccess && hiBo.release() == kIOReturnSuccess && aliasBo.release() == kIOReturnSuccess);
    assert(vm.detach() == kIOReturnSuccess);
    assert(loTables.retireAfterQuiescence() == kIOReturnSuccess && loTables.release() == kIOReturnSuccess);
    assert(hiTables.retireAfterQuiescence() == kIOReturnSuccess && hiTables.release() == kIOReturnSuccess);
    printf("  [OK] Test 5: dual-region (lower TTBR0 + upper TTBR1) map/unmap/findAddress/cross-region alias\n");
}

struct SmmuTlbRecorder {
    uint64_t now_us = 100;
    uint32_t idr0 = A830_SMMU_IDR0_SM8750;
    uint32_t idr1 = A830_SMMU_IDR1_SM8750;
    uint32_t idr2 = A830_SMMU_IDR2_SM8750;
    std::vector<uint8_t> regs = std::vector<uint8_t>(0x40000, 0);
    uint32_t tlbival_writes = 0, tlbiva_writes = 0, tlbivaa_writes = 0;
    uint32_t tlbiasid_writes = 0, tlbiall_writes = 0, tlbsync_writes = 0;
    uint32_t last_tlbiasid = 0, last_tlbsync = 0;
    uint64_t last_tlbival = 0, last_tlbivaa = 0;
    void resetCounts() {
        tlbival_writes = tlbiva_writes = tlbivaa_writes = 0;
        tlbiasid_writes = tlbiall_writes = tlbsync_writes = 0;
        last_tlbiasid = last_tlbsync = 0;
        last_tlbival = last_tlbivaa = 0;
    }
};
static uint64_t rec_now_us(void *c) { return static_cast<SmmuTlbRecorder *>(c)->now_us; }
static void rec_delay_us(void *c, uint32_t us) { static_cast<SmmuTlbRecorder *>(c)->now_us += us; }
static int rec_read32(void *c, size_t at, uint32_t *val) {
    auto *r = static_cast<SmmuTlbRecorder *>(c);
    if (at == A830_SMMU_GR0_IDR0) { *val = r->idr0; return 0; }
    if (at == A830_SMMU_GR0_IDR1) { *val = r->idr1; return 0; }
    if (at == A830_SMMU_GR0_IDR2) { *val = r->idr2; return 0; }
    if (at == A830_SMMU_GR0_SCR0) { *val = A830_SMMU_SCR0_USFCFG; return 0; }
    if (at + 4 <= r->regs.size()) { memcpy(val, &r->regs[at], 4); return 0; }
    *val = 0;
    return 0;
}
static int rec_read64(void *c, size_t at, uint64_t *val) {
    auto *r = static_cast<SmmuTlbRecorder *>(c);
    if (at + 8 <= r->regs.size()) { memcpy(val, &r->regs[at], 8); return 0; }
    *val = 0; return 0;
}
static int rec_write32(void *c, size_t at, uint32_t val) {
    auto *r = static_cast<SmmuTlbRecorder *>(c);
    if (at + 4 <= r->regs.size()) memcpy(&r->regs[at], &val, 4);
    const uint32_t reg = uint32_t(at & 0xFFF);
    if (reg == A830_SMMU_CB_TLBIASID) { ++r->tlbiasid_writes; r->last_tlbiasid = val; }
    else if (reg == A830_SMMU_CB_TLBIALL) { ++r->tlbiall_writes; }
    else if (reg == A830_SMMU_CB_TLBSYNC) { ++r->tlbsync_writes; r->last_tlbsync = val; }
    return 0;
}
static int rec_write64(void *c, size_t at, uint64_t val) {
    auto *r = static_cast<SmmuTlbRecorder *>(c);
    if (at + 8 <= r->regs.size()) memcpy(&r->regs[at], &val, 8);
    const uint32_t reg = uint32_t(at & 0xFFF);
    if (reg == A830_SMMU_CB_TLBIVAL) { ++r->tlbival_writes; r->last_tlbival = val; }
    else if (reg == A830_SMMU_CB_TLBIVA) { ++r->tlbiva_writes; r->last_tlbival = val; }
    else if (reg == A830_SMMU_CB_TLBIVAA || reg == A830_SMMU_CB_TLBIVAAL) { ++r->tlbivaa_writes; r->last_tlbivaa = val; }
    return 0;
}
static int rec_barrier(void *) { return 0; }

static void test_a830smmu_annibale_tlbival()
{
    adreno830_profile_value = A830ProfileAnnibale;
    SmmuTlbRecorder rec{};
    ArmSmmu4KIo io{&rec, 0x40000, rec_read32, rec_read64, rec_write32, rec_write64, rec_barrier};
    A830SmmuPlatform plat{&rec, rec_now_us, rec_delay_us, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    A830SmmuConfig cfg{};
    cfg.io = &io;
    cfg.platform = plat;
    cfg.sid_gpu = 0; cfg.sid_lpac = 1; cfg.sid_gmu = 5;
    cfg.slot_gpu = 0; cfg.slot_lpac = 3; cfg.slot_gmu = 1;
    cfg.cb_gpu = 0; cfg.cb_gmu = 2;
    cfg.actlr = 0x303;
    A830Smmu smmu{};
    A830SmmuSurvey srv{};
    assert(smmu.init(cfg) == kIOReturnSuccess);
    assert(smmu.survey(&srv) == kIOReturnSuccess);
    assert(smmu.annibale());
    ArmSmmu4KContextImage img{};
    img.ttbr0 = (1ull << 48) | 0x80000000ull; /* ASID = 1 */
    img.tcr = A830SmmuAnnibaleTcr;
    img.mair0 = A830SmmuAnnibaleMair0;
    img.sctlr = A830SmmuAnnibaleSctlr;
    assert(smmu.resetBank(0) == kIOReturnSuccess);
    assert(smmu.programContext(0, img, 0x303, 0, nullptr) == kIOReturnSuccess);
    const ArmSmmu4KIo *tio = smmu.tableIo();
    const size_t cb0 = smmu.contextOffset(0); /* ASID = 1 */

    /* 1. Single-page TLBIVAL: forwarded as 64-bit store with bankAsid=1, ZERO TLBIASID, 1 TLBSYNC=1 */
    rec.resetCounts();
    assert(tio->write64(tio->cookie, cb0 + A830_SMMU_CB_TLBIVAL, 0x20001ull | (99ull << 48)) == 0);
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBSYNC, UINT32_MAX) == 0);
    assert(rec.tlbival_writes == 1 && rec.last_tlbival == (0x20001ull | (1ull << 48)));
    assert(rec.tlbiasid_writes == 0 && rec.tlbsync_writes == 1 && rec.last_tlbsync == A830SmmuAnnibaleTlbSync);

    /* 2. Exact boundary 512 pages (2 MiB): all 512 forwarded, ZERO TLBIASID, 1 TLBSYNC=1 */
    rec.resetCounts();
    for (uint64_t p = 0; p < A830_SMMU_TLBI_PAGE_LIMIT; ++p) {
        assert(tio->write64(tio->cookie, cb0 + A830_SMMU_CB_TLBIVAL, (0x10000ull + p) | (1ull << 48)) == 0);
    }
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBSYNC, UINT32_MAX) == 0);
    assert(rec.tlbival_writes == 512 && rec.tlbiasid_writes == 0 && rec.tlbsync_writes == 1);

    /* 3. Over limit (513 pages): stops forwarding at 512 and falls back to 1 TLBIASID(1) + TLBSYNC=1 */
    rec.resetCounts();
    for (uint64_t p = 0; p < A830_SMMU_TLBI_PAGE_LIMIT + 1u; ++p) {
        assert(tio->write64(tio->cookie, cb0 + A830_SMMU_CB_TLBIVAL, (0x20000ull + p) | (1ull << 48)) == 0);
    }
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBSYNC, UINT32_MAX) == 0);
    assert(rec.tlbival_writes == 512 && rec.tlbiasid_writes == 1 && rec.last_tlbiasid == 1 && rec.tlbsync_writes == 1);

    /* 4. Explicit TLBIASID / teardown: 1 TLBIASID(1) + 1 TLBSYNC=1 */
    rec.resetCounts();
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBIASID, 1u) == 0);
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBSYNC, UINT32_MAX) == 0);
    assert(rec.tlbival_writes == 0 && rec.tlbiasid_writes == 1 && rec.last_tlbiasid == 1 && rec.tlbsync_writes == 1);

    /* 5. Bare TLBSYNC (e.g. sync_after_map): emits 1 TLBIASID(1) + 1 TLBSYNC=1 */
    rec.resetCounts();
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBSYNC, UINT32_MAX) == 0);
    assert(rec.tlbival_writes == 0 && rec.tlbiasid_writes == 1 && rec.last_tlbiasid == 1 && rec.tlbsync_writes == 1);

    /* 6. TLBIVAA preserves upper bits (no ASID rewrite) */
    rec.resetCounts();
    assert(tio->write64(tio->cookie, cb0 + A830_SMMU_CB_TLBIVAA, 0x12345ull | (7ull << 48)) == 0);
    assert(tio->write32(tio->cookie, cb0 + A830_SMMU_CB_TLBSYNC, UINT32_MAX) == 0);
    assert(rec.tlbivaa_writes == 1 && rec.last_tlbivaa == (0x12345ull | (7ull << 48)));
    assert(rec.tlbiasid_writes == 0 && rec.tlbsync_writes == 1);

    printf("  [OK] Test 6: A830Smmu p1 (annibale) TLBIVAL <= 512, >512 fallback, explicit/bare TLBIASID\n");
}

int main()
{
    printf("Running wuji Adreno NativeAdrenoVm O(M) fast-path ASan+UBSan tests...\n");
    test_interleaved_maps_and_unmaps();
    test_alias_conflict_detection(true, 0);    /* pairwise small other (<=32) */
    test_alias_conflict_detection(true, 128);  /* indexed large other (>32) with alias_scratch */
    test_alias_conflict_detection(false, 128); /* fallback pairwise without alias_scratch */
    test_overlap_find_reserve_and_detach();
    test_over_262k_spans_no_oom();
    test_dual_region();
    test_a830smmu_annibale_tlbival();
    printf("wuji Adreno NativeAdrenoVm O(M) fast-path tests: ALL PASS\n");
    return 0;
}
