#include "NVPascalAcr.hpp"
#include "NVPascalCore.hpp"
#include "NVPascalFirmware.hpp"

#define NV_LOG(fmt, ...) IOLog("NVPascalCore: " fmt "\n", ##__VA_ARGS__)

namespace {

// Falcon MMIO Register Offsets (relative to Falcon PRI base)
enum : uint32_t {
    FLCN_IRQSCLR    = 0x0004U,
    FLCN_IRQSTAT    = 0x0008U,
    FLCN_IRQMCLR    = 0x0014U,
    FLCN_IRQDEST    = 0x001CU,
    FLCN_MAILBOX0   = 0x0040U,
    FLCN_MAILBOX1   = 0x0044U,
    FLCN_ITFEN      = 0x0048U,
    FLCN_CTX_BIND   = 0x0054U,
    FLCN_CTX_COMMIT = 0x0058U,
    FLCN_BOOT_REG   = 0x0084U,
    FLCN_FBIF_CTL2  = 0x0090U,
    FLCN_ENG_CTL    = 0x00A4U,
    FLCN_BIND_STAT  = 0x00DCU,
    FLCN_CPUCTL     = 0x0100U,
    FLCN_BOOTVEC    = 0x0104U,
    FLCN_HWCFG      = 0x0108U,
    FLCN_DMACTL     = 0x010CU,
    FLCN_HWCFG1     = 0x012CU,
    FLCN_CPUCTL_AL  = 0x0130U,
    FLCN_IMEMC_BASE = 0x0180U,
    FLCN_IMEMD_BASE = 0x0184U,
    FLCN_IMEMT_BASE = 0x0188U,
    FLCN_DMEMC_BASE = 0x01C0U,
    FLCN_DMEMD_BASE = 0x01C4U,
    FLCN_SCTL       = 0x0240U,
    FLCN_ENG_RESET  = 0x03C0U,
    FLCN_DEBUG_REG  = 0x0408U,
    FLCN_TRANSCFG_0 = 0x0600U,
    FLCN_TRANSCFG_1 = 0x0604U,
    FLCN_BAR_CTL    = 0x0624U,

    SEC2_CMDQ_HEAD0 = 0x0A00U,
    SEC2_CMDQ_TAIL0 = 0x0A04U,
    SEC2_MSGQ_HEAD0 = 0x0A30U,
    SEC2_MSGQ_TAIL0 = 0x0A34U,
    FLCN_EMEMC_BASE = 0x0AC0U,
    FLCN_EMEMD_BASE = 0x0AC4U,
};

enum : uint32_t {
    FALCON_DMAIDX_UCODE      = 0U,
    FALCON_DMAIDX_VIRT       = 1U,
    FALCON_SEC2_DMAIDX_UCODE = 6U,
};

enum : uint32_t {
    LSF_ID_PMU   = 0U,
    LSF_ID_FECS  = 2U,
    LSF_ID_GPCCS = 3U,
    LSF_ID_SEC2  = 7U,
};

constexpr uint32_t kLsfForcePrivLoad   = 0x00000008U;
constexpr uint32_t kWprIdInvalid       = 0xFFFFFFFFU;
constexpr uint32_t kWprStatusCopy      = 1U;
constexpr uint32_t kSec2EmemAddr       = 0x01000000U;
constexpr uint8_t  kSec2UnitAcr        = 0x08U;
constexpr uint8_t  kSec2AcrCmdBootFlcn = 0x00U;

#pragma pack(push, 1)
struct NvfwBinHdr {
    uint32_t binMagic;
    uint32_t binVer;
    uint32_t binSize;
    uint32_t headerOffset;
    uint32_t dataOffset;
    uint32_t dataSize;
};

struct NvfwBlDesc {
    uint32_t startTag;
    uint32_t dmemLoadOff;
    uint32_t codeOff;
    uint32_t codeSize;
    uint32_t dataOff;
    uint32_t dataSize;
};

struct NvfwHsHeader {
    uint32_t sigDbgOffset;
    uint32_t sigDbgSize;
    uint32_t sigProdOffset;
    uint32_t sigProdSize;
    uint32_t patchLoc;
    uint32_t patchSig;
    uint32_t hdrOffset;
    uint32_t hdrSize;
};

struct NvfwHsLoadHeader {
    uint32_t nonSecCodeOff;
    uint32_t nonSecCodeSize;
    uint32_t dataDmaBase;
    uint32_t dataSize;
    uint32_t numApps;
    uint32_t apps[2]; // [0]=imem_off, [numApps+0]=imem_size when numApps==1
};

struct NvfwLsDescHead {
    uint32_t descriptorSize;
    uint32_t imageSize;
    uint32_t toolsVersion;
    uint32_t appVersion;
    char     date[64];
    uint32_t bootloaderStartOffset;
    uint32_t bootloaderSize;
    uint32_t bootloaderImemOffset;
    uint32_t bootloaderEntryPoint;
    uint32_t appStartOffset;
    uint32_t appSize;
    uint32_t appImemOffset;
    uint32_t appImemEntry;
    uint32_t appDmemOffset;
    uint32_t appResidentCodeOffset;
    uint32_t appResidentCodeSize;
    uint32_t appResidentDataOffset;
    uint32_t appResidentDataSize;
};

struct FlcnBlDmemDescV2 {
    uint32_t reserved[4];
    uint32_t signature[4];
    uint32_t ctxDma;
    uint64_t codeDmaBase;
    uint32_t nonSecCodeOff;
    uint32_t nonSecCodeSize;
    uint32_t secCodeOff;
    uint32_t secCodeSize;
    uint32_t codeEntryPoint;
    uint64_t dataDmaBase;
    uint32_t dataSize;
    uint32_t argc;
    uint32_t argv;
};

struct WprHeaderV1 {
    uint32_t falconId;
    uint32_t lsbOffset;
    uint32_t bootstrapOwner;
    uint32_t lazyBootstrap;
    uint32_t binVersion;
    uint32_t status;
};

struct LsfSignatureV1 {
    uint8_t  prdKeys[2][16];
    uint8_t  dbgKeys[2][16];
    uint32_t bPrdPresent;
    uint32_t bDbgPresent;
    uint32_t falconId;
    uint32_t supportsVersioning;
    uint32_t version;
    uint32_t depmapCount;
    uint8_t  depmap[11 * 2 * 4];
    uint8_t  kdf[16];
};

struct LsbHeaderTail {
    uint32_t ucodeOff;
    uint32_t ucodeSize;
    uint32_t dataSize;
    uint32_t blCodeSize;
    uint32_t blImemOff;
    uint32_t blDataOff;
    uint32_t blDataSize;
    uint32_t appCodeOff;
    uint32_t appCodeSize;
    uint32_t appDataOff;
    uint32_t appDataSize;
    uint32_t flags;
};

struct LsbHeaderV1 {
    LsfSignatureV1 signature;
    LsbHeaderTail  tail;
};

struct NvfwFalconMsgHdr {
    uint8_t unitId;
    uint8_t size;
    uint8_t ctrlFlags;
    uint8_t seqId;
};

struct NvSec2InitMsg {
    NvfwFalconMsgHdr hdr;
    uint8_t  msgType;
    uint8_t  numQueues;
    uint16_t osDebugEntryPoint;
    struct {
        uint32_t offset;
        uint16_t size;
        uint8_t  index;
        uint8_t  id;
    } queueInfo[2];
    uint32_t swManagedAreaOffset;
    uint16_t swManagedAreaSize;
};
#pragma pack(pop)

// FlcnAcrDescV1 uses natural C struct alignment (64-bit ucodeBlobBase aligned to 8).
struct FlcnAcrDescV1 {
    uint8_t  reservedDmem[0x200];
    uint32_t signatures[4];
    uint32_t wprRegionId;
    uint32_t wprOffset;
    uint32_t mmuMemoryRange;
    struct {
        uint32_t noRegions;
        struct {
            uint32_t startAddr;
            uint32_t endAddr;
            uint32_t regionId;
            uint32_t readMask;
            uint32_t writeMask;
            uint32_t clientMask;
            uint32_t shadowMemStartAddr;
        } regionProps[2];
    } regions;
    uint32_t ucodeBlobSize;
    uint64_t ucodeBlobBase;
    struct {
        uint32_t vprEnabled;
        uint32_t vprStart;
        uint32_t vprEnd;
        uint32_t hdcpPolicies;
    } vprDesc;
};

struct NvSec2AcrBootstrapFalconCmd {
    NvfwFalconMsgHdr hdr;
    uint8_t  cmdType;
    uint8_t  pad[3];
    uint32_t flags;
    uint32_t falconId;
};

struct NvSec2AcrBootstrapFalconMsg {
    NvfwFalconMsgHdr hdr;
    uint8_t  msgType;
    uint8_t  pad[3];
    uint32_t errorCode;
    uint32_t falconId;
};

static_assert(sizeof(FlcnBlDmemDescV2) == 84, "FlcnBlDmemDescV2 ABI size");
static_assert(sizeof(WprHeaderV1) == 24, "WprHeaderV1 ABI size");
static_assert(sizeof(LsfSignatureV1) == 192, "LsfSignatureV1 ABI size");
static_assert(sizeof(LsbHeaderV1) == 240, "LsbHeaderV1 ABI size");
static_assert(sizeof(NvfwFalconMsgHdr) == 4, "NvfwFalconMsgHdr ABI size");
static_assert(sizeof(NvSec2AcrBootstrapFalconCmd) == 16, "SEC2 ACR cmd ABI size");
static_assert(sizeof(NvSec2AcrBootstrapFalconMsg) == 16, "SEC2 ACR msg ABI size");

inline uint32_t alignUp(uint32_t v, uint32_t a) {
    return (v + (a - 1U)) & ~(a - 1U);
}

inline uint64_t alignUp64(uint64_t v, uint64_t a) {
    return (v + (a - 1ULL)) & ~(a - 1ULL);
}

inline uint32_t readU32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Falcon PIO / Reset / Bind Helpers
bool falconReset(NVPascalCore &core, uint32_t base, int resetBit) {
    if (resetBit >= 0) {
        core.regMask32(NV_PMC_ENABLE, 1U << resetBit, 0U);
        IODelay(10);
        core.regMask32(NV_PMC_ENABLE, 0U, 1U << resetBit);
    }

    // Engine-level Falcon reset pulse (gp102_flcn_reset_eng)
    core.regMask32(base + FLCN_ENG_RESET, 0x1U, 0x1U);
    IODelay(10);
    core.regMask32(base + FLCN_ENG_RESET, 0x1U, 0x0U);

    if (!core.regWaitMask32(base + FLCN_DMACTL, 0x6U, 0x0U, 20000U)) {
        NV_LOG("ERROR: Falcon 0x%06x mem scrub timeout (DMACTL=0x%08x)",
               base, core.regRead32(base + FLCN_DMACTL));
        return false;
    }

    core.regWrite32(base + FLCN_BOOT_REG, core.regRead32(NV_PMC_BOOT_0));
    return true;
}

bool falconBindInst(NVPascalCore &core, uint32_t base, uint64_t instAddr) {
    // PMU places its FBIF aperture registers at +0x0E00 rather than +0x0600.
    uint32_t fbifBase = (base == 0x0010A000U) ? (base + 0x0E00U) : (base + 0x0600U);
    core.regMask32(base + FLCN_ITFEN, 0x1U, 0x1U);
    core.regMask32(fbifBase + 4U, 0x7U, 0x0U); // DMAIDX_VIRT = local VRAM virtual
    core.regWrite32(base + FLCN_CTX_BIND,
                    (1U << 30) | (0U << 28) | static_cast<uint32_t>(instAddr >> 12));
    core.regMask32(base + FLCN_FBIF_CTL2, 0x00010000U, 0x00010000U);
    core.regMask32(base + FLCN_ENG_CTL, 0x00000008U, 0x00000008U);

    if (!core.regWaitMask32(base + FLCN_IRQSTAT, 0x8U, 0x8U, 10000U)) {
        NV_LOG("ERROR: Falcon 0x%06x bind IRQ timeout (IRQSTAT=0x%08x BIND=0x%08x)",
               base, core.regRead32(base + FLCN_IRQSTAT), core.regRead32(base + FLCN_BIND_STAT));
        return false;
    }
    if (!core.regWaitMask32(base + FLCN_BIND_STAT, 0x7000U, 0x5000U, 10000U)) {
        NV_LOG("ERROR: Falcon 0x%06x bind state != 5 (0x%08x)",
               base, core.regRead32(base + FLCN_BIND_STAT));
        return false;
    }

    core.regMask32(base + FLCN_IRQSCLR, 0x8U, 0x8U);
    core.regMask32(base + FLCN_CTX_COMMIT, 0x2U, 0x2U);

    if (!core.regWaitMask32(base + FLCN_BIND_STAT, 0x7000U, 0x0U, 10000U)) {
        NV_LOG("ERROR: Falcon 0x%06x bind commit timeout (0x%08x)",
               base, core.regRead32(base + FLCN_BIND_STAT));
        return false;
    }
    return true;
}

void falconLoadImem(NVPascalCore &core,
                    uint32_t base,
                    const uint8_t *data,
                    uint32_t size,
                    uint32_t imemBase,
                    uint16_t startTag,
                    bool sec) {
    uint32_t paddedWords = alignUp(size, 256U) / 4U;
    uint32_t fullWords   = size / 4U;
    uint32_t remBytes    = size & 3U;

    core.regWrite32(base + FLCN_IMEMC_BASE,
                    imemBase | (1U << 24) | (sec ? (1U << 28) : 0U));

    uint16_t tag = startTag;
    for (uint32_t i = 0; i < paddedWords; ++i) {
        if ((i & 0x3FU) == 0U) {
            core.regWrite32(base + FLCN_IMEMT_BASE, tag++);
        }
        uint32_t word = 0U;
        if (i < fullWords) {
            word = readU32(data + (i * 4U));
        } else if (i == fullWords && remBytes > 0U) {
            for (uint32_t b = 0; b < remBytes; ++b) {
                word |= static_cast<uint32_t>(data[i * 4U + b]) << (b * 8U);
            }
        }
        core.regWrite32(base + FLCN_IMEMD_BASE, word);
    }
}

inline void selectFalconDataPort(uint32_t addr,
                                 uint32_t &ctlOff,
                                 uint32_t &dataOff,
                                 uint32_t &localAddr) {
    if (addr >= kSec2EmemAddr) {
        ctlOff    = FLCN_EMEMC_BASE;
        dataOff   = FLCN_EMEMD_BASE;
        localAddr = addr - kSec2EmemAddr;
    } else {
        ctlOff    = FLCN_DMEMC_BASE;
        dataOff   = FLCN_DMEMD_BASE;
        localAddr = addr;
    }
}

void falconWriteDmem(NVPascalCore &core,
                     uint32_t base,
                     const void *data,
                     uint32_t size,
                     uint32_t dmemBase) {
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    uint32_t words       = alignUp(size, 4U) / 4U;
    uint32_t ctlOff      = 0U;
    uint32_t dataOff     = 0U;
    uint32_t localAddr   = 0U;
    selectFalconDataPort(dmemBase, ctlOff, dataOff, localAddr);

    core.regWrite32(base + ctlOff, localAddr | (1U << 24));
    for (uint32_t i = 0; i < words; ++i) {
        uint32_t word = 0U;
        uint32_t off  = i * 4U;
        for (uint32_t b = 0; b < 4U && (off + b) < size; ++b) {
            word |= static_cast<uint32_t>(bytes[off + b]) << (b * 8U);
        }
        core.regWrite32(base + dataOff, word);
    }
}

void falconReadDmem(NVPascalCore &core,
                    uint32_t base,
                    void *dst,
                    uint32_t size,
                    uint32_t dmemBase) {
    uint8_t *out       = static_cast<uint8_t *>(dst);
    uint32_t words     = alignUp(size, 4U) / 4U;
    uint32_t ctlOff    = 0U;
    uint32_t dataOff   = 0U;
    uint32_t localAddr = 0U;
    selectFalconDataPort(dmemBase, ctlOff, dataOff, localAddr);

    core.regWrite32(base + ctlOff, localAddr | (1U << 25));
    for (uint32_t i = 0; i < words; ++i) {
        uint32_t word = core.regRead32(base + dataOff);
        uint32_t off  = i * 4U;
        for (uint32_t b = 0; b < 4U && (off + b) < size; ++b) {
            out[off + b] = static_cast<uint8_t>((word >> (b * 8U)) & 0xFFU);
        }
    }
}

struct LsfImageSpec {
    uint32_t       falconId;
    const char    *name;
    bool           lazyBootstrap;
    uint32_t       flags;
    uint32_t       ctxDma;
    uint32_t       argc;
    uint32_t       argv;

    // Layout inside WPR
    uint32_t       blSize;
    uint32_t       blImemOffset;
    uint32_t       appStartOffset;
    uint32_t       appSize;
    uint32_t       appImemEntry;
    uint32_t       appResCodeOff;
    uint32_t       appResCodeSize;
    uint32_t       appResDataOff;
    uint32_t       appResDataSize;
    uint32_t       ucodeSize;
    uint32_t       dataSize;
    uint32_t       imgTotalSize;

    // Source segments written sequentially at offsetImg
    const uint8_t *seg0;
    uint32_t       seg0Len;
    uint32_t       seg0PadLen;
    const uint8_t *seg1;
    uint32_t       seg1Len;
    uint32_t       seg1PadLen;
    const uint8_t *seg2;
    uint32_t       seg2Len;
    uint32_t       seg2PadLen;

    const uint8_t *sigData;
    uint32_t       sigSize;

    // Assigned WPR offsets
    uint32_t       offsetLsb;
    uint32_t       offsetImg;
    uint32_t       offsetBld;
};

bool buildLsfFromDesc(uint32_t falconId,
                      const char *name,
                      bool lazyBootstrap,
                      uint32_t ctxDma,
                      uint32_t argv,
                      const NVFirmwareBlob &descBlob,
                      const NVFirmwareBlob &imgBlob,
                      const NVFirmwareBlob &sigBlob,
                      LsfImageSpec &out) {
    if (descBlob.size < sizeof(NvfwLsDescHead)) {
        return false;
    }
    NvfwLsDescHead desc {};
    bcopy(descBlob.data, &desc, sizeof(desc));

    out.falconId       = falconId;
    out.name           = name;
    out.lazyBootstrap  = lazyBootstrap;
    out.flags          = 0U;
    out.ctxDma         = ctxDma;
    out.argc           = 1U;
    out.argv           = argv;

    out.blSize         = alignUp(desc.bootloaderSize, 256U);
    out.blImemOffset   = desc.bootloaderImemOffset;
    out.appStartOffset = desc.appStartOffset;
    out.appSize        = alignUp(desc.appSize, 256U);
    out.appImemEntry   = desc.appImemEntry;
    out.appResCodeOff  = desc.appResidentCodeOffset;
    out.appResCodeSize = desc.appResidentCodeSize;
    out.appResDataOff  = desc.appResidentDataOffset;
    out.appResDataSize = desc.appResidentDataSize;
    out.ucodeSize      = alignUp(out.appResDataOff, 256U) + out.blSize;
    out.dataSize       = out.appSize + out.blSize - out.ucodeSize;
    out.imgTotalSize   = imgBlob.size;

    out.seg0           = imgBlob.data;
    out.seg0Len        = imgBlob.size;
    out.seg0PadLen     = imgBlob.size;
    out.seg1           = nullptr;
    out.seg1Len        = 0U;
    out.seg1PadLen     = 0U;
    out.seg2           = nullptr;
    out.seg2Len        = 0U;
    out.seg2PadLen     = 0U;

    out.sigData        = sigBlob.data;
    out.sigSize        = sigBlob.size;
    return true;
}

bool buildLsfFromBlInstData(uint32_t falconId,
                            const char *name,
                            uint32_t flags,
                            const NVFirmwareBlob &blBlob,
                            const NVFirmwareBlob &instBlob,
                            const NVFirmwareBlob &dataBlob,
                            const NVFirmwareBlob &sigBlob,
                            LsfImageSpec &out) {
    if (blBlob.size < sizeof(NvfwBinHdr)) {
        return false;
    }
    NvfwBinHdr hdr {};
    bcopy(blBlob.data, &hdr, sizeof(hdr));
    if ((hdr.headerOffset + sizeof(NvfwBlDesc)) > blBlob.size ||
        (hdr.dataOffset + hdr.dataSize) > blBlob.size) {
        return false;
    }
    NvfwBlDesc desc {};
    bcopy(blBlob.data + hdr.headerOffset, &desc, sizeof(desc));

    uint32_t blSz   = alignUp(desc.codeSize, 256U);
    uint32_t codeSz = alignUp(instBlob.size, 256U);
    uint32_t dataSz = alignUp(dataBlob.size, 256U);
    if ((hdr.dataOffset + blSz) > blBlob.size) {
        return false;
    }

    out.falconId       = falconId;
    out.name           = name;
    out.lazyBootstrap  = true;
    out.flags          = flags;
    out.ctxDma         = FALCON_DMAIDX_UCODE;
    out.argc           = 0U;
    out.argv           = 0U;

    out.blSize         = blSz;
    out.blImemOffset   = desc.startTag << 8;
    out.appStartOffset = blSz;
    out.appSize        = codeSz + dataSz;
    out.appImemEntry   = 0U;
    out.appResCodeOff  = 0U;
    out.appResCodeSize = codeSz;
    out.appResDataOff  = codeSz;
    out.appResDataSize = dataSz;
    out.ucodeSize      = alignUp(out.appResDataOff, 256U) + out.blSize;
    out.dataSize       = out.appSize + out.blSize - out.ucodeSize;
    out.imgTotalSize   = blSz + codeSz + dataSz;

    out.seg0           = blBlob.data + hdr.dataOffset;
    out.seg0Len        = desc.codeSize;
    out.seg0PadLen     = blSz;
    out.seg1           = instBlob.data;
    out.seg1Len        = instBlob.size;
    out.seg1PadLen     = codeSz;
    out.seg2           = dataBlob.data;
    out.seg2Len        = dataBlob.size;
    out.seg2PadLen     = dataSz;

    out.sigData        = sigBlob.data;
    out.sigSize        = sigBlob.size;
    return true;
}

bool sec2SendAcrBootstrap(NVPascalCore &core,
                          uint32_t sec2Base,
                          uint32_t cmdqIdx,
                          uint32_t cmdqOff,
                          uint32_t cmdqSize,
                          uint32_t msgqIdx,
                          uint32_t msgqOff,
                          uint8_t seqId,
                          uint32_t targetFalconId,
                          const char *targetName,
                          uint32_t flags) {
    uint32_t cmdHeadReg = sec2Base + SEC2_CMDQ_HEAD0 + (cmdqIdx * 8U);
    uint32_t cmdTailReg = sec2Base + SEC2_CMDQ_TAIL0 + (cmdqIdx * 8U);
    uint32_t msgHeadReg = sec2Base + SEC2_MSGQ_HEAD0 + (msgqIdx * 8U);
    uint32_t msgTailReg = sec2Base + SEC2_MSGQ_TAIL0 + (msgqIdx * 8U);

    uint32_t head = core.regRead32(cmdHeadReg);
    uint32_t tail = core.regRead32(cmdTailReg);

    NvSec2AcrBootstrapFalconCmd cmd {};
    cmd.hdr.unitId    = kSec2UnitAcr;
    cmd.hdr.size      = sizeof(cmd);
    cmd.hdr.ctrlFlags = 0x3U; // STATUS | INTR
    cmd.hdr.seqId     = seqId;
    cmd.cmdType       = kSec2AcrCmdBootFlcn;
    cmd.flags         = flags;
    cmd.falconId      = targetFalconId;

    if (cmdqSize < sizeof(cmd)) {
        NV_LOG("ERROR: invalid SEC2 CMDQ size %u", cmdqSize);
        return false;
    }

    if (head >= tail && (cmdqOff + cmdqSize - head) < (sizeof(cmd) + sizeof(NvfwFalconMsgHdr))) {
        NvfwFalconMsgHdr rewind {};
        rewind.unitId = 0x00U; // NV_FALCON_CMD_UNIT_ID_REWIND
        rewind.size   = sizeof(rewind);
        falconWriteDmem(core, sec2Base, &rewind, sizeof(rewind), head);
        head = cmdqOff;
    }

    falconWriteDmem(core, sec2Base, &cmd, sizeof(cmd), head);
    core.regWrite32(cmdHeadReg, head + alignUp(sizeof(cmd), 4U));

    // Poll MSGQ head != tail for ACR bootstrap reply
    constexpr uint32_t kTimeoutUs = 2000000U;
    uint32_t elapsed = 0U;
    uint32_t msgHead = 0U;
    uint32_t msgTail = 0U;

    while (elapsed < kTimeoutUs) {
        msgHead = core.regRead32(msgHeadReg);
        msgTail = core.regRead32(msgTailReg);
        if (msgHead != msgTail) {
            break;
        }
        IODelay(50);
        elapsed += 50U;
    }

    if (msgHead == msgTail) {
        NV_LOG("ERROR: SEC2 ACR_BOOTSTRAP_FALCON(%s) timeout", targetName);
        return false;
    }

    if (msgHead < msgTail) {
        msgTail = msgqOff;
    }

    NvSec2AcrBootstrapFalconMsg reply {};
    falconReadDmem(core, sec2Base, &reply, sizeof(reply), msgTail);
    core.regWrite32(msgTailReg, msgTail + alignUp(reply.hdr.size, 4U));
    core.regWrite32(sec2Base + FLCN_IRQSCLR, 0x00000040U);

    if (reply.errorCode != 0U || reply.falconId != targetFalconId) {
        NV_LOG("ERROR: SEC2 ACR_BOOTSTRAP_FALCON(%s) failed: err=0x%08x id=%u",
               targetName, reply.errorCode, reply.falconId);
        return false;
    }

    NV_LOG("SEC2 ACR authenticated & loaded LS Falcon: %s (id=%u)", targetName, targetFalconId);
    return true;
}

} // namespace

uint64_t NVPascalVmm::praminRead64(NVPascalCore &core, uint64_t addr) {
    uint64_t lo = core.praminRead32(addr);
    uint64_t hi = core.praminRead32(addr + 4ULL);
    return (hi << 32) | lo;
}

void NVPascalVmm::praminWrite64(NVPascalCore &core, uint64_t addr, uint64_t val) {
    core.praminWrite32(addr, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    core.praminWrite32(addr + 4ULL, static_cast<uint32_t>(val >> 32));
}

uint64_t NVPascalVmm::ensureChildTable(NVPascalCore &core, uint64_t entryAddr) {
    uint64_t pde = praminRead64(core, entryAddr);
    if ((pde & (3ULL << 1)) != 0ULL) {
        return (pde & ~0xFFULL) << 4;
    }

    uint64_t child = core.vramAlloc(0x1000ULL, 0x1000ULL, true);
    if (child == 0ULL) {
        return 0ULL;
    }
    // gp100_vmm_pde: aperture=1 (VRAM) in bits [2:1], bit 0 stays 0.
    praminWrite64(core, entryAddr, (child >> 4) | (1ULL << 1));
    return child;
}

bool NVPascalVmm::init(NVPascalCore &core, uint64_t vmmLimitBytes) {
    instAddr = core.vramAlloc(0x1000ULL, 0x1000ULL, true);
    pd3Addr  = core.vramAlloc(0x1000ULL, 0x1000ULL, true);
    limit    = vmmLimitBytes;
    if (instAddr == 0ULL || pd3Addr == 0ULL || limit < 0x1000ULL) {
        return false;
    }

    // gp100_vmm_join: PDB at inst+0x200 (VER2 | 64K big page), limit-1 at inst+0x208
    uint64_t pdbEntry = pd3Addr | (1ULL << 10) | (1ULL << 11);
    praminWrite64(core, instAddr + 0x0200ULL, pdbEntry);
    praminWrite64(core, instAddr + 0x0208ULL, limit - 1ULL);
    return true;
}

bool NVPascalVmm::mapVram4K(NVPascalCore &core,
                            uint64_t va,
                            uint64_t vramPhys,
                            uint64_t sizeBytes) const {
    if (pd3Addr == 0ULL || (va & 0xFFFULL) != 0ULL || (vramPhys & 0xFFFULL) != 0ULL) {
        return false;
    }

    uint64_t pages = alignUp64(sizeBytes, 0x1000ULL) >> 12;
    for (uint64_t p = 0; p < pages; ++p) {
        uint64_t curVa   = va + (p << 12);
        uint64_t curPhys = vramPhys + (p << 12);

        uint64_t pd3Idx = (curVa >> 47) & 0x3ULL;
        uint64_t pd2Idx = (curVa >> 38) & 0x1FFULL;
        uint64_t pd1Idx = (curVa >> 29) & 0x1FFULL;
        uint64_t pd0Idx = (curVa >> 21) & 0xFFULL;
        uint64_t sptIdx = (curVa >> 12) & 0x1FFULL;

        uint64_t pd2 = ensureChildTable(core, pd3Addr + (pd3Idx * 8ULL));
        uint64_t pd1 = pd2 ? ensureChildTable(core, pd2 + (pd2Idx * 8ULL)) : 0ULL;
        uint64_t pd0 = pd1 ? ensureChildTable(core, pd1 + (pd1Idx * 8ULL)) : 0ULL;
        // PD0 entries are 16B: +0 is LPT (64K), +8 is SPT (4K).
        uint64_t spt = pd0 ? ensureChildTable(core, pd0 + (pd0Idx * 16ULL) + 8ULL) : 0ULL;
        if (spt == 0ULL) {
            return false;
        }

        // gp100_vmm_pgt_pte: VALID (bit 0) | VRAM (aperture 0 in bits [2:1])
        uint64_t pte = (curPhys >> 4) | 1ULL;
        praminWrite64(core, spt + (sptIdx * 8ULL), pte);
    }
    return true;
}

bool NVPascalVmm::flushTlb(NVPascalCore &core, bool hubOnly) const {
    if (!core.regWaitMask32(NV_PFB_PRI_MMU_CTRL, 0x00FF0000U, 0x00FF0000U, 50000U)) {
        // Fallback check: non-zero free flush slots in bits [23:16]
        if ((core.regRead32(NV_PFB_PRI_MMU_CTRL) & 0x00FF0000U) == 0U) {
            NV_LOG("ERROR: MMU TLB flush slots busy (0x100c80=0x%08x)",
                   core.regRead32(NV_PFB_PRI_MMU_CTRL));
            return false;
        }
    }

    uint64_t pdbAddrField = (pd3Addr >> 12) << 4; // VRAM target = 0 in bits [3:0]
    core.regWrite32(NV_PFB_PRI_MMU_INVALIDATE_PDB, static_cast<uint32_t>(pdbAddrField));
    core.regWrite32(NV_PFB_PRI_MMU_INVALIDATE_PDB_HI, static_cast<uint32_t>(pdbAddrField >> 32));
    core.regWrite32(NV_PFB_PRI_MMU_INVALIDATE, 0x80000000U | 0x1U | (hubOnly ? 0x4U : 0x0U));

    if (!core.regWaitMask32(NV_PFB_PRI_MMU_CTRL, 0x00008000U, 0x00008000U, 50000U)) {
        NV_LOG("ERROR: MMU TLB invalidate queue timeout (0x100c80=0x%08x)",
               core.regRead32(NV_PFB_PRI_MMU_CTRL));
        return false;
    }
    return true;
}

bool nvPascalInitBar2Mmu(NVPascalCore &core, NVPascalVmm &bar2Vmm) {
    volatile uint8_t *bar2Virt = core.getBar2Virt();
    IOByteCount       bar2Len  = core.getBar2Len();
    if (!bar2Virt || bar2Len < 0x1000U) {
        NV_LOG("WARN: skipping BAR2 MMU bring-up (BAR2 unmapped)");
        return false;
    }

    if (!bar2Vmm.init(core, static_cast<uint64_t>(bar2Len))) {
        NV_LOG("ERROR: failed to allocate BAR2 INSTMEM / PD3");
        return false;
    }

    uint64_t testPage = core.vramAlloc(0x1000ULL, 0x1000ULL, true);
    if (testPage == 0ULL || !bar2Vmm.mapVram4K(core, 0ULL, testPage, 0x1000ULL)) {
        NV_LOG("ERROR: failed to map BAR2 test page");
        return false;
    }

    if (!bar2Vmm.flushTlb(core, true)) {
        return false;
    }

    core.regWrite32(NV_PBUS_BAR2_BLOCK, 0x80000000U | static_cast<uint32_t>(bar2Vmm.instAddr >> 12));
    if (!core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x0000000CU, 0U, 50000U)) {
        NV_LOG("ERROR: BAR2 bind timeout (0x1710=0x%08x)", core.regRead32(NV_PBUS_BAR_BIND_STATUS));
        return false;
    }

    volatile uint32_t *bar2Reg = reinterpret_cast<volatile uint32_t *>(bar2Virt);
    *bar2Reg = 0xA55A1337U;
    __asm__ volatile("mfence" ::: "memory");
    uint32_t praminReadback = core.praminRead32(testPage);

    core.praminWrite32(testPage, 0xCAFEBABEU);
    uint32_t bar2Readback = *bar2Reg;
    __asm__ volatile("lfence" ::: "memory");

    if (praminReadback != 0xA55A1337U || bar2Readback != 0xCAFEBABEU) {
        NV_LOG("ERROR: BAR2 MMU loopback mismatch (pramin=0x%08x, bar2=0x%08x)",
               praminReadback, bar2Readback);
        return false;
    }

    NV_LOG("BAR2 MMU verified: inst=0x%llx pd3=0x%llx testPage=0x%llx",
           bar2Vmm.instAddr, bar2Vmm.pd3Addr, testPage);
    core.setProperty("nv-bar2-inst", bar2Vmm.instAddr, 64);
    return true;
}

bool nvPascalSec2BootstrapFalcon(NVPascalCore &core,
                                 const NVSec2Queues &queues,
                                 uint8_t seqId,
                                 uint32_t falconId,
                                 const char *falconName,
                                 uint32_t flags) {
    if (!queues.ready) {
        return false;
    }
    return sec2SendAcrBootstrap(core,
                                queues.sec2Base,
                                queues.cmdqIdx,
                                queues.cmdqOff,
                                queues.cmdqSize,
                                queues.msgqIdx,
                                queues.msgqOff,
                                seqId,
                                falconId,
                                falconName,
                                flags);
}

bool nvPascalFalconReset(NVPascalCore &core, uint32_t base, int resetBit) {
    return falconReset(core, base, resetBit);
}

bool nvPascalFalconBindInst(NVPascalCore &core, uint32_t base, uint64_t instAddr) {
    return falconBindInst(core, base, instAddr);
}

void nvPascalFalconWriteDmem(NVPascalCore &core,
                             uint32_t base,
                             const void *data,
                             uint32_t size,
                             uint32_t dmemBase) {
    falconWriteDmem(core, base, data, size, dmemBase);
}

void nvPascalFalconReadDmem(NVPascalCore &core,
                            uint32_t base,
                            void *dst,
                            uint32_t size,
                            uint32_t dmemBase) {
    falconReadDmem(core, base, dst, size, dmemBase);
}

bool nvPascalRunAcrBootstrap(NVPascalCore &core, NVSec2Queues &queuesOut) {
    queuesOut = {};
    const NVEngineInfo &sec2Info = core.getSec2Info();
    uint32_t sec2Base = sec2Info.present ? sec2Info.priBase : 0x00840000U;
    int      sec2Rst  = sec2Info.hasReset ? static_cast<int>(sec2Info.resetBit) : 14;

    core.regWrite32(NV_PFB_PRI_MMU_WPR_INFO, 2U);
    uint64_t preWprStart = static_cast<uint64_t>(core.regRead32(NV_PFB_PRI_MMU_WPR_INFO) & 0xFFFFFF00U) << 8;
    core.regWrite32(NV_PFB_PRI_MMU_WPR_INFO, 3U);
    uint64_t preWprEnd   = static_cast<uint64_t>(core.regRead32(NV_PFB_PRI_MMU_WPR_INFO) & 0xFFFFFF00U) << 8;
    NV_LOG("Pre-ACR WPR1 state: start=0x%llx rawEnd=0x%llx", preWprStart, preWprEnd);

    const NVPascalGp108Firmware &fw = nvGetGp108Firmware();

    uint32_t pmuDmemSize = (core.regRead32(0x0010A000U + FLCN_HWCFG) >> 1) & 0x1FF00U;
    if (pmuDmemSize < 0x1000U) {
        pmuDmemSize = 0x10000U;
    }

    // 1. Assemble WPR layout: SEC2 (bootstrapOwner=7, non-lazy), PMU (non-lazy), FECS, GPCCS
    LsfImageSpec lsfs[4] {};
    if (!buildLsfFromDesc(LSF_ID_SEC2, "sec2", false, FALCON_SEC2_DMAIDX_UCODE, kSec2EmemAddr,
                          fw.sec2Desc, fw.sec2Image, fw.sec2Sig, lsfs[0]) ||
        !buildLsfFromDesc(LSF_ID_PMU, "pmu", false, FALCON_DMAIDX_UCODE, pmuDmemSize - 0x3CU,
                          fw.pmuDesc, fw.pmuImage, fw.pmuSig, lsfs[1]) ||
        !buildLsfFromBlInstData(LSF_ID_FECS, "fecs", 0U,
                                fw.grFecsBl, fw.grFecsInst, fw.grFecsData, fw.grFecsSig, lsfs[2]) ||
        !buildLsfFromBlInstData(LSF_ID_GPCCS, "gpccs", kLsfForcePrivLoad,
                                fw.grGpccsBl, fw.grGpccsInst, fw.grGpccsData, fw.grGpccsSig, lsfs[3])) {
        NV_LOG("ERROR: failed to parse LS Falcon firmware descriptors");
        return false;
    }

    uint32_t wprCursor = alignUp(11U * sizeof(WprHeaderV1), 256U) + 0x100U;
    for (uint32_t i = 0; i < 4U; ++i) {
        wprCursor         = alignUp(wprCursor, 256U);
        lsfs[i].offsetLsb = wprCursor;
        wprCursor        += sizeof(LsbHeaderV1);

        wprCursor         = alignUp(wprCursor, 4096U);
        lsfs[i].offsetImg = wprCursor;
        wprCursor        += lsfs[i].imgTotalSize;

        wprCursor         = alignUp(wprCursor, 256U);
        lsfs[i].offsetBld = wprCursor;
        wprCursor        += 256U;
    }

    uint64_t halfWprSize = alignUp64(wprCursor, 0x40000ULL);
    // Avoid 512 KB PRAMIN wipe: zero only the WPR header table & alignment tails we touch.
    uint64_t shadowStart = core.vramAlloc(halfWprSize * 2ULL, 0x40000ULL, false);
    if (shadowStart == 0ULL) {
        NV_LOG("ERROR: failed to allocate 0x%llx bytes for ACR WPR", halfWprSize * 2ULL);
        return false;
    }
    for (uint32_t off = 0; off < 0x300U; off += 4U) {
        core.praminWrite32(shadowStart + off, 0U);
    }
    uint64_t wprStart = shadowStart + halfWprSize;
    uint64_t wprEnd   = wprStart + halfWprSize;

    // Write WPR headers, LSB headers, LS images, and patched boot descriptors into shadowStart.
    uint32_t hdrOff = 0U;
    for (uint32_t i = 0; i < 4U; ++i) {
        const LsfImageSpec &lsf = lsfs[i];
        if (lsf.sigSize != sizeof(LsfSignatureV1)) {
            NV_LOG("ERROR: unexpected sig size %u for %s", lsf.sigSize, lsf.name);
            return false;
        }

        LsfSignatureV1 sig {};
        bcopy(lsf.sigData, &sig, sizeof(sig));

        WprHeaderV1 wprHdr {};
        wprHdr.falconId       = lsf.falconId;
        wprHdr.lsbOffset      = lsf.offsetLsb;
        wprHdr.bootstrapOwner = LSF_ID_SEC2;
        wprHdr.lazyBootstrap  = lsf.lazyBootstrap ? 1U : 0U;
        wprHdr.binVersion     = sig.version;
        wprHdr.status         = kWprStatusCopy;
        core.praminWriteBytes(shadowStart + hdrOff, &wprHdr, sizeof(wprHdr));
        hdrOff += sizeof(WprHeaderV1);

        LsbHeaderV1 lsbHdr {};
        bcopy(&sig, &lsbHdr.signature, sizeof(sig));
        lsbHdr.tail.ucodeOff    = lsf.offsetImg;
        lsbHdr.tail.ucodeSize   = lsf.ucodeSize;
        lsbHdr.tail.dataSize    = lsf.dataSize;
        lsbHdr.tail.blCodeSize  = lsf.blSize;
        lsbHdr.tail.blImemOff   = lsf.blImemOffset;
        lsbHdr.tail.blDataOff   = lsf.offsetBld;
        lsbHdr.tail.blDataSize  = 256U;
        lsbHdr.tail.appCodeOff  = lsf.appStartOffset + lsf.appResCodeOff;
        lsbHdr.tail.appCodeSize = lsf.appResCodeSize;
        lsbHdr.tail.appDataOff  = lsf.appStartOffset + lsf.appResDataOff;
        lsbHdr.tail.appDataSize = lsf.appResDataSize;
        lsbHdr.tail.flags       = lsf.flags;
        core.praminWriteBytes(shadowStart + lsf.offsetLsb, &lsbHdr, sizeof(lsbHdr));

        uint8_t *imgBuf = static_cast<uint8_t *>(IOMalloc(lsf.imgTotalSize));
        if (!imgBuf) {
            return false;
        }
        bzero(imgBuf, lsf.imgTotalSize);

        uint32_t imgCursor = 0U;
        if (lsf.seg0 && lsf.seg0Len) {
            bcopy(lsf.seg0, imgBuf + imgCursor, lsf.seg0Len);
            imgCursor += lsf.seg0PadLen;
        }
        if (lsf.seg1 && lsf.seg1Len) {
            bcopy(lsf.seg1, imgBuf + imgCursor, lsf.seg1Len);
            imgCursor += lsf.seg1PadLen;
        }
        if (lsf.seg2 && lsf.seg2Len) {
            bcopy(lsf.seg2, imgBuf + imgCursor, lsf.seg2Len);
        }

        bool wroteImg = core.praminWriteBytes(shadowStart + lsf.offsetImg, imgBuf, lsf.imgTotalSize);
        IOFree(imgBuf, lsf.imgTotalSize);
        if (!wroteImg) {
            return false;
        }

        uint8_t bldBuf[256] {};
        FlcnBlDmemDescV2 *bld  = reinterpret_cast<FlcnBlDmemDescV2 *>(bldBuf);
        uint64_t         base = wprStart + lsf.offsetImg + lsf.appStartOffset;
        bld->ctxDma           = lsf.ctxDma;
        bld->codeDmaBase      = (lsf.falconId == LSF_ID_SEC2 || lsf.falconId == LSF_ID_PMU)
                                    ? base
                                    : (base + lsf.appResCodeOff);
        bld->nonSecCodeOff    = lsf.appResCodeOff;
        bld->nonSecCodeSize   = lsf.appResCodeSize;
        bld->codeEntryPoint   = lsf.appImemEntry;
        bld->dataDmaBase      = base + lsf.appResDataOff;
        bld->dataSize         = lsf.appResDataSize;
        bld->argc             = lsf.argc;
        bld->argv             = lsf.argv;
        core.praminWriteBytes(shadowStart + lsf.offsetBld, bldBuf, sizeof(bldBuf));
    }
    core.praminWrite32(shadowStart + hdrOff, kWprIdInvalid);

    // 2. Allocate ACR VMM + INSTMEM and prepare HS ACR image (acr/ucode_load.bin)
    NVPascalVmm acrVmm {};
    if (!acrVmm.init(core, 0x10000000ULL)) {
        NV_LOG("ERROR: failed to initialize ACR VMM");
        return false;
    }

    if (fw.acrUcodeLoad.size < sizeof(NvfwBinHdr) || fw.acrBl.size < sizeof(NvfwBinHdr)) {
        return false;
    }
    NvfwBinHdr loadBinHdr {};
    bcopy(fw.acrUcodeLoad.data, &loadBinHdr, sizeof(loadBinHdr));
    NvfwHsHeader hsHdr {};
    bcopy(fw.acrUcodeLoad.data + loadBinHdr.headerOffset, &hsHdr, sizeof(hsHdr));
    NvfwHsLoadHeader lhdr {};
    bcopy(fw.acrUcodeLoad.data + hsHdr.hdrOffset, &lhdr, sizeof(lhdr));

    uint32_t patchLoc = readU32(fw.acrUcodeLoad.data + hsHdr.patchLoc);
    uint32_t patchSig = readU32(fw.acrUcodeLoad.data + hsHdr.patchSig);

    NvfwBinHdr blBinHdr {};
    bcopy(fw.acrBl.data, &blBinHdr, sizeof(blBinHdr));
    NvfwBlDesc blDesc {};
    bcopy(fw.acrBl.data + blBinHdr.headerOffset, &blDesc, sizeof(blDesc));

    // Take SEC2 out of reset and inspect debug fuse before patching prod/dbg HS signature.
    if (!falconReset(core, sec2Base, sec2Rst)) {
        return false;
    }

    bool     isDebugFused = (core.regRead32(sec2Base + FLCN_DEBUG_REG) & 0x00100000U) != 0U;
    uint32_t sigSrcOff    = (isDebugFused ? hsHdr.sigDbgOffset : hsHdr.sigProdOffset) + patchSig;
    uint32_t sigSize      = isDebugFused ? hsHdr.sigDbgSize : hsHdr.sigProdSize;

    if ((patchLoc + sigSize) > loadBinHdr.dataSize ||
        (lhdr.dataDmaBase + sizeof(FlcnAcrDescV1)) > loadBinHdr.dataSize ||
        (sigSrcOff + sigSize) > fw.acrUcodeLoad.size) {
        NV_LOG("ERROR: ACR HS firmware bounds invalid (loc=0x%x dataSz=0x%x)",
               patchLoc, loadBinHdr.dataSize);
        return false;
    }

    uint32_t acrImgAligned = alignUp(loadBinHdr.dataSize, 4096U);
    uint8_t *acrImgBuf     = static_cast<uint8_t *>(IOMalloc(acrImgAligned));
    if (!acrImgBuf) {
        return false;
    }
    bzero(acrImgBuf, acrImgAligned);
    bcopy(fw.acrUcodeLoad.data + loadBinHdr.dataOffset, acrImgBuf, loadBinHdr.dataSize);
    bcopy(fw.acrUcodeLoad.data + sigSrcOff, acrImgBuf + patchLoc, sigSize);

    FlcnAcrDescV1 *acrDesc = reinterpret_cast<FlcnAcrDescV1 *>(acrImgBuf + lhdr.dataDmaBase);
    acrDesc->wprRegionId                        = 1U;
    acrDesc->regions.noRegions                  = 2U;
    acrDesc->regions.regionProps[0].startAddr   = static_cast<uint32_t>(wprStart >> 8);
    acrDesc->regions.regionProps[0].endAddr     = static_cast<uint32_t>(wprEnd >> 8);
    acrDesc->regions.regionProps[0].regionId    = 1U;
    acrDesc->regions.regionProps[0].readMask    = 0xFU;
    acrDesc->regions.regionProps[0].writeMask   = 0xCU;
    acrDesc->regions.regionProps[0].clientMask  = 0x2U;
    acrDesc->regions.regionProps[0].shadowMemStartAddr = static_cast<uint32_t>(shadowStart >> 8);

    uint64_t acrImgPhys = core.vramAlloc(acrImgAligned, 4096ULL, false);
    constexpr uint64_t kAcrImgVa = 0x00200000ULL;
    bool ok = (acrImgPhys != 0ULL) &&
              core.praminWriteBytes(acrImgPhys, acrImgBuf, acrImgAligned) &&
              acrVmm.mapVram4K(core, kAcrImgVa, acrImgPhys, acrImgAligned) &&
              acrVmm.flushTlb(core, false);
    IOFree(acrImgBuf, acrImgAligned);
    if (!ok) {
        NV_LOG("ERROR: failed to map ACR HS image into VRAM/VMM");
        return false;
    }

    // 3. Bind ACR INSTMEM to SEC2, load bootloader + FlcnBlDmemDescV2, and execute HS ACR
    if (!falconBindInst(core, sec2Base, acrVmm.instAddr)) {
        return false;
    }

    uint32_t hwcfg     = core.regRead32(sec2Base + FLCN_HWCFG);
    uint32_t codeLimit = (hwcfg & 0x1FFU) << 8;
    uint32_t blAddr    = blDesc.startTag << 8;
    if (codeLimit < blDesc.codeSize) {
        NV_LOG("ERROR: invalid SEC2 codeLimit=0x%x (hwcfg=0x%08x)", codeLimit, hwcfg);
        return false;
    }

    falconLoadImem(core, sec2Base,
                   fw.acrBl.data + blBinHdr.dataOffset + blDesc.codeOff,
                   blDesc.codeSize,
                   codeLimit - blDesc.codeSize,
                   static_cast<uint16_t>(blDesc.startTag),
                   false);

    FlcnBlDmemDescV2 hsBld {};
    hsBld.ctxDma         = FALCON_DMAIDX_VIRT;
    hsBld.codeDmaBase    = kAcrImgVa;
    hsBld.nonSecCodeOff  = lhdr.nonSecCodeOff;
    hsBld.nonSecCodeSize = lhdr.nonSecCodeSize;
    hsBld.secCodeOff     = (lhdr.apps[0] + 0xFFU) & ~0xFFU;
    hsBld.secCodeSize    = lhdr.apps[1];
    hsBld.codeEntryPoint = 0U;
    hsBld.dataDmaBase    = kAcrImgVa + lhdr.dataDmaBase;
    hsBld.dataSize       = lhdr.dataSize;
    falconWriteDmem(core, sec2Base, &hsBld, sizeof(hsBld), 0U);

    core.regWrite32(sec2Base + FLCN_MAILBOX0, 0xCAFEBEEFU);
    core.regWrite32(sec2Base + FLCN_BOOTVEC, blAddr);
    core.regWrite32(sec2Base + FLCN_CPUCTL, 0x2U);

    if (!core.regWaitMask32(sec2Base + FLCN_CPUCTL, 0x10U, 0x10U, 2000000U)) {
        NV_LOG("ERROR: SEC2 HS ACR boot timeout (CPUCTL=0x%08x MBOX0=0x%08x SCTL=0x%08x)",
               core.regRead32(sec2Base + FLCN_CPUCTL),
               core.regRead32(sec2Base + FLCN_MAILBOX0),
               core.regRead32(sec2Base + FLCN_SCTL));
        return false;
    }

    uint32_t mbox0 = core.regRead32(sec2Base + FLCN_MAILBOX0);
    uint32_t mbox1 = core.regRead32(sec2Base + FLCN_MAILBOX1);
    core.regWrite32(sec2Base + FLCN_IRQSCLR, 0x10U);

    if (mbox0 != 0U) {
        NV_LOG("ERROR: SEC2 HS ACR returned error mbox0=0x%08x mbox1=0x%08x", mbox0, mbox1);
        for (uint32_t i = 0U; i < 4U; ++i) {
            WprHeaderV1 postHdr {};
            core.praminReadBytes(wprStart + (i * sizeof(WprHeaderV1)), &postHdr, sizeof(postHdr));
            NV_LOG("  post-ACR WPR[%u]: id=%u owner=%u lazy=%u status=%u lsbOff=0x%x ver=%u",
                   i, postHdr.falconId, postHdr.bootstrapOwner, postHdr.lazyBootstrap,
                   postHdr.status, postHdr.lsbOffset, postHdr.binVersion);
        }
        return false;
    }

    core.regWrite32(NV_PFB_PRI_MMU_WPR_INFO, 2U);
    uint64_t hwWprStart = static_cast<uint64_t>(core.regRead32(NV_PFB_PRI_MMU_WPR_INFO) & 0xFFFFFF00U) << 8;
    core.regWrite32(NV_PFB_PRI_MMU_WPR_INFO, 3U);
    uint64_t hwWprLimit = (static_cast<uint64_t>(core.regRead32(NV_PFB_PRI_MMU_WPR_INFO) & 0xFFFFFF00U) << 8) + 0x20000ULL;

    if (hwWprStart != wprStart || hwWprLimit != wprEnd) {
        NV_LOG("ERROR: WPR1 mismatch! expected [0x%llx..0x%llx) got [0x%llx..0x%llx)",
               wprStart, wprEnd, hwWprStart, hwWprLimit);
        return false;
    }
    NV_LOG("ACR WPR1 locked & verified: [0x%llx..0x%llx) (shadow=0x%llx, dbg=%u)",
           hwWprStart, hwWprLimit, shadowStart, isDebugFused ? 1U : 0U);

    // SEC2 & PMU both marked non-lazy; PMU boots next as ACR RPC owner for FECS/GPCCS.
    queuesOut.sec2Base = sec2Base;
    queuesOut.ready    = false;

    core.setProperty("nv-wpr-start", hwWprStart, 64);
    core.setProperty("nv-wpr-end", hwWprLimit, 64);
    core.setProperty("nv-acr-booted", true);
    return true;
}

bool nvRunPmuAcrUnload(NVPascalCore &core) {
    constexpr uint32_t kPmuBase = 0x0010A000U;
    constexpr int      kPmuRst  = 13;
    constexpr uint64_t kAcrUnloadImgVa = 0x00200000ULL;

    const NVPascalGp108Firmware &fw = nvGetGp108Firmware();
    if (!fw.acrUcodeUnload.data || fw.acrUcodeUnload.size < sizeof(NvfwBinHdr) ||
        !fw.acrUnloadBl.data || fw.acrUnloadBl.size < sizeof(NvfwBinHdr)) {
        NV_LOG("PMU ACR unload: missing firmware blobs");
        return false;
    }

    NvfwBinHdr uBinHdr {};
    bcopy(fw.acrUcodeUnload.data, &uBinHdr, sizeof(uBinHdr));
    if (uBinHdr.binMagic != 0x10DEU ||
        uBinHdr.headerOffset + sizeof(NvfwHsHeader) > fw.acrUcodeUnload.size ||
        uBinHdr.dataOffset + uBinHdr.dataSize > fw.acrUcodeUnload.size) {
        NV_LOG("PMU ACR unload: invalid ucode_unload bin header (magic=0x%x)", uBinHdr.binMagic);
        return false;
    }
    NvfwHsHeader hsHdr {};
    bcopy(fw.acrUcodeUnload.data + uBinHdr.headerOffset, &hsHdr, sizeof(hsHdr));
    if (hsHdr.hdrOffset + sizeof(NvfwHsLoadHeader) > fw.acrUcodeUnload.size ||
        hsHdr.patchLoc + sizeof(uint32_t) > fw.acrUcodeUnload.size ||
        hsHdr.patchSig + sizeof(uint32_t) > fw.acrUcodeUnload.size) {
        NV_LOG("PMU ACR unload: invalid HS header bounds");
        return false;
    }
    NvfwHsLoadHeader lhdr {};
    bcopy(fw.acrUcodeUnload.data + hsHdr.hdrOffset, &lhdr, sizeof(lhdr));
    const uint32_t patchLoc = readU32(fw.acrUcodeUnload.data + hsHdr.patchLoc);
    const uint32_t patchSig = readU32(fw.acrUcodeUnload.data + hsHdr.patchSig);

    NvfwBinHdr blBinHdr {};
    bcopy(fw.acrUnloadBl.data, &blBinHdr, sizeof(blBinHdr));
    if (blBinHdr.binMagic != 0x10DEU ||
        blBinHdr.headerOffset + sizeof(NvfwBlDesc) > fw.acrUnloadBl.size ||
        blBinHdr.dataOffset + blBinHdr.dataSize > fw.acrUnloadBl.size) {
        NV_LOG("PMU ACR unload: invalid unload_bl bin header (magic=0x%x)", blBinHdr.binMagic);
        return false;
    }
    NvfwBlDesc blDesc {};
    bcopy(fw.acrUnloadBl.data + blBinHdr.headerOffset, &blDesc, sizeof(blDesc));

    if (!falconReset(core, kPmuBase, kPmuRst)) {
        NV_LOG("PMU ACR unload: falconReset failed");
        return false;
    }

    const bool     isDebugFused = (core.regRead32(kPmuBase + FLCN_DEBUG_REG) & 0x00100000U) != 0U;
    const uint32_t sigSrcOff    = (isDebugFused ? hsHdr.sigDbgOffset : hsHdr.sigProdOffset) + patchSig;
    const uint32_t sigSize      = isDebugFused ? hsHdr.sigDbgSize : hsHdr.sigProdSize;
    if ((patchLoc + sigSize) > uBinHdr.dataSize ||
        (sigSrcOff + sigSize) > fw.acrUcodeUnload.size ||
        (blDesc.codeOff + blDesc.codeSize) > blBinHdr.dataSize) {
        NV_LOG("PMU ACR unload: firmware payload bounds invalid (loc=0x%x sigSz=0x%x dataSz=0x%x)",
               patchLoc, sigSize, uBinHdr.dataSize);
        return false;
    }

    const uint32_t imgAligned = alignUp(uBinHdr.dataSize, 4096U);
    uint8_t *imgBuf = static_cast<uint8_t *>(IOMalloc(imgAligned));
    if (!imgBuf) {
        return false;
    }
    bzero(imgBuf, imgAligned);
    bcopy(fw.acrUcodeUnload.data + uBinHdr.dataOffset, imgBuf, uBinHdr.dataSize);
    if (sigSize > 0U) {
        bcopy(fw.acrUcodeUnload.data + sigSrcOff, imgBuf + patchLoc, sigSize);
    }

    NVPascalGpuVmm vmm {};
    if (!vmm.init(core, 0x10000000ULL, false)) {
        IOFree(imgBuf, imgAligned);
        NV_LOG("PMU ACR unload: VMM init failed");
        return false;
    }

    const uint64_t imgPhys = core.vramAlloc(imgAligned, 4096ULL, false);
    const bool mapped = (imgPhys != 0ULL) &&
                        core.praminWriteBytes(imgPhys, imgBuf, imgAligned) &&
                        vmm.mapContiguous4K(core, kAcrUnloadImgVa, imgPhys, imgAligned, 0U, true, true, true);
    IOFree(imgBuf, imgAligned);
    if (!mapped) {
        if (imgPhys != 0ULL) core.vramFree(imgPhys, imgAligned);
        vmm.destroy(core);
        NV_LOG("PMU ACR unload: failed to map unload image");
        return false;
    }

    bool ok = false;
    if (falconBindInst(core, kPmuBase, vmm.instAddr)) {
        const uint32_t hwcfg     = core.regRead32(kPmuBase + FLCN_HWCFG);
        const uint32_t codeLimit = (hwcfg & 0x1FFU) << 8;
        if (codeLimit >= blDesc.codeSize) {
            falconLoadImem(core, kPmuBase,
                           fw.acrUnloadBl.data + blBinHdr.dataOffset + blDesc.codeOff,
                           blDesc.codeSize,
                           codeLimit - blDesc.codeSize,
                           static_cast<uint16_t>(blDesc.startTag),
                           false);
            FlcnBlDmemDescV2 hsBld {};
            hsBld.ctxDma         = FALCON_DMAIDX_VIRT;
            hsBld.codeDmaBase    = kAcrUnloadImgVa;
            hsBld.nonSecCodeOff  = lhdr.nonSecCodeOff;
            hsBld.nonSecCodeSize = lhdr.nonSecCodeSize;
            hsBld.secCodeOff     = (lhdr.apps[0] + 0xFFU) & ~0xFFU;
            hsBld.secCodeSize    = lhdr.apps[1];
            hsBld.codeEntryPoint = 0U;
            hsBld.dataDmaBase    = kAcrUnloadImgVa + lhdr.dataDmaBase;
            hsBld.dataSize       = lhdr.dataSize;
            falconWriteDmem(core, kPmuBase, &hsBld, sizeof(hsBld), 0U);

            core.regWrite32(kPmuBase + FLCN_MAILBOX0, 0xCAFEBEEFU);
            core.regWrite32(kPmuBase + FLCN_BOOTVEC, blDesc.startTag << 8);
            core.regWrite32(kPmuBase + FLCN_CPUCTL, 0x2U);

            if (core.regWaitMask32(kPmuBase + FLCN_CPUCTL, 0x10U, 0x10U, 500000U)) {
                const uint32_t mbox0 = core.regRead32(kPmuBase + FLCN_MAILBOX0);
                const uint32_t mbox1 = core.regRead32(kPmuBase + FLCN_MAILBOX1);
                core.regWrite32(kPmuBase + FLCN_IRQSCLR, 0x10U);
                NV_LOG("PMU ACR unload halted: MBOX0=0x%08x MBOX1=0x%08x", mbox0, mbox1);
                ok = (mbox0 == 0U);
            } else {
                NV_LOG("PMU ACR unload timeout (CPUCTL=0x%08x MBOX0=0x%08x)",
                       core.regRead32(kPmuBase + FLCN_CPUCTL),
                       core.regRead32(kPmuBase + FLCN_MAILBOX0));
            }
        }
    }

    core.vramFree(imgPhys, imgAligned);
    vmm.destroy(core);
    return ok;
}
