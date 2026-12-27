#ifndef NV_PASCAL_IOSURFACE_ABI_HPP
#define NV_PASCAL_IOSURFACE_ABI_HPP

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSObject.h>
#include <stdint.h>

// Minimal non-virtual kernel ABI declarations exported by com.apple.iokit.IOSurface.
class IOSurface : public OSObject {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    uint32_t getWidth() const;
    uint32_t getHeight() const;
    uint32_t getPlaneBytesPerRow(uint32_t plane) const;
    uint32_t getPixelFormat() const;
};

class IOSurfaceRoot : public IOService {
public:
    IOSurface *lookupSurface(uint32_t surfaceID, task_t task);
};

inline IOSurface *nvLookupIOSurface(uint32_t surfaceId, task_t task) {
    if (surfaceId == 0U) {
        return nullptr;
    }
    OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
    if (!match) {
        return nullptr;
    }
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) {
        return nullptr;
    }
    IOSurfaceRoot *root = nullptr;
    OSObject *obj = it->getNextObject();
    if (obj) {
        root = static_cast<IOSurfaceRoot *>(OSDynamicCast(IOService, obj));
    }
    it->release();
    if (!root) {
        return nullptr;
    }
    return root->lookupSurface(surfaceId, task ? task : kernel_task);
}

#endif // NV_PASCAL_IOSURFACE_ABI_HPP
