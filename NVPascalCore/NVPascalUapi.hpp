#ifndef NV_PASCAL_UAPI_HPP
#define NV_PASCAL_UAPI_HPP

#include <stdint.h>

// IOUserClient externalMethod selectors (M3–M4 NVK-shaped UAPI)
enum : uint32_t {
    kNvUcGetParam       = 0U,
    kNvUcBoNew          = 1U,
    kNvUcBoClose        = 2U,
    kNvUcVmInit         = 3U,
    kNvUcVmDestroy      = 4U,
    kNvUcVmBind         = 5U,
    kNvUcChannelInit    = 6U,
    kNvUcChannelDestroy = 7U,
    kNvUcExec           = 8U,
    kNvUcSyncObjCreate  = 9U,
    kNvUcSyncObjWait    = 10U,
    kNvUcSyncObjSignal  = 11U,
    kNvUcSyncObjQuery   = 12U,
    kNvUcSyncObjDestroy = 13U,
    kNvUcRegRead        = 14U, // Read-only BAR0 register peek (PDISP/PTRIM/PMGR/PFIFO/PGRAPH status)
    kNvUcPhase4Try      = 15U, // Phase 4 best-effort PCIe link retrain & safe PTRIM write probe
    kNvUcVbiosRead       = 16U, // Read-only cached VBIOS ROM image reader (Phase 5)
    kNvUcBoImportIOSurface = 17U, // Import IOSurfaceID into GART BO for zero-copy GMMU binding
    kNvUcPmuRpc          = 18U, // Execute synchronous RM_PMU_CMD_FLAGS_RPC on booted PMU RTOS
    kNvUcSuperSurfRw     = 19U, // Read/write chunks of PMU SuperSurface (0x285c8 B) in VRAM
    kNvUcPmuCmd          = 20U, // Submit raw CMDQ packet (up to 48 B) + optional DMEM staging payload
    kNvUcSelectorCount   = 21U,
};

// BO allocation flags
enum : uint32_t {
    kNvBoFlagVram = (1U << 0), // Local GDDR5 VRAM (mapped via BAR1 for CPU access)
    kNvBoFlagGart = (1U << 1), // Pinned 64-bit PCIe system memory (SYS_COH)
};

// VM_BIND operation & page flags
enum : uint32_t {
    kNvVmBindOpMap     = 0U,
    kNvVmBindOpUnmap   = 1U,
    kNvVmBindOpMask    = 0x3U,
    kNvVmBindWriteable = (1U << 2),
};

// Channel engine target
enum : uint32_t {
    kNvEngineGr = 0U, // PGRAPH (3D 0xC197 + Compute 0xC1C0 + Copy 0xC1B5)
    kNvEngineCe = 1U, // Async Copy Engine (0xC1B5 on dedicated CE runlist)
};

// UAPI ABI structures (identical layout in kernel & x86_64 userland)
struct NVGetParamOut {
    uint32_t chipset;
    uint32_t gpcCount;
    uint32_t tpcCount;
    uint32_t ceCount;
    uint32_t goldenCtxSize;
    uint32_t numRunqs;
    uint32_t numChids;
    uint32_t reserved;
    uint64_t vramTotalBytes;
    uint64_t vramFreeBytes;
    uint64_t irqCount;
    uint64_t faultCount;
    uint64_t tdrCount;
};

struct NVBoNewIn {
    uint64_t sizeBytes;
    uint64_t alignBytes;
    uint32_t flags;
    uint32_t reserved;
};

struct NVBoNewOut {
    uint32_t boHandle;
    uint32_t flags;
    uint64_t actualSize;
    uint64_t gpuPhysOrBar1Offset;
};

struct NVBoImportIOSurfaceIn {
    uint32_t surfaceId;
    uint32_t reserved;
};

struct NVBoImportIOSurfaceOut {
    uint32_t boHandle;
    uint32_t width;
    uint32_t height;
    uint32_t bytesPerRow;
    uint32_t pixelFormat;
    uint32_t reserved;
    uint64_t actualSize;
};

struct NVVmInitIn {
    uint64_t limitBytes; // 0 = default 1 TB (1ULL << 40)
};

struct NVVmInitOut {
    uint32_t vmHandle;
    uint32_t reserved;
    uint64_t reservedFenceVa;
};

struct NVVmBindIn {
    uint32_t vmHandle;
    uint32_t boHandle;
    uint64_t gpuVa;
    uint64_t boOffset;
    uint64_t sizeBytes;
    uint32_t flags;
    uint8_t  pteKind;
    uint8_t  reservedPad[3];
};

struct NVChannelInitIn {
    uint32_t vmHandle;
    uint32_t engine; // kNvEngineGr or kNvEngineCe
};

struct NVChannelInitOut {
    uint32_t chanHandle;
    uint32_t hwChanId;
};

struct NVExecSegmentUapi {
    uint64_t gpuVa;
    uint32_t dwordCount;
    uint32_t reserved;
};

struct NVExecIn {
    static constexpr uint32_t kMaxSegments = 8U;
    static constexpr uint32_t kMaxWaits    = 4U;

    uint32_t          chanHandle;
    uint32_t          segmentCount;
    NVExecSegmentUapi segments[kMaxSegments];
    uint32_t          waitCount;
    uint32_t          signalSyncId;
    uint32_t          waitSyncIds[kMaxWaits];
    uint64_t          waitSyncVals[kMaxWaits];
    uint64_t          signalSyncVal;
    uint32_t          timeoutMs;
    uint32_t          reserved;
};

struct NVExecOut {
    uint64_t fenceSeq;
};

struct NVSyncObjWaitIn {
    uint32_t syncObjId;
    uint32_t reserved;
    uint64_t targetVal;
    uint64_t timeoutNs;
};

struct NVSyncObjWaitOut {
    uint64_t currentVal;
    int32_t  waitStatus;
    uint32_t reserved;
};

struct NVSyncObjSignalIn {
    uint32_t syncObjId;
    uint32_t reserved;
    uint64_t value;
};

struct NVSyncObjQueryOut {
    uint64_t currentVal;
    int32_t  lastError;
    uint32_t reserved;
};

enum : uint32_t {
    kNvPhase4ModePcieInfo    = 0U, // Read RP05 + PXSX + HDA PCIe LinkCap/Ctl/Sta/Ctl2
    kNvPhase4ModePcieRetrain = 1U, // Set TargetLinkSpeed (default 2 = Gen2) & trigger RP05 RetrainLink
    kNvPhase4ModePtrimWrite  = 2U, // Safe read-write-verify (and optional restore) on whitelisted PTRIM reg
};

struct NVPhase4TryIn {
    uint32_t mode;
    uint32_t regOffset;
    uint32_t writeVal;
    uint32_t flags; // mode 1: targetSpeed (0 -> 2); mode 2: bit 0 = restore original value
};

struct NVPhase4TryOut {
    uint32_t rpLinkCap;
    uint16_t rpLinkCtlBefore;
    uint16_t rpLinkStaBefore;
    uint16_t rpLinkCtl2Before;
    uint16_t rpLinkCtlAfter;
    uint16_t rpLinkStaAfter;
    uint16_t rpLinkCtl2After;

    uint32_t gpuLinkCap;
    uint16_t gpuLinkCtlBefore;
    uint16_t gpuLinkStaBefore;
    uint16_t gpuLinkCtl2Before;
    uint16_t gpuLinkCtlAfter;
    uint16_t gpuLinkStaAfter;
    uint16_t gpuLinkCtl2After;

    uint32_t regBefore;
    uint32_t regAfter;
    uint32_t pmcBoot0After;
    uint8_t  rpCapOff;
    uint8_t  gpuCapOff;
    uint8_t  hdaCapOff;
    uint8_t  reserved0;
    uint16_t hdaLinkCtl2;
    uint16_t hdaLinkSta;
    uint32_t status; // 0 = ok, 1 = no rp/cap found, 2 = training timeout, 3 = pri error
    uint32_t reserved1;
};

struct NVVbiosReadIn {
    uint32_t offset;
    uint32_t length; // clamped to <= 2048 bytes per call
};

struct NVVbiosReadOut {
    static constexpr uint32_t kMaxChunk = 2048U;
    uint32_t totalSize;
    uint32_t bytesRead;
    uint8_t  data[kMaxChunk];
};

struct NVPmuRpcIn {
    static constexpr uint32_t kMaxRpcBytes = 1536U;
    uint8_t  unitId;
    uint8_t  functionId;
    uint8_t  rpcFlags;
    uint8_t  reserved0;
    uint16_t payloadSize; // must be in [12, kMaxRpcBytes]
    uint16_t scratchSize;
    uint8_t  payload[kMaxRpcBytes];
};

struct NVPmuRpcOut {
    uint32_t rpcOk;       // 1 if PMU replied, 0 if sendRpc failed/timeout
    uint8_t  flcnStatus;
    uint8_t  reserved[3];
    uint16_t payloadSize;
    uint16_t reserved1;
    uint8_t  payload[NVPmuRpcIn::kMaxRpcBytes];
};

struct NVSuperSurfRwIn {
    static constexpr uint32_t kMaxChunk = 2048U;
    uint32_t offset;
    uint32_t length; // <= kMaxChunk
    uint32_t write;  // 0 = read into out.data, 1 = write in.data into SuperSurface
    uint32_t reserved;
    uint8_t  data[kMaxChunk];
};

struct NVSuperSurfRwOut {
    uint32_t totalSize;
    uint32_t bytesDone;
    uint8_t  data[NVSuperSurfRwIn::kMaxChunk];
};

struct NVPmuCmdIn {
    static constexpr uint32_t kMaxCmdBytes  = 48U;
    static constexpr uint32_t kMaxDmemBytes = 1536U;
    uint8_t  cmdSize;      // [4, kMaxCmdBytes], must match cmd[1]
    uint8_t  dmemPatchOff; // byte offset inside cmd[] to overwrite with dmemAddr (0xff = none)
    uint16_t dmemInLen;    // bytes from dmemIn to write at dmemAddr before submitting
    uint16_t dmemOutLen;   // bytes to read back from dmemAddr into out.dmemOut after reply
    uint16_t dmemAllocLen; // total DMEM range reserved (>= max(dmemInLen, dmemOutLen))
    uint8_t  cmd[kMaxCmdBytes];
    uint8_t  dmemIn[kMaxDmemBytes];
};

struct NVPmuCmdOut {
    uint32_t ok;         // 1 if CMDQ accepted and MSGQ replied, 0 on timeout/error
    uint32_t dmemAddr;   // DMEM address used for staging
    uint8_t  msgUnitId;
    uint8_t  msgSize;
    uint8_t  msgSeqId;
    uint8_t  msgType;
    uint32_t dmemOutLen;
    uint8_t  msg[64];    // raw MSGQ packet read back
    uint8_t  dmemOut[NVPmuCmdIn::kMaxDmemBytes];
};

#endif // NV_PASCAL_UAPI_HPP
