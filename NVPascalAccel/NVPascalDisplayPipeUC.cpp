#include "NVPascalDisplayPipeUC.hpp"
#include "NVPascalAccel.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSerialize.h>
#include <string.h>

#define NV_DP_LOG(fmt, ...) IOLog("IOAccelPascalDisplayPipeUC: " fmt "\n", ##__VA_ARGS__)

#define super IOUserClient
OSDefineMetaClassAndStructors(IOAccelPascalDisplayPipeUserClient, IOUserClient)

namespace {

constexpr uint32_t kDPSelSetPipeIndex          = 0U;
constexpr uint32_t kDPSelGetScaler             = 1U;
constexpr uint32_t kDPSelGetCapabilities       = 2U;
constexpr uint32_t kDPSelRequestNotify         = 3U;
constexpr uint32_t kDPSelTransactionBegin      = 4U;
constexpr uint32_t kDPSelSetPlaneGamma         = 5U;
constexpr uint32_t kDPSelSetPipePreGamma       = 6U;
constexpr uint32_t kDPSelSetPipePostGamma      = 7U;
constexpr uint32_t kDPSelTransactionEnd        = 8U;
constexpr uint32_t kDPSelTransactionWait       = 9U;
constexpr uint32_t kDPSelSetPipePreCSC         = 10U;
constexpr uint32_t kDPSelSetPipePostCSC        = 11U;
constexpr uint32_t kDPSelCopySurface           = 12U;
constexpr uint32_t kDPSelTriage                = 13U;

} // namespace

bool IOAccelPascalDisplayPipeUserClient::initWithTask(task_t owningTask,
                                                      void *securityID,
                                                      UInt32 type,
                                                      OSDictionary *properties) {
    if (!super::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    fTask         = owningTask;
    fLock         = IOLockAlloc();
    fAccelId      = 4096U;
    fPipeIndex    = 0U;
    fPipeBound    = false;
    fNextTxId      = 1U;
    fCompletedTxId = 0U;
    fLastSurfaceId = 0U;
    fHasNotifyRef  = false;
    fClosed        = false;
    bzero(fNotifyRef, sizeof(fNotifyRef));
    return fLock != nullptr;
}

bool IOAccelPascalDisplayPipeUserClient::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }
    fProvider = OSDynamicCast(NVPascalAccel, provider);
    (void)findSiblingFB();
    return fProvider != nullptr;
}

void IOAccelPascalDisplayPipeUserClient::stop(IOService *provider) {
    super::stop(provider);
}

void IOAccelPascalDisplayPipeUserClient::free() {
    if (fFbService) {
        fFbService->release();
        fFbService = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    super::free();
}

IOReturn IOAccelPascalDisplayPipeUserClient::clientClose() {
    if (fLock) {
        IOLockLock(fLock);
        fClosed = true;
        fHasNotifyRef = false;
        bzero(fNotifyRef, sizeof(fNotifyRef));
        IOLockWakeup(fLock, &fCompletedTxId, false);
        IOLockUnlock(fLock);
    }
    if (!isInactive()) {
        terminate();
    }
    return kIOReturnSuccess;
}

void IOAccelPascalDisplayPipeUserClient::setAccelInfo(uint32_t accelId, IOService *fbService) {
    if (accelId != 0U) {
        fAccelId = accelId;
    }
    if (fbService && !fFbService) {
        fFbService = fbService;
        fFbService->retain();
    }
}

IOService *IOAccelPascalDisplayPipeUserClient::findSiblingFB() {
    if (fFbService) {
        return fFbService;
    }
    if (!fProvider) {
        return nullptr;
    }
    IORegistryEntry *parent = fProvider->getParentEntry(gIOServicePlane);
    if (!parent) {
        return nullptr;
    }
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) {
        return nullptr;
    }
    OSObject *obj = nullptr;
    while ((obj = it->getNextObject()) != nullptr) {
        IOService *svc = OSDynamicCast(IOService, obj);
        if (svc && svc->metaCast("NVPascalFB") != nullptr) {
            fFbService = svc;
            fFbService->retain();
            break;
        }
    }
    it->release();
    return fFbService;
}

IOReturn IOAccelPascalDisplayPipeUserClient::copyInputBytes(IOExternalMethodArguments *args,
                                                            void *dst,
                                                            uint32_t expectedLen) {
    if (!args || !dst) {
        return kIOReturnBadArgument;
    }
    if (args->structureInput && args->structureInputSize >= expectedLen) {
        memcpy(dst, args->structureInput, expectedLen);
        return kIOReturnSuccess;
    }
    if (args->structureInputDescriptor) {
        IOMemoryDescriptor *md = args->structureInputDescriptor;
        if (md->getLength() < expectedLen) {
            return kIOReturnBadArgument;
        }
        IOReturn rc = md->prepare();
        if (rc != kIOReturnSuccess) {
            return rc;
        }
        IOByteCount n = md->readBytes(0, dst, expectedLen);
        (void)md->complete();
        return (n == expectedLen) ? kIOReturnSuccess : kIOReturnVMError;
    }
    return kIOReturnBadArgument;
}

IOReturn IOAccelPascalDisplayPipeUserClient::copyOutputBytes(IOExternalMethodArguments *args,
                                                             const void *src,
                                                             uint32_t len) {
    if (!args || !src) {
        return kIOReturnBadArgument;
    }
    if (args->structureOutput) {
        if (args->structureOutputSize < len) {
            return kIOReturnNoSpace;
        }
        memcpy(args->structureOutput, src, len);
        args->structureOutputSize = len;
        return kIOReturnSuccess;
    }
    if (args->structureOutputDescriptor) {
        IOMemoryDescriptor *md = args->structureOutputDescriptor;
        IOByteCount cap = md->getLength();
        if (cap < len) {
            return kIOReturnNoSpace;
        }
        IOReturn rc = md->prepare();
        if (rc != kIOReturnSuccess) {
            return rc;
        }
        IOByteCount n = md->writeBytes(0, src, len);
        (void)md->complete();
        if (n != len) {
            return kIOReturnVMError;
        }
        args->structureOutputDescriptorSize = len;
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleSetPipeIndex(IOExternalMethodArguments *args) {
    if (!args || args->scalarInputCount != 1 || args->scalarOutputCount != 1 ||
        !args->scalarInput || !args->scalarOutput) {
        return kIOReturnBadArgument;
    }
    const uint32_t idx = static_cast<uint32_t>(args->scalarInput[0]);
    if (idx != 0U) {
        return kIOReturnBadArgument;
    }
    IOLockLock(fLock);
    fPipeIndex = idx;
    fPipeBound = true;
    const uint64_t pipeId = static_cast<uint64_t>(fAccelId);
    IOLockUnlock(fLock);

    args->scalarOutput[0] = pipeId;
    return kIOReturnSuccess;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleGetScaler(IOExternalMethodArguments *args) {
    NVDisplayPipeScalerOut scaler {};
    return copyOutputBytes(args, &scaler, sizeof(scaler));
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleGetCapabilities(IOExternalMethodArguments *args) {
    OSDictionary *dict = OSDictionary::withCapacity(4);
    if (!dict) {
        return kIOReturnNoMemory;
    }
    dict->setObject("DisplayPipeSupported", kOSBooleanTrue);
    dict->setObject("TransactionsSupported", kOSBooleanTrue);

    OSSerialize *s = OSSerialize::withCapacity(4096);
    if (!s) {
        dict->release();
        return kIOReturnNoMemory;
    }
    const bool ok = dict->serialize(s);
    dict->release();
    if (!ok) {
        s->release();
        return kIOReturnNoMemory;
    }

    const uint32_t xmlLen = s->getLength();
    const uint32_t copyLen = xmlLen + 1U;
    char *tmp = static_cast<char *>(IOMallocData(copyLen));
    if (!tmp) {
        s->release();
        return kIOReturnNoMemory;
    }
    memcpy(tmp, s->text(), xmlLen);
    tmp[xmlLen] = '\0';
    s->release();

    IOReturn rc = copyOutputBytes(args, tmp, copyLen);
    IOFreeData(tmp, copyLen);
    return rc;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleRequestNotify(IOExternalMethodArguments *args) {
    if (!args || !args->asyncReference || args->asyncReferenceCount == 0U) {
        return kIOReturnBadArgument;
    }
    NVDisplayPipeRequestNotifyIn inArgs {};
    IOReturn rc = copyInputBytes(args, &inArgs, sizeof(inArgs));
    if (rc != kIOReturnSuccess) {
        return rc;
    }
    if (inArgs.notifyType > 1U) {
        return kIOReturnBadArgument;
    }
    IOLockLock(fLock);
    memcpy(fNotifyRef, args->asyncReference, sizeof(fNotifyRef));
    fHasNotifyRef = true;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleTransactionBegin(IOExternalMethodArguments *args) {
    if (!args || args->scalarOutputCount != 1 || !args->scalarOutput) {
        return kIOReturnBadArgument;
    }
    IOLockLock(fLock);
    const uint32_t txId = fNextTxId++;
    if (fNextTxId == 0U) {
        fNextTxId = 1U;
    }
    IOLockUnlock(fLock);
    args->scalarOutput[0] = static_cast<uint64_t>(txId);
    return kIOReturnSuccess;
}

void IOAccelPascalDisplayPipeUserClient::onPipeFlipComplete(OSObject *target, uint32_t txId) {
    auto *self = OSDynamicCast(IOAccelPascalDisplayPipeUserClient, target);
    if (self) {
        self->completeTransaction(txId);
    }
}

void IOAccelPascalDisplayPipeUserClient::completeTransaction(uint32_t txId) {
    bool doNotify = false;
    OSAsyncReference64 notifyCopy {};
    IOLockLock(fLock);
    if (txId > fCompletedTxId) {
        fCompletedTxId = txId;
    }
    IOLockWakeup(fLock, &fCompletedTxId, false);
    if (fHasNotifyRef && !fClosed) {
        memcpy(notifyCopy, fNotifyRef, sizeof(notifyCopy));
        doNotify = true;
    }
    IOLockUnlock(fLock);

    if (doNotify) {
        io_user_reference_t payload = static_cast<io_user_reference_t>(txId);
        (void)IOUserClient::sendAsyncResult64(notifyCopy, kIOReturnSuccess, &payload, 1U);
    }
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleTransactionEnd(IOExternalMethodArguments *args) {
    NVDisplayPipeTransactionArgs txArgs {};
    IOReturn rc = copyInputBytes(args, &txArgs, sizeof(txArgs));
    if (rc != kIOReturnSuccess) {
        return rc;
    }

    uint32_t surfId = 0U;
    if ((txArgs.dirtyBits & 0x1ULL) != 0ULL && txArgs.planes[0].op == 1U) {
        surfId = txArgs.planes[0].surfaceId[0];
    }

    if (surfId != 0U) {
        IOLockLock(fLock);
        fLastSurfaceId = surfId;
        IOLockUnlock(fLock);
    }

    IOService *fb = findSiblingFB();
    if (fb) {
        void *platArgs[5] = {
            reinterpret_cast<void *>(static_cast<uintptr_t>(surfId)),
            reinterpret_cast<void *>(fTask),
            reinterpret_cast<void *>(static_cast<uintptr_t>(txArgs.transactionId)),
            reinterpret_cast<void *>(&IOAccelPascalDisplayPipeUserClient::onPipeFlipComplete),
            this
        };
        if (fb->callPlatformFunction("nvpascal_fb_pipe_transaction", false,
                                     platArgs, nullptr, nullptr, nullptr) == kIOReturnSuccess) {
            return kIOReturnSuccess;
        }
    }

    completeTransaction(txArgs.transactionId);
    return kIOReturnSuccess;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleTransactionWait(IOExternalMethodArguments *args) {
    NVDisplayPipeTransactionWaitIn waitIn {};
    IOReturn rc = copyInputBytes(args, &waitIn, sizeof(waitIn));
    if (rc != kIOReturnSuccess) {
        return rc;
    }

    IOLockLock(fLock);
    if (fCompletedTxId < waitIn.transactionId && !fClosed && waitIn.timeoutMs > 0U) {
        const uint32_t cappedMs = (waitIn.timeoutMs > 200U) ? 200U : waitIn.timeoutMs;
        AbsoluteTime deadline {};
        clock_interval_to_deadline(cappedMs, kMillisecondScale, &deadline);
        while (fCompletedTxId < waitIn.transactionId && !fClosed) {
            int waitRes = IOLockSleepDeadline(fLock, &fCompletedTxId, deadline, THREAD_ABORTSAFE);
            if (waitRes != THREAD_AWAKENED) {
                break;
            }
        }
    }
    const bool done = (fCompletedTxId >= waitIn.transactionId);
    IOLockUnlock(fLock);
    return done ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleCopySurface(IOExternalMethodArguments *args) {
    if (!args || args->scalarInputCount != 2) {
        return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
}

IOReturn IOAccelPascalDisplayPipeUserClient::handleTriage(IOExternalMethodArguments *args) {
    static const char kTriage[] = "NVPascalAccel IOAccelPascalDisplayPipeUserClient\n";
    return copyOutputBytes(args, kTriage, sizeof(kTriage));
}

IOReturn IOAccelPascalDisplayPipeUserClient::externalMethod(uint32_t selector,
                                                            IOExternalMethodArguments *arguments,
                                                            IOExternalMethodDispatch *dispatch,
                                                            OSObject *target,
                                                            void *reference) {
    (void)dispatch;
    (void)target;
    (void)reference;

    switch (selector) {
    case kDPSelSetPipeIndex:
        return handleSetPipeIndex(arguments);
    case kDPSelGetScaler:
        return handleGetScaler(arguments);
    case kDPSelGetCapabilities:
        return handleGetCapabilities(arguments);
    case kDPSelRequestNotify:
        return handleRequestNotify(arguments);
    case kDPSelTransactionBegin:
        return handleTransactionBegin(arguments);
    case kDPSelSetPlaneGamma:
    case kDPSelSetPipePreGamma:
    case kDPSelSetPipePostGamma:
    case kDPSelSetPipePreCSC:
    case kDPSelSetPipePostCSC:
        return kIOReturnSuccess;
    case kDPSelTransactionEnd:
        return handleTransactionEnd(arguments);
    case kDPSelTransactionWait:
        return handleTransactionWait(arguments);
    case kDPSelCopySurface:
        return handleCopySurface(arguments);
    case kDPSelTriage:
        return handleTriage(arguments);
    default:
        return kIOReturnUnsupported;
    }
}
