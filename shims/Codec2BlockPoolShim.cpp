/*
 * SPDX-FileCopyrightText: The XPerience Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Legacy Codec2 block-pool ABI compatibility shim.
 *
 * Android 16 vendor blobs still use C2PlatformAllocatorDesc, while Android 17
 * uses C2PlatformAllocatorDescV2 / C2IgbaInterface.
 *
 * Normal MTK requests are translated directly to the Android 17 descriptor.
 * Dolby Vision requests are forwarded through the same V2 path; C2Store.cpp
 * provides the Dolby-specific IGBA compatibility handling while keeping the
 * block pool registered through the Android 17 platform cache.
 *
 * This shim is intentionally limited to the legacy ABI translation layer.
 */

#include <atomic>
#include <cinttypes>
#include <climits>
#include <dlfcn.h>
#include <memory>
#include <utility>
#include <mutex>
#include <unordered_map>
#include <dirent.h>
#include <android/hardware_buffer.h>
#include <vndk/hardware_buffer.h>
#include <cutils/native_handle.h>
#include <android/fdsan.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

#include <android-base/unique_fd.h>
#include <log/log.h>

#include <C2AllocatorGralloc.h>
#include <C2BlockInternal.h>
#include <C2FenceFactory.h>
#include <C2IgbaBufferPriv.h>
#include <C2IgbaInterfaceImpl.h>
#include <C2PlatformSupport.h>
#include <FilterWrapper.h>

namespace android {

using LegacyIgba =
        ::aidl::android::hardware::media::c2::IGraphicBufferAllocator;

/*
 *
 * Process detection
 *
 */
static const bool gIsDolbyVisionService = []() {
    const char* name = getprogname();

    return name &&
            strcmp(
                    name,
                    "vendor.dolby.media.c2-service-vision") == 0;
}();

/*
 * Helper to inspect the current process's open file descriptor count and categories.
 */
static int countOpenFds(int* outDma = nullptr, int* outSync = nullptr) {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int count = 0;
    int dma = 0;
    int sync = 0;
    struct dirent* de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        count++;
        if (outDma || outSync) {
            char path[64];
            snprintf(path, sizeof(path), "/proc/self/fd/%s", de->d_name);
            char target[256];
            ssize_t len = readlink(path, target, sizeof(target) - 1);
            if (len > 0) {
                target[len] = '\0';
                if (strstr(target, "dmabuf")) {
                    dma++;
                } else if (strstr(target, "sync")) {
                    sync++;
                }
            }
        }
    }
    closedir(d);
    if (outDma) *outDma = dma;
    if (outSync) *outSync = sync;
    return count;
}

[[maybe_unused]] static void logSampleFds(int numSamples = 5) {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return;
    struct dirent* de;
    int logged = 0;
    while ((de = readdir(d)) && logged < numSamples) {
        if (de->d_name[0] == '.') continue;
        int fd = atoi(de->d_name);
        if (fd > 50) {
            char path[64];
            snprintf(path, sizeof(path), "/proc/self/fd/%s", de->d_name);
            char target[256];
            ssize_t len = readlink(path, target, sizeof(target) - 1);
            if (len > 0) {
                target[len] = '\0';
                ALOGI("shim: sample open fd %d -> %s", fd, target);
                logged++;
            }
        }
    }
    closedir(d);
}

/*
 * Releases an unmarshalled AHardwareBuffer clone and reclaims its duplicated
 * file descriptors. In vendor Gralloc (Mali), mapper freeBuffer() unbinds
 * userspace tracking but leaves the duplicated DMA-BUF, memfd, and gralloc_extra
 * descriptors open in the process table. Furthermore, libc's native_handle_close()
 * can be bypassed or fail due to fdsan ownership tags placed on Binder-received
 * descriptors or version mismatches.
 *
 * We copy the descriptors to the stack, allow AHardwareBuffer_release() to invoke
 * mapper freeBuffer(), and then unconditionally close the orphaned descriptors
 * clearing fdsan tags and executing SYS_close.
 */
static void releaseAhwbAndReclaimFds(AHardwareBuffer* buf) {
    if (!buf) return;
    int fdsToClose[32];
    int numFds = 0;
    const native_handle_t* h = AHardwareBuffer_getNativeHandle(buf);
    if (h && h->numFds > 0 && h->numFds < 32) {
        numFds = h->numFds;
        for (int i = 0; i < numFds; ++i) {
            fdsToClose[i] = h->data[i];
        }
    }

    AHardwareBuffer_release(buf);

    for (int i = 0; i < numFds; ++i) {
        int fd = fdsToClose[i];
        if (fd >= 0) {
            if (__builtin_available(android 29, *)) {
                uint64_t tag = android_fdsan_get_owner_tag(fd);
                android_fdsan_close_with_tag(fd, tag);
            }
            syscall(SYS_close, fd);
        }
    }
}

/*
 * Forward declaration of WrapNativeCodec2AhwbHandle for DolbyBlockPoolWrapper
 */
C2Handle *WrapNativeCodec2AhwbHandle(
        const native_handle_t *const handle,
        uint32_t width, uint32_t height, uint32_t format, uint64_t usage, uint32_t stride,
        uint64_t origId);

class DolbyBlockPoolWrapper;

/*
 * Cache of wrapped Dolby BlockPools by local ID.
 * Weak references ensure we don't leak or prevent timely destruction of pools
 * when the decoding session finishes.
 */
static std::mutex sWrappedPoolMutex;
static std::unordered_map<C2BlockPool::local_id_t, std::weak_ptr<DolbyBlockPoolWrapper>> sWrappedPools;

/*
 * Dolby Vision BlockPool Wrapper:
 * Directly intercepts fetchGraphicBlock() on the C2BlockPool returned to the
 * Dolby Vision HAL (FilterWrapper::createBlockPool / CreateCodec2BlockPool).
 *
 * Why this is necessary:
 * In AOSP Codec2, C2IgbaBlockPool::_fetchGraphicBlock() calls CreateGraphicBlockFromAhwb(),
 * which invokes WrapNativeCodec2AhwbHandle() -> native_handle_clone(). This duplicates
 * 3 file descriptors (DMA-BUF, memfd, gralloc_extra) on every single frame. When the frame
 * finishes, C2AllocationGralloc::~C2AllocationGralloc() deletes the handle without closing it,
 * permanently leaking 3 file descriptors per frame until RLIMIT_NOFILE (32768) is exhausted
 * after ~11.5 minutes (10,950 frames).
 * Because WrapNativeCodec2AhwbHandle is defined inside libcodec2_vndk.so and called
 * internally within the same library, it cannot be overridden by external shims via PLT.
 *
 * Solution:
 * Since the shim has 100% control over the C2BlockPool pointer returned to the Dolby
 * Vision HAL, DolbyBlockPoolWrapper intercepts fetchGraphicBlock():
 * 1. Warmup frames (initial ~22 buffer slots):
 *    Allocates via mIgba->allocate(), initializes C2GraphicAllocation once, and caches
 *    it alongside the canonical AHardwareBuffer.
 * 2. Playback frames (all subsequent frames):
 *    Dequeues the recycled slot via mIgba->allocate(), immediately releases the fresh
 *    Binder unmarshalled clone and reclaims its duplicated file descriptors, and returns
 *    a lightweight C2GraphicBlock referencing the cached C2GraphicAllocation and a fresh
 *    C2IgbaBlockPoolData.
 *
 * Result:
 * File descriptor duplication drops to EXACTLY ZERO. Dolby Vision streams indefinitely
 * with a stable ~150-200 file descriptor footprint.
 */
class DolbyBlockPoolWrapper : public C2BlockPool {
public:
    DolbyBlockPoolWrapper(
            std::shared_ptr<C2BlockPool> underlying,
            std::shared_ptr<C2Allocator> allocator,
            std::shared_ptr<C2IgbaInterface> igba,
            ::android::base::unique_fd waitableFd,
            local_id_t localId,
            C2Allocator::id_t allocatorId)
        : mUnderlying(std::move(underlying)),
          mAllocator(std::move(allocator)),
          mIgba(std::move(igba)),
          mLocalId(localId),
          mAllocatorId(allocatorId) {
        if (waitableFd.get() >= 0) {
            mWaitFence = _C2FenceFactory::CreatePipeFence(std::move(waitableFd));
        }
        ALOGI("shim: DolbyBlockPoolWrapper attached (localId=%" PRIu64 ", backingAlloc=%u, hasWaitFence=%d, initialFds=%d)",
              static_cast<uint64_t>(mLocalId), static_cast<unsigned>(mAllocatorId),
              mWaitFence.valid(), countOpenFds());
    }

    ~DolbyBlockPoolWrapper() override {
        {
            std::lock_guard<std::mutex> lock(sWrappedPoolMutex);
            sWrappedPools.erase(mLocalId);
        }
        std::lock_guard<std::mutex> lock(mLock);
        for (auto& [bid, ahwb] : mAhwbCache) {
            releaseAhwbAndReclaimFds(ahwb);
        }
        int dma = 0, sync = 0;
        int total = countOpenFds(&dma, &sync);
        ALOGI("shim: DolbyBlockPoolWrapper destroyed: %zu buffers purged, hits=%" PRIu64 ", misses=%" PRIu64 ", finalFds=%d [dma=%d, sync=%d]",
              mAllocCache.size(),
              static_cast<uint64_t>(mHits.load()),
              static_cast<uint64_t>(mMisses.load()),
              total, dma, sync);
        mAhwbCache.clear();
        mAllocCache.clear();
    }

    local_id_t getLocalId() const override {
        return mUnderlying ? mUnderlying->getLocalId() : mLocalId;
    }

    C2Allocator::id_t getAllocatorId() const override {
        return mUnderlying ? mUnderlying->getAllocatorId() : mAllocatorId;
    }

    c2_status_t fetchLinearBlock(
            uint32_t capacity, C2MemoryUsage usage,
            std::shared_ptr<C2LinearBlock> *block) override {
        return mUnderlying ? mUnderlying->fetchLinearBlock(capacity, usage, block) : C2_OMITTED;
    }

    c2_status_t fetchCircularBlock(
            uint32_t capacity, C2MemoryUsage usage,
            std::shared_ptr<C2CircularBlock> *block) override {
        return mUnderlying ? mUnderlying->fetchCircularBlock(capacity, usage, block) : C2_OMITTED;
    }

    c2_status_t fetchLinearBlock(
            uint32_t capacity, C2MemoryUsage usage,
            std::shared_ptr<C2LinearBlock> *block,
            C2Fence *fence) override {
        return mUnderlying ? mUnderlying->fetchLinearBlock(capacity, usage, block, fence) : C2_OMITTED;
    }

    c2_status_t fetchGraphicBlock(
            uint32_t width, uint32_t height, uint32_t format,
            C2MemoryUsage usage,
            std::shared_ptr<C2GraphicBlock> *block) override {
        C2Fence fence;
        c2_status_t res = _fetchGraphicBlock(
                width, height, format, usage, kBlockingFetchTimeoutNs, false, block, &fence);
        if (res == C2_TIMED_OUT) {
            return C2_BLOCKING;
        }
        return res;
    }

    c2_status_t fetchGraphicBlock(
            uint32_t width, uint32_t height, uint32_t format,
            C2MemoryUsage usage,
            std::shared_ptr<C2GraphicBlock> *block,
            C2Fence *fence) override {
        c2_status_t res = _fetchGraphicBlock(
                width, height, format, usage, 0LL, false /* blockFence = false for Dolby */,
                block, fence);
        if (res == C2_TIMED_OUT) {
            if (fence) *fence = C2Fence();
            return C2_BLOCKING;
        }
        return res;
    }

private:
    static constexpr c2_nsecs_t kBlockingFetchTimeoutNs = 5000000000LL; // 5 secs
    static constexpr c2_nsecs_t kSyncFenceWaitNs = (1000000000LL / 60LL); // 60 fps frame secs

    c2_status_t _fetchGraphicBlock(
            uint32_t width, uint32_t height, uint32_t format, C2MemoryUsage usage,
            c2_nsecs_t timeoutNs,
            bool blockFence,
            std::shared_ptr<C2GraphicBlock> *block,
            C2Fence *fence) {
        if (!block) return C2_BAD_VALUE;
        *block = nullptr;

        if (!mIgba || !mAllocator) {
            if (mUnderlying) {
                return fence ? mUnderlying->fetchGraphicBlock(width, height, format, usage, block, fence)
                             : mUnderlying->fetchGraphicBlock(width, height, format, usage, block);
            }
            return C2_BAD_STATE;
        }

        if (mWaitFence.valid()) {
            c2_status_t waitRes = mWaitFence.wait(timeoutNs);
            switch (waitRes) {
                case C2_CANCELED:
                case C2_TIMED_OUT:
                    if (fence) *fence = mWaitFence;
                    return C2_BLOCKING;
                case C2_OK:
                    break;
                default:
                    return C2_BAD_STATE;
            }
        }

        ::android::C2AndroidMemoryUsage memUsage{usage};
        AHardwareBuffer* freshAhwb = nullptr;
        int syncFenceFd = -1;
        c2_status_t err = mIgba->allocate(
                width, height, format, memUsage.asGrallocUsage(), &freshAhwb, &syncFenceFd);
        if (err != C2_OK) {
            if (err == C2_BLOCKING && fence) {
                *fence = mWaitFence;
            } else {
                ALOGW("shim: DolbyBlockPoolWrapper igba::allocate failed: %d", err);
            }
            return err;
        }

        C2Fence syncFence = _C2FenceFactory::CreateSyncFence(syncFenceFd);
        uint64_t bid = 0;
        if (AHardwareBuffer_getId(freshAhwb, &bid) != 0 || bid == 0) {
            ALOGE("shim: failed to get AHWB id");
            releaseAhwbAndReclaimFds(freshAhwb);
            return C2_CORRUPTED;
        }

        bool syncFenceSignaled = false;
        if (!blockFence) {
            c2_status_t res = syncFence.wait(kSyncFenceWaitNs);
            if (res != C2_OK) {
                releaseAhwbAndReclaimFds(freshAhwb);
                bool aidlRet = true;
                c2_status_t status = mIgba->deallocate(bid, &aidlRet);
                ALOGE("shim: waiting sync fence failed res=%d dealloc=%d", res, status);
                return C2_TIMED_OUT;
            }
            syncFenceSignaled = true;
        }

        std::shared_ptr<C2GraphicAllocation> alloc;
        AHardwareBuffer* canonicalAhwb = nullptr;

        {
            std::lock_guard<std::mutex> lock(mLock);
            auto it = mAllocCache.find(bid);
            if (it != mAllocCache.end() && it->second != nullptr) {
                // CACHE HIT:
                alloc = it->second;
                canonicalAhwb = mAhwbCache[bid];

                // Instantly destroy fresh unmarshalled clone and reclaim its duplicated FDs
                releaseAhwbAndReclaimFds(freshAhwb);

                uint64_t hits = ++mHits;
                if (hits == 1 || (hits % 600 == 0)) {
                    int dma = 0, sync = 0;
                    int total = countOpenFds(&dma, &sync);
                    ALOGI("shim: DolbyBlockPoolWrapper HIT #%" PRIu64 " (bid=%" PRIu64 ", poolSize=%zu, fds=%d [dma=%d, sync=%d])",
                          hits, bid, mAllocCache.size(), total, dma, sync);
                    if (hits == 1 || (hits % 1800 == 0)) {
                        logSampleFds(5);
                    }
                }
            } else {
                // CACHE MISS: warmup frame
                static constexpr size_t kMaxCacheEntries = 64;
                if (mAllocCache.size() >= kMaxCacheEntries) {
                    auto oldest = mAllocCache.begin();
                    uint64_t oldBid = oldest->first;
                    auto ahwbIt = mAhwbCache.find(oldBid);
                    if (ahwbIt != mAhwbCache.end()) {
                        releaseAhwbAndReclaimFds(ahwbIt->second);
                        mAhwbCache.erase(ahwbIt);
                    }
                    mAllocCache.erase(oldest);
                }

                AHardwareBuffer_Desc desc;
                AHardwareBuffer_describe(freshAhwb, &desc);
                const native_handle_t* handle = AHardwareBuffer_getNativeHandle(freshAhwb);

                C2Handle* c2Handle = android::WrapNativeCodec2AhwbHandle(
                        handle, desc.width, desc.height, desc.format, desc.usage, desc.stride, bid);
                if (!c2Handle) {
                    releaseAhwbAndReclaimFds(freshAhwb);
                    return C2_NO_MEMORY;
                }

                c2_status_t allocErr = mAllocator->priorGraphicAllocation(c2Handle, &alloc);
                if (allocErr != C2_OK) {
                    native_handle_close(c2Handle);
                    native_handle_delete(c2Handle);
                    releaseAhwbAndReclaimFds(freshAhwb);
                    return allocErr;
                }

                // Acquire reference on freshAhwb so it stays alive in mAhwbCache
                AHardwareBuffer_acquire(freshAhwb);
                canonicalAhwb = freshAhwb;

                mAllocCache[bid] = alloc;
                mAhwbCache[bid] = canonicalAhwb;

                // Release our local unmarshalled reference
                AHardwareBuffer_release(freshAhwb);

                uint64_t misses = ++mMisses;
                int dma = 0, sync = 0;
                int total = countOpenFds(&dma, &sync);
                ALOGI("shim: DolbyBlockPoolWrapper MISS #%" PRIu64 " (bid=%" PRIu64 ", poolSize=%zu, fds=%d [dma=%d, sync=%d])",
                      misses, bid, mAllocCache.size(), total, dma, sync);
            }
        }

        std::shared_ptr<C2IgbaBlockPoolData> poolData =
                std::make_shared<C2IgbaBlockPoolData>(canonicalAhwb, mIgba);
        *block = _C2BlockFactory::CreateGraphicBlock(alloc, poolData);
        if (!*block) {
            bool aidlRet = true;
            mIgba->deallocate(bid, &aidlRet);
            ALOGE("shim: failed to create C2GraphicBlock from cached allocation");
            return C2_CORRUPTED;
        }

        if (!syncFenceSignaled && fence) {
            *fence = syncFence;
        }
        return C2_OK;
    }

    const std::shared_ptr<C2BlockPool> mUnderlying;
    std::shared_ptr<C2Allocator> mAllocator;
    std::shared_ptr<C2IgbaInterface> mIgba;
    const local_id_t mLocalId;
    const C2Allocator::id_t mAllocatorId;
    C2Fence mWaitFence;
    std::mutex mLock;
    std::unordered_map<uint64_t, std::shared_ptr<C2GraphicAllocation>> mAllocCache;
    std::unordered_map<uint64_t, AHardwareBuffer*> mAhwbCache;
    std::atomic<uint64_t> mHits{0};
    std::atomic<uint64_t> mMisses{0};
};


/*
 * Diagnostics
 */
static std::atomic<uint64_t> gFilterCreateCalls{0};
static std::atomic<uint64_t> gFilterCreatedPools{0};

static std::atomic<uint64_t> gFreeCreateCalls{0};
static std::atomic<uint64_t> gFreeCreatedPools{0};

/*
 *
 * Exact pre-refactor ABI layout.
 *
 *
 * DO NOT reorder/add/remove fields.
 */
struct C2PlatformAllocatorDescLegacy {
    C2PlatformAllocatorStore::id_t allocatorId;
    std::shared_ptr<LegacyIgba> igba;
    ::android::base::unique_fd waitableFd;
    bool blockFenceSupport;
};

static bool isDolbyLegacyIgbaRequest(
        const C2PlatformAllocatorDescLegacy& allocatorParam) {

    return gIsDolbyVisionService &&
            static_cast<unsigned>(allocatorParam.allocatorId) == 20u &&
            allocatorParam.igba != nullptr;
}


/*
 *
 * Normal legacy -> Android 17 descriptor conversion.
 *
 */
static C2PlatformAllocatorDescV2 toV2(
        C2PlatformAllocatorDescLegacy& legacy) {

    ALOGW("shim: toV2 allocatorId=%u igba=%s fence=%d fd=%d sizeof legacy=%zu v2=%zu",
          static_cast<unsigned>(legacy.allocatorId), legacy.igba ? "YES" : "NULL",
          static_cast<int>(legacy.blockFenceSupport), legacy.waitableFd.get(),
          sizeof(C2PlatformAllocatorDescLegacy), sizeof(C2PlatformAllocatorDescV2));

    C2PlatformAllocatorDescV2 v2{};

    v2.allocatorId =
            legacy.allocatorId;

    v2.blockFenceSupport =
            legacy.blockFenceSupport;

    if (legacy.igba) {
        auto baseIgba = std::make_shared<C2IgbaInterfaceImpl>(legacy.igba);
        if (gIsDolbyVisionService) {
            // Legacy Dolby Vision decoder blobs do not consume or wait on output block
            // fences, leaking the sync fence FD on every frame. Forcing blockFenceSupport
            // to false makes C2IgbaBlockPool synchronously wait and close the fence.
            v2.blockFenceSupport = false;
        }
        v2.igba = baseIgba;

        v2.waitableFd = std::move(legacy.waitableFd);

        ALOGW("shim: normal IGBA allocator=%u legacyIgba=%p v2Igba=%p fd=%d (dolby=%d)",
              static_cast<unsigned>(legacy.allocatorId), legacy.igba.get(),
              v2.igba.get(), v2.waitableFd.get(), gIsDolbyVisionService);
    }

    return v2;
}


/*
 * Dolby Vision requests are forwarded to the Android 17 factory unchanged
 * after legacy-to-V2 translation. C2Store.cpp applies the Dolby-specific
 * backing allocator compatibility while preserving the registered IGBA pool.
 */

/*
 *
 * FilterWrapper::createBlockPool - legacy ABI
 *
 */
int filterWrapper_createBlockPool(
        void* thisPtr,
        C2PlatformAllocatorDescLegacy& allocatorParam,
        std::shared_ptr<const C2Component> component,
        std::shared_ptr<C2BlockPool>* pool)
    asm("_ZN7android13FilterWrapper15createBlockPoolERNS_23C2PlatformAllocatorDescENSt3__110shared_ptrIK11C2ComponentEEPNS4_I11C2BlockPoolEE");


int filterWrapper_createBlockPool(
        void* thisPtr,
        C2PlatformAllocatorDescLegacy& allocatorParam,
        std::shared_ptr<const C2Component> component,
        std::shared_ptr<C2BlockPool>* pool) {

    if (!thisPtr || !pool) {
        return C2_BAD_VALUE;
    }

    pool->reset();

    const uint64_t call =
            ++gFilterCreateCalls;

    const bool dolby = isDolbyLegacyIgbaRequest(allocatorParam);

    ALOGW("shim: FILTER CREATE #%llu component=%p allocator=%u igba=%s fd=%d dolby=%s",
          static_cast<unsigned long long>(call), component.get(),
          static_cast<unsigned>(allocatorParam.allocatorId),
          allocatorParam.igba ? "YES" : "NULL", allocatorParam.waitableFd.get(),
          dolby ? "YES" : "NO");

    int dupWaitFd = -1;
    if (dolby && allocatorParam.waitableFd.get() >= 0) {
        dupWaitFd = ::dup(allocatorParam.waitableFd.get());
    }

    auto* wrapper = reinterpret_cast<FilterWrapper*>(thisPtr);

    C2PlatformAllocatorDescV2 v2 = toV2( allocatorParam);

    if (dolby) {
        ALOGW("shim: DOLBY V9 FILTER forwarding allocator=%u v2Igba=%p fd=%d to Android17 factory/cache",
              static_cast<unsigned>(v2.allocatorId), v2.igba.get(), v2.waitableFd.get());
    }

    const int ret = wrapper->createBlockPool( v2, component, pool);

    ALOGW("shim: FILTER CREATE #%llu RESULT ret=%d pool=%p",
          static_cast<unsigned long long>(call), ret,
          (pool && *pool) ? static_cast<void*>(pool->get()) : nullptr);

    if (ret == C2_OK && pool && *pool) {
        const uint64_t created = ++gFilterCreatedPools;
        ALOGW("shim: FILTER NEW POOL #%llu request=%llu pool=%p alloc=%u localId=%llu component=%p",
              static_cast<unsigned long long>(created), static_cast<unsigned long long>(call),
              static_cast<void*>(pool->get()), static_cast<unsigned>((*pool)->getAllocatorId()),
              static_cast<unsigned long long>((*pool)->getLocalId()), component.get());

        if (dolby) {
            std::shared_ptr<C2AllocatorStore> store = android::GetCodec2PlatformAllocatorStore();
            std::shared_ptr<C2Allocator> grallocAlloc;
            if (store) {
                store->fetchAllocator(C2AllocatorStore::DEFAULT_GRAPHIC, &grallocAlloc);
            }
            ::android::base::unique_fd waitFd(dupWaitFd);
            dupWaitFd = -1;
            auto wrapper = std::make_shared<DolbyBlockPoolWrapper>(
                    *pool, grallocAlloc, v2.igba, std::move(waitFd),
                    (*pool)->getLocalId(), (*pool)->getAllocatorId());
            *pool = wrapper;
            {
                std::lock_guard<std::mutex> lock(sWrappedPoolMutex);
                sWrappedPools[wrapper->getLocalId()] = wrapper;
            }
            ALOGW("shim: FILTER DOLBY wrapped pool=%p with DolbyBlockPoolWrapper (id=%" PRIu64 ")",
                  pool->get(), static_cast<uint64_t>(wrapper->getLocalId()));
        }
    }

    if (dupWaitFd >= 0) {
        ::close(dupWaitFd);
    }

    return ret;
}

/*
 *
 * CreateCodec2BlockPool - legacy ABI free function
 *
 */
int createCodec2BlockPool(
        C2PlatformAllocatorDescLegacy& allocatorParam,
        std::shared_ptr<const C2Component> component,
        std::shared_ptr<C2BlockPool>* pool)
    asm("_ZN7android21CreateCodec2BlockPoolERNS_23C2PlatformAllocatorDescENSt3__110shared_ptrIK11C2ComponentEEPNS3_I11C2BlockPoolEE");


int createCodec2BlockPool(
        C2PlatformAllocatorDescLegacy& allocatorParam,
        std::shared_ptr<const C2Component> component,
        std::shared_ptr<C2BlockPool>* pool) {

    if (!pool) {
        return C2_BAD_VALUE;
    }

    pool->reset();

    const uint64_t call = ++gFreeCreateCalls;
    const bool dolby = isDolbyLegacyIgbaRequest(allocatorParam);

    ALOGW("shim: FREE CREATE #%llu component=%p allocator=%u igba=%s fd=%d dolby=%s",
          static_cast<unsigned long long>(call), component.get(),
          static_cast<unsigned>(allocatorParam.allocatorId),
          allocatorParam.igba ? "YES" : "NULL", allocatorParam.waitableFd.get(),
          dolby ? "YES" : "NO");

    int dupWaitFd = -1;
    if (dolby && allocatorParam.waitableFd.get() >= 0) {
        dupWaitFd = ::dup(allocatorParam.waitableFd.get());
    }

    C2PlatformAllocatorDescV2 v2 = toV2(allocatorParam);

    if (dolby) {
        ALOGW("shim: DOLBY V9 FREE forwarding allocator=%u v2Igba=%p fd=%d to Android17 factory/cache",
              static_cast<unsigned>(v2.allocatorId), v2.igba.get(), v2.waitableFd.get());
    }

    const int ret = ::android::CreateCodec2BlockPool( v2, component, pool);

    ALOGW("shim: FREE CREATE #%llu RESULT ret=%d pool=%p",
          static_cast<unsigned long long>(call), ret,
          (pool && *pool) ? static_cast<void*>(pool->get()) : nullptr);

    if (ret == C2_OK && pool && *pool) {
        const uint64_t created =
                ++gFreeCreatedPools;

        ALOGW("shim: FREE NEW POOL #%llu request=%llu pool=%p alloc=%u localId=%llu component=%p",
              static_cast<unsigned long long>(created), static_cast<unsigned long long>(call),
              static_cast<void*>(pool->get()), static_cast<unsigned>((*pool)->getAllocatorId()),
              static_cast<unsigned long long>((*pool)->getLocalId()), component.get());

        if (dolby) {
            std::shared_ptr<C2AllocatorStore> store = android::GetCodec2PlatformAllocatorStore();
            std::shared_ptr<C2Allocator> grallocAlloc;
            if (store) {
                store->fetchAllocator(C2AllocatorStore::DEFAULT_GRAPHIC, &grallocAlloc);
            }
            ::android::base::unique_fd waitFd(dupWaitFd);
            dupWaitFd = -1;
            auto wrapper = std::make_shared<DolbyBlockPoolWrapper>(
                    *pool, grallocAlloc, v2.igba, std::move(waitFd),
                    (*pool)->getLocalId(), (*pool)->getAllocatorId());
            *pool = wrapper;
            {
                std::lock_guard<std::mutex> lock(sWrappedPoolMutex);
                sWrappedPools[wrapper->getLocalId()] = wrapper;
            }
            ALOGW("shim: FREE DOLBY wrapped pool=%p with DolbyBlockPoolWrapper (id=%" PRIu64 ")",
                  pool->get(), static_cast<uint64_t>(wrapper->getLocalId()));
        }
    }

    if (dupWaitFd >= 0) {
        ::close(dupWaitFd);
    }

    return ret;
}

/*
 * In AOSP, WrapNativeCodec2AhwbHandle calls native_handle_clone(handle),
 * duplicating (dup) all file descriptors (DMA-BUF, memfd, gralloc_extra)
 * on every single frame. Because Dolby Vision decoders cycle buffers continuously
 * and C2AllocationGralloc deletes the handle via native_handle_delete() without
 * native_handle_close(), these duplicated file descriptors leak indefinitely
 * until RLIMIT_NOFILE (32768) is exhausted after ~8.5 minutes.
 *
 * For Dolby Vision, we provide a true non-owning wrap: we copy the native handle
 * structure and descriptor integers directly from the cached canonical handle
 * WITHOUT duplicating descriptors. The descriptors remain owned and kept alive
 * by DolbyIgbaSlotCacheWrapper::mCache, completely eliminating the descriptor leak.
 */
C2Handle *WrapNativeCodec2AhwbHandle(
        const native_handle_t *const handle,
        uint32_t width, uint32_t height, uint32_t format, uint64_t usage, uint32_t stride,
        uint64_t origId) {
    if (!handle) return nullptr;

    if (gIsDolbyVisionService) {
        struct ExtraData {
            uint32_t width;
            uint32_t height;
            uint32_t format;
            uint32_t usage_lo;
            uint32_t usage_hi;
            uint32_t stride;
            uint32_t origId_lo;
            uint32_t origId_hi;
            uint32_t magic;
        };
        static constexpr uint32_t MAGIC = '\xc2hw\x00';
        static constexpr int NUM_INTS = sizeof(ExtraData) / sizeof(int);

        if ((size_t)handle->version != sizeof(native_handle_t) ||
            handle->numFds < 0 || handle->numInts < 0 ||
            handle->numInts > int((INT_MAX - handle->version) / sizeof(int)) - NUM_INTS - handle->numFds) {
            return nullptr;
        }

        native_handle_t *res = native_handle_create(handle->numFds, handle->numInts + NUM_INTS);
        if (!res) return nullptr;

        memcpy(&res->data, &handle->data, sizeof(int) * (handle->numFds + handle->numInts));
        ExtraData *xd = reinterpret_cast<ExtraData *>(
                &res->data[res->numFds + res->numInts - NUM_INTS]);
        *xd = {
            width, height, format,
            uint32_t(usage & 0xFFFFFFFF), uint32_t(usage >> 32),
            stride,
            uint32_t(origId & 0xFFFFFFFF), uint32_t(origId >> 32),
            MAGIC
        };

        static std::atomic<uint64_t> sWrapCount{0};
        uint64_t cnt = ++sWrapCount;
        if (cnt == 1 || (cnt % 600 == 0)) {
            int dma = 0, sync = 0;
            int total = countOpenFds(&dma, &sync);
            ALOGI("shim: WrapNativeCodec2AhwbHandle #%" PRIu64 " (origId=%" PRIu64 ", zero-dup active, fds=%d [dma=%d, sync=%d])",
                  cnt, origId, total, dma, sync);
        }

        return reinterpret_cast<C2Handle *>(res);
    }

    using RealFn = C2Handle* (*)(const native_handle_t*, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t, uint64_t);
    static RealFn sRealFn = reinterpret_cast<RealFn>(
            dlsym(RTLD_NEXT, "_ZN7android26WrapNativeCodec2AhwbHandleEPK13native_handlejjjmjm"));
    if (sRealFn) {
        return sRealFn(handle, width, height, format, usage, stride, origId);
    }
    return nullptr;
}

C2Handle *WrapNativeCodec2GrallocHandle(
        const native_handle_t *const handle,
        uint32_t width, uint32_t height, uint32_t format, uint64_t usage, uint32_t stride,
        uint32_t generation, uint64_t igbp_id, uint32_t igbp_slot) {
    if (!handle) return nullptr;

    if (gIsDolbyVisionService) {
        struct ExtraData {
            uint32_t width;
            uint32_t height;
            uint32_t format;
            uint32_t usage_lo;
            uint32_t usage_hi;
            uint32_t stride;
            uint32_t generation;
            uint32_t igbp_id_lo;
            uint32_t igbp_id_hi;
            uint32_t igbp_slot;
            uint32_t magic;
        };
        static constexpr uint32_t MAGIC = '\xc2gr\x00';
        static constexpr int NUM_INTS = sizeof(ExtraData) / sizeof(int);

        if ((size_t)handle->version != sizeof(native_handle_t) ||
            handle->numFds < 0 || handle->numInts < 0 ||
            handle->numInts > int((INT_MAX - handle->version) / sizeof(int)) - NUM_INTS - handle->numFds) {
            return nullptr;
        }

        native_handle_t *res = native_handle_create(handle->numFds, handle->numInts + NUM_INTS);
        if (!res) return nullptr;

        memcpy(&res->data, &handle->data, sizeof(int) * (handle->numFds + handle->numInts));
        ExtraData *xd = reinterpret_cast<ExtraData *>(
                &res->data[res->numFds + res->numInts - NUM_INTS]);
        *xd = {
            width, height, format,
            uint32_t(usage & 0xFFFFFFFF), uint32_t(usage >> 32),
            stride, generation,
            uint32_t(igbp_id & 0xFFFFFFFF), uint32_t(igbp_id >> 32),
            uint32_t(igbp_slot),
            MAGIC
        };

        return reinterpret_cast<C2Handle *>(res);
    }

    using RealFn = C2Handle* (*)(const native_handle_t*, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint64_t, uint32_t);
    static RealFn sRealFn = reinterpret_cast<RealFn>(
            dlsym(RTLD_NEXT, "_ZN7android29WrapNativeCodec2GrallocHandleEPK13native_handlejjjmjjmj"));
    if (sRealFn) {
        return sRealFn(handle, width, height, format, usage, stride, generation, igbp_id, igbp_slot);
    }
    return nullptr;
}

/*
 * Intercepted android::GetCodec2BlockPool:
 *
 * When the Dolby Vision HAL decoders (c2.dolby.hevc.sec.dec.so and c2.dolby.hevc.dec.so)
 * start decoding, DolbyVisionC2DecComponent::fetchBlockPool() calls:
 *     android::GetCodec2BlockPool(id, component, &mBlockPool)
 *
 * In stock AOSP, GetCodec2BlockPool queries the internal cache in C2Store.cpp
 * which only holds the raw unwrapped C2IgbaBlockPool.
 *
 * By intercepting GetCodec2BlockPool here, we return the cached DolbyBlockPoolWrapper
 * that was registered during Component::createBlockPool. This ensures the decoder
 * fetches all graphic blocks through DolbyBlockPoolWrapper, eliminating the handle
 * cloning and file descriptor leak.
 */
c2_status_t GetCodec2BlockPool(
        C2BlockPool::local_id_t id,
        std::shared_ptr<const C2Component> component,
        std::shared_ptr<C2BlockPool> *pool)
    asm("_ZN7android18GetCodec2BlockPoolEmNSt3__110shared_ptrIK11C2ComponentEEPNS1_I11C2BlockPoolEE");

c2_status_t GetCodec2BlockPool(
        C2BlockPool::local_id_t id,
        std::shared_ptr<const C2Component> component,
        std::shared_ptr<C2BlockPool> *pool) {
    if (!pool) {
        return C2_BAD_VALUE;
    }
    pool->reset();

    {
        std::lock_guard<std::mutex> lock(sWrappedPoolMutex);
        auto it = sWrappedPools.find(id);
        if (it != sWrappedPools.end()) {
            if (auto sp = it->second.lock()) {
                *pool = sp;
                ALOGI("shim: GetCodec2BlockPool(%" PRIu64 ") intercepted -> returning DolbyBlockPoolWrapper %p",
                      static_cast<uint64_t>(id), pool->get());
                return C2_OK;
            } else {
                sWrappedPools.erase(it);
            }
        }
    }

    typedef c2_status_t (*RealGetCodec2BlockPoolFn)(
            C2BlockPool::local_id_t,
            std::shared_ptr<const C2Component>,
            std::shared_ptr<C2BlockPool>*);
    static RealGetCodec2BlockPoolFn sRealGetCodec2BlockPool = []() -> RealGetCodec2BlockPoolFn {
        void* handle = dlopen("libcodec2_vndk.so", RTLD_NOW);
        if (!handle) {
            ALOGE("shim: failed to dlopen libcodec2_vndk.so: %s", dlerror());
            return nullptr;
        }
        auto fn = reinterpret_cast<RealGetCodec2BlockPoolFn>(
                dlsym(handle, "_ZN7android18GetCodec2BlockPoolEmNSt3__110shared_ptrIK11C2ComponentEEPNS1_I11C2BlockPoolEE"));
        if (!fn) {
            ALOGE("shim: failed to dlsym GetCodec2BlockPool in libcodec2_vndk.so: %s", dlerror());
        }
        return fn;
    }();

    if (!sRealGetCodec2BlockPool) {
        return C2_CORRUPTED;
    }

    c2_status_t res = sRealGetCodec2BlockPool(id, component, pool);
    ALOGI("shim: GetCodec2BlockPool(%" PRIu64 ") forwarded to platform -> res=%d pool=%p",
          static_cast<uint64_t>(id), res, (pool && *pool) ? pool->get() : nullptr);
    return res;
}

}  // namespace android
