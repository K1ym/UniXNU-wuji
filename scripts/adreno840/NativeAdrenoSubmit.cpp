/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSubmit.h"
#include "AdrenoPM4.h"
#include <IOKit/IOLib.h>

/* CP_INDIRECT_BUFFER is opcode 0x3f with a 3-word payload: 64-bit GPU address and IB_SIZE in dwords (bits 0..19), exactly as the
 * pinned adreno_pm4.xml domain states and Linux msm_gem_submit.c converts the userspace byte size. */
enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,
    SubmitMaxIbBytes=0xfffffu*4u};
static_assert(NativeAdrenoSubmitJobs==NativeAdrenoSubmitRanges+NativeAdrenoSubmitSharedJobs && NativeAdrenoSubmitRanges<=32,
              "one reserved job slot per client range, the rest shared");

namespace {
/* Ring fences are 32-bit sequence numbers: a is at or after b. */
bool atOrAfter(uint32_t a,uint32_t b) {return a-b<0x80000000u;}
}

IOReturn NativeAdrenoSubmit::poison()
{
    __atomic_store_n(&poisoned_,true,__ATOMIC_RELEASE);return kIOReturnIOError;
}
uint32_t NativeAdrenoSubmit::completedValue() const
{
    /* memptrs + 4, the BR fence the CACHE_CLEAN timestamp writes (ARCHITECTURE 4.13.1): Normal-NC on both sides, so an acquire load
     * is the whole read; it orders this CPU's later accesses after the fence it saw. */
    const volatile uint32_t *memptrs=ring_?ring_->memptrs():nullptr;
    return memptrs?__atomic_load_n(const_cast<const uint32_t *>(&memptrs[1]),__ATOMIC_ACQUIRE):0;
}
NativeAdrenoRingFence NativeAdrenoSubmit::state(uint32_t fence,uint32_t *observed) const
{
    const uint32_t value=completedValue();
    if(observed)*observed=value;
    if(!ring_ || !fence || !atOrAfter(ring_->lastSubmitted(),fence))return NativeAdrenoRingFenceArgument;
    return atOrAfter(value,fence)?NativeAdrenoRingFenceComplete:NativeAdrenoRingFenceTimeout;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::findLocked(uint32_t fence)
{
    if(fence)for(auto &job:jobs_)if(job.active && job.fence==fence)return &job;
    return nullptr;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::slotLocked(uint32_t range)
{
    if(!jobs_[range].active)return &jobs_[range];
    /* Admission control (ARCHITECTURE 4.17, 5.4): only the render server's range takes the shared slots. */
    if(range)return nullptr;
    for(uint32_t i=NativeAdrenoSubmitRanges;i<NativeAdrenoSubmitJobs;++i)if(!jobs_[i].active)return &jobs_[i];
    return nullptr;
}
bool NativeAdrenoSubmit::rangeOutstandingLocked(uint32_t first,uint32_t count) const
{
    for(const auto &job:jobs_)if(job.active && job.queue-first<count)return true;
    return false;
}
size_t NativeAdrenoSubmit::outstandingLocked() const
{
    size_t count=0;for(const auto &job:jobs_)if(job.active)++count;return count;
}
void NativeAdrenoSubmit::dropReferences(const uint64_t *handles,size_t count)
{
    size_t retired=0;
    NativeAdrenoVm *vm=__atomic_load_n(&vm_,__ATOMIC_ACQUIRE);
    if(vm)(void)vm->retireJobsAfterCompletion(handles,count,&retired);
    __atomic_fetch_add(&stats_.references_retired,retired,__ATOMIC_RELAXED);
}
void NativeAdrenoSubmit::waitPendingRetire() const
{
    while(__atomic_load_n(&pending_retire_,__ATOMIC_ACQUIRE)!=0u) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
}
IOReturn NativeAdrenoSubmit::releaseLocked(Job &job)
{
    size_t retired=0;
    const IOReturn status=vm_->retireJobsAfterCompletion(job.handles,job.count,&retired);
    __atomic_fetch_add(&stats_.references_retired,retired,__ATOMIC_RELAXED);
    if(status)return poison();
    job.active=false;job.count=0;job.fence=0;job.queue=0;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::retireCompletedLocked()
{
    /* One read of the fence decides every job: the ring completes in order. */
    const uint32_t observed=completedValue();
    for(auto &job:jobs_) {
        if(!job.active || !job.fence || !atOrAfter(observed,job.fence))continue;
        const IOReturn status=releaseLocked(job);
        if(status)return status;
        ++stats_.completed;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,NativeAdrenoRing *ring)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(attached_ || poisoned_ || vm_ || ring_)return kIOReturnBusy;
    if(!vm || !ring || vm->poisoned() || ring->poisoned())return kIOReturnBadArgument;
    __atomic_store_n(&vm_,vm,__ATOMIC_RELEASE);ring_=ring;stats_={};
    __atomic_store_n(&pending_retire_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&poisoned_,false,__ATOMIC_RELEASE);
    __atomic_store_n(&attached_,true,__ATOMIC_RELEASE);
    __atomic_store_n(&last_rs_fence_,0u,__ATOMIC_RELEASE);
    for(auto &job:jobs_) {job.active=false;job.count=0;job.fence=0;job.queue=0;}
    for(auto &entry:history_)entry=0;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::detach()
{
    waitPendingRetire();
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(poisoned_ || outstandingLocked() || __atomic_load_n(&pending_retire_,__ATOMIC_ACQUIRE)!=0u)return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    __atomic_store_n(&last_rs_fence_,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&attached_,false,__ATOMIC_RELEASE);
    __atomic_store_n(&vm_,static_cast<NativeAdrenoVm *>(nullptr),__ATOMIC_RELEASE);ring_=nullptr;return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attachLocks(const NativeAdrenoSubmitLocks *locks)
{
    /* No lock is held here: the hooks change only while nothing can be using them (no job outstanding, before publication). */
    if(outstandingLocked())return kIOReturnBusy;
    if(locks && (!locks->lock || !locks->unlock))return kIOReturnBadArgument;
    locks_=locks?*locks:NativeAdrenoSubmitLocks{};
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::queueOutstanding(uint32_t queue) const
{
    return rangeOutstanding(queue,1);
}
bool NativeAdrenoSubmit::rangeOutstanding(uint32_t first,uint32_t count) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return rangeOutstandingLocked(first,count);
}
size_t NativeAdrenoSubmit::outstanding() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return outstandingLocked();
}
IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,uint32_t queue,uint32_t *fence,
    uint32_t *retry_fence,uint32_t context,uint32_t source)
{
    if(!fence)return kIOReturnBadArgument;
    *fence=0;
    if(retry_fence)*retry_fence=0;
    if(!buffers || !count || count>SubmitMaxBuffers)return kIOReturnBadArgument;
    const uint32_t range=queue/NativeAdrenoSubmitRangeQueues;
    if(range>=NativeAdrenoSubmitRanges)return kIOReturnBadArgument;
    /* fix23: Build PM4 words and run vm_->prepareSubmit() OUTSIDE ring_lock so a concurrent BoMap/BoFree holding
     * VM_LOCKED can never stall ring_lock (previously WaitRing=42 ms). Stack-local for <=16 IBs (99.9% of submits),
     * heap-allocated for >16 IBs so kernel stack stays tiny. */
    if(!__atomic_load_n(&attached_,__ATOMIC_ACQUIRE) || __atomic_load_n(&poisoned_,__ATOMIC_ACQUIRE))return kIOReturnNotReady;
    NativeAdrenoVm *vm=__atomic_load_n(&vm_,__ATOMIC_ACQUIRE);
    if(!vm)return kIOReturnNotReady;
    enum : size_t {InlineIbs=16};
    NativeAdrenoVmSubmitCheck inline_checks[InlineIbs];
    uint64_t inline_handles[InlineIbs];
    uint32_t inline_words[InlineIbs*(1+SubmitIbWords)];
    struct HeapBufs {
        NativeAdrenoVmSubmitCheck *checks=nullptr;uint64_t *handles=nullptr;uint32_t *words=nullptr;size_t cap=0;
        ~HeapBufs() {
            if(checks)IODeleteData(checks,NativeAdrenoVmSubmitCheck,cap);
            if(handles)IODeleteData(handles,uint64_t,cap);
            if(words)IODeleteData(words,uint32_t,cap*(1+SubmitIbWords));
        }
    } heap;
    NativeAdrenoVmSubmitCheck *checks=inline_checks;
    uint64_t *handles=inline_handles;
    uint32_t *words=inline_words;
    if(count>InlineIbs) {
        heap.cap=count;
        heap.checks=IONewData(NativeAdrenoVmSubmitCheck,count);
        heap.handles=IONewData(uint64_t,count);
        heap.words=IONewData(uint32_t,count*(1+SubmitIbWords));
        if(!heap.checks || !heap.handles || !heap.words)return kIOReturnNoMemory;
        checks=heap.checks;handles=heap.handles;words=heap.words;
    }
    size_t handle_count=0,word_count=0;
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoSubmitBuffer &buffer=buffers[i];
        if(!buffer.handle || !buffer.bytes || (buffer.bytes&3) || buffer.bytes>SubmitMaxIbBytes)return kIOReturnBadArgument;
        checks[i]={buffer.handle,buffer.iova,buffer.bytes};
        uint32_t header=0;
        if(AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&header)!=AdrenoPM4Success) {
            NativeAdrenoSubmitGuard ring_lock(this,NativeAdrenoSubmitLockRing);
            return poison();
        }
        words[word_count++]=header;
        words[word_count++]=(uint32_t)buffer.iova;
        words[word_count++]=(uint32_t)(buffer.iova>>32);
        words[word_count++]=(uint32_t)(buffer.bytes/4);
        bool known=false;
        for(size_t j=0;j<handle_count;++j)if(handles[j]==buffer.handle) {known=true;break;}
        if(!known)handles[handle_count++]=buffer.handle;
    }
    /* Single VM_LOCKED acquisition BEFORE ring_lock: validates all IB ranges, cleans maintained imports, and holds
     * job references so no buffer can be unmapped while we acquire ring_lock. */
    IOReturn status=vm->prepareSubmit(checks,count,handles,handle_count);
    if(status)return status;
    bool need_drop=false;
    uint32_t value=0;
    {
        NativeAdrenoSubmitGuard ring_lock(this,NativeAdrenoSubmitLockRing);
        if(!attached_ || poisoned_) {need_drop=true;status=kIOReturnNotReady;}
        else if(halted_) {
            /* A recovery holds the ring: a caller with work in flight waits for its fence, any other sleeps. */
            need_drop=true;
            if(rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {++stats_.busy;status=kIOReturnBusy;}
            else {++stats_.retries;status=NativeAdrenoSubmitRetry;}
        } else {
            /* A job slot: the range's own one, or (range 0) a shared one. */
            Job *job=slotLocked(range);
            if(!job) {
                ++stats_.sweeps;
                const IOReturn swept=retireCompletedLocked();
                if(swept) {need_drop=true;status=swept;}
                else job=slotLocked(range);
            }
            if(!need_drop && !job) {
                ++stats_.busy;
                need_drop=true;
                status=kIOReturnBusy;
            }
            if(!need_drop) {
                stats_.references_held+=handle_count;
                if(context)ring_->useContext(context);
                status=ring_->submitFramed(words,word_count,&value,source);
                if(status==kIOReturnBusy) {
                    need_drop=true;
                    if(rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {++stats_.busy;status=kIOReturnBusy;}
                    else {
                        const uint32_t done=completedValue(),newest=ring_->lastSubmitted();
                        if(retry_fence)*retry_fence=atOrAfter(done,newest)?newest:done+1;
                        ++stats_.retries;
                        status=NativeAdrenoSubmitRetry;
                    }
                } else if(status) {
                    if(ring_->poisoned()) {
                        job->fence=0;job->queue=queue;job->count=(uint32_t)handle_count;job->active=true;
                        for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
                        ++stats_.poisoned_jobs;
                        status=poison();
                    } else {
                        need_drop=true;
                    }
                } else {
                    job->fence=value;job->queue=queue;job->count=(uint32_t)handle_count;job->active=true;
                    if(source==NativeAdrenoRingSourceRender)__atomic_store_n(&last_rs_fence_,value,__ATOMIC_RELEASE);
                    history_[value%NativeAdrenoSubmitHistory]=uint64_t(value)|uint64_t(range)<<32|uint64_t(1)<<63;
                    for(size_t i=0;i<handle_count;++i)job->handles[i]=handles[i];
                    ++stats_.submissions;
                    const size_t now_outstanding=outstandingLocked();
                    if(now_outstanding>stats_.peak_jobs)stats_.peak_jobs=now_outstanding;
                }
            }
        }
    }
    if(need_drop) {
        dropReferences(handles,handle_count);
        return status;
    }
    if(status)return status;
    /* Stamp each buffer's last_use OUTSIDE ring_lock: job's device reference covers them until GPU completes value. */
    (void)vm->noteUseBatch(handles,handle_count,value);
    *fence=value;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            const NativeAdrenoRingFence result=state(fence,nullptr);
            if(result==NativeAdrenoRingFenceArgument)return kIOReturnBadArgument;
            if(result==NativeAdrenoRingFenceComplete) {
                if(Job *job=findLocked(fence)) {
                    const IOReturn status=releaseLocked(*job);
                    if(status)return status;
                    ++stats_.completed;
                }
                return kIOReturnSuccess;
            }
            if(!timeout_us || !clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        /* The pause is the clock's (until the next GPU interrupt or a short sleep), with no lock held. */
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
IOReturn NativeAdrenoSubmit::waitRange(uint32_t first,uint32_t count,const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            const IOReturn swept=retireCompletedLocked();
            if(swept)return swept;
            if(!rangeOutstandingLocked(first,count)) {
                if(__atomic_load_n(&pending_retire_,__ATOMIC_ACQUIRE)==0u)return kIOReturnSuccess;
            }
            if(!clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
IOReturn NativeAdrenoSubmit::waitAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    return waitRange(0,UINT32_MAX,clock,timeout_us);
}
IOReturn NativeAdrenoSubmit::retireCompleted()
{
    /* fix23: Dequeue completed jobs under ring_lock, then run vm_->retireJobsAfterCompletion() OUTSIDE ring_lock
     * in one batched VM_LOCKED acquisition so fence IRQ retirement never stalls submit() behind BoMap/BoFree. */
    enum : size_t {BatchCap=64};
    uint64_t batch[BatchCap];
    for(;;) {
        size_t batch_count=0;
        bool more=false;
        NativeAdrenoVm *vm=nullptr;
        {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            vm=vm_;
            const uint32_t observed=completedValue();
            for(auto &job:jobs_) {
                if(!job.active || !job.fence || !atOrAfter(observed,job.fence))continue;
                if(batch_count+job.count>BatchCap && batch_count>0) {more=true;break;}
                if(job.count>BatchCap) {
                    const IOReturn st=releaseLocked(job);
                    if(st)return st;
                    ++stats_.completed;
                    continue;
                }
                for(uint32_t i=0;i<job.count;++i)batch[batch_count++]=job.handles[i];
                job.active=false;job.count=0;job.fence=0;job.queue=0;
                ++stats_.completed;
            }
            if(batch_count)__atomic_fetch_add(&pending_retire_,1u,__ATOMIC_ACQ_REL);
        }
        if(!batch_count) {
            waitPendingRetire();
            return kIOReturnSuccess;
        }
        size_t retired=0;
        const IOReturn st=vm->retireJobsAfterCompletion(batch,batch_count,&retired);
        __atomic_fetch_add(&stats_.references_retired,retired,__ATOMIC_RELAXED);
        __atomic_fetch_sub(&pending_retire_,1u,__ATOMIC_RELEASE);
        if(st) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            return poison();
        }
        if(!more) {
            waitPendingRetire();
            return kIOReturnSuccess;
        }
    }
}
bool NativeAdrenoSubmit::issued(uint64_t fence) const
{
    return __atomic_load_n(&attached_,__ATOMIC_ACQUIRE) && ring_ && fence && fence<=UINT32_MAX && atOrAfter(ring_->lastSubmitted(),(uint32_t)fence);
}
bool NativeAdrenoSubmit::completed(uint32_t fence) const
{
    return __atomic_load_n(&attached_,__ATOMIC_ACQUIRE) && state(fence,nullptr)==NativeAdrenoRingFenceComplete;
}
uint32_t NativeAdrenoSubmit::lastSubmitted() const
{
    return __atomic_load_n(&attached_,__ATOMIC_ACQUIRE) && ring_?ring_->lastSubmitted():0;
}
IOReturn NativeAdrenoSubmit::rangesInFlight(uint32_t completed,uint32_t issued,uint32_t *ranges) const
{
    if(!ranges)return kIOReturnBadArgument;
    *ranges=0;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    const uint32_t count=issued-completed;
    if(count>NativeAdrenoSubmitHistory)return kIOReturnUnsupported;   /* also a completed fence past the issued one */
    uint32_t mask=0;
    for(uint32_t i=1;i<=count;++i) {
        const uint32_t fence=completed+i;
        const uint64_t entry=history_[fence%NativeAdrenoSubmitHistory];
        if(!(entry>>63) || uint32_t(entry)!=fence)return kIOReturnUnsupported;
        mask|=1u<<((entry>>32)&(NativeAdrenoSubmitRanges-1));
    }
    *ranges=mask;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::halt(uint32_t *ranges_in_flight,uint32_t *oldest_range)
{
    if(ranges_in_flight)*ranges_in_flight=0;
    if(oldest_range)*oldest_range=UINT32_MAX;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    __atomic_store_n(&halted_,true,__ATOMIC_RELEASE);
    /* Jobs the CP already passed are not lost: retire them first (a poisoned object has nothing to retire safely). */
    if(!poisoned_)(void)retireCompletedLocked();
    uint32_t ranges=0,oldest=UINT32_MAX,distance=UINT32_MAX;
    const uint32_t done=completedValue();
    for(const auto &job:jobs_) {
        if(!job.active)continue;
        ranges|=1u<<(job.queue/NativeAdrenoSubmitRangeQueues);
        /* Fences are sequence numbers: the job the CP stands in is the one nearest after the completed fence. A job the CP already
         * passed (a poisoned object retires nothing) and a poisoned commit's job (fence 0, never issued) are not in flight on the CP:
         * never chosen, and with no other job there is no culprit. */
        if(!job.fence || atOrAfter(done,job.fence))continue;
        const uint32_t ahead=job.fence-done;
        if(ahead<distance) {distance=ahead;oldest=job.queue/NativeAdrenoSubmitRangeQueues;}
    }
    if(ranges_in_flight)*ranges_in_flight=ranges;
    if(oldest_range)*oldest_range=oldest;
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::resume()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    __atomic_store_n(&halted_,false,__ATOMIC_RELEASE);
}
IOReturn NativeAdrenoSubmit::recover(uint32_t *abandoned_ranges)
{
    if(abandoned_ranges)*abandoned_ranges=0;
    waitPendingRetire();
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    uint32_t ranges=0;
    IOReturn result=kIOReturnSuccess;
    for(auto &job:jobs_) {
        if(!job.active)continue;
        ranges|=1u<<(job.queue/NativeAdrenoSubmitRangeQueues);
        const IOReturn status=releaseLocked(job);
        if(status && !result)result=status;
        if(!status)++stats_.abandoned;
    }
    __atomic_store_n(&last_rs_fence_,0u,__ATOMIC_RELEASE);
    if(abandoned_ranges)*abandoned_ranges=ranges;
    if(result)return poison();
    __atomic_store_n(&poisoned_,false,__ATOMIC_RELEASE);
    return kIOReturnSuccess;
}
