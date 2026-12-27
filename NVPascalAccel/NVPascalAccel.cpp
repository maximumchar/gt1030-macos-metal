#include "NVPascalAccel.hpp"
#include "NVPascalDisplayPipeUC.hpp"

#include <IOKit/IOLib.h>
#include <kern/debug.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>

extern "C" {
#include <pexpert/pexpert.h>
}

#define NV_ACCEL_LOG(fmt, ...) IOLog("NVPascalAccel: " fmt "\n", ##__VA_ARGS__)

#define super IOAccelerator
OSDefineMetaClassAndStructors(NVPascalAccel, IOAccelerator)

bool NVPascalAccel::init(OSDictionary *dictionary) {
    if (!super::init(dictionary)) {
        return false;
    }
    fPci        = nullptr;
    fAccelId    = 0;
    fHasAccelId = false;
    return true;
}

IOService *NVPascalAccel::probe(IOService *provider, SInt32 *score) {
    uint32_t disable = 0U;
    if (PE_parse_boot_argn("nvpascal_disable", &disable, sizeof(disable)) && disable != 0U) {
        return nullptr;
    }

    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) {
        return nullptr;
    }

    uint16_t vendor = pci->configRead16(kIOPCIConfigVendorID);
    uint16_t device = pci->configRead16(kIOPCIConfigDeviceID);
    if (vendor != 0x10DEU || device != 0x1D01U) {
        return nullptr;
    }

    return super::probe(provider, score);
}

bool NVPascalAccel::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }

    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) {
        super::stop(provider);
        return false;
    }

    if (IOAccelerator::createAccelID(0U, &fAccelId) == kIOReturnSuccess) {
        fHasAccelId = true;
        IOAccelerator::retainAccelID(0U, fAccelId);
    }

    setProperty("IOClass", "NVPascalAccel");
    setProperty("IOMatchCategory", "IOAccelerator");
    setProperty("MetalPluginName", "NVMTLDriver");
    setProperty("MetalPluginClassName", "NVMTLDevice");
    setProperty("IOGLBundleName", "AppleMetalGLRenderer");
    setProperty("IOVARendererID", static_cast<uint64_t>(0x01020000ULL), 32);
    setProperty("VRAM,totalMB", static_cast<uint64_t>(2048ULL), 32);
    setProperty("model", "NVIDIA GeForce GT 1030");
    setProperty("nv-accel-id", static_cast<uint64_t>(fAccelId), 32);
    setProperty("IOFBDependentID", static_cast<uint64_t>(fPci->getRegistryEntryID()), 64);
    setProperty("IOFBDependentIndex", 0ULL, 32);

    if (OSDictionary *perf = OSDictionary::withCapacity(2)) {
        if (OSNumber *vramFree = OSNumber::withNumber(static_cast<uint64_t>(1997ULL * 1024ULL * 1024ULL), 64)) {
            perf->setObject("vramFreeBytes", vramFree);
            vramFree->release();
        }
        if (OSNumber *vramUsed = OSNumber::withNumber(static_cast<uint64_t>(51ULL * 1024ULL * 1024ULL), 64)) {
            perf->setObject("vramUsedBytes", vramUsed);
            vramUsed->release();
        }
        setProperty("PerformanceStatistics", perf);
        perf->release();
    }

    registerService();
    NV_ACCEL_LOG("Started GP108 IOAccelerator (accelId=%d, plugin=NVMTLDriver/NVMTLDevice)", fAccelId);
    return true;
}

void NVPascalAccel::stop(IOService *provider) {
    if (fHasAccelId) {
        IOAccelerator::releaseAccelID(0U, fAccelId);
        fHasAccelId = false;
    }
    fPci = nullptr;
    super::stop(provider);
}

void NVPascalAccel::free() {
    super::free();
}

IOReturn NVPascalAccel::newUserClient(task_t owningTask,
                                      void *securityID,
                                      UInt32 type,
                                      OSDictionary *properties,
                                      IOUserClient **handler) {
    if (!handler) {
        return kIOReturnBadArgument;
    }
    if (type == 0U && fPci) {
        IOService *coreSvc = nullptr;
        if (OSIterator *it = fPci->getChildIterator(gIOServicePlane)) {
            OSObject *obj = nullptr;
            while ((obj = it->getNextObject()) != nullptr) {
                IOService *svc = OSDynamicCast(IOService, obj);
                if (svc && svc->metaCast("NVPascalCore") != nullptr) {
                    coreSvc = svc;
                    coreSvc->retain();
                    break;
                }
            }
            it->release();
        }
        if (coreSvc) {
            IOUserClient *delegated = nullptr;
            void *args[6] = {
                reinterpret_cast<void *>(owningTask),
                securityID,
                reinterpret_cast<void *>(static_cast<uintptr_t>(type)),
                properties,
                this,
                &delegated
            };
            IOReturn rc = coreSvc->callPlatformFunction("nvpascal_accel_open_uc", false,
                                                       args, nullptr, nullptr, nullptr);
            coreSvc->release();
            if (rc == kIOReturnSuccess && delegated) {
                *handler = delegated;
                return kIOReturnSuccess;
            }
        }
    }

    if (type == 4U) {
        auto *dpuc = OSTypeAlloc(IOAccelPascalDisplayPipeUserClient);
        if (!dpuc) {
            return kIOReturnNoMemory;
        }
        if (!dpuc->initWithTask(owningTask, securityID, type, properties)) {
            dpuc->release();
            return kIOReturnBadArgument;
        }
        dpuc->setAccelInfo(fHasAccelId ? static_cast<uint32_t>(fAccelId) : 4096U, nullptr);
        if (!dpuc->attach(this) || !dpuc->start(this)) {
            dpuc->detach(this);
            dpuc->release();
            return kIOReturnError;
        }
        *handler = dpuc;
        return kIOReturnSuccess;
    }

    auto *uc = OSTypeAlloc(NVPascalAccelUserClient);
    if (!uc) {
        return kIOReturnNoMemory;
    }
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnBadArgument;
    }
    if (!uc->attach(this) || !uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(NVPascalAccelUserClient, IOUserClient)

bool NVPascalAccelUserClient::initWithTask(task_t owningTask,
                                           void *securityID,
                                           UInt32 type,
                                           OSDictionary *properties) {
    if (!super::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    fTask = owningTask;
    fType = type;
    return true;
}

bool NVPascalAccelUserClient::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }
    fAccel = OSDynamicCast(NVPascalAccel, provider);
    return (fAccel != nullptr);
}

void NVPascalAccelUserClient::stop(IOService *provider) {
    fAccel = nullptr;
    super::stop(provider);
}

void NVPascalAccelUserClient::free() {
    super::free();
}

IOReturn NVPascalAccelUserClient::clientClose() {
    if (!isInactive()) {
        terminate();
    }
    return kIOReturnSuccess;
}

IOReturn NVPascalAccelUserClient::externalMethod(uint32_t,
                                                 IOExternalMethodArguments *,
                                                 IOExternalMethodDispatch *,
                                                 OSObject *,
                                                 void *) {
    return kIOReturnUnsupported;
}

extern "C" {

void *__dso_handle = nullptr;

int __cxa_atexit(void (*)(void *), void *, void *) {
    return 0;
}

void __cxa_pure_virtual(void) {
    panic("NVPascalAccel: __cxa_pure_virtual called");
}

static kern_return_t _kmod_start(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

static kern_return_t _kmod_stop(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

KMOD_EXPLICIT_DECL(com.ashish.driver.NVPascalAccel, "0.1.0", _kmod_start, _kmod_stop)

} // extern "C"
