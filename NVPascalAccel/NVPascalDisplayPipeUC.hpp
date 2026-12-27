#ifndef NV_PASCAL_DISPLAY_PIPE_UC_HPP
#define NV_PASCAL_DISPLAY_PIPE_UC_HPP

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <stdint.h>

class NVPascalAccel;

struct __attribute__((packed)) NVDisplayPipeScalerOut {
    uint32_t data[6];
};
static_assert(sizeof(NVDisplayPipeScalerOut) == 24, "NVDisplayPipeScalerOut must be 24 bytes");

struct __attribute__((packed)) NVDisplayPipeRequestNotifyIn {
    uint64_t reserved0;
    uint64_t reserved1;
    uint32_t notifyType;
    uint32_t reserved2;
};
static_assert(sizeof(NVDisplayPipeRequestNotifyIn) == 24, "NVDisplayPipeRequestNotifyIn must be 24 bytes");

struct __attribute__((packed)) NVDisplayPipePlaneArgs {
    uint32_t op;
    uint32_t planeOptions;
    uint32_t surfaceId[2];
    float    srcRect[4];
    float    dstRect[4];
    float    dirtyRect[4];
};
static_assert(sizeof(NVDisplayPipePlaneArgs) == 64, "NVDisplayPipePlaneArgs must be 64 bytes");

struct __attribute__((packed)) NVDisplayPipeTransactionArgs {
    uint64_t               dirtyBits;
    uint64_t               reserved0;
    uint32_t               transactionId;
    uint32_t               transactionOptions;
    NVDisplayPipePlaneArgs planes[3];
    uint8_t                tail[64];
};
static_assert(sizeof(NVDisplayPipeTransactionArgs) == 280, "NVDisplayPipeTransactionArgs must be 280 bytes");

struct __attribute__((packed)) NVDisplayPipeTransactionWaitIn {
    uint32_t transactionId;
    uint32_t flags;
    uint32_t timeoutMs;
};
static_assert(sizeof(NVDisplayPipeTransactionWaitIn) == 12, "NVDisplayPipeTransactionWaitIn must be 12 bytes");

class IOAccelPascalDisplayPipeUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelPascalDisplayPipeUserClient)

public:
    bool initWithTask(task_t owningTask,
                      void *securityID,
                      UInt32 type,
                      OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) APPLE_KEXT_OVERRIDE;

    void setAccelInfo(uint32_t accelId, IOService *fbService);

    static void onPipeFlipComplete(OSObject *target, uint32_t txId);

private:
    void completeTransaction(uint32_t txId);
    IOReturn handleSetPipeIndex(IOExternalMethodArguments *args);
    IOReturn handleGetScaler(IOExternalMethodArguments *args);
    IOReturn handleGetCapabilities(IOExternalMethodArguments *args);
    IOReturn handleRequestNotify(IOExternalMethodArguments *args);
    IOReturn handleTransactionBegin(IOExternalMethodArguments *args);
    IOReturn handleTransactionEnd(IOExternalMethodArguments *args);
    IOReturn handleTransactionWait(IOExternalMethodArguments *args);
    IOReturn handleCopySurface(IOExternalMethodArguments *args);
    IOReturn handleTriage(IOExternalMethodArguments *args);
    IOReturn copyInputBytes(IOExternalMethodArguments *args, void *dst, uint32_t expectedLen);
    IOReturn copyOutputBytes(IOExternalMethodArguments *args, const void *src, uint32_t len);
    IOService *findSiblingFB();

    NVPascalAccel     *fProvider {nullptr};
    IOService         *fFbService {nullptr};
    task_t             fTask {nullptr};
    IOLock            *fLock {nullptr};
    uint32_t           fAccelId {4096U};
    uint32_t           fPipeIndex {0U};
    bool               fPipeBound {false};
    uint32_t           fNextTxId {1U};
    uint32_t           fCompletedTxId {0U};
    uint32_t           fLastSurfaceId {0U};
    bool               fHasNotifyRef {false};
    bool               fClosed {false};
    OSAsyncReference64 fNotifyRef {};
};

#endif // NV_PASCAL_DISPLAY_PIPE_UC_HPP
