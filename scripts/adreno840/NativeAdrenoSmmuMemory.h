/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SMMU_MEMORY_H
#define NATIVE_ADRENO_SMMU_MEMORY_H
#include "NativeAdrenoMemory.h"
#include "ArmSmmu4KLive.h"

struct NativeAdrenoSmmuTablePool {
    NativeAdrenoMemory *memory=nullptr;
    size_t used_pages=0;
    ArmSmmu4KTablePages provider{};
};

IOReturn NativeAdrenoPrepareSmmuMemory(NativeAdrenoMemory *,NativeAdrenoSmmuTablePool *,unsigned input_bits,
    unsigned output_bits,uint64_t iova,uint64_t bytes,unsigned upper,size_t leaf_budget,
    ArmSmmu4KLiveArena *,ArmSmmu4KLiveState *,ArmSmmu4KLiveVisibility *);
IOReturn NativeAdrenoBindSmmuVisibility(NativeAdrenoMemory *,ArmSmmu4KLiveVisibility *);
IOReturn NativeAdrenoBindSmmuVisibilityCoherent(NativeAdrenoMemory *,ArmSmmu4KLiveVisibility *);
IOReturn NativeAdrenoPrepareGuardTable(NativeAdrenoMemory *,unsigned output_bits);
#endif
