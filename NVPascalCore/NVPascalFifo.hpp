#ifndef NVPASCAL_FIFO_HPP
#define NVPASCAL_FIFO_HPP

#include "NVPascalMemory.hpp"
#include <IOKit/IOLocks.h>
#include <stdint.h>

class NVPascalCore;

/**
 * Pushbuffer segment descriptor passed by internal callers or IOUserClient EXEC.
 */
struct NVGpuPushSegment {
    uint64_t gpuVa;
    uint32_t dwordCount;
};

/**
 * Hardware channel state backed by INST (4 KB), RAMFC, BAR1 USERD,
 * GART GPFIFO ring, and (for GR channels) golden/cloned PGRAPH context.
 */
struct NVFifoChannel {
    bool     active {false};
    bool     reserved {false};
    bool     errored {false};
    bool     isGr {false};
    bool     priv {false};
    uint32_t id {0};
    uint32_t runlistId {0};
    uint32_t localRunq {0};

    uint64_t instVramAddr {0};
    NVPascalGpuVmm *vmm {nullptr};

    NVGartBuffer gpfifoGart {};
    uint64_t     gpfifoGpuVa {0};
    uint32_t     gpfifoEntries {0};
    uint32_t     gpPut {0};

    NVGartBuffer *fenceGart {nullptr};
    uint64_t      fenceGpuVa {0};
    volatile uint32_t *fenceCpu {nullptr};

    NVGartBuffer  postambleGart {};
    uint64_t      postambleGpuVa {0};
    uint32_t      postambleCursor {0};

    volatile uint32_t *userdCpu {nullptr};

    // Per-channel GR context & mapped circular buffers
    uint64_t grCtxVram {0};
    uint64_t grCtxGpuVa {0};
    uint64_t mmioVram {0};
    uint64_t mmioGpuVa {0};
    uint64_t pagepoolGpuVa {0};
    uint64_t bundleGpuVa {0};
    uint64_t attribCbGpuVa {0};
    uint32_t grCtxSize {0};

    uint64_t nextFenceSeq {1ULL};
    uint64_t completedSeq {0ULL};
};

/**
 * Tracked incomplete submission monitored by the TDR watchdog and MSI interrupt handler.
 */
struct NVPendingFence {
    bool     active {false};
    uint32_t chanId {0};
    uint64_t seq {0ULL};
    uint64_t deadlineNs {0ULL};
    uint32_t signalSyncObj {0};
    uint64_t signalValue {0ULL};
    IOReturn status {kIOReturnSuccess};
};

/**
 * Timeline synchronization object exposed to kernel waits and IOUserClient SYNCOBJ_*.
 */
struct NVSyncObj {
    bool     active {false};
    uint64_t value {0ULL};
    IOReturn lastError {kIOReturnSuccess};
};

/**
 * GP108 PFIFO, PBDMA, Runlist, Interrupt, Golden GR Context, CE DMA, SyncObj,
 * and TDR Watchdog Manager.
 */
struct NVPascalFifo {
    static constexpr uint32_t kMaxChannels      = 128U;
    static constexpr uint32_t kMaxRunlists      = 8U;
    static constexpr uint32_t kMaxPendingFences = 512U;
    static constexpr uint32_t kMaxSyncObjs      = 512U;

    IOLock *lock {nullptr};
    IOLock *ceLock {nullptr};

    uint32_t numRunqs {0};
    uint32_t numChids {0};
    uint32_t pmcStallMask {0};
    uint32_t pmcNonstallMask {0};

    // Shared USERD allocation in VRAM mapped via BAR1
    uint64_t userdVramAddr {0};
    uint64_t userdBytes {0};
    uint64_t userdBar1Offset {0};
    bool     userdMapped {false};

    // Per-runlist RAMRL buffers in VRAM (8 KB per runlist, two 4 KB ping-pong halves)
    uint64_t ramrlVramAddr[kMaxRunlists] {};
    uint32_t ramrlFlip[kMaxRunlists] {};

    // Internal kernel VM + CE2 async DMA channel (runlist 5) for fast GR context cloning
    NVPascalGpuVmm kernelVm {};
    NVGartBuffer   kernelFenceGart {};
    uint64_t       kernelFenceGpuVa {0};
    uint32_t       ceChanId {UINT32_MAX};

    // Captured Golden PGRAPH context template + shared GR global buffers in VRAM
    bool     goldenCaptured {false};
    uint64_t goldenCtxVram {0};
    uint32_t goldenCtxSize {0};
    uint64_t pagepoolVram {0};
    uint32_t pagepoolSize {0x20000U};
    uint64_t bundleVram {0};
    uint32_t bundleSize {0x3000U};
    uint64_t attribCbVram {0};
    uint32_t attribCbSize {0};

    // Counters / diagnostics
    uint64_t irqCount {0ULL};
    uint64_t faultCount {0ULL};
    uint64_t tdrCount {0ULL};
    bool     initialized {false};

    NVFifoChannel  channels[kMaxChannels] {};
    NVPendingFence pending[kMaxPendingFences] {};
    NVSyncObj      syncObjs[kMaxSyncObjs] {};

    bool init(NVPascalCore &core);
    void destroy(NVPascalCore &core);

    void enableHardwareInterrupts(const NVPascalCore &core) const;
    void disableHardwareInterrupts(const NVPascalCore &core) const;
    void handleInterrupt(NVPascalCore &core);
    void handleWatchdogTick(NVPascalCore &core);

    // SyncObj API
    bool createSyncObj(uint64_t initialVal, uint32_t &outId);
    void destroySyncObj(uint32_t syncObjId);
    bool signalSyncObj(uint32_t syncObjId, uint64_t value, IOReturn status = kIOReturnSuccess);
    bool querySyncObj(uint32_t syncObjId, uint64_t &outValue, IOReturn *outErr = nullptr);
    IOReturn waitSyncObj(NVPascalCore &core, uint32_t syncObjId, uint64_t targetVal, uint64_t timeoutNs);

    // Channel lifecycle & submission
    bool createChannel(NVPascalCore &core,
                       NVPascalGpuVmm &vmm,
                       NVGartBuffer &vmFenceGart,
                       uint64_t vmFenceGpuVa,
                       bool isGr,
                       bool priv,
                       uint32_t &outChanId);
    void destroyChannel(NVPascalCore &core, uint32_t chanId);

    bool submitExec(NVPascalCore &core,
                    uint32_t chanId,
                    const NVGpuPushSegment *segments,
                    uint32_t segmentCount,
                    const uint32_t *waitSyncIds,
                    const uint64_t *waitSyncVals,
                    uint32_t waitCount,
                    uint32_t signalSyncId,
                    uint64_t signalSyncVal,
                    uint32_t timeoutMs,
                    uint64_t &outSeq);

    bool copyVramWithCe(NVPascalCore &core, uint64_t dstVram, uint64_t srcVram, uint32_t bytes);

private:
    bool captureGoldenGrContext(NVPascalCore &core);
    bool attachGrContextToChannel(NVPascalCore &core, NVFifoChannel &ch);
    void detachGrContextFromChannel(NVPascalCore &core, NVFifoChannel &ch);

    bool commitRunlistLocked(NVPascalCore &core, uint32_t runlistId);
    void handleFifoInterruptLocked(NVPascalCore &core);
    void handleGrInterruptLocked(NVPascalCore &core);
    void recoverHungChannelLocked(NVPascalCore &core, uint32_t chanId, IOReturn err);
    void pollCompletionsLocked(NVPascalCore &core);
    bool runPmuAcrUnload(NVPascalCore &core);
};

#endif // NVPASCAL_FIFO_HPP
