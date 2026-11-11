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

static void logSampleFds(int numSamples = 5) {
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
 * Dolby Vision Slot-Cache Wrapper:
 * Bridges Android 17's per-frame dynamic buffer allocation back to the
 * slot-reusing semantics expected by legacy Dolby Vision decoder blobs.
 *
 * In Android 17, C2IgbaBlockPoolData calls deallocate() per frame as a render
 * completion acknowledgement, but the underlying GraphicBuffer remains alive
 * in BufferQueue and is recycled across frames with the same unique buffer ID.
 *
 * By retaining the canonical AHardwareBuffer in mCache across deallocate() calls,
 * subsequent allocate() calls hit the cache, immediately releasing the fresh
 * Binder-unpacked clone to destroy its duplicated DMA-BUF FDs, and returning the
 * cached buffer with an acquired reference.
 */
class DolbyIgbaSlotCacheWrapper : public C2IgbaInterface {
public:
    explicit DolbyIgbaSlotCacheWrapper(std::shared_ptr<C2IgbaInterface> underlying)
        : mUnderlying(std::move(underlying)) {
        ALOGI("shim: DolbyIgbaSlotCacheWrapper attached to Dolby Vision pipeline (initial openFDs=%d)",
              countOpenFds());
    }

    ~DolbyIgbaSlotCacheWrapper() override {
        std::lock_guard<std::mutex> lock(mLock);
        for (auto& [id, ahwb] : mCache) {
            releaseAhwbAndReclaimFds(ahwb);
        }
        int dma = 0, sync = 0;
        int total = countOpenFds(&dma, &sync);
        ALOGI("shim: DolbyIgbaSlotCacheWrapper destroyed: %zu buffers purged, total hits=%" PRIu64 ", misses=%" PRIu64 ", final openFDs=%d [dma=%d, sync=%d]",
              mCache.size(),
              static_cast<uint64_t>(mHits.load()),
              static_cast<uint64_t>(mMisses.load()),
              total, dma, sync);
        mCache.clear();
    }

    c2_status_t allocate(
            uint32_t width, uint32_t height, uint32_t format, uint64_t usage,
            AHardwareBuffer **pBuf, int *syncFence) override {
        if (!pBuf || !mUnderlying) {
            return C2_BAD_VALUE;
        }

        AHardwareBuffer* freshAhwb = nullptr;
        c2_status_t res = mUnderlying->allocate(width, height, format, usage, &freshAhwb, syncFence);
        if (res != C2_OK || !freshAhwb) {
            return res;
        }

        uint64_t bid = 0;
        if (__builtin_available(android __ANDROID_API_T__, *)) {
            if (AHardwareBuffer_getId(freshAhwb, &bid) != 0 || bid == 0) {
                *pBuf = freshAhwb;
                return C2_OK;
            }
        } else {
            *pBuf = freshAhwb;
            return C2_OK;
        }

        std::lock_guard<std::mutex> lock(mLock);
        auto it = mCache.find(bid);
        if (it != mCache.end() && it->second != nullptr) {
            const native_handle_t* h = AHardwareBuffer_getNativeHandle(freshAhwb);
            int freshNumFds = h ? h->numFds : -1;
            releaseAhwbAndReclaimFds(freshAhwb);

            // Return the canonical cached instance with an acquired refcount.
            AHardwareBuffer_acquire(it->second);
            *pBuf = it->second;

            uint64_t hits = ++mHits;
            if (hits == 1 || (hits % 600 == 0)) {
                int dma = 0, sync = 0;
                int total = countOpenFds(&dma, &sync);
                ALOGI("shim: Dolby Vision IGBA cache HIT #%" PRIu64 " (bid=%" PRIu64 ", poolSize=%zu, fds=%d [dma=%d, sync=%d], freshFds=%d)",
                      hits, bid, mCache.size(), total, dma, sync, freshNumFds);
                if (hits == 1 || (hits % 1800 == 0)) {
                    logSampleFds(5);
                }
            }
            return C2_OK;
        }

        // Cache miss: initial pool allocation or adaptive bitrate step.
        // Cap upper bound to NUM_BUFFER_SLOTS (64) to guard against unbounded growth across resolution changes.
        static constexpr size_t kMaxCacheEntries = 64;
        if (mCache.size() >= kMaxCacheEntries) {
            auto oldest = mCache.begin();
            releaseAhwbAndReclaimFds(oldest->second);
            mCache.erase(oldest);
        }

        AHardwareBuffer_acquire(freshAhwb);
        mCache[bid] = freshAhwb;
        *pBuf = freshAhwb;

        uint64_t misses = ++mMisses;
        int dma = 0, sync = 0;
        int total = countOpenFds(&dma, &sync);
        ALOGI("shim: Dolby Vision IGBA cache MISS #%" PRIu64 " (bid=%" PRIu64 ", poolSize=%zu, fds=%d [dma=%d, sync=%d])",
              misses, bid, mCache.size(), total, dma, sync);
        return C2_OK;
    }

    c2_status_t deallocate(uint64_t ahwbId, bool *deallocated) override {
        if (!mUnderlying) {
            return C2_BAD_VALUE;
        }
        // In Android 17, deallocate() is invoked per frame when C2IgbaBlockPoolData
        // destroys the C2GraphicBlock after display. The physical GraphicBuffer is
        // recycled in BufferQueue and will reappear in subsequent allocate() calls.
        // DO NOT erase from mCache here; retain the canonical AHardwareBuffer reference
        // so allocate() continues to hit the cache and suppress FD duplication.
        return mUnderlying->deallocate(ahwbId, deallocated);
    }

private:
    const std::shared_ptr<C2IgbaInterface> mUnderlying;
    std::mutex mLock;
    std::unordered_map<uint64_t, AHardwareBuffer*> mCache;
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
            v2.igba = std::make_shared<DolbyIgbaSlotCacheWrapper>(baseIgba);
        } else {
            v2.igba = baseIgba;
        }

        v2.waitableFd = std::move(legacy.waitableFd);

        ALOGW("shim: normal IGBA allocator=%u legacyIgba=%p wrappedIgba=%p fd=%d (dolbyCache=%d)",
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

    auto* wrapper = reinterpret_cast<FilterWrapper*>(thisPtr);

    C2PlatformAllocatorDescV2 v2 = toV2( allocatorParam);

    if (dolby) {
        ALOGW("shim: DOLBY V9 FILTER forwarding allocator=%u wrappedIgba=%p fd=%d to Android17 factory/cache",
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

    C2PlatformAllocatorDescV2 v2 = toV2(allocatorParam);

    if (dolby) {
        ALOGW("shim: DOLBY V9 FREE forwarding allocator=%u wrappedIgba=%p fd=%d to Android17 factory/cache",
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

}  // namespace android
