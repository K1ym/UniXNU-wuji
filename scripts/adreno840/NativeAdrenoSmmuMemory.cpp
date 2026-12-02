/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSmmuMemory.h"
#include <string.h>

static bool pageOfPool(const NativeAdrenoMemory *memory,volatile uint64_t *page,size_t bytes)
{
    if(!memory || !page || bytes!=4096 || ((uintptr_t)page&4095) ||
        (uintptr_t)page<(uintptr_t)memory->mapping())return false;
    const uintptr_t offset=(uintptr_t)page-(uintptr_t)memory->mapping();
    return offset<=memory->bytes() && bytes<=memory->bytes()-offset;
}
static int publishTable(void *cookie,volatile uint64_t *page,size_t bytes)
{
    auto *memory=static_cast<NativeAdrenoMemory *>(cookie);
    if(!pageOfPool(memory,page,bytes))return 1;
    const uintptr_t offset=(uintptr_t)page-(uintptr_t)memory->mapping();
    return memory->publishForDevice(offset,bytes,false)==kIOReturnSuccess?0:1;
}
static int publishTableCoherent(void *cookie,volatile uint64_t *page,size_t bytes)
{
    auto *memory=static_cast<NativeAdrenoMemory *>(cookie);
    if(!pageOfPool(memory,page,bytes) || memory->quarantined())return 1;
    NativeAdrenoStoreBarrier();
    return 0;
}
static int poolAllocate(void *cookie,uint64_t *physical,volatile uint64_t **mapping)
{
    auto *pool=static_cast<NativeAdrenoSmmuTablePool *>(cookie);
    if(!pool || !pool->memory || !physical || !mapping)return 1;
    const size_t cap=pool->memory->bytes()/4096;
    if(pool->used_pages>=cap)return 1;
    const size_t off=pool->used_pages*4096;
    auto *va=static_cast<uint8_t *>(pool->memory->mapping())+off;
    memset(va,0,4096);
    *physical=pool->memory->spans()[0].physical+off;
    *mapping=reinterpret_cast<volatile uint64_t *>(va);
    pool->used_pages++;
    return 0;
}
static volatile uint64_t *poolFind(void *cookie,uint64_t physical)
{
    auto *pool=static_cast<NativeAdrenoSmmuTablePool *>(cookie);
    if(!pool || !pool->memory || (physical&4095))return nullptr;
    const uint64_t base=pool->memory->spans()[0].physical;
    const uint64_t limit=pool->used_pages*UINT64_C(4096);
    if(physical<base || physical-base>=limit)return nullptr;
    auto *va=static_cast<uint8_t *>(pool->memory->mapping())+(physical-base);
    return reinterpret_cast<volatile uint64_t *>(va);
}
static int poolOverlaps(void *cookie,uint64_t physical,uint64_t bytes)
{
    auto *pool=static_cast<NativeAdrenoSmmuTablePool *>(cookie);
    if(!pool || !pool->memory || !bytes)return 0;
    const uint64_t base=pool->memory->spans()[0].physical;
    const uint64_t total=pool->memory->bytes();
    return (physical<base+total && base<physical+bytes)?1:0;
}
static IOReturn bindVisibility(NativeAdrenoMemory *memory,ArmSmmu4KLiveVisibility *visibility,
    int (*publish)(void *,volatile uint64_t *,size_t))
{
    if(!visibility)return kIOReturnBadArgument;*visibility={};
    if(!memory || memory->quarantined() || !memory->deviceReferences() || !memory->mapping() ||
        memory->spanCount()!=1 || memory->spans()[0].offset ||
        memory->spans()[0].bytes!=memory->bytes())return kIOReturnBadArgument;
    *visibility={memory,publish};return kIOReturnSuccess;
}
IOReturn NativeAdrenoBindSmmuVisibility(NativeAdrenoMemory *memory,ArmSmmu4KLiveVisibility *visibility)
{return bindVisibility(memory,visibility,publishTable);}
IOReturn NativeAdrenoBindSmmuVisibilityCoherent(NativeAdrenoMemory *memory,ArmSmmu4KLiveVisibility *visibility)
{return bindVisibility(memory,visibility,publishTableCoherent);}
IOReturn NativeAdrenoPrepareSmmuMemory(NativeAdrenoMemory *memory,NativeAdrenoSmmuTablePool *pool,
    unsigned input_bits,unsigned output_bits,uint64_t iova,uint64_t bytes,unsigned upper,size_t budget,
    ArmSmmu4KLiveArena *arena,ArmSmmu4KLiveState *state,ArmSmmu4KLiveVisibility *visibility)
{
    if(!memory || !pool || !arena || !state || !visibility)return kIOReturnBadArgument;
    *visibility={};
    if(state->prepared || state->poisoned || memory->quarantined() || memory->deviceReferences())
        return kIOReturnBusy;
    if(!memory->mapping() || memory->spanCount()!=1 ||
        memory->spans()[0].offset || memory->spans()[0].bytes!=memory->bytes() ||
        !memory->bytes() || (memory->bytes()&4095))return kIOReturnUnsupported;
    *pool={};
    pool->memory=memory;
    pool->used_pages=0;
    pool->provider={pool,poolAllocate,poolFind,poolOverlaps};
    uint64_t root_phys=0;
    volatile uint64_t *root_va=nullptr;
    if(poolAllocate(pool,&root_phys,&root_va))return kIOReturnNoResources;
    *arena={{input_bits,output_bits,root_phys,budget},iova,bytes,upper,&pool->provider,nullptr,0};
    ArmSmmu4KStatus status=ArmSmmu4KLivePrepare(arena,state);
    if(status!=ArmSmmu4KSuccess)return status==ArmSmmu4KCapacity?kIOReturnNoResources:kIOReturnBadArgument;
    ArmSmmu4KLiveResult audit;
    status=ArmSmmu4KLiveAudit(arena,state,nullptr,0,&audit);
    if(status!=ArmSmmu4KSuccess) {state->poisoned=1;return kIOReturnIOError;}
    IOReturn result=memory->publishForDevice(0,pool->used_pages*4096,false);
    if(result==kIOReturnSuccess)result=memory->holdForDevice();
    if(result!=kIOReturnSuccess) {state->poisoned=1;return result;}
    return NativeAdrenoBindSmmuVisibility(memory,visibility);
}
IOReturn NativeAdrenoPrepareGuardTable(NativeAdrenoMemory *memory,unsigned output_bits)
{
    if(!memory)return kIOReturnBadArgument;
    if(output_bits<32 || output_bits>48)return kIOReturnBadArgument;
    if(memory->quarantined() || memory->deviceReferences())return kIOReturnBusy;
    if(!memory->mapping() || memory->spanCount()!=1 || memory->spans()[0].offset ||
        memory->spans()[0].bytes!=4096 || memory->bytes()!=4096)return kIOReturnUnsupported;
    const uint64_t phys=memory->spans()[0].physical;
    if(!phys || (phys&4095) || phys>=(UINT64_C(1)<<output_bits))return kIOReturnUnsupported;
    memset(memory->mapping(),0,4096);
    const IOReturn pub=memory->publishForDevice(0,4096,false);
    if(pub!=kIOReturnSuccess)return pub;
    return memory->holdForDevice();
}
