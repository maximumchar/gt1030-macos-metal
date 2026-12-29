#include "nvpascal_drm_shim.h"
#include "NVPascalUapi.hpp"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <dispatch/dispatch.h>
#include <os/log.h>

extern "C" {
#include <xf86drm.h>
#include <nouveau_drm.h>
#include <nvif/cl0080.h>
#include <nvif/class.h>
#include <nvif/ioctl.h>
}

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char *kRenderNodePath = "/dev/null";
constexpr uint16_t kNvidiaVendorId    = 0x10DE;
constexpr uint16_t kGp108DeviceId     = 0x1D01;
constexpr uint8_t  kGp108RevisionId   = 0xA1;

struct ShimBoInfo {
    uint32_t handle {0};
    uint64_t size {0};
    uint32_t domain {0};
    uint64_t mapHandle {0};
};

struct MappedRegion {
    io_connect_t conn {MACH_PORT_NULL};
    uint32_t     boHandle {0};
    size_t       size {0};
};

struct KernelSyncSlot {
    uint32_t kSyncId {0};
    uint64_t nextVal {0};
    bool     inUse {false};
};

struct ShimDevice;

struct PendingFence {
    std::shared_ptr<ShimDevice> dev;
    size_t                      poolIdx {0};
    uint32_t                kSyncId {0};
    uint64_t                targetVal {0};
    std::mutex              mu;
    std::condition_variable cv;
    bool                    completed {false};
    int                     status {0};
};

struct UserSyncObj {
    uint32_t                       handle {0};
    std::mutex                     mu;
    std::condition_variable        cv;
    uint64_t                       value {0};
    bool                           submitted {false};
    uint64_t                       pendingTargetVal {0};
    std::shared_ptr<PendingFence>  pendingFence;
};

struct ShimChannel {
    uint32_t chanHandle {0};
    uint32_t engine {kNvEngineGr};
    bool     killed {false};
};

struct ShimDevice {
    ~ShimDevice() {
        if (conn != MACH_PORT_NULL) {
            IOServiceClose(conn);
            conn = MACH_PORT_NULL;
        }
    }

    int             fd {-1};
    io_connect_t    conn {MACH_PORT_NULL};
    uint32_t        vmHandle {0};
    NVGetParamOut   params {};

    std::mutex mu;
    std::unordered_map<uint32_t, ShimBoInfo>                    bos;
    std::unordered_map<uint32_t, ShimChannel>                   channels;
    uint32_t                                                    nextSyncHandle {1};
    std::unordered_map<uint32_t, std::shared_ptr<UserSyncObj>>  syncobjs;
    std::vector<KernelSyncSlot>                                 kSyncPool;
};

struct PrimeFdInfo {
    uint32_t boHandle {0};
    uint64_t size {0};
};

// Intentionally leaky heap singletons: during process exit(), XNU/IOKit can
// tear down guarded io_connect_t ports and background threads before
// __cxa_finalize_ranges finishes, triggering EXC_GUARD INVALID_NAME in
// IOServiceClose(). Explicit nvp_drm_close() still releases connections cleanly.
std::mutex                                               &g_globalMu      = *new std::mutex();
std::unordered_map<int, std::shared_ptr<ShimDevice>>     &g_devicesByFd   = *new std::unordered_map<int, std::shared_ptr<ShimDevice>>();
std::unordered_map<uintptr_t, MappedRegion>              &g_mappedRegions = *new std::unordered_map<uintptr_t, MappedRegion>();
std::unordered_map<uint64_t, PrimeFdInfo>                &g_primeByInode  = *new std::unordered_map<uint64_t, PrimeFdInfo>();

int64_t monotonicNowNs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int setErr(int e) {
    errno = e;
    return -e;
}

bool ensureRenderNodeFile() {
    return true;
}

bool serviceExists() {
    const char *names[2] = {"NVPascalAccel", "NVPascalCore"};
    for (const char *name : names) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching(name));
        if (svc != MACH_PORT_NULL) {
            IOObjectRelease(svc);
            return true;
        }
    }
    return false;
}

std::shared_ptr<ShimDevice> lookupDev(int fd) {
    std::lock_guard<std::mutex> lk(g_globalMu);
    auto it = g_devicesByFd.find(fd);
    return (it != g_devicesByFd.end()) ? it->second : nullptr;
}

bool queryKernelParams(io_connect_t conn, NVGetParamOut &out) {
    size_t outSize = sizeof(out);
    IOReturn ret = IOConnectCallStructMethod(conn, kNvUcGetParam, nullptr, 0, &out, &outSize);
    return ret == kIOReturnSuccess;
}

drmDevicePtr buildPciDrmDevice() {
    if (!ensureRenderNodeFile() || !serviceExists()) {
        return nullptr;
    }

    drmDevicePtr d = static_cast<drmDevicePtr>(calloc(1, sizeof(drmDevice)));
    if (!d) {
        return nullptr;
    }

    d->nodes = static_cast<char **>(calloc(DRM_NODE_MAX, sizeof(char *)));
    d->businfo.pci = static_cast<drmPciBusInfoPtr>(calloc(1, sizeof(drmPciBusInfo)));
    d->deviceinfo.pci = static_cast<drmPciDeviceInfoPtr>(calloc(1, sizeof(drmPciDeviceInfo)));
    if (!d->nodes || !d->businfo.pci || !d->deviceinfo.pci) {
        drmFreeDevice(&d);
        return nullptr;
    }

    d->nodes[DRM_NODE_RENDER] = strdup(kRenderNodePath);
    if (!d->nodes[DRM_NODE_RENDER]) {
        drmFreeDevice(&d);
        return nullptr;
    }

    d->available_nodes = (1 << DRM_NODE_RENDER);
    d->bustype         = DRM_BUS_PCI;

    d->businfo.pci->domain = 0;
    d->businfo.pci->bus    = 1;
    d->businfo.pci->dev    = 0;
    d->businfo.pci->func   = 0;

    d->deviceinfo.pci->vendor_id    = kNvidiaVendorId;
    d->deviceinfo.pci->device_id    = kGp108DeviceId;
    d->deviceinfo.pci->subvendor_id = 0;
    d->deviceinfo.pci->subdevice_id = 0;
    d->deviceinfo.pci->revision_id  = kGp108RevisionId;
    return d;
}

bool acquireKernelSyncSlot(ShimDevice *dev, size_t &slotIdx, uint32_t &kSyncId, uint64_t &targetVal) {
    std::lock_guard<std::mutex> lk(dev->mu);
    for (size_t i = 0; i < dev->kSyncPool.size(); ++i) {
        if (!dev->kSyncPool[i].inUse) {
            dev->kSyncPool[i].inUse = true;
            dev->kSyncPool[i].nextVal++;
            slotIdx   = i;
            kSyncId   = dev->kSyncPool[i].kSyncId;
            targetVal = dev->kSyncPool[i].nextVal;
            return true;
        }
    }

    if (dev->kSyncPool.size() >= 32) {
        return false;
    }

    uint64_t initVal = 0;
    uint64_t outVal  = 0;
    uint32_t outCnt  = 1;
    IOReturn ret = IOConnectCallScalarMethod(dev->conn, kNvUcSyncObjCreate,
                                             &initVal, 1, &outVal, &outCnt);
    if (ret != kIOReturnSuccess || outVal == 0) {
        return false;
    }

    KernelSyncSlot slot {};
    slot.kSyncId = static_cast<uint32_t>(outVal);
    slot.nextVal = 1;
    slot.inUse   = true;
    slotIdx = dev->kSyncPool.size();
    dev->kSyncPool.push_back(slot);

    kSyncId   = slot.kSyncId;
    targetVal = 1;
    return true;
}

void releaseKernelSyncSlot(ShimDevice *dev, size_t slotIdx) {
    std::lock_guard<std::mutex> lk(dev->mu);
    if (slotIdx < dev->kSyncPool.size()) {
        dev->kSyncPool[slotIdx].inUse = false;
    }
}

void completeFenceAndNotify(const std::shared_ptr<PendingFence> &fence,
                            std::vector<std::pair<std::shared_ptr<UserSyncObj>, uint64_t>> targets) {
    NVSyncObjWaitIn win {};
    win.syncObjId = fence->kSyncId;
    win.targetVal = fence->targetVal;
    win.timeoutNs = 5000000000ULL;

    NVSyncObjWaitOut wout {};
    size_t woutSize = sizeof(wout);
    IOReturn ret = IOConnectCallStructMethod(fence->dev->conn, kNvUcSyncObjWait,
                                             &win, sizeof(win), &wout, &woutSize);

    int status = 0;
    if (ret != kIOReturnSuccess || wout.waitStatus != 0) {
        status = -ENODEV;
    }

    releaseKernelSyncSlot(fence->dev.get(), fence->poolIdx);

    {
        std::lock_guard<std::mutex> lk(fence->mu);
        fence->status    = status;
        fence->completed = true;
    }
    fence->cv.notify_all();

    for (auto &pair : targets) {
        auto &sobj = pair.first;
        uint64_t sigVal = pair.second;
        std::lock_guard<std::mutex> slk(sobj->mu);
        if (sobj->pendingFence == fence) {
            if (status == 0 && sigVal > sobj->value) {
                sobj->value = sigVal;
            }
            sobj->pendingFence.reset();
        }
        sobj->cv.notify_all();
    }
}

struct FenceCallbackCtx {
    std::shared_ptr<PendingFence> fence;
    std::vector<std::pair<std::shared_ptr<UserSyncObj>, uint64_t>> targets;
};

void fenceCallbackTrampoline(void *raw) {
    std::unique_ptr<FenceCallbackCtx> ctx(static_cast<FenceCallbackCtx *>(raw));
    completeFenceAndNotify(ctx->fence, std::move(ctx->targets));
}

struct TransferCallbackCtx {
    std::shared_ptr<PendingFence> fence;
    std::shared_ptr<UserSyncObj>  dst;
    uint64_t                      dstVal {0};
};

void transferCallbackTrampoline(void *raw) {
    std::unique_ptr<TransferCallbackCtx> ctx(static_cast<TransferCallbackCtx *>(raw));
    {
        std::unique_lock<std::mutex> flk(ctx->fence->mu);
        ctx->fence->cv.wait(flk, [&] { return ctx->fence->completed; });
    }
    {
        std::lock_guard<std::mutex> dlk(ctx->dst->mu);
        if (ctx->dstVal > ctx->dst->value) {
            ctx->dst->value = ctx->dstVal;
        }
        ctx->dst->submitted = true;
    }
    ctx->dst->cv.notify_all();
}

std::shared_ptr<UserSyncObj> getSyncObj(ShimDevice *dev, uint32_t handle) {
    std::lock_guard<std::mutex> lk(dev->mu);
    auto it = dev->syncobjs.find(handle);
    return (it != dev->syncobjs.end()) ? it->second : nullptr;
}

int waitUserSyncObjects(ShimDevice *dev,
                        const uint32_t *handles,
                        const uint64_t *points,
                        uint32_t count,
                        int64_t absTimeoutNs,
                        unsigned flags,
                        uint32_t *firstSignaled) {
    if (count == 0) {
        return 0;
    }

    const bool waitAll       = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
    const bool waitAvailable = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;

    std::vector<std::shared_ptr<UserSyncObj>> objs(count);
    for (uint32_t i = 0; i < count; ++i) {
        objs[i] = getSyncObj(dev, handles[i]);
        if (!objs[i]) {
            return setErr(ENOENT);
        }
    }

    auto checkOne = [&](uint32_t idx, std::shared_ptr<PendingFence> *outFence) -> bool {
        auto &sobj = objs[idx];
        uint64_t target = points ? points[idx] : 1ULL;
        if (target == 0ULL && !waitAvailable) {
            target = 1ULL;
        }

        std::lock_guard<std::mutex> lk(sobj->mu);
        if (waitAvailable) {
            if (sobj->value >= target || (sobj->pendingFence && sobj->pendingTargetVal >= target)) {
                return true;
            }
        } else {
            if (sobj->value >= target) {
                return true;
            }
        }
        if (outFence && sobj->pendingFence) {
            *outFence = sobj->pendingFence;
        }
        return false;
    };

    while (true) {
        uint32_t readyCount = 0;
        uint32_t firstReady = 0;
        std::shared_ptr<PendingFence> fenceToWait;

        for (uint32_t i = 0; i < count; ++i) {
            std::shared_ptr<PendingFence> f;
            if (checkOne(i, &f)) {
                if (readyCount == 0) {
                    firstReady = i;
                }
                readyCount++;
                if (!waitAll) {
                    if (firstSignaled) {
                        *firstSignaled = firstReady;
                    }
                    return 0;
                }
            } else if (!fenceToWait && f) {
                fenceToWait = f;
            }
        }

        if (waitAll && readyCount == count) {
            if (firstSignaled) {
                *firstSignaled = 0;
            }
            return 0;
        }

        int64_t now = monotonicNowNs();
        if (absTimeoutNs <= now) {
            return setErr(ETIME);
        }

        int64_t remNs = absTimeoutNs - now;
        int64_t sliceNs = std::min<int64_t>(remNs, 20000000LL); // 20ms cap for multi-handle changes

        if (fenceToWait) {
            std::unique_lock<std::mutex> flk(fenceToWait->mu);
            if (!fenceToWait->completed) {
                fenceToWait->cv.wait_for(flk, std::chrono::nanoseconds(sliceNs));
            }
            if (fenceToWait->completed && fenceToWait->status != 0) {
                return setErr(ENODEV);
            }
        } else {
            // Wait for CPU signal or submission on the first unready object
            uint32_t idx = 0;
            for (uint32_t i = 0; i < count; ++i) {
                if (!checkOne(i, nullptr)) {
                    idx = i;
                    break;
                }
            }
            std::unique_lock<std::mutex> slk(objs[idx]->mu);
            if ((flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == 0 && !objs[idx]->submitted &&
                !objs[idx]->pendingFence && objs[idx]->value == 0) {
                return setErr(EINVAL);
            }
            objs[idx]->cv.wait_for(slk, std::chrono::nanoseconds(sliceNs));
        }
    }
}

int handleGetParam(ShimDevice *dev, struct drm_nouveau_getparam *gp) {
    if (!gp) {
        return setErr(EINVAL);
    }

    if (gp->param == NOUVEAU_GETPARAM_VRAM_USED) {
        queryKernelParams(dev->conn, dev->params);
    }

    switch (gp->param) {
    case NOUVEAU_GETPARAM_PCI_VENDOR:
        gp->value = kNvidiaVendorId;
        return 0;
    case NOUVEAU_GETPARAM_PCI_DEVICE:
        gp->value = kGp108DeviceId;
        return 0;
    case NOUVEAU_GETPARAM_BUS_TYPE:
        gp->value = 2ULL; // PCIE
        return 0;
    case NOUVEAU_GETPARAM_FB_SIZE:
        gp->value = dev->params.vramTotalBytes;
        return 0;
    case NOUVEAU_GETPARAM_AGP_SIZE:
        gp->value = (4ULL << 30);
        return 0;
    case NOUVEAU_GETPARAM_CHIPSET_ID:
        gp->value = dev->params.chipset;
        return 0;
    case NOUVEAU_GETPARAM_VM_VRAM_BASE:
        gp->value = 0ULL;
        return 0;
    case NOUVEAU_GETPARAM_GRAPH_UNITS:
        gp->value = (static_cast<uint64_t>(dev->params.gpcCount) & 0xFFULL) |
                    ((static_cast<uint64_t>(dev->params.tpcCount) & 0xFFFFULL) << 8);
        return 0;
    case NOUVEAU_GETPARAM_PTIMER_TIME:
        gp->value = static_cast<uint64_t>(monotonicNowNs());
        return 0;
    case NOUVEAU_GETPARAM_HAS_BO_USAGE:
        gp->value = 1ULL;
        return 0;
    case NOUVEAU_GETPARAM_HAS_PAGEFLIP:
        gp->value = 0ULL;
        return 0;
    case NOUVEAU_GETPARAM_EXEC_PUSH_MAX:
        gp->value = NVExecIn::kMaxSegments;
        return 0;
    case NOUVEAU_GETPARAM_VRAM_BAR_SIZE:
        gp->value = 256ULL * 1024ULL * 1024ULL;
        return 0;
    case NOUVEAU_GETPARAM_VRAM_USED: {
        uint64_t used = (dev->params.vramTotalBytes > dev->params.vramFreeBytes)
                            ? (dev->params.vramTotalBytes - dev->params.vramFreeBytes)
                            : (32ULL * 1024ULL * 1024ULL);
        gp->value = (used > 0ULL) ? used : (32ULL * 1024ULL * 1024ULL);
        return 0;
    }
    case NOUVEAU_GETPARAM_HAS_VMA_TILEMODE:
        gp->value = 0ULL;
        return 0;
    default:
        return setErr(EINVAL);
    }
}

int handleNvif(ShimDevice *dev, void *data, unsigned long size) {
    if (!data || size < sizeof(struct nvif_ioctl_v0)) {
        return setErr(EINVAL);
    }

    auto *hdr = static_cast<struct nvif_ioctl_v0 *>(data);
    switch (hdr->type) {
    case NVIF_IOCTL_V0_NEW:
    case NVIF_IOCTL_V0_DEL:
    case NVIF_IOCTL_V0_NOP:
        return 0;

    case NVIF_IOCTL_V0_MTHD: {
        if (size < sizeof(struct nvif_ioctl_v0) + sizeof(struct nvif_ioctl_mthd_v0)) {
            return setErr(EINVAL);
        }
        auto *mthd = reinterpret_cast<struct nvif_ioctl_mthd_v0 *>(hdr->data);
        if (mthd->method == NV_DEVICE_V0_INFO) {
            if (size < sizeof(struct nvif_ioctl_v0) + sizeof(struct nvif_ioctl_mthd_v0) +
                           sizeof(struct nv_device_info_v0)) {
                return setErr(EINVAL);
            }
            auto *info = reinterpret_cast<struct nv_device_info_v0 *>(mthd->data);
            std::memset(info, 0, sizeof(*info));
            info->version  = 0;
            info->platform = NV_DEVICE_INFO_V0_PCIE;
            info->chipset  = static_cast<uint16_t>(dev->params.chipset);
            info->revision = kGp108RevisionId;
            info->family   = NV_DEVICE_INFO_V0_MAXWELL;
            info->ram_size = dev->params.vramTotalBytes;
            info->ram_user = dev->params.vramTotalBytes;
            std::snprintf(info->chip, sizeof(info->chip), "GP108");
            std::snprintf(info->name, sizeof(info->name), "NVIDIA GeForce GT 1030");
            return 0;
        }
        return 0;
    }

    case NVIF_IOCTL_V0_SCLASS: {
        if (size < sizeof(struct nvif_ioctl_v0) + sizeof(struct nvif_ioctl_sclass_v0)) {
            return setErr(EINVAL);
        }
        auto *sc = reinterpret_cast<struct nvif_ioctl_sclass_v0 *>(hdr->data);
        static constexpr int32_t kGp108Classes[] = {
            0x0000C1B5, // PASCAL_DMA_COPY_B
            0x0000902D, // FERMI_TWOD_A
            0x0000C197, // PASCAL_B (3D)
            0x0000C1C0, // PASCAL_COMPUTE_B
            0x0000A140, // KEPLER_INLINE_TO_MEMORY_B
        };
        uint8_t cap = sc->count;
        uint8_t n   = static_cast<uint8_t>(std::min<size_t>(cap, sizeof(kGp108Classes) / sizeof(kGp108Classes[0])));
        sc->count = n;
        for (uint8_t i = 0; i < n; ++i) {
            sc->oclass[i].oclass = kGp108Classes[i];
            sc->oclass[i].minver = 0;
            sc->oclass[i].maxver = 0;
        }
        return 0;
    }

    default:
        return 0;
    }
}

int handleVmInit(ShimDevice *dev, struct drm_nouveau_vm_init *vi) {
    if (!vi) {
        return setErr(EINVAL);
    }
    if (dev->vmHandle != 0) {
        return 0;
    }

    NVVmInitIn in {};
    in.limitBytes = (1ULL << 40);
    NVVmInitOut out {};
    size_t outSize = sizeof(out);
    IOReturn ret = IOConnectCallStructMethod(dev->conn, kNvUcVmInit,
                                             &in, sizeof(in), &out, &outSize);
    if (ret != kIOReturnSuccess || out.vmHandle == 0) {
        return setErr(ENOMEM);
    }

    dev->vmHandle = out.vmHandle;
    return 0;
}

int handleGemNew(ShimDevice *dev, struct drm_nouveau_gem_new *gn) {
    if (!gn) {
        return setErr(EINVAL);
    }

    uint32_t wantVram = (gn->info.domain & NOUVEAU_GEM_DOMAIN_VRAM) != 0;

    NVBoNewIn in {};
    in.sizeBytes  = gn->info.size;
    in.alignBytes = (gn->align < 4096U) ? 4096ULL : gn->align;
    in.flags      = wantVram ? kNvBoFlagVram : kNvBoFlagGart;

    NVBoNewOut out {};
    size_t outSize = sizeof(out);
    IOReturn ret = IOConnectCallStructMethod(dev->conn, kNvUcBoNew,
                                             &in, sizeof(in), &out, &outSize);
    if (ret != kIOReturnSuccess && wantVram) {
        in.flags = kNvBoFlagGart;
        outSize  = sizeof(out);
        ret = IOConnectCallStructMethod(dev->conn, kNvUcBoNew,
                                        &in, sizeof(in), &out, &outSize);
    }
    if (ret != kIOReturnSuccess || out.boHandle == 0) {
        return setErr(ENOMEM);
    }

    ShimBoInfo bo {};
    bo.handle    = out.boHandle;
    bo.size      = out.actualSize;
    bo.domain    = (out.flags & kNvBoFlagVram) ? NOUVEAU_GEM_DOMAIN_VRAM : NOUVEAU_GEM_DOMAIN_GART;
    bo.mapHandle = static_cast<uint64_t>(out.boHandle) << 12;

    {
        std::lock_guard<std::mutex> lk(dev->mu);
        dev->bos[bo.handle] = bo;
    }

    gn->info.handle     = bo.handle;
    gn->info.size       = bo.size;
    gn->info.domain     = bo.domain | NOUVEAU_GEM_DOMAIN_MAPPABLE;
    gn->info.map_handle = bo.mapHandle;
    gn->info.offset     = out.gpuPhysOrBar1Offset;
    return 0;
}

int handleGemInfo(ShimDevice *dev, struct drm_nouveau_gem_info *info) {
    if (!dev || !info || info->handle == 0) {
        return setErr(EINVAL);
    }

    ShimBoInfo bo {};
    {
        std::lock_guard<std::mutex> lk(dev->mu);
        auto it = dev->bos.find(info->handle);
        if (it == dev->bos.end()) {
            return setErr(ENOENT);
        }
        bo = it->second;
    }

    info->handle     = bo.handle;
    info->domain     = bo.domain | NOUVEAU_GEM_DOMAIN_MAPPABLE | NOUVEAU_GEM_DOMAIN_COHERENT;
    info->size       = bo.size;
    info->offset     = 0;
    info->map_handle = bo.mapHandle;
    info->tile_mode  = 0;
    info->tile_flags = 0;
    return 0;
}

int handleVmBind(ShimDevice *dev, struct drm_nouveau_vm_bind *vb) {
    if (!vb || dev->vmHandle == 0) {
        return setErr(EINVAL);
    }

    if (vb->wait_count > 0 && vb->wait_ptr != 0) {
        const auto *waits = reinterpret_cast<const struct drm_nouveau_sync *>(static_cast<uintptr_t>(vb->wait_ptr));
        for (uint32_t i = 0; i < vb->wait_count; ++i) {
            uint64_t pt = (waits[i].flags & DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ) ? waits[i].timeline_value : 1ULL;
            int err = waitUserSyncObjects(dev, &waits[i].handle, &pt, 1, INT64_MAX,
                                          DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr);
            if (err != 0) {
                return err;
            }
        }
    }

    if (vb->op_count > 0 && vb->op_ptr != 0) {
        const auto *ops = reinterpret_cast<const struct drm_nouveau_vm_bind_op *>(static_cast<uintptr_t>(vb->op_ptr));
        for (uint32_t i = 0; i < vb->op_count; ++i) {
            NVVmBindIn in {};
            in.vmHandle  = dev->vmHandle;
            in.gpuVa     = ops[i].addr;
            in.sizeBytes = ops[i].range;

            if (ops[i].op == DRM_NOUVEAU_VM_BIND_OP_MAP) {
                in.boHandle = ops[i].handle;
                in.boOffset = ops[i].bo_offset;
                in.flags    = kNvVmBindOpMap | kNvVmBindWriteable;
                in.pteKind  = static_cast<uint8_t>(ops[i].flags & 0xFFU);
            } else if (ops[i].op == DRM_NOUVEAU_VM_BIND_OP_UNMAP) {
                in.boHandle = 0;
                in.boOffset = 0;
                in.flags    = kNvVmBindOpUnmap;
            } else {
                continue;
            }

            IOReturn ret = IOConnectCallStructMethod(dev->conn, kNvUcVmBind,
                                                     &in, sizeof(in), nullptr, nullptr);
            if (ret != kIOReturnSuccess) {
                return setErr(ENOMEM);
            }
        }
    }

    if (vb->sig_count > 0 && vb->sig_ptr != 0) {
        const auto *sigs = reinterpret_cast<const struct drm_nouveau_sync *>(static_cast<uintptr_t>(vb->sig_ptr));
        for (uint32_t i = 0; i < vb->sig_count; ++i) {
            auto sobj = getSyncObj(dev, sigs[i].handle);
            if (!sobj) {
                return setErr(ENOENT);
            }
            uint64_t val = (sigs[i].flags & DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ) ? sigs[i].timeline_value : 1ULL;
            {
                std::lock_guard<std::mutex> lk(sobj->mu);
                if (val > sobj->value) {
                    sobj->value = val;
                }
                sobj->submitted = true;
            }
            sobj->cv.notify_all();
        }
    }

    return 0;
}

int handleChannelAlloc(ShimDevice *dev, struct drm_nouveau_channel_alloc *ca) {
    if (!ca || dev->vmHandle == 0) {
        return setErr(EINVAL);
    }

    uint32_t eng = 0;
    if (ca->tt_ctxdma_handle == NOUVEAU_FIFO_ENGINE_CE) {
        eng = kNvEngineCe;
    } else if (ca->tt_ctxdma_handle == 0 || ca->tt_ctxdma_handle == NOUVEAU_FIFO_ENGINE_GR) {
        eng = kNvEngineGr;
    } else {
        return setErr(ENODEV);
    }
    NVChannelInitIn in {};
    in.vmHandle = dev->vmHandle;
    in.engine   = eng;

    NVChannelInitOut out {};
    size_t outSize = sizeof(out);
    IOReturn ret = IOConnectCallStructMethod(dev->conn, kNvUcChannelInit,
                                             &in, sizeof(in), &out, &outSize);
    if (ret != kIOReturnSuccess || out.chanHandle == 0) {
        return setErr(ENOSPC);
    }

    ShimChannel ch {};
    ch.chanHandle = out.chanHandle;
    ch.engine     = eng;
    {
        std::lock_guard<std::mutex> lk(dev->mu);
        dev->channels[ch.chanHandle] = ch;
    }

    ca->channel         = static_cast<int32_t>(out.chanHandle);
    ca->pushbuf_domains = NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART;
    return 0;
}

int handleChannelFree(ShimDevice *dev, struct drm_nouveau_channel_free *cf) {
    if (!cf || cf->channel <= 0) {
        return setErr(EINVAL);
    }

    uint32_t chId = static_cast<uint32_t>(cf->channel);
    {
        std::lock_guard<std::mutex> lk(dev->mu);
        dev->channels.erase(chId);
    }

    uint64_t arg = chId;
    IOConnectCallScalarMethod(dev->conn, kNvUcChannelDestroy, &arg, 1, nullptr, nullptr);
    return 0;
}

int handleExec(const std::shared_ptr<ShimDevice> &devPtr, struct drm_nouveau_exec *ex) {
    ShimDevice *dev = devPtr.get();
    if (!dev || !ex || ex->channel == 0) {
        return setErr(EINVAL);
    }

    {
        std::lock_guard<std::mutex> lk(dev->mu);
        auto it = dev->channels.find(ex->channel);
        if (it == dev->channels.end()) {
            return setErr(ENODEV);
        }
        if (it->second.killed) {
            return setErr(ENODEV);
        }
    }

    if (ex->wait_count > 0 && ex->wait_ptr != 0) {
        const auto *waits = reinterpret_cast<const struct drm_nouveau_sync *>(static_cast<uintptr_t>(ex->wait_ptr));
        for (uint32_t i = 0; i < ex->wait_count; ++i) {
            uint64_t pt = (waits[i].flags & DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ) ? waits[i].timeline_value : 1ULL;
            int err = waitUserSyncObjects(dev, &waits[i].handle, &pt, 1, INT64_MAX,
                                          DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr);
            if (err != 0) {
                return err;
            }
        }
    }

    const auto *pushes = reinterpret_cast<const struct drm_nouveau_exec_push *>(static_cast<uintptr_t>(ex->push_ptr));
    const auto *sigs   = reinterpret_cast<const struct drm_nouveau_sync *>(static_cast<uintptr_t>(ex->sig_ptr));

    std::vector<std::pair<std::shared_ptr<UserSyncObj>, uint64_t>> sigTargets;
    if (ex->sig_count > 0 && sigs != nullptr) {
        sigTargets.reserve(ex->sig_count);
        for (uint32_t i = 0; i < ex->sig_count; ++i) {
            auto sobj = getSyncObj(dev, sigs[i].handle);
            if (!sobj) {
                return setErr(ENOENT);
            }
            uint64_t val = (sigs[i].flags & DRM_NOUVEAU_SYNC_TIMELINE_SYNCOBJ) ? sigs[i].timeline_value : 1ULL;
            sigTargets.emplace_back(sobj, val);
        }
    }

    if (ex->push_count == 0) {
        for (auto &pair : sigTargets) {
            std::lock_guard<std::mutex> lk(pair.first->mu);
            if (pair.second > pair.first->value) {
                pair.first->value = pair.second;
            }
            pair.first->submitted = true;
            pair.first->cv.notify_all();
        }
        return 0;
    }

    uint32_t offset = 0;
    while (offset < ex->push_count) {
        uint32_t chunk = std::min<uint32_t>(ex->push_count - offset, NVExecIn::kMaxSegments);
        bool isLast    = (offset + chunk) == ex->push_count;

        NVExecIn in {};
        in.chanHandle   = ex->channel;
        in.segmentCount = chunk;
        for (uint32_t i = 0; i < chunk; ++i) {
            in.segments[i].gpuVa      = pushes[offset + i].va;
            in.segments[i].dwordCount = pushes[offset + i].va_len / 4U;
        }
        in.timeoutMs = 3000U;

        std::shared_ptr<PendingFence> fence;
        if (isLast && !sigTargets.empty()) {
            size_t slotIdx = 0;
            uint32_t kSyncId = 0;
            uint64_t kVal = 0;
            if (!acquireKernelSyncSlot(dev, slotIdx, kSyncId, kVal)) {
                return setErr(ENOMEM);
            }
            fence = std::make_shared<PendingFence>();
            fence->dev       = devPtr;
            fence->poolIdx   = slotIdx;
            fence->kSyncId   = kSyncId;
            fence->targetVal = kVal;

            in.signalSyncId  = kSyncId;
            in.signalSyncVal = kVal;

            for (auto &pair : sigTargets) {
                std::lock_guard<std::mutex> lk(pair.first->mu);
                pair.first->submitted        = true;
                pair.first->pendingTargetVal = pair.second;
                pair.first->pendingFence     = fence;
            }
        }

        NVExecOut out {};
        size_t outSize = sizeof(out);
        IOReturn ret = IOConnectCallStructMethod(dev->conn, kNvUcExec,
                                                 &in, sizeof(in), &out, &outSize);
        if (ret != kIOReturnSuccess) {
            if (fence) {
                releaseKernelSyncSlot(dev, fence->poolIdx);
                std::lock_guard<std::mutex> lk(fence->mu);
                fence->status    = -ENODEV;
                fence->completed = true;
                fence->cv.notify_all();
                for (auto &pair : sigTargets) {
                    std::lock_guard<std::mutex> slk(pair.first->mu);
                    if (pair.first->pendingFence == fence) {
                        pair.first->pendingFence.reset();
                    }
                    pair.first->cv.notify_all();
                }
            }
            std::lock_guard<std::mutex> lk(dev->mu);
            auto it = dev->channels.find(ex->channel);
            if (it != dev->channels.end()) {
                it->second.killed = true;
            }
            return setErr(ENODEV);
        }

        if (fence) {
            auto *ctx = new FenceCallbackCtx{fence, sigTargets};
            dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
                             ctx, &fenceCallbackTrampoline);
        }

        offset += chunk;
    }

    return 0;
}

} // namespace

extern "C" {

int nvp_drm_open(const char *path, int flags) {
    (void)flags;
    ensureRenderNodeFile();
    int fd = ::open(path ? path : kRenderNodePath, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        os_log(OS_LOG_DEFAULT, "NVPascalDrmShim: open(%s) failed pid=%d uid=%u errno=%d",
               path ? path : kRenderNodePath, getpid(), getuid(), errno);
        return -1;
    }

    const char *names[2] = {"NVPascalAccel", "NVPascalCore"};
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t lastKr = KERN_FAILURE;
    for (const char *name : names) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching(name));
        if (svc == MACH_PORT_NULL) {
            continue;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
        lastKr = kr;
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS && conn != MACH_PORT_NULL) {
            break;
        }
        os_log(OS_LOG_DEFAULT, "NVPascalDrmShim: IOServiceOpen(%s) failed pid=%d uid=%u kr=0x%x",
               name, getpid(), getuid(), kr);
        conn = MACH_PORT_NULL;
    }
    if (conn == MACH_PORT_NULL) {
        os_log(OS_LOG_DEFAULT, "NVPascalDrmShim: no service opened pid=%d uid=%u lastKr=0x%x",
               getpid(), getuid(), lastKr);
        ::close(fd);
        errno = EACCES;
        return -1;
    }

    auto dev = std::make_shared<ShimDevice>();
    dev->fd   = fd;
    dev->conn = conn;
    if (!queryKernelParams(conn, dev->params)) {
        os_log(OS_LOG_DEFAULT, "NVPascalDrmShim: queryKernelParams failed pid=%d uid=%u", getpid(), getuid());
        ::close(fd);
        errno = EIO;
        return -1;
    }

    std::lock_guard<std::mutex> lk(g_globalMu);
    g_devicesByFd[fd] = std::move(dev);
    return fd;
}

int nvp_drm_close(int fd) {
    std::shared_ptr<ShimDevice> dev;
    {
        std::lock_guard<std::mutex> lk(g_globalMu);
        auto it = g_devicesByFd.find(fd);
        if (it != g_devicesByFd.end()) {
            dev = std::move(it->second);
            g_devicesByFd.erase(it);
        }
    }
    dev.reset();
    return ::close(fd);
}

void *nvp_drm_mmap(void *addr, size_t len, int prot, int flags, int fd, uint64_t offset) {
    if ((flags & MAP_ANONYMOUS) || fd < 0) {
        if ((flags & MAP_FIXED) && addr) {
            MappedRegion oldReg {};
            bool hadOld = false;
            {
                std::lock_guard<std::mutex> lk(g_globalMu);
                auto it = g_mappedRegions.find(reinterpret_cast<uintptr_t>(addr));
                if (it != g_mappedRegions.end()) {
                    oldReg = it->second;
                    g_mappedRegions.erase(it);
                    hadOld = true;
                }
            }
            if (hadOld) {
                IOConnectUnmapMemory64(oldReg.conn, oldReg.boHandle, mach_task_self(),
                                       reinterpret_cast<mach_vm_address_t>(addr));
            }
        }
        return ::mmap(addr, len, prot, flags, fd, static_cast<off_t>(offset));
    }

    auto dev = lookupDev(fd);
    if (!dev) {
        errno = EBADF;
        return (void *)(intptr_t)-1;
    }

    uint32_t boHandle = static_cast<uint32_t>(offset >> 12);
    mach_vm_address_t mapAddr = (flags & MAP_FIXED) ? reinterpret_cast<mach_vm_address_t>(addr) : 0;
    mach_vm_size_t    mapSize = len;
    IOOptionBits      opts    = (flags & MAP_FIXED) ? kIOMapOverwrite : kIOMapAnywhere;
    kern_return_t kr = IOConnectMapMemory64(dev->conn, boHandle, mach_task_self(),
                                            &mapAddr, &mapSize, opts);
    if (kr != KERN_SUCCESS || mapAddr == 0) {
        errno = ENOMEM;
        return (void *)(intptr_t)-1;
    }

    std::lock_guard<std::mutex> lk(g_globalMu);
    g_mappedRegions[static_cast<uintptr_t>(mapAddr)] = MappedRegion{dev->conn, boHandle, static_cast<size_t>(mapSize)};
    return reinterpret_cast<void *>(static_cast<uintptr_t>(mapAddr));
}

int nvp_drm_munmap(void *addr, size_t len) {
    if (!addr) {
        return 0;
    }

    MappedRegion reg {};
    {
        std::lock_guard<std::mutex> lk(g_globalMu);
        auto it = g_mappedRegions.find(reinterpret_cast<uintptr_t>(addr));
        if (it == g_mappedRegions.end()) {
            return ::munmap(addr, len);
        }
        reg = it->second;
        g_mappedRegions.erase(it);
    }

    IOConnectUnmapMemory64(reg.conn, reg.boHandle, mach_task_self(),
                           reinterpret_cast<mach_vm_address_t>(addr));
    return 0;
}

int drmAvailable(void) {
    return serviceExists() ? 1 : 0;
}

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices) {
    (void)flags;
    if (!serviceExists()) {
        return 0;
    }
    if (!devices || max_devices <= 0) {
        return 1;
    }
    drmDevicePtr d = buildPciDrmDevice();
    if (!d) {
        return 0;
    }
    devices[0] = d;
    return 1;
}

void drmFreeDevices(drmDevicePtr devices[], int count) {
    if (!devices) {
        return;
    }
    for (int i = 0; i < count; ++i) {
        drmFreeDevice(&devices[i]);
    }
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device) {
    (void)flags;
    if (!device || !lookupDev(fd)) {
        return setErr(ENODEV);
    }
    *device = buildPciDrmDevice();
    return *device ? 0 : setErr(ENOMEM);
}

int drmGetDeviceFromDevId(dev_t dev_id, uint32_t flags, drmDevicePtr *device) {
    (void)flags;
    (void)dev_id;
    if (!device) {
        return setErr(EINVAL);
    }
    *device = buildPciDrmDevice();
    return *device ? 0 : setErr(ENODEV);
}

void drmFreeDevice(drmDevicePtr *device) {
    if (!device || !*device) {
        return;
    }
    drmDevicePtr d = *device;
    if (d->nodes) {
        for (int i = 0; i < DRM_NODE_MAX; ++i) {
            free(d->nodes[i]);
        }
        free(d->nodes);
    }
    free(d->businfo.pci);
    free(d->deviceinfo.pci);
    free(d);
    *device = nullptr;
}

drmVersionPtr drmGetVersion(int fd) {
    if (!lookupDev(fd)) {
        errno = EBADF;
        return nullptr;
    }
    drmVersionPtr v = static_cast<drmVersionPtr>(calloc(1, sizeof(drmVersion)));
    if (!v) {
        return nullptr;
    }
    v->version_major      = 1;
    v->version_minor      = 4;
    v->version_patchlevel = 0;
    v->name               = strdup("nouveau");
    v->name_len           = v->name ? static_cast<int>(strlen(v->name)) : 0;
    v->date               = strdup("20261203");
    v->date_len           = v->date ? static_cast<int>(strlen(v->date)) : 0;
    v->desc               = strdup("NVPascalCore GP108 IOKit Shim");
    v->desc_len           = v->desc ? static_cast<int>(strlen(v->desc)) : 0;
    return v;
}

void drmFreeVersion(drmVersionPtr v) {
    if (!v) {
        return;
    }
    free(v->name);
    free(v->date);
    free(v->desc);
    free(v);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    if (!value || !lookupDev(fd)) {
        return setErr(EINVAL);
    }
    switch (capability) {
    case DRM_CAP_SYNCOBJ:
    case DRM_CAP_SYNCOBJ_TIMELINE:
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        *value = 1;
        return 0;
    case DRM_CAP_PRIME:
        *value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
        return 0;
    case DRM_CAP_DUMB_BUFFER:
    case DRM_CAP_ADDFB2_MODIFIERS:
        *value = 0;
        return 0;
    default:
        *value = 0;
        return 0;
    }
}

int drmCommandNone(int fd, unsigned long drmCommandIndex) {
    (void)fd;
    (void)drmCommandIndex;
    return setErr(ENOTSUP);
}

int drmCommandRead(int fd, unsigned long drmCommandIndex, void *data, unsigned long size) {
    return drmCommandWriteRead(fd, drmCommandIndex, data, size);
}

int drmCommandWrite(int fd, unsigned long drmCommandIndex, void *data, unsigned long size) {
    return drmCommandWriteRead(fd, drmCommandIndex, data, size);
}

int drmCommandWriteRead(int fd, unsigned long drmCommandIndex, void *data, unsigned long size) {
    auto dev = lookupDev(fd);
    if (!dev) {
        return setErr(EBADF);
    }

    switch (drmCommandIndex) {
    case DRM_NOUVEAU_GETPARAM:
        return handleGetParam(dev.get(), static_cast<struct drm_nouveau_getparam *>(data));
    case DRM_NOUVEAU_NVIF:
        return handleNvif(dev.get(), data, size);
    case DRM_NOUVEAU_VM_INIT:
        return handleVmInit(dev.get(), static_cast<struct drm_nouveau_vm_init *>(data));
    case DRM_NOUVEAU_VM_BIND:
        return handleVmBind(dev.get(), static_cast<struct drm_nouveau_vm_bind *>(data));
    case DRM_NOUVEAU_GEM_NEW:
        return handleGemNew(dev.get(), static_cast<struct drm_nouveau_gem_new *>(data));
    case DRM_NOUVEAU_GEM_INFO:
        return handleGemInfo(dev.get(), static_cast<struct drm_nouveau_gem_info *>(data));
    case DRM_NOUVEAU_GEM_CPU_PREP:
    case DRM_NOUVEAU_GEM_CPU_FINI:
        return 0;
    case DRM_NOUVEAU_CHANNEL_ALLOC:
        return handleChannelAlloc(dev.get(), static_cast<struct drm_nouveau_channel_alloc *>(data));
    case DRM_NOUVEAU_CHANNEL_FREE:
        return handleChannelFree(dev.get(), static_cast<struct drm_nouveau_channel_free *>(data));
    case DRM_NOUVEAU_EXEC:
        return handleExec(dev, static_cast<struct drm_nouveau_exec *>(data));
    case DRM_NOUVEAU_GEM_PUSHBUF: {
        const auto *pb = static_cast<const struct drm_nouveau_gem_pushbuf *>(data);
        if (!pb) {
            return setErr(EINVAL);
        }
        std::lock_guard<std::mutex> lk(dev->mu);
        auto it = dev->channels.find(pb->channel);
        if (it == dev->channels.end() || it->second.killed) {
            return setErr(ENODEV);
        }
        return 0;
    }
    case DRM_NOUVEAU_GET_ZCULL_INFO:
        return setErr(EINVAL);
    default:
        return setErr(ENOTSUP);
    }
}

int drmIoctl(int fd, unsigned long request, void *arg) {
    (void)fd;
    (void)request;
    (void)arg;
    return setErr(ENOTSUP);
}

int drmCloseBufferHandle(int fd, uint32_t handle) {
    auto dev = lookupDev(fd);
    if (!dev) {
        return setErr(EBADF);
    }
    {
        std::lock_guard<std::mutex> lk(dev->mu);
        dev->bos.erase(handle);
    }
    {
        std::lock_guard<std::mutex> glk(g_globalMu);
        for (auto it = g_primeByInode.begin(); it != g_primeByInode.end();) {
            if (it->second.boHandle == handle) it = g_primeByInode.erase(it);
            else ++it;
        }
    }
    uint64_t arg = handle;
    IOReturn ret = IOConnectCallScalarMethod(dev->conn, kNvUcBoClose, &arg, 1, nullptr, nullptr);
    return (ret == kIOReturnSuccess) ? 0 : setErr(ENOENT);
}

static uint64_t inodeKeyForFd(int fd) {
    struct stat st {};
    if (fstat(fd, &st) != 0) return 0ULL;
    return (static_cast<uint64_t>(static_cast<uint32_t>(st.st_dev)) << 32) ^
           static_cast<uint64_t>(st.st_ino);
}

int nvp_drm_import_iosurface_fd(uint32_t surfaceId,
                                uint64_t *actualSizeOut,
                                uint32_t *rowBytesOut,
                                int *primeFdOut) {
    if (surfaceId == 0 || !primeFdOut) {
        return setErr(EINVAL);
    }
    std::shared_ptr<ShimDevice> dev;
    {
        std::lock_guard<std::mutex> lk(g_globalMu);
        if (!g_devicesByFd.empty()) {
            dev = g_devicesByFd.begin()->second;
        }
    }
    if (!dev) {
        return setErr(ENODEV);
    }

    NVBoImportIOSurfaceIn in {};
    in.surfaceId = surfaceId;
    NVBoImportIOSurfaceOut out {};
    size_t outSize = sizeof(out);
    IOReturn ret = IOConnectCallStructMethod(dev->conn, kNvUcBoImportIOSurface,
                                             &in, sizeof(in), &out, &outSize);
    if (ret != kIOReturnSuccess || out.boHandle == 0 || out.actualSize == 0) {
        return setErr(ENOMEM);
    }

    const char *tmpBase = getenv("TMPDIR");
    if (!tmpBase || !tmpBase[0]) tmpBase = "/private/tmp";
    char pathBuf[512];
    snprintf(pathBuf, sizeof(pathBuf), "%s/nvp_iosurf_XXXXXX", tmpBase);
    int pfd = mkstemp(pathBuf);
    if (pfd < 0) {
        snprintf(pathBuf, sizeof(pathBuf), "/tmp/nvp_iosurf_XXXXXX");
        pfd = mkstemp(pathBuf);
    }
    if (pfd < 0) {
        uint64_t arg = out.boHandle;
        IOConnectCallScalarMethod(dev->conn, kNvUcBoClose, &arg, 1, nullptr, nullptr);
        return setErr(EIO);
    }
    unlink(pathBuf);
    if (ftruncate(pfd, static_cast<off_t>(out.actualSize)) != 0) {
        close(pfd);
        uint64_t arg = out.boHandle;
        IOConnectCallScalarMethod(dev->conn, kNvUcBoClose, &arg, 1, nullptr, nullptr);
        return setErr(EIO);
    }

    uint64_t ikey = inodeKeyForFd(pfd);
    if (ikey == 0ULL) {
        close(pfd);
        uint64_t arg = out.boHandle;
        IOConnectCallScalarMethod(dev->conn, kNvUcBoClose, &arg, 1, nullptr, nullptr);
        return setErr(EIO);
    }
    {
        std::lock_guard<std::mutex> lk(g_globalMu);
        g_primeByInode[ikey] = PrimeFdInfo{out.boHandle, out.actualSize};
    }

    if (actualSizeOut) *actualSizeOut = out.actualSize;
    if (rowBytesOut) *rowBytesOut = out.bytesPerRow;
    *primeFdOut = pfd;
    return 0;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd) {
    (void)flags;
    auto dev = lookupDev(fd);
    if (!dev || !prime_fd) {
        return setErr(EINVAL);
    }
    uint64_t sz = 0;
    {
        std::lock_guard<std::mutex> lk(dev->mu);
        auto it = dev->bos.find(handle);
        if (it == dev->bos.end()) return setErr(ENOENT);
        sz = it->second.size;
    }
    const char *tmpBase = getenv("TMPDIR");
    if (!tmpBase || !tmpBase[0]) tmpBase = "/private/tmp";
    char pathBuf[512];
    snprintf(pathBuf, sizeof(pathBuf), "%s/nvp_prime_XXXXXX", tmpBase);
    int pfd = mkstemp(pathBuf);
    if (pfd < 0) return setErr(EIO);
    unlink(pathBuf);
    if (ftruncate(pfd, static_cast<off_t>(sz ? sz : 4096ULL)) != 0) {
        close(pfd);
        return setErr(EIO);
    }
    uint64_t ikey = inodeKeyForFd(pfd);
    if (ikey != 0ULL) {
        std::lock_guard<std::mutex> lk(g_globalMu);
        g_primeByInode[ikey] = PrimeFdInfo{handle, sz};
    }
    *prime_fd = pfd;
    return 0;
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle) {
    auto dev = lookupDev(fd);
    if (!dev || prime_fd < 0 || !handle) {
        return setErr(EINVAL);
    }
    uint64_t ikey = inodeKeyForFd(prime_fd);
    PrimeFdInfo pinfo {};
    {
        std::lock_guard<std::mutex> lk(g_globalMu);
        auto it = g_primeByInode.find(ikey);
        if (it == g_primeByInode.end()) {
            return setErr(ENOENT);
        }
        pinfo = it->second;
    }
    {
        std::lock_guard<std::mutex> lk(dev->mu);
        ShimBoInfo bo {};
        bo.handle    = pinfo.boHandle;
        bo.size      = pinfo.size;
        bo.domain    = NOUVEAU_GEM_DOMAIN_GART;
        bo.mapHandle = static_cast<uint64_t>(pinfo.boHandle) << 12;
        dev->bos[pinfo.boHandle] = bo;
    }
    *handle = pinfo.boHandle;
    return 0;
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    auto dev = lookupDev(fd);
    if (!dev || !handle) {
        return setErr(EINVAL);
    }

    auto sobj = std::make_shared<UserSyncObj>();
    if (flags & DRM_SYNCOBJ_CREATE_SIGNALED) {
        sobj->value     = 1;
        sobj->submitted = true;
    }

    std::lock_guard<std::mutex> lk(dev->mu);
    uint32_t h = dev->nextSyncHandle++;
    sobj->handle = h;
    dev->syncobjs[h] = sobj;
    *handle = h;
    return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle) {
    auto dev = lookupDev(fd);
    if (!dev) {
        return setErr(EBADF);
    }
    std::lock_guard<std::mutex> lk(dev->mu);
    return (dev->syncobjs.erase(handle) > 0) ? 0 : setErr(ENOENT);
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd) {
    (void)fd;
    (void)handle;
    (void)obj_fd;
    return setErr(ENOTSUP);
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) {
    (void)fd;
    (void)obj_fd;
    (void)handle;
    return setErr(ENOTSUP);
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd) {
    (void)fd;
    (void)handle;
    (void)sync_file_fd;
    return setErr(ENOTSUP);
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd) {
    (void)fd;
    (void)handle;
    (void)sync_file_fd;
    return setErr(ENOTSUP);
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles,
                   int64_t timeout_nsec, unsigned flags,
                   uint32_t *first_signaled) {
    auto dev = lookupDev(fd);
    if (!dev) {
        return setErr(EBADF);
    }
    return waitUserSyncObjects(dev.get(), handles, nullptr, num_handles, timeout_nsec, flags, first_signaled);
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count) {
    auto dev = lookupDev(fd);
    if (!dev || !handles) {
        return setErr(EINVAL);
    }
    for (uint32_t i = 0; i < handle_count; ++i) {
        auto sobj = getSyncObj(dev.get(), handles[i]);
        if (!sobj) {
            return setErr(ENOENT);
        }
        std::lock_guard<std::mutex> lk(sobj->mu);
        sobj->value            = 0;
        sobj->submitted        = false;
        sobj->pendingTargetVal = 0;
        sobj->pendingFence.reset();
    }
    return 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count) {
    auto dev = lookupDev(fd);
    if (!dev || !handles) {
        return setErr(EINVAL);
    }
    for (uint32_t i = 0; i < handle_count; ++i) {
        auto sobj = getSyncObj(dev.get(), handles[i]);
        if (!sobj) {
            return setErr(ENOENT);
        }
        {
            std::lock_guard<std::mutex> lk(sobj->mu);
            sobj->value     = 1;
            sobj->submitted = true;
            sobj->pendingFence.reset();
        }
        sobj->cv.notify_all();
    }
    return 0;
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles,
                             uint64_t *points, uint32_t handle_count) {
    auto dev = lookupDev(fd);
    if (!dev || !handles || !points) {
        return setErr(EINVAL);
    }
    for (uint32_t i = 0; i < handle_count; ++i) {
        auto sobj = getSyncObj(dev.get(), handles[i]);
        if (!sobj) {
            return setErr(ENOENT);
        }
        {
            std::lock_guard<std::mutex> lk(sobj->mu);
            if (points[i] > sobj->value) {
                sobj->value = points[i];
            }
            sobj->submitted = true;
        }
        sobj->cv.notify_all();
    }
    return 0;
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points,
                           unsigned num_handles, int64_t timeout_nsec,
                           unsigned flags, uint32_t *first_signaled) {
    auto dev = lookupDev(fd);
    if (!dev) {
        return setErr(EBADF);
    }
    return waitUserSyncObjects(dev.get(), handles, points, num_handles, timeout_nsec, flags, first_signaled);
}

int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count) {
    return drmSyncobjQuery2(fd, handles, points, handle_count, 0);
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points,
                     uint32_t handle_count, uint32_t flags) {
    auto dev = lookupDev(fd);
    if (!dev || !handles || !points) {
        return setErr(EINVAL);
    }
    for (uint32_t i = 0; i < handle_count; ++i) {
        auto sobj = getSyncObj(dev.get(), handles[i]);
        if (!sobj) {
            return setErr(ENOENT);
        }
        std::lock_guard<std::mutex> lk(sobj->mu);
        if ((flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) && sobj->pendingFence) {
            points[i] = std::max(sobj->value, sobj->pendingTargetVal);
        } else {
            points[i] = sobj->value;
        }
    }
    return 0;
}

int drmSyncobjTransfer(int fd,
                       uint32_t dst_handle, uint64_t dst_point,
                       uint32_t src_handle, uint64_t src_point,
                       uint32_t flags) {
    (void)flags;
    auto dev = lookupDev(fd);
    if (!dev) {
        return setErr(EBADF);
    }
    auto src = getSyncObj(dev.get(), src_handle);
    auto dst = getSyncObj(dev.get(), dst_handle);
    if (!src || !dst) {
        return setErr(ENOENT);
    }

    uint64_t dstVal = dst_point ? dst_point : 1ULL;
    std::shared_ptr<PendingFence> fence;
    uint64_t srcVal = 0;
    {
        std::lock_guard<std::mutex> lk(src->mu);
        srcVal = src->value;
        fence  = src->pendingFence;
    }

    if (fence && (src_point == 0 || srcVal < src_point)) {
        auto *ctx = new TransferCallbackCtx{fence, dst, dstVal};
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
                         ctx, &transferCallbackTrampoline);
    } else {
        {
            std::lock_guard<std::mutex> dlk(dst->mu);
            if (dstVal > dst->value) {
                dst->value = dstVal;
            }
            dst->submitted = true;
        }
        dst->cv.notify_all();
    }
    return 0;
}

int drmGetMagic(int fd, drm_magic_t *magic) {
    (void)fd;
    if (magic) {
        *magic = 0;
    }
    return 0;
}

int drmGetNodeTypeFromDevId(dev_t devid) {
    (void)devid;
    return DRM_NODE_RENDER;
}

int drmGetNodeTypeFromFd(int fd) {
    return lookupDev(fd) ? DRM_NODE_RENDER : setErr(ENODEV);
}

char *drmGetRenderDeviceNameFromFd(int fd) {
    return lookupDev(fd) ? strdup(kRenderNodePath) : nullptr;
}

char *drmGetPrimaryDeviceNameFromFd(int fd) {
    (void)fd;
    return nullptr;
}

char *drmGetDeviceNameFromFd2(int fd) {
    return drmGetRenderDeviceNameFromFd(fd);
}

int drmDevicesEqual(drmDevicePtr a, drmDevicePtr b) {
    if (!a || !b || a->bustype != b->bustype) {
        return 0;
    }
    if (a->bustype == DRM_BUS_PCI && a->businfo.pci && b->businfo.pci) {
        return (a->businfo.pci->domain == b->businfo.pci->domain &&
                a->businfo.pci->bus == b->businfo.pci->bus &&
                a->businfo.pci->dev == b->businfo.pci->dev &&
                a->businfo.pci->func == b->businfo.pci->func) ? 1 : 0;
    }
    return (a == b) ? 1 : 0;
}

} // extern "C"
