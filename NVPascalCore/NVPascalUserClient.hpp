#ifndef NV_PASCAL_USER_CLIENT_HPP
#define NV_PASCAL_USER_CLIENT_HPP

#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include "NVPascalMemory.hpp"
#include "NVPascalUapi.hpp"

class NVPascalCore;

class NVPascalUserClient : public IOUserClient {
    OSDeclareDefaultStructors(NVPascalUserClient)

public:
    static constexpr uint32_t kMaxClientBos      = 1024U;
    static constexpr uint32_t kMaxClientVms      = 8U;
    static constexpr uint32_t kMaxClientChannels = 16U;
    static constexpr uint32_t kMaxClientSyncObjs = 256U;

    struct ClientBo {
        bool         active {false};
        uint32_t     flags {0};
        uint64_t     sizeBytes {0};
        uint64_t     vramPhys {0};
        uint64_t     bar1Offset {0};
        bool         bar1Mapped {false};
        NVGartBuffer gart {};
    };

    struct ClientVm {
        bool           active {false};
        uint32_t       refCount {0};
        NVPascalGpuVmm vmm {};
        NVGartBuffer   fenceGart {};
        uint64_t       fenceGpuVa {0};
    };

    struct ClientChannel {
        bool     active {false};
        uint32_t vmHandle {0};
        uint32_t hwChanId {0};
    };

    bool initWithTask(task_t owningTask,
                      void *securityID,
                      UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    void setResolvedCore(NVPascalCore *core) { fPendingCore = core; }

    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type,
                                 IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch = nullptr,
                            OSObject *target = nullptr,
                            void *reference = nullptr) override;

private:
    void cleanupClientResources();

    IOReturn extGetParam(IOExternalMethodArguments *args);
    IOReturn extBoNew(IOExternalMethodArguments *args);
    IOReturn extBoClose(IOExternalMethodArguments *args);
    IOReturn extVmInit(IOExternalMethodArguments *args);
    IOReturn extVmDestroy(IOExternalMethodArguments *args);
    IOReturn extVmBind(IOExternalMethodArguments *args);
    IOReturn extChannelInit(IOExternalMethodArguments *args);
    IOReturn extChannelDestroy(IOExternalMethodArguments *args);
    IOReturn extExec(IOExternalMethodArguments *args);
    IOReturn extSyncObjCreate(IOExternalMethodArguments *args);
    IOReturn extSyncObjWait(IOExternalMethodArguments *args);
    IOReturn extSyncObjSignal(IOExternalMethodArguments *args);
    IOReturn extSyncObjQuery(IOExternalMethodArguments *args);
    IOReturn extSyncObjDestroy(IOExternalMethodArguments *args);
    IOReturn extRegRead(IOExternalMethodArguments *args);
    IOReturn extPhase4Try(IOExternalMethodArguments *args);
    IOReturn extVbiosRead(IOExternalMethodArguments *args);
    IOReturn extBoImportIOSurface(IOExternalMethodArguments *args);
    IOReturn extPmuRpc(IOExternalMethodArguments *args);
    IOReturn extSuperSurfRw(IOExternalMethodArguments *args);
    IOReturn extPmuCmd(IOExternalMethodArguments *args);

    bool ownsSyncObjLocked(uint32_t syncObjId) const;
    void removeOwnedSyncObjLocked(uint32_t syncObjId);

    NVPascalCore *fCore {nullptr};
    NVPascalCore *fPendingCore {nullptr};
    bool          fRetainedCore {false};
    task_t        fTask {nullptr};
    IOLock       *fLock {nullptr};
    bool          fCleanedUp {false};

    ClientBo      fBos[kMaxClientBos] {};
    ClientVm      fVms[kMaxClientVms] {};
    ClientChannel fChannels[kMaxClientChannels] {};
    uint32_t      fOwnedSyncObjs[kMaxClientSyncObjs] {};
};

/// IOAccelerator-prefixed subclass of NVPascalUserClient so WindowServer and
/// App Sandbox (which match class prefix "IOAccel" and connection "IOAccelerator")
/// can open NVPascalAccel user clients backed by NVPascalCore.
class IOAccelPascalUserClient : public NVPascalUserClient {
    OSDeclareDefaultStructors(IOAccelPascalUserClient)
};

#endif // NV_PASCAL_USER_CLIENT_HPP
