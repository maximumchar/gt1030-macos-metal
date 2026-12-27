#ifndef NV_PASCAL_ACCEL_HPP
#define NV_PASCAL_ACCEL_HPP

#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/pci/IOPCIDevice.h>

class NVPascalAccel : public IOAccelerator {
    OSDeclareDefaultStructors(NVPascalAccel)

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn newUserClient(task_t owningTask,
                           void *securityID,
                           UInt32 type,
                           OSDictionary *properties,
                           IOUserClient **handler) override;

private:
    IOPCIDevice *fPci {nullptr};
    IOAccelID    fAccelId {0};
    bool         fHasAccelId {false};
};

class NVPascalAccelUserClient : public IOUserClient {
    OSDeclareDefaultStructors(NVPascalAccelUserClient)

public:
    bool initWithTask(task_t owningTask,
                      void *securityID,
                      UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch = nullptr,
                            OSObject *target = nullptr,
                            void *reference = nullptr) override;

private:
    NVPascalAccel *fAccel {nullptr};
    task_t         fTask {nullptr};
    UInt32         fType {0};
};

#endif // NV_PASCAL_ACCEL_HPP
