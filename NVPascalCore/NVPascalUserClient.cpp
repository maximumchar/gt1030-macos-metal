#include "NVPascalUserClient.hpp"
#include "NVPascalCore.hpp"
#include "NVPascalIOSurfaceABI.hpp"
#include "NVPascalFifo.hpp"
#include "NVPascalGr.hpp"
#include <string.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(NVPascalUserClient, IOUserClient)
OSDefineMetaClassAndStructors(IOAccelPascalUserClient, NVPascalUserClient)

#define NV_UC_LOG(fmt, ...) IOLog("NVPascalCore[UC]: " fmt "\n", ##__VA_ARGS__)

namespace {
constexpr uint64_t kPageSize4K          = 0x1000ULL;
constexpr uint64_t kDefaultClientVmmLim = (1ULL << 40); // 1 TB
constexpr uint64_t kClientFenceGpuVa    = 0xFFF0000000ULL;
} // namespace

IOReturn NVPascalCore::newUserClient(task_t owningTask,
                                     void *securityID,
                                     UInt32 type,
                                     OSDictionary *properties,
                                     IOUserClient **handler) {
    if (!handler) {
        return kIOReturnBadArgument;
    }
    if (!fFifoInitialized) {
        return kIOReturnNotReady;
    }

    NVPascalUserClient *client = OSTypeAlloc(NVPascalUserClient);
    if (!client) {
        return kIOReturnNoMemory;
    }

    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnBadArgument;
    }

    if (!client->attach(this)) {
        client->release();
        return kIOReturnInternalError;
    }

    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnInternalError;
    }

    *handler = client;
    return kIOReturnSuccess;
}

bool NVPascalUserClient::initWithTask(task_t owningTask,
                                      void *securityID,
                                      UInt32 type,
                                      OSDictionary *properties) {
    if (!super::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    fCore         = nullptr;
    fRetainedCore = false;
    fTask         = owningTask;
    fLock         = nullptr;
    fCleanedUp    = false;
    return true;
}

bool NVPascalUserClient::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }

    fCore = fPendingCore ? fPendingCore : OSDynamicCast(NVPascalCore, provider);
    if (!fCore) {
        return false;
    }
    if (fPendingCore && fCore != provider) {
        fCore->retain();
        fRetainedCore = true;
    }
    fPendingCore = nullptr;

    fLock = IOLockAlloc();
    if (!fLock) {
        return false;
    }

    NV_UC_LOG("opened user client for task=%p", fTask);
    return true;
}

void NVPascalUserClient::cleanupClientResources() {
    if (!fLock || !fCore) {
        return;
    }

    IOLockLock(fLock);
    if (fCleanedUp) {
        IOLockUnlock(fLock);
        return;
    }
    fCleanedUp = true;

    NVPascalFifo &fifo = fCore->getFifo();

    // 1. Preempt & destroy all channels owned by this client
    for (uint32_t i = 1U; i < kMaxClientChannels; ++i) {
        if (fChannels[i].active) {
            uint32_t hwCid = fChannels[i].hwChanId;
            uint32_t vmH   = fChannels[i].vmHandle;
            fChannels[i]   = {};
            fifo.destroyChannel(*fCore, hwCid);
            if (vmH > 0U && vmH < kMaxClientVms && fVms[vmH].refCount > 0U) {
                --fVms[vmH].refCount;
            }
        }
    }

    // 2. Destroy owned timeline syncobjs
    for (uint32_t i = 0U; i < kMaxClientSyncObjs; ++i) {
        if (fOwnedSyncObjs[i] != 0U) {
            fifo.destroySyncObj(fOwnedSyncObjs[i]);
            fOwnedSyncObjs[i] = 0U;
        }
    }

    // 3. Tear down per-client GMMU page tables and fence GART buffers
    for (uint32_t i = 1U; i < kMaxClientVms; ++i) {
        if (fVms[i].active) {
            fVms[i].vmm.destroy(*fCore);
            fVms[i].fenceGart.destroy();
            fVms[i] = {};
        }
    }

    // 4. Unmap BAR1 & free all VRAM/GART BOs
    NVBar1Manager &bar1 = fCore->getBar1Manager();
    for (uint32_t i = 1U; i < kMaxClientBos; ++i) {
        if (fBos[i].active) {
            if (fBos[i].flags & kNvBoFlagVram) {
                if (fBos[i].bar1Mapped && fBos[i].sizeBytes > 0ULL) {
                    bar1.unmapVram(*fCore, fBos[i].bar1Offset, fBos[i].sizeBytes);
                    fBos[i].bar1Mapped = false;
                }
                if (fBos[i].vramPhys != 0ULL) {
                    fCore->vramFree(fBos[i].vramPhys, fBos[i].sizeBytes);
                }
            } else {
                fBos[i].gart.destroy();
            }
            fBos[i] = {};
        }
    }

    IOLockUnlock(fLock);
}

IOReturn NVPascalUserClient::clientClose() {
    NV_UC_LOG("closing user client for task=%p", fTask);
    cleanupClientResources();
    terminate();
    return kIOReturnSuccess;
}

void NVPascalUserClient::stop(IOService *provider) {
    cleanupClientResources();
    super::stop(provider);
}

void NVPascalUserClient::free() {
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    if (fRetainedCore && fCore) {
        fCore->release();
    }
    fRetainedCore = false;
    fCore         = nullptr;
    fPendingCore  = nullptr;
    fTask         = nullptr;
    super::free();
}

IOReturn NVPascalUserClient::clientMemoryForType(UInt32 type,
                                                   IOOptionBits *options,
                                                   IOMemoryDescriptor **memory) {
    if (!options || !memory || !fLock || !fCore) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (type == 0U || type >= kMaxClientBos || !fBos[type].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }

    ClientBo &bo = fBos[type];
    IOMemoryDescriptor *desc = nullptr;
    IOOptionBits mapOpts = 0;

    if (bo.flags & kNvBoFlagVram) {
        if (!bo.bar1Mapped) {
            uint64_t bar1Off = 0ULL;
            if (!fCore->getBar1Manager().mapVram(*fCore, bo.vramPhys, bo.sizeBytes, bar1Off)) {
                IOLockUnlock(fLock);
                return kIOReturnNoSpace;
            }
            bo.bar1Offset = bar1Off;
            bo.bar1Mapped = true;
        }
        desc    = fCore->getBar1Manager().createUserMappingDescriptor(bo.bar1Offset, bo.sizeBytes);
        mapOpts = kIOMapWriteCombineCache;
    } else if (bo.gart.mem) {
        bo.gart.mem->retain();
        desc    = bo.gart.mem;
        mapOpts = 0;
    }

    IOLockUnlock(fLock);

    if (!desc) {
        return kIOReturnNoMemory;
    }

    *options = mapOpts;
    *memory  = desc;
    return kIOReturnSuccess;
}

bool NVPascalUserClient::ownsSyncObjLocked(uint32_t syncObjId) const {
    if (syncObjId == 0U) {
        return false;
    }
    for (uint32_t i = 0U; i < kMaxClientSyncObjs; ++i) {
        if (fOwnedSyncObjs[i] == syncObjId) {
            return true;
        }
    }
    return false;
}

void NVPascalUserClient::removeOwnedSyncObjLocked(uint32_t syncObjId) {
    for (uint32_t i = 0U; i < kMaxClientSyncObjs; ++i) {
        if (fOwnedSyncObjs[i] == syncObjId) {
            fOwnedSyncObjs[i] = 0U;
        }
    }
}

IOReturn NVPascalUserClient::externalMethod(uint32_t selector,
                                            IOExternalMethodArguments *arguments,
                                            IOExternalMethodDispatch *,
                                            OSObject *,
                                            void *) {
    if (!arguments || !fCore || !fLock) {
        return kIOReturnBadArgument;
    }

    switch (selector) {
    case kNvUcGetParam:       return extGetParam(arguments);
    case kNvUcBoNew:          return extBoNew(arguments);
    case kNvUcBoClose:        return extBoClose(arguments);
    case kNvUcVmInit:         return extVmInit(arguments);
    case kNvUcVmDestroy:      return extVmDestroy(arguments);
    case kNvUcVmBind:         return extVmBind(arguments);
    case kNvUcChannelInit:    return extChannelInit(arguments);
    case kNvUcChannelDestroy: return extChannelDestroy(arguments);
    case kNvUcExec:           return extExec(arguments);
    case kNvUcSyncObjCreate:  return extSyncObjCreate(arguments);
    case kNvUcSyncObjWait:    return extSyncObjWait(arguments);
    case kNvUcSyncObjSignal:  return extSyncObjSignal(arguments);
    case kNvUcSyncObjQuery:   return extSyncObjQuery(arguments);
    case kNvUcSyncObjDestroy: return extSyncObjDestroy(arguments);
    case kNvUcRegRead:        return extRegRead(arguments);
    case kNvUcPhase4Try:      return extPhase4Try(arguments);
    case kNvUcVbiosRead:         return extVbiosRead(arguments);
    case kNvUcBoImportIOSurface: return extBoImportIOSurface(arguments);
    case kNvUcPmuRpc:            return extPmuRpc(arguments);
    case kNvUcSuperSurfRw:       return extSuperSurfRw(arguments);
    case kNvUcPmuCmd:            return extPmuCmd(arguments);
    default:                     return kIOReturnUnsupported;
    }
}

IOReturn NVPascalUserClient::extGetParam(IOExternalMethodArguments *args) {
    if (!args->structureOutput || args->structureOutputSize < sizeof(NVGetParamOut)) {
        return kIOReturnBadArgument;
    }

    const NVPascalGrState &gr   = fCore->getGrState();
    const NVPascalFifo    &fifo = fCore->getFifo();

    NVGetParamOut out {};
    out.chipset        = fCore->getChipset();
    out.gpcCount       = gr.gpcNr;
    out.tpcCount       = gr.tpcTotal;
    out.ceCount        = fCore->getCeCount();
    out.goldenCtxSize  = fifo.goldenCtxSize;
    out.numRunqs       = fifo.numRunqs;
    out.numChids       = fifo.numChids;
    out.vramTotalBytes = fCore->getVramSizeBytes();
    out.vramFreeBytes  = fCore->vramAvailableBytes();
    out.irqCount       = fifo.irqCount;
    out.faultCount     = fifo.faultCount;
    out.tdrCount       = fifo.tdrCount;

    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extBoNew(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVBoNewIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVBoNewOut)) {
        return kIOReturnBadArgument;
    }

    NVBoNewIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    if (in.sizeBytes == 0ULL) {
        return kIOReturnBadArgument;
    }

    bool isVram = (in.flags & kNvBoFlagVram) != 0U;
    bool isGart = (in.flags & kNvBoFlagGart) != 0U;
    if (isVram == isGart) {
        return kIOReturnBadArgument;
    }

    uint64_t alignedSize = (in.sizeBytes + 4095ULL) & ~4095ULL;
    uint64_t align       = (in.alignBytes < kPageSize4K) ? kPageSize4K : in.alignBytes;

    IOLockLock(fLock);
    uint32_t slot = 0U;
    for (uint32_t i = 1U; i < kMaxClientBos; ++i) {
        if (!fBos[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == 0U) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }
    fBos[slot].active = true;
    IOLockUnlock(fLock);

    ClientBo newBo {};
    newBo.active    = true;
    newBo.flags     = in.flags;
    newBo.sizeBytes = alignedSize;

    if (isVram) {
        constexpr uint64_t kVramReserveBytes = 32ULL * 1024ULL * 1024ULL;
        const uint64_t avail = fCore->vramAvailableBytes();
        if (avail >= alignedSize + kVramReserveBytes) {
            newBo.vramPhys = fCore->vramAlloc(alignedSize, align, true);
        }
        newBo.bar1Offset = 0ULL;
        newBo.bar1Mapped = false;
        if (newBo.vramPhys == 0ULL) {
            // Transparently spill over to coherent GART when VRAM is full,
            // fragmented, or below the 32 MB reserve.
            newBo.flags = (in.flags & ~kNvBoFlagVram) | kNvBoFlagGart;
            if (!newBo.gart.init(static_cast<size_t>(alignedSize), true)) {
                IOLockLock(fLock);
                fBos[slot] = {};
                IOLockUnlock(fLock);
                return kIOReturnNoMemory;
            }
        }
    } else {
        if (!newBo.gart.init(static_cast<size_t>(alignedSize), true)) {
            IOLockLock(fLock);
            fBos[slot] = {};
            IOLockUnlock(fLock);
            return kIOReturnNoMemory;
        }
    }

    IOLockLock(fLock);
    fBos[slot] = newBo;
    IOLockUnlock(fLock);

    NVBoNewOut out {};
    out.boHandle            = slot;
    out.flags               = newBo.flags;
    out.actualSize          = alignedSize;
    out.gpuPhysOrBar1Offset = 0ULL;

    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extBoClose(IOExternalMethodArguments *args) {
    if (args->scalarInputCount < 1U || !args->scalarInput) {
        return kIOReturnBadArgument;
    }

    uint32_t boHandle = static_cast<uint32_t>(args->scalarInput[0]);
    if (boHandle == 0U || boHandle >= kMaxClientBos) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (!fBos[boHandle].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    ClientBo bo    = fBos[boHandle];
    fBos[boHandle] = {};
    IOLockUnlock(fLock);

    if (bo.flags & kNvBoFlagVram) {
        if (bo.bar1Mapped && bo.sizeBytes > 0ULL) {
            fCore->getBar1Manager().unmapVram(*fCore, bo.bar1Offset, bo.sizeBytes);
        }
        if (bo.vramPhys != 0ULL) {
            fCore->vramFree(bo.vramPhys, bo.sizeBytes);
        }
    } else {
        bo.gart.destroy();
    }
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extVmInit(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVVmInitIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVVmInitOut)) {
        return kIOReturnBadArgument;
    }

    NVVmInitIn in {};
    bcopy(args->structureInput, &in, sizeof(in));
    uint64_t limit = (in.limitBytes == 0ULL) ? kDefaultClientVmmLim : in.limitBytes;
    if (limit > kDefaultClientVmmLim) {
        limit = kDefaultClientVmmLim;
    }

    IOLockLock(fLock);
    uint32_t slot = 0U;
    for (uint32_t i = 1U; i < kMaxClientVms; ++i) {
        if (!fVms[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == 0U) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }
    fVms[slot].active = true;
    IOLockUnlock(fLock);

    ClientVm newVm {};
    newVm.active     = true;
    newVm.refCount   = 0U;
    newVm.fenceGpuVa = kClientFenceGpuVa;

    if (!newVm.vmm.init(*fCore, limit, false) ||
        !newVm.fenceGart.init(kPageSize4K, true) ||
        !newVm.vmm.mapGart4K(*fCore, kClientFenceGpuVa, newVm.fenceGart, 0ULL, kPageSize4K, true, false, true)) {
        newVm.vmm.destroy(*fCore);
        newVm.fenceGart.destroy();
        IOLockLock(fLock);
        fVms[slot] = {};
        IOLockUnlock(fLock);
        return kIOReturnNoMemory;
    }

    IOLockLock(fLock);
    fVms[slot] = newVm;
    IOLockUnlock(fLock);

    NVVmInitOut out {};
    out.vmHandle        = slot;
    out.reservedFenceVa = kClientFenceGpuVa;
    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extVmDestroy(IOExternalMethodArguments *args) {
    if (args->scalarInputCount < 1U || !args->scalarInput) {
        return kIOReturnBadArgument;
    }

    uint32_t vmHandle = static_cast<uint32_t>(args->scalarInput[0]);
    if (vmHandle == 0U || vmHandle >= kMaxClientVms) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (!fVms[vmHandle].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    if (fVms[vmHandle].refCount != 0U) {
        IOLockUnlock(fLock);
        return kIOReturnBusy;
    }
    ClientVm vm    = fVms[vmHandle];
    fVms[vmHandle] = {};
    IOLockUnlock(fLock);

    vm.vmm.destroy(*fCore);
    vm.fenceGart.destroy();
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extVmBind(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVVmBindIn)) {
        return kIOReturnBadArgument;
    }

    NVVmBindIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    uint32_t op        = in.flags & kNvVmBindOpMask;
    bool     writeable = (in.flags & kNvVmBindWriteable) != 0U;

    if (in.vmHandle == 0U || in.vmHandle >= kMaxClientVms ||
        in.sizeBytes == 0ULL || (in.sizeBytes & 0xFFFULL) != 0ULL ||
        (in.gpuVa & 0xFFFULL) != 0ULL || (in.boOffset & 0xFFFULL) != 0ULL ||
        (in.gpuVa + in.sizeBytes) > kClientFenceGpuVa) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (!fVms[in.vmHandle].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }

    ClientVm &vm = fVms[in.vmHandle];
    bool ok = false;

    if (op == kNvVmBindOpUnmap) {
        ok = vm.vmm.unmap4K(*fCore, in.gpuVa, in.sizeBytes, true);
    } else if (op == kNvVmBindOpMap) {
        if (in.boHandle == 0U || in.boHandle >= kMaxClientBos || !fBos[in.boHandle].active) {
            IOLockUnlock(fLock);
            return kIOReturnNotFound;
        }
        const ClientBo &bo = fBos[in.boHandle];
        if ((in.boOffset + in.sizeBytes) > bo.sizeBytes) {
            IOLockUnlock(fLock);
            return kIOReturnBadArgument;
        }
        if (bo.flags & kNvBoFlagVram) {
            ok = vm.vmm.mapContiguous4K(*fCore,
                                        in.gpuVa,
                                        bo.vramPhys + in.boOffset,
                                        in.sizeBytes,
                                        0U,
                                        writeable,
                                        false,
                                        true,
                                        in.pteKind);
        } else {
            ok = vm.vmm.mapGart4K(*fCore,
                                  in.gpuVa,
                                  bo.gart,
                                  in.boOffset,
                                  in.sizeBytes,
                                  writeable,
                                  false,
                                  true,
                                  in.pteKind);
        }
    } else {
        IOLockUnlock(fLock);
        return kIOReturnBadArgument;
    }

    IOLockUnlock(fLock);
    return ok ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn NVPascalUserClient::extChannelInit(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVChannelInitIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVChannelInitOut)) {
        return kIOReturnBadArgument;
    }

    NVChannelInitIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    if (in.vmHandle == 0U || in.vmHandle >= kMaxClientVms ||
        (in.engine != kNvEngineGr && in.engine != kNvEngineCe)) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (!fVms[in.vmHandle].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }

    uint32_t slot = 0U;
    for (uint32_t i = 1U; i < kMaxClientChannels; ++i) {
        if (!fChannels[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == 0U) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }

    fChannels[slot].active   = true;
    fChannels[slot].vmHandle = in.vmHandle;
    ++fVms[in.vmHandle].refCount;

    ClientVm &vm = fVms[in.vmHandle];
    uint32_t hwChanId = UINT32_MAX;
    bool ok = fCore->getFifo().createChannel(*fCore,
                                             vm.vmm,
                                             vm.fenceGart,
                                             vm.fenceGpuVa,
                                             in.engine == kNvEngineGr,
                                             false,
                                             hwChanId);
    if (!ok) {
        --fVms[in.vmHandle].refCount;
        fChannels[slot] = {};
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }

    fChannels[slot].hwChanId = hwChanId;
    IOLockUnlock(fLock);

    NVChannelInitOut out {};
    out.chanHandle = slot;
    out.hwChanId   = hwChanId;
    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extChannelDestroy(IOExternalMethodArguments *args) {
    if (args->scalarInputCount < 1U || !args->scalarInput) {
        return kIOReturnBadArgument;
    }

    uint32_t chanHandle = static_cast<uint32_t>(args->scalarInput[0]);
    if (chanHandle == 0U || chanHandle >= kMaxClientChannels) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (!fChannels[chanHandle].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    uint32_t hwCid = fChannels[chanHandle].hwChanId;
    uint32_t vmH   = fChannels[chanHandle].vmHandle;
    fChannels[chanHandle] = {};
    if (vmH > 0U && vmH < kMaxClientVms && fVms[vmH].refCount > 0U) {
        --fVms[vmH].refCount;
    }
    IOLockUnlock(fLock);

    fCore->getFifo().destroyChannel(*fCore, hwCid);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extExec(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVExecIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVExecOut)) {
        return kIOReturnBadArgument;
    }

    NVExecIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    if (in.chanHandle == 0U || in.chanHandle >= kMaxClientChannels ||
        in.segmentCount == 0U || in.segmentCount > NVExecIn::kMaxSegments ||
        in.waitCount > NVExecIn::kMaxWaits) {
        return kIOReturnBadArgument;
    }

    IOLockLock(fLock);
    if (!fChannels[in.chanHandle].active) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    if (in.signalSyncId != 0U && !ownsSyncObjLocked(in.signalSyncId)) {
        IOLockUnlock(fLock);
        return kIOReturnBadArgument;
    }
    for (uint32_t w = 0U; w < in.waitCount; ++w) {
        if (!ownsSyncObjLocked(in.waitSyncIds[w])) {
            IOLockUnlock(fLock);
            return kIOReturnBadArgument;
        }
    }
    uint32_t hwChanId = fChannels[in.chanHandle].hwChanId;
    IOLockUnlock(fLock);

    NVPascalFifo &fifo = fCore->getFifo();
    uint64_t waitTimeoutNs = (in.timeoutMs == 0U) ? 2000000000ULL
                                                  : (static_cast<uint64_t>(in.timeoutMs) * 1000000ULL);
    for (uint32_t w = 0U; w < in.waitCount; ++w) {
        IOReturn wr = fifo.waitSyncObj(*fCore, in.waitSyncIds[w], in.waitSyncVals[w], waitTimeoutNs);
        if (wr != kIOReturnSuccess) {
            return wr;
        }
    }

    NVGpuPushSegment segs[NVExecIn::kMaxSegments] {};
    for (uint32_t s = 0U; s < in.segmentCount; ++s) {
        if ((in.segments[s].gpuVa & 0x3ULL) != 0ULL) {
            return kIOReturnBadArgument;
        }
        segs[s].gpuVa      = in.segments[s].gpuVa;
        segs[s].dwordCount = in.segments[s].dwordCount;
    }

    uint64_t fenceSeq = 0ULL;
    bool ok = fifo.submitExec(*fCore,
                              hwChanId,
                              segs,
                              in.segmentCount,
                              nullptr,
                              nullptr,
                              0U,
                              in.signalSyncId,
                              in.signalSyncVal,
                              in.timeoutMs,
                              fenceSeq);
    if (!ok) {
        return kIOReturnIOError;
    }

    NVExecOut out {};
    out.fenceSeq = fenceSeq;
    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extSyncObjCreate(IOExternalMethodArguments *args) {
    if (!args->scalarOutput || args->scalarOutputCount < 1U) {
        return kIOReturnBadArgument;
    }

    uint64_t initVal = (args->scalarInput && args->scalarInputCount >= 1U) ? args->scalarInput[0] : 0ULL;

    IOLockLock(fLock);
    uint32_t freeIdx = UINT32_MAX;
    for (uint32_t i = 0U; i < kMaxClientSyncObjs; ++i) {
        if (fOwnedSyncObjs[i] == 0U) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx == UINT32_MAX) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }

    uint32_t syncId = 0U;
    if (!fCore->getFifo().createSyncObj(initVal, syncId)) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }

    fOwnedSyncObjs[freeIdx] = syncId;
    IOLockUnlock(fLock);

    args->scalarOutput[0]   = syncId;
    args->scalarOutputCount = 1U;
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extSyncObjWait(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVSyncObjWaitIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVSyncObjWaitOut)) {
        return kIOReturnBadArgument;
    }

    NVSyncObjWaitIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    IOLockLock(fLock);
    bool owned = ownsSyncObjLocked(in.syncObjId);
    IOLockUnlock(fLock);
    if (!owned) {
        return kIOReturnNotFound;
    }

    NVPascalFifo &fifo = fCore->getFifo();
    IOReturn waitRet = fifo.waitSyncObj(*fCore, in.syncObjId, in.targetVal, in.timeoutNs);

    uint64_t curVal = 0ULL;
    fifo.querySyncObj(in.syncObjId, curVal, nullptr);

    NVSyncObjWaitOut out {};
    out.currentVal = curVal;
    out.waitStatus = waitRet;
    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extSyncObjSignal(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVSyncObjSignalIn)) {
        return kIOReturnBadArgument;
    }

    NVSyncObjSignalIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    IOLockLock(fLock);
    bool owned = ownsSyncObjLocked(in.syncObjId);
    IOLockUnlock(fLock);
    if (!owned) {
        return kIOReturnNotFound;
    }

    return fCore->getFifo().signalSyncObj(in.syncObjId, in.value, kIOReturnSuccess)
               ? kIOReturnSuccess
               : kIOReturnNotFound;
}

IOReturn NVPascalUserClient::extSyncObjQuery(IOExternalMethodArguments *args) {
    if (!args->scalarInput || args->scalarInputCount < 1U ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVSyncObjQueryOut)) {
        return kIOReturnBadArgument;
    }

    uint32_t syncId = static_cast<uint32_t>(args->scalarInput[0]);

    IOLockLock(fLock);
    bool owned = ownsSyncObjLocked(syncId);
    IOLockUnlock(fLock);
    if (!owned) {
        return kIOReturnNotFound;
    }

    uint64_t curVal = 0ULL;
    IOReturn lastErr = kIOReturnSuccess;
    if (!fCore->getFifo().querySyncObj(syncId, curVal, &lastErr)) {
        return kIOReturnNotFound;
    }

    NVSyncObjQueryOut out {};
    out.currentVal = curVal;
    out.lastError  = lastErr;
    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extSyncObjDestroy(IOExternalMethodArguments *args) {
    if (!args->scalarInput || args->scalarInputCount < 1U) {
        return kIOReturnBadArgument;
    }

    uint32_t syncId = static_cast<uint32_t>(args->scalarInput[0]);

    IOLockLock(fLock);
    if (!ownsSyncObjLocked(syncId)) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    removeOwnedSyncObjLocked(syncId);
    IOLockUnlock(fLock);

    fCore->getFifo().destroySyncObj(syncId);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extRegRead(IOExternalMethodArguments *args) {
    if (!args->scalarInput || args->scalarInputCount < 1U ||
        !args->scalarOutput || args->scalarOutputCount < 1U) {
        return kIOReturnBadArgument;
    }

    uint32_t offset = static_cast<uint32_t>(args->scalarInput[0]);
    if ((offset & 0x3U) != 0U) {
        return kIOReturnBadArgument;
    }

    bool allowed = (offset <= 0x00001FFCU) ||
                   (offset >= 0x00002000U && offset <= 0x00002FFCU) ||
                   (offset >= 0x0000D000U && offset <= 0x0000FFFCU) ||
                   (offset >= 0x00020000U && offset <= 0x00022FFCU) ||
                   (offset >= 0x00070000U && offset <= 0x00070FFCU) ||
                   (offset >= 0x00088000U && offset <= 0x0008FFFCU) ||
                   (offset >= 0x00100000U && offset <= 0x0010FFFCU) ||
                   (offset >= 0x00120000U && offset <= 0x00123FFCU) ||
                   (offset >= 0x00130000U && offset <= 0x0013FFFCU) ||
                   (offset >= 0x00400600U && offset <= 0x004007FCU) ||
                   (offset >= 0x00610000U && offset <= 0x0069FFFCU);
    if (!allowed) {
        return kIOReturnNotPrivileged;
    }

    args->scalarOutput[0] = fCore->regRead32(offset);
    args->scalarOutputCount = 1U;
    return kIOReturnSuccess;
}

namespace {

uint8_t findPcieCapInSpace(IOPCIDevice *dev, IOPCIAddressSpace space) {
    if (!dev) {
        return 0U;
    }
    IOPCIAddressSpace s = space;
    s.s.registerNum = 0U;
    uint32_t id = dev->configRead32(s, kIOPCIConfigVendorID);
    if (id == 0xFFFFFFFFU || id == 0U) {
        return 0U;
    }
    uint16_t status = dev->configRead16(s, kIOPCIConfigStatus);
    if ((status & 0x0010U) == 0U) {
        return 0U;
    }
    uint8_t ptr = static_cast<uint8_t>(dev->configRead8(s, kIOPCIConfigCapabilitiesPtr) & 0xFCU);
    for (uint32_t i = 0U; i < 48U && ptr >= 0x40U; ++i) {
        uint16_t hdr = dev->configRead16(s, ptr);
        if ((hdr & 0xFFU) == kIOPCIPCIExpressCapability) {
            return ptr;
        }
        ptr = static_cast<uint8_t>((hdr >> 8U) & 0xFCU);
    }
    return 0U;
}

} // namespace

IOReturn NVPascalUserClient::extPhase4Try(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVPhase4TryIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVPhase4TryOut)) {
        return kIOReturnBadArgument;
    }

    NVPhase4TryIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    NVPhase4TryOut out {};
    IOPCIDevice *gpuPci = fCore->getPciDevice();
    if (!gpuPci) {
        return kIOReturnNotReady;
    }

    IOPCIAddressSpace gpuSpace = gpuPci->space;
    gpuSpace.s.registerNum = 0U;

    IOPCIAddressSpace hdaSpace = gpuSpace;
    hdaSpace.s.functionNum = 1U;
    hdaSpace.s.registerNum = 0U;

    IOPCIAddressSpace rpSpace {};
    bool foundRp = false;
    IORegistryEntry *cur = gpuPci->getParentEntry(gIOServicePlane);
    while (cur) {
        if (IOPCIDevice *anc = OSDynamicCast(IOPCIDevice, cur)) {
            rpSpace = anc->space;
            rpSpace.s.registerNum = 0U;
            foundRp = true;
            break;
        }
        cur = cur->getParentEntry(gIOServicePlane);
    }

    uint8_t gpuCap = 0U;
    gpuPci->findPCICapability(kIOPCIPCIExpressCapability, &gpuCap);
    uint8_t hdaCap = findPcieCapInSpace(gpuPci, hdaSpace);
    uint8_t rpCap  = foundRp ? findPcieCapInSpace(gpuPci, rpSpace) : 0U;

    out.gpuCapOff = gpuCap;
    out.hdaCapOff = hdaCap;
    out.rpCapOff  = rpCap;

    if (gpuCap != 0U) {
        out.gpuLinkCap        = gpuPci->configRead32(gpuSpace, static_cast<UInt8>(gpuCap + 0x0CU));
        out.gpuLinkCtlBefore  = gpuPci->configRead16(gpuSpace, static_cast<UInt8>(gpuCap + 0x10U));
        out.gpuLinkStaBefore  = gpuPci->configRead16(gpuSpace, static_cast<UInt8>(gpuCap + 0x12U));
        out.gpuLinkCtl2Before = gpuPci->configRead16(gpuSpace, static_cast<UInt8>(gpuCap + 0x30U));
    }
    if (hdaCap != 0U) {
        out.hdaLinkSta  = gpuPci->configRead16(hdaSpace, static_cast<UInt8>(hdaCap + 0x12U));
        out.hdaLinkCtl2 = gpuPci->configRead16(hdaSpace, static_cast<UInt8>(hdaCap + 0x30U));
    }
    if (rpCap != 0U) {
        out.rpLinkCap        = gpuPci->configRead32(rpSpace, static_cast<UInt8>(rpCap + 0x0CU));
        out.rpLinkCtlBefore  = gpuPci->configRead16(rpSpace, static_cast<UInt8>(rpCap + 0x10U));
        out.rpLinkStaBefore  = gpuPci->configRead16(rpSpace, static_cast<UInt8>(rpCap + 0x12U));
        out.rpLinkCtl2Before = gpuPci->configRead16(rpSpace, static_cast<UInt8>(rpCap + 0x30U));
    }

    out.rpLinkCtlAfter   = out.rpLinkCtlBefore;
    out.rpLinkStaAfter   = out.rpLinkStaBefore;
    out.rpLinkCtl2After  = out.rpLinkCtl2Before;
    out.gpuLinkCtlAfter  = out.gpuLinkCtlBefore;
    out.gpuLinkStaAfter  = out.gpuLinkStaBefore;
    out.gpuLinkCtl2After = out.gpuLinkCtl2Before;

    if (in.mode == kNvPhase4ModePcieInfo) {
        out.pmcBoot0After = fCore->regRead32(NV_PMC_BOOT_0);
    } else if (in.mode == kNvPhase4ModePcieRetrain) {
        if (!foundRp || rpCap == 0U || gpuCap == 0U) {
            out.status = 1U;
            out.pmcBoot0After = fCore->regRead32(NV_PMC_BOOT_0);
        } else {
            uint16_t targetSpeed = static_cast<uint16_t>(in.flags & 0xFU);
            if (targetSpeed == 0U) {
                targetSpeed = 2U;
            }
            uint16_t rpMax  = static_cast<uint16_t>(out.rpLinkCap  & 0xFU);
            uint16_t gpuMax = static_cast<uint16_t>(out.gpuLinkCap & 0xFU);
            if (targetSpeed > rpMax) {
                targetSpeed = rpMax;
            }
            if (targetSpeed > gpuMax) {
                targetSpeed = gpuMax;
            }

            IOLockLock(fLock);

            uint16_t newGpuCtl2 = static_cast<uint16_t>((out.gpuLinkCtl2Before & ~0x000FU) | targetSpeed);
            uint16_t newRpCtl2  = static_cast<uint16_t>((out.rpLinkCtl2Before  & ~0x000FU) | targetSpeed);
            if (hdaCap != 0U) {
                uint16_t newHdaCtl2 = static_cast<uint16_t>((out.hdaLinkCtl2 & ~0x000FU) | targetSpeed);
                gpuPci->configWrite16(hdaSpace, static_cast<UInt8>(hdaCap + 0x30U), newHdaCtl2);
            }
            gpuPci->configWrite16(gpuSpace, static_cast<UInt8>(gpuCap + 0x30U), newGpuCtl2);
            gpuPci->configWrite16(rpSpace,  static_cast<UInt8>(rpCap  + 0x30U), newRpCtl2);
            IODelay(1000);

            // Trigger Root Port Link Retrain without touching downstream BAR0 during LTSSM recovery
            uint16_t retrainCtl = static_cast<uint16_t>(out.rpLinkCtlBefore | 0x0020U);
            gpuPci->configWrite16(rpSpace, static_cast<UInt8>(rpCap + 0x10U), retrainCtl);
            IOSleep(25);

            bool trainingDone = false;
            for (uint32_t i = 0U; i < 100U; ++i) {
                uint16_t st = gpuPci->configRead16(rpSpace, static_cast<UInt8>(rpCap + 0x12U));
                if ((st & 0x0800U) == 0U) {
                    trainingDone = true;
                    break;
                }
                IOSleep(2);
            }
            IOSleep(10);

            out.rpLinkCtlAfter   = gpuPci->configRead16(rpSpace,  static_cast<UInt8>(rpCap  + 0x10U));
            out.rpLinkStaAfter   = gpuPci->configRead16(rpSpace,  static_cast<UInt8>(rpCap  + 0x12U));
            out.rpLinkCtl2After  = gpuPci->configRead16(rpSpace,  static_cast<UInt8>(rpCap  + 0x30U));
            out.gpuLinkCtlAfter  = gpuPci->configRead16(gpuSpace, static_cast<UInt8>(gpuCap + 0x10U));
            out.gpuLinkStaAfter  = gpuPci->configRead16(gpuSpace, static_cast<UInt8>(gpuCap + 0x12U));
            out.gpuLinkCtl2After = gpuPci->configRead16(gpuSpace, static_cast<UInt8>(gpuCap + 0x30U));
            if (hdaCap != 0U) {
                out.hdaLinkSta  = gpuPci->configRead16(hdaSpace, static_cast<UInt8>(hdaCap + 0x12U));
                out.hdaLinkCtl2 = gpuPci->configRead16(hdaSpace, static_cast<UInt8>(hdaCap + 0x30U));
            }
            out.pmcBoot0After = fCore->regRead32(NV_PMC_BOOT_0);
            if (!trainingDone) {
                out.status = 2U;
            } else if (out.pmcBoot0After != 0x138000A1U) {
                out.status = 3U;
            }
            IOLockUnlock(fLock);
        }
    } else if (in.mode == kNvPhase4ModePtrimWrite) {
        // Explicit allow-list for safe mux/LDIV probing (excludes PLMs, GPCPLL/NAFLL cfg, MPLL, etc.)
        static constexpr uint32_t kSafePtrimWriteAllowList[] = {
            0x00132844U, // GPC_BCAST mux
            0x00132860U, // GPC_BCAST GPC2CLK_OUT
            0x001328B0U, // GPC_BCAST secondary mux
            0x00137120U, // OUT_LDIV_0
            0x00137128U, // OUT_LDIV_2
            0x0013713CU, // OUT_LDIV_7
            0x00137140U, // ALT_LDIV_0
            0x00137144U, // ALT_LDIV_1
            0x00137148U, // ALT_LDIV_2
            0x0013715CU, // ALT_LDIV_7
            0x001371D0U,
            0x001371D8U,
            0x001371ECU,
            0x00137254U,
            0x00137258U,
            0x0013726CU,
            0x00137270U,
            0x00137280U,
            0x00137288U,
            0x00137310U,
            0x00137330U,
        };
        bool allowed = false;
        if ((in.regOffset & 0x3U) == 0U) {
            for (uint32_t reg : kSafePtrimWriteAllowList) {
                if (in.regOffset == reg) {
                    allowed = true;
                    break;
                }
            }
        }
        if (!allowed) {
            return kIOReturnNotPrivileged;
        }
        IOLockLock(fLock);
        out.regBefore = fCore->regRead32(in.regOffset);
        fCore->regWrite32(in.regOffset, in.writeVal);
        IODelay(20);
        out.regAfter = fCore->regRead32(in.regOffset);
        out.pmcBoot0After = fCore->regRead32(NV_PMC_BOOT_0);
        if ((in.flags & 1U) != 0U || fCore->isPriError(out.pmcBoot0After)) {
            fCore->regWrite32(in.regOffset, out.regBefore);
            IODelay(20);
        }
        if (fCore->isPriError(out.regAfter) || out.pmcBoot0After != 0x138000A1U) {
            out.status = 3U;
        }
        IOLockUnlock(fLock);
    } else {
        return kIOReturnBadArgument;
    }

    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extVbiosRead(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVVbiosReadIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVVbiosReadOut)) {
        return kIOReturnBadArgument;
    }

    NVVbiosReadIn in {};
    bcopy(args->structureInput, &in, sizeof(in));

    const uint8_t *vbios = fCore->getVbiosData();
    uint32_t       total = fCore->getVbiosDataSize();

    auto *out = reinterpret_cast<NVVbiosReadOut *>(args->structureOutput);
    bzero(out, sizeof(*out));
    out->totalSize = total;
    if (vbios && total > 0U && in.offset < total && in.length > 0U) {
        uint32_t avail = total - in.offset;
        uint32_t n     = (in.length < avail) ? in.length : avail;
        if (n > NVVbiosReadOut::kMaxChunk) {
            n = NVVbiosReadOut::kMaxChunk;
        }
        bcopy(vbios + in.offset, out->data, n);
        out->bytesRead = n;
    }

    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extBoImportIOSurface(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVBoImportIOSurfaceIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVBoImportIOSurfaceOut)) {
        return kIOReturnBadArgument;
    }

    NVBoImportIOSurfaceIn in {};
    bcopy(args->structureInput, &in, sizeof(in));
    if (in.surfaceId == 0U) {
        return kIOReturnBadArgument;
    }

    IOSurface *surf = nvLookupIOSurface(in.surfaceId, fTask);
    if (!surf) {
        return kIOReturnNotFound;
    }

    IOMemoryDescriptor *md = surf->getMemoryDescriptor();
    const uint32_t width  = surf->getWidth();
    const uint32_t height = surf->getHeight();
    const uint32_t bpr    = surf->getPlaneBytesPerRow(0U);
    const uint32_t pixFmt = surf->getPixelFormat();
    if (!md) {
        surf->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fLock);
    uint32_t slot = 0U;
    for (uint32_t i = 1U; i < kMaxClientBos; ++i) {
        if (!fBos[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == 0U) {
        IOLockUnlock(fLock);
        surf->release();
        return kIOReturnNoResources;
    }
    fBos[slot].active = true;
    IOLockUnlock(fLock);

    ClientBo newBo {};
    newBo.active = true;
    newBo.flags  = kNvBoFlagGart;
    const bool ok = newBo.gart.initFromExternalDescriptor(md, false);
    surf->release();
    if (!ok) {
        IOLockLock(fLock);
        fBos[slot] = {};
        IOLockUnlock(fLock);
        return kIOReturnNoMemory;
    }
    newBo.sizeBytes = newBo.gart.sizeBytes;

    IOLockLock(fLock);
    fBos[slot] = newBo;
    IOLockUnlock(fLock);

    NVBoImportIOSurfaceOut out {};
    out.boHandle    = slot;
    out.width       = width;
    out.height      = height;
    out.bytesPerRow = bpr;
    out.pixelFormat = pixFmt;
    out.actualSize  = newBo.sizeBytes;
    bcopy(&out, args->structureOutput, sizeof(out));
    args->structureOutputSize = sizeof(out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extPmuRpc(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVPmuRpcIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVPmuRpcOut)) {
        return kIOReturnBadArgument;
    }

    const auto *in = reinterpret_cast<const NVPmuRpcIn *>(args->structureInput);
    if (in->payloadSize < 12U || in->payloadSize > NVPmuRpcIn::kMaxRpcBytes) {
        return kIOReturnBadArgument;
    }

    NVPascalPmuState &pmu = fCore->getPmuMutable();
    if (!pmu.booted) {
        return kIOReturnNotReady;
    }

    auto *out = reinterpret_cast<NVPmuRpcOut *>(args->structureOutput);
    bzero(out, sizeof(*out));
    bcopy(in->payload, out->payload, in->payloadSize);
    out->payloadSize = in->payloadSize;

    IOLockLock(fLock);
    uint8_t flcnStatus = 0xFFU;
    bool ok = pmu.sendRpc(*fCore,
                          in->unitId,
                          in->functionId,
                          out->payload,
                          in->payloadSize,
                          in->scratchSize,
                          in->rpcFlags,
                          &flcnStatus);
    IOLockUnlock(fLock);

    out->rpcOk      = ok ? 1U : 0U;
    out->flcnStatus = flcnStatus;
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extSuperSurfRw(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVSuperSurfRwIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVSuperSurfRwOut)) {
        return kIOReturnBadArgument;
    }

    const auto *in = reinterpret_cast<const NVSuperSurfRwIn *>(args->structureInput);
    const NVPascalPmuState &pmu = fCore->getPmu();
    if (!pmu.booted || pmu.superSurfAddr == 0ULL || pmu.superSurfSize == 0U) {
        return kIOReturnNotReady;
    }
    if (in->offset >= pmu.superSurfSize || in->length == 0U || in->length > NVSuperSurfRwIn::kMaxChunk) {
        return kIOReturnBadArgument;
    }

    uint32_t avail = pmu.superSurfSize - in->offset;
    uint32_t n     = (in->length < avail) ? in->length : avail;

    auto *out = reinterpret_cast<NVSuperSurfRwOut *>(args->structureOutput);
    bzero(out, sizeof(*out));
    out->totalSize = pmu.superSurfSize;

    IOLockLock(fLock);
    bool ok = false;
    if (in->write != 0U) {
        ok = fCore->praminWriteBytes(pmu.superSurfAddr + in->offset, in->data, n);
    } else {
        ok = fCore->praminReadBytes(pmu.superSurfAddr + in->offset, out->data, n);
    }
    IOLockUnlock(fLock);

    if (!ok) {
        return kIOReturnIOError;
    }
    out->bytesDone = n;
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn NVPascalUserClient::extPmuCmd(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize < sizeof(NVPmuCmdIn) ||
        !args->structureOutput || args->structureOutputSize < sizeof(NVPmuCmdOut)) {
        return kIOReturnBadArgument;
    }

    const auto *in = reinterpret_cast<const NVPmuCmdIn *>(args->structureInput);
    if (in->cmdSize < 4U || in->cmdSize > NVPmuCmdIn::kMaxCmdBytes ||
        in->dmemInLen > NVPmuCmdIn::kMaxDmemBytes ||
        in->dmemOutLen > NVPmuCmdIn::kMaxDmemBytes) {
        return kIOReturnBadArgument;
    }

    NVPascalPmuState &pmu = fCore->getPmuMutable();
    if (!pmu.booted) {
        return kIOReturnNotReady;
    }

    uint8_t cmdBuf[NVPmuCmdIn::kMaxCmdBytes] {};
    bcopy(in->cmd, cmdBuf, in->cmdSize);

    auto *out = reinterpret_cast<NVPmuCmdOut *>(args->structureOutput);
    bzero(out, sizeof(*out));

    uint8_t  msgSize  = 0U;
    uint32_t dmemAddr = 0U;
    IOLockLock(fLock);
    bool ok = pmu.sendRawCmd(*fCore,
                             cmdBuf,
                             in->cmdSize,
                             in->dmemPatchOff,
                             in->dmemInLen ? in->dmemIn : nullptr,
                             in->dmemInLen,
                             in->dmemOutLen ? out->dmemOut : nullptr,
                             in->dmemOutLen,
                             in->dmemAllocLen,
                             out->msg,
                             &msgSize,
                             &dmemAddr);
    IOLockUnlock(fLock);

    out->ok         = ok ? 1U : 0U;
    out->dmemAddr   = dmemAddr;
    out->msgUnitId  = out->msg[0];
    out->msgSize    = msgSize;
    out->msgSeqId   = out->msg[3];
    out->msgType    = out->msg[4];
    out->dmemOutLen = (ok && in->dmemOutLen > 0U) ? in->dmemOutLen : 0U;
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}
