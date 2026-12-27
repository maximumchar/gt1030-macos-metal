#include "NVPascalAGDC.hpp"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSDictionary.h>
#include <stddef.h>
#include <string.h>

namespace {

constexpr uint32_t kAGDCSelectorVendorInfo  = 1U;
constexpr uint32_t kAGDCSelectorStreamFBMap = 2432U;

struct __attribute__((packed)) AGDCVendorInfoOut {
    uint32_t version;
    char     vendor[32];
    uint32_t vendorId;
    uint32_t status;
};
static_assert(sizeof(AGDCVendorInfoOut) == 44, "AGDCVendorInfoOut must be 44 bytes");

struct __attribute__((packed)) AGDCStreamFBInfoOut {
    uint64_t  masks[4];
    uint32_t  counts[5];
    uintptr_t providerEntry;
    uintptr_t fbEntries[20];
};
static_assert(sizeof(AGDCStreamFBInfoOut) == 220, "AGDCStreamFBInfoOut must be 220 bytes");
static_assert(offsetof(AGDCStreamFBInfoOut, counts) == 32, "counts must be at offset 0x20");
static_assert(offsetof(AGDCStreamFBInfoOut, providerEntry) == 52, "providerEntry must be at offset 0x34");
static_assert(offsetof(AGDCStreamFBInfoOut, fbEntries) == 60, "fbEntries must be at offset 0x3c");

} // namespace

OSDefineMetaClassAndStructors(NVPascalAGDC, AppleGraphicsDeviceControl)

bool NVPascalAGDC::initWithEntries(IORegistryEntry *pciEntry, IORegistryEntry *fbEntry) {
    if (!AppleGraphicsDeviceControl::init(static_cast<OSDictionary *>(nullptr))) {
        return false;
    }
    fPciEntry = pciEntry;
    fFbEntry  = fbEntry;
    if (fPciEntry) {
        fPciEntry->retain();
        fPciRegId = fPciEntry->getRegistryEntryID();
    }
    if (fFbEntry) {
        fFbEntry->retain();
        fFbRegId = fFbEntry->getRegistryEntryID();
    }
    return true;
}

void NVPascalAGDC::clearEntries() {
    if (fFbEntry) {
        fFbEntry->release();
        fFbEntry = nullptr;
    }
    if (fPciEntry) {
        fPciEntry->release();
        fPciEntry = nullptr;
    }
}

bool NVPascalAGDC::start(IOService *provider) {
    setName("NVPascalAGDC");
    setProperty("IOUserClientClass", "AppleGraphicsDeviceControlClient");
    setProperty("NeedsPolicyDriver", false);
    setProperty("IOPCITunnelled", false);
    setProperty("nvagdc-pci-regid", fPciRegId, 64);
    setProperty("nvagdc-fb-regid", fFbRegId, 64);
    if (!AppleGraphicsDeviceControl::start(provider)) {
        IOLog("NVPascalAGDC: AppleGraphicsDeviceControl::start failed\n");
        return false;
    }
    IOLog("NVPascalAGDC: started (pci=0x%llx fb=0x%llx)\n",
          static_cast<unsigned long long>(fPciRegId),
          static_cast<unsigned long long>(fFbRegId));
    return true;
}

void NVPascalAGDC::stop(IOService *provider) {
    AppleGraphicsDeviceControl::stop(provider);
    clearEntries();
}

void NVPascalAGDC::free() {
    clearEntries();
    AppleGraphicsDeviceControl::free();
}

IOReturn NVPascalAGDC::vendor_doDeviceAttribute(uint32_t attribute,
                                                unsigned long *in,
                                                unsigned long inSize,
                                                unsigned long *out,
                                                unsigned long *outSize,
                                                IOExternalMethodArguments *args) {
    (void)in;
    (void)inSize;
    (void)args;

    if (!out || !outSize) {
        return kIOReturnBadArgument;
    }

    IOLog("NVPascalAGDC: vendor_doDeviceAttribute attr=%u inSz=%lu outSz=%lu\n",
          attribute, inSize, *outSize);

    switch (attribute) {
    case kAGDCSelectorVendorInfo: {
        if (*outSize < sizeof(AGDCVendorInfoOut)) {
            return kIOReturnBadArgument;
        }
        AGDCVendorInfoOut info {};
        info.version  = 0x10000U;
        strlcpy(info.vendor, "NVPascal", sizeof(info.vendor));
        info.vendorId = 0x10deU;
        info.status   = 2U;
        memcpy(out, &info, sizeof(info));
        *outSize = sizeof(info);
        return kIOReturnSuccess;
    }
    case kAGDCSelectorStreamFBMap: {
        if (*outSize < sizeof(AGDCStreamFBInfoOut)) {
            return kIOReturnBadArgument;
        }
        AGDCStreamFBInfoOut fbMap {};
        const uint64_t mask = (fFbEntry != nullptr) ? 0x2ULL : 0ULL;
        for (int i = 0; i < 4; ++i) {
            fbMap.masks[i] = mask;
        }
        const uint32_t count = (fFbEntry != nullptr) ? 1U : 0U;
        for (int i = 0; i < 5; ++i) {
            fbMap.counts[i] = count;
        }
        // AppleGraphicsDeviceControl::filtered_doDeviceAttribute (0x980) converts these
        // IORegistryEntry * kernel pointers to uint64_t registry entry IDs via getRegistryEntryID().
        fbMap.providerEntry = reinterpret_cast<uintptr_t>(fPciEntry);
        fbMap.fbEntries[0]  = reinterpret_cast<uintptr_t>(fFbEntry);
        memcpy(out, &fbMap, sizeof(fbMap));
        *outSize = sizeof(fbMap);
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}
