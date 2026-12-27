#ifndef NV_PASCAL_AGDC_HPP
#define NV_PASCAL_AGDC_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <stdint.h>

struct AGDCClientState_t;

// Kernel ABI wrapper for AppleGraphicsDeviceControl (com.apple.AppleGraphicsDeviceControl).
// Base instance size on Sequoia 24H241 is 0x110 (272) bytes = sizeof(IOService) (136) + 136.
class AppleGraphicsDeviceControl : public IOService {
    OSDeclareAbstractStructors(AppleGraphicsDeviceControl)

public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    bool terminate(IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask,
                           void *securityID,
                           UInt32 type,
                           OSDictionary *properties,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE;

    // slot[266] (+0x850): invoked by slot[267] with AGDCClientState_t::args.
    virtual IOReturn vendor_doDeviceAttribute(uint32_t attribute,
                                              unsigned long *in,
                                              unsigned long inSize,
                                              unsigned long *out,
                                              unsigned long *outSize,
                                              IOExternalMethodArguments *args) = 0;

    // slot[267] (+0x858): invoked by AppleGraphicsDeviceControl::filtered_doDeviceAttribute.
    virtual IOReturn vendor_doDeviceAttribute(uint32_t attribute,
                                              unsigned long *in,
                                              unsigned long inSize,
                                              unsigned long *out,
                                              unsigned long *outSize,
                                              AGDCClientState_t *state);

    virtual void _RESERVEDAppleGraphicsDeviceControl0();
    virtual void _RESERVEDAppleGraphicsDeviceControl1();
    virtual void _RESERVEDAppleGraphicsDeviceControl2();
    virtual void _RESERVEDAppleGraphicsDeviceControl3();
    virtual void _RESERVEDAppleGraphicsDeviceControl4();
    virtual void _RESERVEDAppleGraphicsDeviceControl5();
    virtual void _RESERVEDAppleGraphicsDeviceControl6();
    virtual void _RESERVEDAppleGraphicsDeviceControl7();

protected:
    uint8_t fAgdcReserved[136];
};

class NVPascalAGDC : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(NVPascalAGDC)

public:
    bool initWithEntries(IORegistryEntry *pciEntry, IORegistryEntry *fbEntry);
    void clearEntries();
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;

    IOReturn vendor_doDeviceAttribute(uint32_t attribute,
                                      unsigned long *in,
                                      unsigned long inSize,
                                      unsigned long *out,
                                      unsigned long *outSize,
                                      IOExternalMethodArguments *args) APPLE_KEXT_OVERRIDE;

private:
    IORegistryEntry *fPciEntry {nullptr};
    IORegistryEntry *fFbEntry  {nullptr};
    uint64_t         fPciRegId {0};
    uint64_t         fFbRegId  {0};
};

#endif // NV_PASCAL_AGDC_HPP
