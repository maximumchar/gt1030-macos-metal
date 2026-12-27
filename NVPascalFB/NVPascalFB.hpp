#ifndef NV_PASCAL_FB_HPP
#define NV_PASCAL_FB_HPP

#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "NVPascalAGDC.hpp"
#include "NVPascalDisp.hpp"
#include "NVPascalVbios.hpp"

struct NVPascalFBMode {
    IODisplayModeID modeId {0};
    uint32_t        width {0};
    uint32_t        height {0};
    uint32_t        refreshMilliHz {60000};
    uint64_t        pixelClockHz {0};
    uint16_t        hBlank {160};
    uint16_t        hSyncOffset {48};
    uint16_t        hSyncWidth {32};
    uint16_t        vBlank {30};
    uint16_t        vSyncOffset {3};
    uint16_t        vSyncWidth {5};
    uint16_t        widthMm {530};
    uint16_t        heightMm {300};
    bool            hSyncPositive {true};
    bool            vSyncPositive {true};
    bool            isDefault {false};
};

class NVPascalFB : public IOFramebuffer {
    OSDeclareDefaultStructors(NVPascalFB)

public:
    bool init(OSDictionary *dictionary = nullptr) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;

    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;

    IOReturn enableController(void) APPLE_KEXT_OVERRIDE;
    const char *getPixelFormats(void) APPLE_KEXT_OVERRIDE;
    IOItemCount getDisplayModeCount(void) APPLE_KEXT_OVERRIDE;
    IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) APPLE_KEXT_OVERRIDE;
    IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
                                          IODisplayModeInformation *info) APPLE_KEXT_OVERRIDE;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode,
                                         IOIndex depth) APPLE_KEXT_OVERRIDE;
    IOReturn getPixelInformation(IODisplayModeID displayMode,
                                 IOIndex depth,
                                 IOPixelAperture aperture,
                                 IOPixelInformation *pixelInfo) APPLE_KEXT_OVERRIDE;
    IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode,
                                   IOIndex *depth) APPLE_KEXT_OVERRIDE;
    IOReturn setDisplayMode(IODisplayModeID displayMode,
                            IOIndex depth) APPLE_KEXT_OVERRIDE;
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                         IOTimingInformation *info) APPLE_KEXT_OVERRIDE;
    IOReturn setGammaTable(UInt32 channelCount,
                           UInt32 dataCount,
                           UInt32 dataWidth,
                           void *data) APPLE_KEXT_OVERRIDE;
    IOReturn setGammaTable(UInt32 channelCount,
                           UInt32 dataCount,
                           UInt32 dataWidth,
                           void *data,
                           bool syncToVBL) APPLE_KEXT_OVERRIDE;

    IODeviceMemory *getApertureRange(IOPixelAperture aperture) APPLE_KEXT_OVERRIDE;
    IODeviceMemory *getVRAMRange(void) APPLE_KEXT_OVERRIDE;

    IOItemCount getConnectionCount(void) APPLE_KEXT_OVERRIDE;
    IOReturn getAttributeForConnection(IOIndex connectIndex,
                                       IOSelect attribute,
                                       uintptr_t *value) APPLE_KEXT_OVERRIDE;
    IOReturn setAttributeForConnection(IOIndex connectIndex,
                                       IOSelect attribute,
                                       uintptr_t value) APPLE_KEXT_OVERRIDE;
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) APPLE_KEXT_OVERRIDE;
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) APPLE_KEXT_OVERRIDE;

    bool hasDDCConnect(IOIndex connectIndex) APPLE_KEXT_OVERRIDE;
    IOReturn getDDCBlock(IOIndex connectIndex,
                         UInt32 blockNumber,
                         IOSelect blockType,
                         IOOptionBits options,
                         UInt8 *data,
                         IOByteCount *length) APPLE_KEXT_OVERRIDE;

    void setDDCClock(IOIndex bus, UInt32 value) APPLE_KEXT_OVERRIDE;
    void setDDCData(IOIndex bus, UInt32 value) APPLE_KEXT_OVERRIDE;
    bool readDDCClock(IOIndex bus) APPLE_KEXT_OVERRIDE;
    bool readDDCData(IOIndex bus) APPLE_KEXT_OVERRIDE;

    IOReturn registerForInterruptType(IOSelect interruptType,
                                      IOFBInterruptProc proc,
                                      OSObject *target,
                                      void *ref,
                                      void **interruptRef) APPLE_KEXT_OVERRIDE;
    IOReturn unregisterInterrupt(void *interruptRef) APPLE_KEXT_OVERRIDE;
    IOReturn setInterruptState(void *interruptRef, UInt32 state) APPLE_KEXT_OVERRIDE;
    IOReturn callPlatformFunction(const OSSymbol *functionName,
                                  bool waitForFunction,
                                  void *param1,
                                  void *param2,
                                  void *param3,
                                  void *param4) APPLE_KEXT_OVERRIDE;

    using PipeCompleteFn = void (*)(OSObject *target, uint32_t txId);

private:
    static constexpr uint32_t kMaxModes = 12U;

    struct InterruptRecord {
        bool              active {false};
        bool              enabled {false};
        IOSelect          type {0};
        IOFBInterruptProc proc {nullptr};
        OSObject         *target {nullptr};
        void             *ref {nullptr};
    };

    void populateDefaultModes();
    void probeMonitorEdid(bool preserveCurrentMode = false);
    void updateActiveModeTelemetry();
    void sampleScanoutRgbTelemetry();
    bool findCoreService(bool allowWait);
    bool allocateVramResources(bool allowWait);
    void releaseVramResources();
    bool applyCurrentDisplayMode(bool forceRetrain = false);
    uint32_t currentVblIntervalMs() const;
    uint32_t computeNextVblDelayUs() const;
    bool readHeadDpca(uint32_t &frameOut, uint32_t &lineOut, uint32_t &vTotalOut, uint32_t &vBlankStartOut) const;
    const NVPascalFBMode *findMode(IODisplayModeID modeId) const;
    static void vblTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void hpdTimerFired(OSObject *owner, IOTimerEventSource *sender);

    IOPCIDevice        *fPciDevice {nullptr};
    IOService          *fCoreService {nullptr};
    NVPascalAGDC       *fAgdc {nullptr};
    IOMemoryMap        *fBar0Map {nullptr};
    volatile uint8_t   *fBar0Virt {nullptr};
    uint32_t            fBar0Len {0};
    IODeviceMemory     *fVramMem {nullptr};
    IODeviceMemory     *fApertureMem {nullptr};
    IODeviceMemory     *fPushMem {nullptr};
    IOMemoryMap        *fPushMap {nullptr};
    IODeviceMemory     *fSyncMem {nullptr};
    IOMemoryMap        *fSyncMap {nullptr};

    IODeviceMemory     *fScanoutWcMem[2] {};
    IOMemoryMap        *fScanoutWcMap[2] {};
    volatile uint8_t   *fScanoutWcVirt[2] {};
    uint32_t            fFrontBufIdx {0};
    IOLock             *fPipeLock {nullptr};
    bool                fHasPendingFlip {false};
    uint32_t            fPendingFlipIdx {0};
    uint32_t            fPendingTxId {0};
    PipeCompleteFn      fPendingCompleteFn {nullptr};
    OSObject           *fPendingCompleteTarget {nullptr};
    uint64_t            fPipeFlipCount {0};

    uint64_t            fScanoutVramPhys {0};
    uint64_t            fScanoutBar1Offset {0};
    uint64_t            fDispVramPhys {0};
    uint64_t            fDispBar1Offset {0};
    bool                fInstUploaded {false};
    NVPascalDispHwState fHwState {};
    uint32_t            fModesetCount {0};

    NVPascalVbiosInfo   fVbios {};
    NVPascalEdidInfo    fEdid {};
    bool                fHasEdid {false};
    uint8_t             fEdidRaw[256] {};
    size_t              fEdidRawLen {0};
    uint8_t             fActiveI2cPort {0x1F};
    uint8_t             fActiveAuxCh {0x1F};
    uint8_t             fActiveSorIdx {0};
    uint8_t             fActiveLinkMask {2};
    bool                fActiveIsHdmi {true};
    uint8_t             fHpdPin {0xFF};
    bool                fHpdActiveLow {false};
    bool                fSclState {true};
    bool                fSdaState {true};

    NVPascalFBMode      fModes[kMaxModes] {};
    uint32_t            fModeCount {0};
    IODisplayModeID     fCurrentModeId {1};
    IOIndex             fCurrentDepth {0};
    bool                fControllerEnabled {false};
    uint32_t            fPowerState {1};

    IOWorkLoop         *fTimerWorkLoop {nullptr};
    IOWorkLoop         *fHpdWorkLoop {nullptr};
    IOTimerEventSource *fVblTimer {nullptr};
    IOTimerEventSource *fHpdTimer {nullptr};
    bool                fLastHpdValid {false};
    bool                fLastHpdConnected {false};
    bool                fHpdSettlePending {false};
    uint32_t            fHpdEventCount {0};
    uint32_t            fHpdPollCount {0};
    uint32_t            fEdidRetryTick {0};
    InterruptRecord     fVblIntr {};
    InterruptRecord     fConnectIntr {};
    uint32_t            fLastVblFrame {0};
    bool                fHaveLastVblFrame {false};
    uint64_t            fLastVblAbsTime {0};
};

#endif // NV_PASCAL_FB_HPP
