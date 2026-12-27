#include "NVPascalPmu.hpp"
#include "NVPascalCore.hpp"

#define NV_LOG(fmt, ...) IOLog("NVPascalCore: " fmt "\n", ##__VA_ARGS__)

namespace {

enum : uint32_t {
    NV_PPWR_BASE             = 0x0010A000U,
    PMU_IRQSCLR              = 0x0004U,
    PMU_IRQSTAT              = 0x0008U,
    PMU_IRQMSET              = 0x0010U,
    PMU_IRQMCLR              = 0x0014U,
    PMU_IRQMASK              = 0x0018U,
    PMU_IRQDEST              = 0x001CU,
    PMU_MAILBOX0             = 0x0040U,
    PMU_MAILBOX1             = 0x0044U,
    PMU_IDLESTATE            = 0x004CU,
    PMU_CURCTX               = 0x0050U,
    PMU_NXTCTX               = 0x0054U,
    PMU_FALCON_OS            = 0x0080U,
    PMU_BOOT_SENTINEL        = 0x0094U,
    PMU_CPUCTL               = 0x0100U,
    PMU_HWCFG                = 0x0108U,
    PMU_DMACTL               = 0x010CU,
    PMU_CPUCTL_AL            = 0x0130U,
    PMU_SCTL                 = 0x0240U,
    PMU_DMEM_VA_BOUND        = 0x0168U,
    PMU_DMEM_VA_ERR          = 0x016CU,
    PMU_ICD_CMD              = 0x0200U,
    PMU_ICD_RDATA            = 0x020CU,
    PMU_MAILBOX_BAR0         = 0x0450U, // NV_PPWR_PMU_MAILBOX(0)..(11) at 0x450+4*i
    PMU_HALT_SENTINEL        = 0x0468U, // NV_PPWR_PMU_MAILBOX(6)
    PMU_CMDQ_HEAD0           = 0x04A0U, // stride 4 per queue on PMU
    PMU_CMDQ_TAIL0           = 0x04B0U, // stride 4 per queue on PMU
    PMU_MSGQ_HEAD0           = 0x04C8U,
    PMU_MSGQ_TAIL0           = 0x04CCU,

    PMU_FBIF_TRANSCFG_0      = 0x0E00U, // UCODE
    PMU_FBIF_TRANSCFG_1      = 0x0E04U, // VIRT
    PMU_FBIF_TRANSCFG_2      = 0x0E08U, // PHYS_VID
    PMU_FBIF_TRANSCFG_3      = 0x0E0CU, // SYS_COH
    PMU_FBIF_TRANSCFG_4      = 0x0E10U, // SYS_NCOH
    PMU_FBIF_CTL             = 0x0E24U,
};

enum : uint32_t {
    PMU_LSF_ID                   = 0U,
    PMU_UNIT_INIT                = 0x07U,
    PMU_UNIT_ACR                 = 0x0AU,
    PMU_UNIT_PMU                 = 0x0FU,
    PMU_INIT_MSG_TYPE_INIT       = 0x00U,
    PMU_ACR_RPC_INIT_WPR         = 0x00U,
    PMU_ACR_RPC_BOOTSTRAP_FALCON = 0x02U,
    PMU_RPC_ID_PMU_INIT          = 0x00U,
    PMU_CMD_FLAGS_RPC            = 0x80U,
    PMU_RPC_FLAGS_SYNC           = 0x01U,
    PMU_CMDLINE_FLAGS_NORMAL     = 0x02U,
    PMU_CMDLINE_FLAGS_ACR        = 0x04U,
    PMU_DMAIDX_VIRT              = 1U,
    PMU_DMAIDX_PHYS_VID          = 2U,
    PMU_DMAIDX_PHYS_SYS_COH      = 3U,
    PMU_DMAIDX_PHYS_SYS_NCOH     = 4U,
};

constexpr uint32_t kPmuHaltSentinel   = 0xDEADDEADU;
constexpr uint32_t kPmuDefaultFreqHz  = 540000000U;
constexpr uint32_t kPmuAppVersion     = 0x016310B2U; // NvfwLsDescHead::appVersion from gp108 pmu/desc.bin
constexpr uint32_t kPmuIrqDest        = 0xFF81FF52U; // NVDAGP100HalWeb 0x16914d
constexpr uint32_t kPmuIrqMask        = 0x000000F3U; // NVDAGP100HalWeb 0x169165
constexpr uint64_t kPmuSuperSurfVa    = 0x00200000ULL;

uint32_t readPmuIcdReg(NVPascalCore &core, uint32_t regIdx) {
    if (regIdx > 0x1FU) {
        return 0xFFFFFFFFU;
    }
    core.regWrite32(NV_PPWR_BASE + PMU_ICD_CMD, ((regIdx & 0x1FU) << 8) | 0x8U);
    return core.regRead32(NV_PPWR_BASE + PMU_ICD_RDATA);
}

void logPmuRegs(NVPascalCore &core, const char *tag) {
    uint32_t cpuctl = core.regRead32(NV_PPWR_BASE + PMU_CPUCTL);
    NV_LOG("PMU_REGS[%s]: CPUCTL=0x%08x SCTL=0x%08x IDLE=0x%08x IRQSTAT=0x%08x MASK=0x%08x DEST=0x%08x MB0=0x%08x MB1=0x%08x 0x94=0x%08x 0x168=0x%08x 0x16c=0x%08x",
           tag,
           cpuctl,
           core.regRead32(NV_PPWR_BASE + PMU_SCTL),
           core.regRead32(NV_PPWR_BASE + PMU_IDLESTATE),
           core.regRead32(NV_PPWR_BASE + PMU_IRQSTAT),
           core.regRead32(NV_PPWR_BASE + PMU_IRQMASK),
           core.regRead32(NV_PPWR_BASE + PMU_IRQDEST),
           core.regRead32(NV_PPWR_BASE + PMU_MAILBOX0),
           core.regRead32(NV_PPWR_BASE + PMU_MAILBOX1),
           core.regRead32(NV_PPWR_BASE + PMU_BOOT_SENTINEL),
           core.regRead32(NV_PPWR_BASE + PMU_DMEM_VA_BOUND),
           core.regRead32(NV_PPWR_BASE + PMU_DMEM_VA_ERR));
    NV_LOG("PMU_MBOX[%s]: 0x450..0x46c = %08x %08x %08x %08x %08x %08x %08x %08x",
           tag,
           core.regRead32(NV_PPWR_BASE + 0x450U),
           core.regRead32(NV_PPWR_BASE + 0x454U),
           core.regRead32(NV_PPWR_BASE + 0x458U),
           core.regRead32(NV_PPWR_BASE + 0x45CU),
           core.regRead32(NV_PPWR_BASE + 0x460U),
           core.regRead32(NV_PPWR_BASE + 0x464U),
           core.regRead32(NV_PPWR_BASE + 0x468U),
           core.regRead32(NV_PPWR_BASE + 0x46CU));
    if ((cpuctl & 0x10U) != 0U) {
        uint32_t spVal  = readPmuIcdReg(core, 0x14U);
        uint32_t r13Val = readPmuIcdReg(core, 13U);
        NV_LOG("PMU_ICD[%s]: PC(0x15)=0x%08x SP(0x14)=0x%08x EV(0x13)=0x%08x IV0(0x10)=0x%08x IV1(0x11)=0x%08x CSW(0x18)=0x%08x CCR(0x19)=0x%08x",
               tag,
               readPmuIcdReg(core, 0x15U),
               spVal,
               readPmuIcdReg(core, 0x13U),
               readPmuIcdReg(core, 0x10U),
               readPmuIcdReg(core, 0x11U),
               readPmuIcdReg(core, 0x18U),
               readPmuIcdReg(core, 0x19U));
        NV_LOG("PMU_ICD_GPR0_7[%s]: %08x %08x %08x %08x %08x %08x %08x %08x",
               tag,
               readPmuIcdReg(core, 0U), readPmuIcdReg(core, 1U),
               readPmuIcdReg(core, 2U), readPmuIcdReg(core, 3U),
               readPmuIcdReg(core, 4U), readPmuIcdReg(core, 5U),
               readPmuIcdReg(core, 6U), readPmuIcdReg(core, 7U));
        NV_LOG("PMU_ICD_GPR8_15[%s]: %08x %08x %08x %08x %08x %08x %08x %08x",
               tag,
               readPmuIcdReg(core, 8U), readPmuIcdReg(core, 9U),
               readPmuIcdReg(core, 10U), readPmuIcdReg(core, 11U),
               readPmuIcdReg(core, 12U), r13Val,
               readPmuIcdReg(core, 14U), readPmuIcdReg(core, 15U));
        NV_LOG("PMU_ICD_MISC[%s]: 12=%08x 16=%08x 17=%08x 1a=%08x 1b=%08x 1c=%08x 1d=%08x 1e=%08x",
               tag,
               readPmuIcdReg(core, 0x12U), readPmuIcdReg(core, 0x16U),
               readPmuIcdReg(core, 0x17U), readPmuIcdReg(core, 0x1AU),
               readPmuIcdReg(core, 0x1BU), readPmuIcdReg(core, 0x1CU),
               readPmuIcdReg(core, 0x1DU), readPmuIcdReg(core, 0x1EU));
        NV_LOG("PMU_EXT[%s]: ENGCTL=0x%08x ENGSTAT=0x%08x QINTR=0x%08x/%08x PPRIV=0x%08x XVE_B8=0x%08x XVE_41C=0x%08x FBIF_PLM=0x%08x",
               tag,
               core.regRead32(NV_PPWR_BASE + 0x3C0U),
               core.regRead32(NV_PPWR_BASE + 0x3C4U),
               core.regRead32(NV_PPWR_BASE + 0x4C0U),
               core.regRead32(NV_PPWR_BASE + 0x4C4U),
               core.regRead32(0x1221FCU),
               core.regRead32(0x0880B8U),
               core.regRead32(0x08841CU),
               core.regRead32(NV_PPWR_BASE + 0xE40U));
        uint32_t stackBase = (spVal >= 0x20U && spVal < 0xFF00U) ? ((spVal - 0x20U) & ~0x3U) : 0x35C0U;
        uint32_t stk[32] {};
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, stk, sizeof(stk), stackBase);
        for (uint32_t row = 0U; row < 4U; ++row) {
            uint32_t i = row * 8U;
            NV_LOG("PMU_STK[%s]@0x%x: %08x %08x %08x %08x %08x %08x %08x %08x",
                   tag, stackBase + i * 4U,
                   stk[i + 0], stk[i + 1], stk[i + 2], stk[i + 3],
                   stk[i + 4], stk[i + 5], stk[i + 6], stk[i + 7]);
        }
        if (r13Val >= 0x100U && r13Val < 0xFF80U) {
            uint32_t r13Base = r13Val & ~0x3U;
            uint32_t r13Buf[16] {};
            nvPascalFalconReadDmem(core, NV_PPWR_BASE, r13Buf, sizeof(r13Buf), r13Base);
            NV_LOG("PMU_R13[%s]@0x%x: %08x %08x %08x %08x %08x %08x %08x %08x",
                   tag, r13Base,
                   r13Buf[0], r13Buf[1], r13Buf[2], r13Buf[3],
                   r13Buf[4], r13Buf[5], r13Buf[6], r13Buf[7]);
        }
    }
}

#pragma pack(push, 1)
struct RmFlcnMemDesc {
    uint32_t addrLo;
    uint32_t addrHi;
    uint32_t params; // [23:0] size, [31:24] dmaIdx
};

struct RmPmuCmdLineArgs {
    uint32_t      cpuFreqHz;        // +0x00
    RmFlcnMemDesc traceBuf;         // +0x04
    uint8_t       secureMode;       // +0x10
    uint8_t       extraFlag;        // +0x11
    uint8_t       reserved[0x1A];   // +0x12..+0x2B
    RmFlcnMemDesc superSurface;     // +0x2C
    uint32_t      flags;            // +0x38
};

struct RmFlcnMsgHdr {
    uint8_t unitId;
    uint8_t size;
    uint8_t ctrlFlags;
    uint8_t seqId;
};

struct RmPmuInitMsg {
    RmFlcnMsgHdr hdr;               // +0x00
    uint8_t      msgType;           // +0x04
    uint8_t      qId[5];            // +0x05..+0x09 (physical CMDQ/MSGQ index)
    uint16_t     qSize[5];          // +0x0a..+0x13 (queue byte sizes; q=4 is MSGQ)
    uint16_t     qBaseDmemOff;      // +0x14
    uint16_t     osHeapOff;         // +0x16 (swManagedAreaOffset)
    uint16_t     osHeapSize;        // +0x18 (swManagedAreaSize)
    uint16_t     osDebugEntryPoint; // +0x1a
    uint32_t     reserved;          // +0x1c
};

struct RmPmuCmdRpc {
    RmFlcnMsgHdr hdr;
    uint8_t      flags;     // 0x80 = RPC
    uint8_t      rpcFlags;
    uint16_t     rpcSize;
    uint32_t     dmemAddr;
};

struct RmPmuRpcHdr {
    uint8_t  unitId;
    uint8_t  function;
    uint8_t  flags;
    uint8_t  flcnStatus;
    uint32_t execTimeNs;
    uint32_t pad;
};

struct RmPmuRpcAcrInitWpr {
    RmPmuRpcHdr hdr;
    uint32_t    wprRegionId;
    uint32_t    wprOffset;
};

struct RmPmuRpcAcrBootstrapFalcon {
    RmPmuRpcHdr hdr;
    uint32_t    falconId;
    uint32_t    flags;
};
#pragma pack(pop)

static_assert(sizeof(RmFlcnMemDesc) == 12, "RM_FLCN_MEM_DESC size");
static_assert(sizeof(RmPmuCmdLineArgs) == 0x3C, "RM_PMU_CMD_LINE_ARGS size");
static_assert(sizeof(RmPmuInitMsg) == 32, "RM_PMU_INIT_MSG size");
static_assert(sizeof(RmPmuCmdRpc) == 12, "RM_PMU_CMD_RPC size");
static_assert(sizeof(RmPmuRpcHdr) == 12, "RM_PMU_RPC_HDR size");
static_assert(sizeof(RmPmuRpcAcrInitWpr) == 20, "RM_PMU_RPC_ACR_INIT_WPR_REGION size");
static_assert(sizeof(RmPmuRpcAcrBootstrapFalcon) == 20, "RM_PMU_RPC_ACR_BOOTSTRAP_FALCON size");

inline uint32_t alignUp4(uint32_t v) {
    return (v + 3U) & ~3U;
}

inline uint16_t readU16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8));
}

inline uint32_t readU32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool waitPmuMsgq(NVPascalCore &core,
                 uint32_t timeoutUs,
                 uint32_t &headOut,
                 uint32_t &tailOut) {
    uint32_t headReg = NV_PPWR_BASE + PMU_MSGQ_HEAD0;
    uint32_t tailReg = NV_PPWR_BASE + PMU_MSGQ_TAIL0;
    uint32_t elapsed = 0U;

    while (elapsed < timeoutUs) {
        uint32_t halt = core.regRead32(NV_PPWR_BASE + PMU_HALT_SENTINEL);
        if (halt == kPmuHaltSentinel) {
            NV_LOG("ERROR: PMU halt sentinel 0xdeaddead (CPUCTL=0x%08x SCTL=0x%08x MB0=0x%08x BOOT94=0x%08x)",
                   core.regRead32(NV_PPWR_BASE + PMU_CPUCTL),
                   core.regRead32(NV_PPWR_BASE + PMU_SCTL),
                   core.regRead32(NV_PPWR_BASE + PMU_MAILBOX0),
                   core.regRead32(NV_PPWR_BASE + PMU_BOOT_SENTINEL));
            logPmuRegs(core, "SENTINEL");
            return false;
        }
        headOut = core.regRead32(headReg);
        tailOut = core.regRead32(tailReg);
        if (headOut != tailOut) {
            return true;
        }
        if (elapsed >= 5000U && (core.regRead32(NV_PPWR_BASE + PMU_CPUCTL) & 0x10U) != 0U) {
            NV_LOG("ERROR: PMU CPU halted while waiting for MSGQ (elapsed=%u us)", elapsed);
            logPmuRegs(core, "HALT");
            return false;
        }
        IODelay(50);
        elapsed += 50U;
    }
    return false;
}

void programPmuFbif(NVPascalCore &core, bool setTranscfg0) {
    if (setTranscfg0) {
        core.regWrite32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_0, 0x4U); // UCODE physical local FB
    }
    core.regWrite32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_1, 0x0U); // VIRT (local FB virtual)
    core.regWrite32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_2, 0x4U); // PHYS_VID (physical local FB)
    core.regWrite32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_3, 0x5U); // PHYS_SYS_COH
    core.regWrite32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_4, 0x6U); // PHYS_SYS_NCOH
    core.regMask32(NV_PPWR_BASE + PMU_FBIF_CTL, 0x80U, 0x80U); // ALLOW_PHYS_NO_CTX
}

void writePmuCmdLineArgs(NVPascalCore &core, const NVPascalPmuState &pmu) {
    RmPmuCmdLineArgs args {};
    args.cpuFreqHz           = kPmuDefaultFreqHz;
    args.secureMode          = 1U;
    // Hardware T2 (PHYS_VID) reads back 0x110 (VIRTUAL) post-ACR and NVDAResmanWeb 0x208628
    // binds SuperSurface on PMU_DMAIDX_VIRT (1) when PMU VMM is active.
    args.superSurface.addrLo = static_cast<uint32_t>(kPmuSuperSurfVa & 0xFFFFFFFFULL);
    args.superSurface.addrHi = static_cast<uint32_t>(kPmuSuperSurfVa >> 32);
    args.superSurface.params = (pmu.superSurfSize & 0x00FFFFFFU) | (PMU_DMAIDX_VIRT << 24);
    args.flags               = PMU_CMDLINE_FLAGS_NORMAL | PMU_CMDLINE_FLAGS_ACR;

    uint32_t argsOffset = pmu.dmemSize - static_cast<uint32_t>(sizeof(args));
    nvPascalFalconWriteDmem(core, NV_PPWR_BASE, &args, sizeof(args), argsOffset);
}

bool preparePmuHardware(NVPascalCore &core, NVPascalPmuState &pmu) {
    pmu.dmemSize = (core.regRead32(NV_PPWR_BASE + PMU_HWCFG) >> 1) & 0x1FF00U;
    if (pmu.dmemSize < 0x1000U) {
        pmu.dmemSize = 0x10000U;
    }

    if (!pmu.vmm.init(core, 0x10000000ULL)) {
        NV_LOG("ERROR: failed to initialize PMU VMM");
        return false;
    }

    uint64_t allocBytes = (pmu.superSurfSize + 0xFFFU) & ~0xFFFULL;
    pmu.superSurfAddr = core.vramAlloc(allocBytes, 0x1000ULL, true);
    if (pmu.superSurfAddr == 0ULL) {
        NV_LOG("ERROR: failed to allocate PMU SuperSurface (%u bytes)", pmu.superSurfSize);
        return false;
    }
    if (!pmu.vmm.mapVram4K(core, kPmuSuperSurfVa, pmu.superSurfAddr, allocBytes)) {
        NV_LOG("ERROR: failed to map PMU SuperSurface into PMU VMM");
        return false;
    }
    pmu.vmm.flushTlb(core, true);

    // Engine-level reset of PMU before binding INSTBLK/FBIF and writing DMEM cmdline args
    if (!nvPascalFalconReset(core, NV_PPWR_BASE, -1)) {
        NV_LOG("ERROR: PMU engine reset failed");
        return false;
    }

    core.regWrite32(NV_PPWR_BASE + PMU_IRQMCLR, 0xFFFFFFFFU);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQSCLR, 0xFFFFFFFFU);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQDEST, kPmuIrqDest);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQMSET, kPmuIrqMask);

    if (!nvPascalFalconBindInst(core, NV_PPWR_BASE, pmu.vmm.instAddr)) {
        NV_LOG("ERROR: PMU INSTBLK bind failed");
        return false;
    }

    programPmuFbif(core, true);
    NV_LOG("PMU pre-ACR: T0=0x%x T1=0x%x T2=0x%x FBIF_CTL=0x%x PLM=0x%x",
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_0),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_1),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_2),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_CTL),
           core.regRead32(NV_PPWR_BASE + 0xE40U));
    writePmuCmdLineArgs(core, pmu);
    pmu.hwPrepared = true;
    return true;
}

} // namespace

bool NVPascalPmuState::prepareHardware(NVPascalCore &core) {
    logClockAndPcieState(core, "pre-PMU");
    logVbiosBitTables(core);
    if (hwPrepared) {
        return true;
    }
    return preparePmuHardware(core, *this);
}

bool NVPascalPmuState::init(NVPascalCore &core) {
    if (!hwPrepared && !prepareHardware(core)) {
        return false;
    }

    uint32_t preCodeDma = 0U;
    uint32_t preArgv    = 0U;
    uint32_t preArgs0   = 0U;
    nvPascalFalconReadDmem(core, NV_PPWR_BASE, &preCodeDma, sizeof(preCodeDma), 0x24U);
    nvPascalFalconReadDmem(core, NV_PPWR_BASE, &preArgv, sizeof(preArgv), 0x50U);
    nvPascalFalconReadDmem(core, NV_PPWR_BASE, &preArgs0, sizeof(preArgs0),
                           dmemSize - static_cast<uint32_t>(sizeof(RmPmuCmdLineArgs)));
    uint32_t cpuctl = core.regRead32(NV_PPWR_BASE + PMU_CPUCTL);
    uint32_t sctl   = core.regRead32(NV_PPWR_BASE + PMU_SCTL);
    uint32_t curCtx = core.regRead32(NV_PPWR_BASE + PMU_CURCTX);
    uint32_t trans0 = core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_0);
    NV_LOG("PMU post-ACR: CPUCTL=0x%08x SCTL=0x%08x CURCTX=0x%08x DMACTL=0x%08x T0=0x%x blCode=0x%08x argv=0x%x args0=0x%08x",
           cpuctl, sctl, curCtx, core.regRead32(NV_PPWR_BASE + PMU_DMACTL),
           trans0, preCodeDma, preArgv, preArgs0);

    // Re-bind INSTBLK without resetting if ACR HS cleared CURCTX, and ensure FBIF + cmdline args survive
    if ((curCtx & 0x40000000U) == 0U) {
        if (!nvPascalFalconBindInst(core, NV_PPWR_BASE, vmm.instAddr)) {
            NV_LOG("WARN: post-ACR PMU INSTBLK bind did not complete");
        }
    }
    programPmuFbif(core, trans0 == 0U);
    writePmuCmdLineArgs(core, *this);
    NV_LOG("PMU post-bind: CURCTX=0x%08x T0=0x%x T1=0x%x T2=0x%x FBIF_CTL=0x%x",
           core.regRead32(NV_PPWR_BASE + PMU_CURCTX),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_0),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_1),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_TRANSCFG_2),
           core.regRead32(NV_PPWR_BASE + PMU_FBIF_CTL));

    uint32_t postArgs0 = 0U;
    nvPascalFalconReadDmem(core, NV_PPWR_BASE, &postArgs0, sizeof(postArgs0),
                           dmemSize - static_cast<uint32_t>(sizeof(RmPmuCmdLineArgs)));
    if (postArgs0 != kPmuDefaultFreqHz) {
        NV_LOG("WARN: post-ACR PMU DMEM write verify args0=0x%08x (expected 0x%08x)",
               postArgs0, kPmuDefaultFreqHz);
    }

    // Start PMU CPU (ACR HS loaded PMU IMEM/DMEM in LS mode as bootstrapOwner=0)
    core.regWrite32(NV_PPWR_BASE + PMU_MAILBOX_BAR0, 0U);
    core.regWrite32(NV_PPWR_BASE + PMU_FALCON_OS, kPmuAppVersion);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQMCLR, 0xFFFFFFFFU);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQSCLR, 0xFFFFFFFFU);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQDEST, kPmuIrqDest);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQMSET, kPmuIrqMask);
    if ((cpuctl & 0x40U) != 0U) {
        core.regWrite32(NV_PPWR_BASE + PMU_CPUCTL_AL, 0x2U);
    } else {
        core.regWrite32(NV_PPWR_BASE + PMU_CPUCTL, 0x2U);
    }

    uint32_t msgHead = 0U;
    uint32_t msgTail = 0U;
    if (!waitPmuMsgq(core, 2000000U, msgHead, msgTail)) {
        NV_LOG("ERROR: PMU INIT message timeout (CPUCTL=0x%08x SCTL=0x%08x IRQ=0x%08x MB0=0x%08x 0x94=0x%08x 0x468=0x%08x)",
               core.regRead32(NV_PPWR_BASE + PMU_CPUCTL),
               core.regRead32(NV_PPWR_BASE + PMU_SCTL),
               core.regRead32(NV_PPWR_BASE + PMU_IRQSTAT),
               core.regRead32(NV_PPWR_BASE + PMU_MAILBOX0),
               core.regRead32(NV_PPWR_BASE + PMU_BOOT_SENTINEL),
               core.regRead32(NV_PPWR_BASE + PMU_HALT_SENTINEL));
        return false;
    }

    uint32_t rawWords[20] {};
    nvPascalFalconReadDmem(core, NV_PPWR_BASE, rawWords, sizeof(rawWords), msgTail);

    RmPmuInitMsg initMsg {};
    bcopy(rawWords, &initMsg, sizeof(initMsg));

    uint32_t consumeSize = alignUp4(initMsg.hdr.size ? initMsg.hdr.size : sizeof(initMsg));
    core.regWrite32(NV_PPWR_BASE + PMU_MSGQ_TAIL0, msgTail + consumeSize);
    core.regWrite32(NV_PPWR_BASE + PMU_IRQSCLR, 0x00000040U);

    NV_LOG("PMU INIT_MSG: unit=0x%02x size=%u msgType=%u qBase=0x%04x head=0x%x tail=0x%x 0x94=0x%08x",
           initMsg.hdr.unitId, initMsg.hdr.size, initMsg.msgType, initMsg.qBaseDmemOff,
           msgHead, msgTail, core.regRead32(NV_PPWR_BASE + PMU_BOOT_SENTINEL));
    NV_LOG("PMU INIT raw[0..7]: %08x %08x %08x %08x %08x %08x %08x %08x",
           rawWords[0], rawWords[1], rawWords[2], rawWords[3],
           rawWords[4], rawWords[5], rawWords[6], rawWords[7]);

    if (initMsg.hdr.unitId != PMU_UNIT_INIT || initMsg.msgType != PMU_INIT_MSG_TYPE_INIT) {
        NV_LOG("ERROR: unexpected PMU init message unit=0x%02x type=%u",
               initMsg.hdr.unitId, initMsg.msgType);
        return false;
    }

    uint32_t offset       = initMsg.qBaseDmemOff;
    uint32_t activeQueues = 0U;
    for (uint32_t q = 0; q < 5U; ++q) {
        uint16_t sz = initMsg.qSize[q];
        NV_LOG("PMU Q[%u]: physIdx=%u off=0x%04x size=%u",
               q, initMsg.qId[q], offset, sz);
        if (sz != 0U) {
            ++activeQueues;
            if (q == 0U && cmdqSize == 0U) {
                cmdqIdx  = initMsg.qId[q];
                cmdqOff  = offset;
                cmdqSize = sz;
            } else if (q == 4U) {
                msgqIdx = initMsg.qId[q];
                msgqOff = offset;
            }
            offset += sz;
        }
    }

    osHeapOff  = initMsg.osHeapOff;
    osHeapSize = initMsg.osHeapSize;
    NV_LOG("PMU swManagedArea: off=0x%x size=%u (dmemSize=0x%x bootSentinel=0x%08x)",
           osHeapOff, osHeapSize, dmemSize, core.regRead32(NV_PPWR_BASE + PMU_BOOT_SENTINEL));

    // Read DMEM descriptor at swManagedAreaOffset if RM stores an extra heap block header there
    if (osHeapOff != 0U && (osHeapOff + 20U) <= dmemSize) {
        uint32_t heapDesc[5] {};
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, heapDesc, sizeof(heapDesc), osHeapOff);
        NV_LOG("PMU osHeapDesc@0x%x: %08x %08x %08x %08x %08x",
               osHeapOff, heapDesc[0], heapDesc[1], heapDesc[2], heapDesc[3], heapDesc[4]);
    }
    logPmuRegs(core, "post-INIT_MSG");
    IOSleep(50);
    logPmuRegs(core, "pre-RPC-50ms");

    booted = true;
    core.setProperty("nv-pmu-booted", 1U, 32);
    core.setProperty("nv-pmu-queues", activeQueues, 32);
    core.setProperty("nv-pmu-supersurf", superSurfAddr, 64);

    // Execute SuperSurface / PMU init RPC (unit=0x0f, func=0x00, size=0x224) per NVDAResmanWeb 0x20ae85..0x20aef5
    if (cmdqSize > 0U && osHeapOff != 0U && osHeapSize >= (0x20U + 0x224U)) {
        uint8_t pmuInitRpc[0x224U] {};
        uint8_t initRpcStatus = 0xFFU;
        if (sendRpc(core, PMU_UNIT_PMU, PMU_RPC_ID_PMU_INIT,
                    pmuInitRpc, sizeof(pmuInitRpc), 0U, PMU_RPC_FLAGS_SYNC, &initRpcStatus)) {
            auto *hdr = reinterpret_cast<const RmPmuRpcHdr *>(pmuInitRpc);
            NV_LOG("PMU SUPERSURF_INIT(0x0f,0x00) RPC completed: flcnStatus=0x%02x execNs=%u",
                   initRpcStatus, hdr->execTimeNs);
        } else {
            NV_LOG("WARN: PMU SUPERSURF_INIT(0x0f,0x00) RPC failed or timed out");
        }
    }

    // Execute ACR_INIT_WPR_REGION RPC (unit=0x0a, func=0x00) to mark WPR1 ready in PMU ACR
    if (cmdqSize > 0U && osHeapOff != 0U && osHeapSize >= sizeof(RmPmuRpcAcrInitWpr)) {
        RmPmuRpcAcrInitWpr acrRpc {};
        acrRpc.wprRegionId = 1U;
        acrRpc.wprOffset   = 0U;
        uint8_t rpcStatus  = 0xFFU;
        if (sendRpc(core, PMU_UNIT_ACR, PMU_ACR_RPC_INIT_WPR,
                    &acrRpc, sizeof(acrRpc), 0U, PMU_RPC_FLAGS_SYNC, &rpcStatus)) {
            acrWprInited = (rpcStatus == 0U);
            NV_LOG("PMU ACR_INIT_WPR_REGION RPC completed: flcnStatus=0x%02x execNs=%u",
                   rpcStatus, acrRpc.hdr.execTimeNs);
        } else {
            NV_LOG("WARN: PMU ACR_INIT_WPR_REGION RPC failed or timed out");
        }
    }

    logClockAndPcieState(core, "post-PMU");
    core.setProperty("nv-pmu-acr-wpr", acrWprInited ? 1U : 0U, 32);
    return true;
}

void NVPascalPmuState::destroy(NVPascalCore &core) {
    if (booted) {
        (void)nvPascalFalconReset(core, NV_PPWR_BASE, -1);
    }
    hwPrepared   = false;
    booted       = false;
    acrWprInited = false;
}

bool NVPascalPmuState::bootstrapFalcon(NVPascalCore &core,
                                       uint32_t falconId,
                                       const char *falconName,
                                       uint32_t flags) {
    if (!booted) {
        NV_LOG("ERROR: PMU not booted for ACR_BOOTSTRAP_FALCON(%s)", falconName ? falconName : "?");
        return false;
    }

    RmPmuRpcAcrBootstrapFalcon rpc {};
    rpc.falconId = falconId;
    rpc.flags    = flags;
    uint8_t rpcStatus = 0xFFU;
    if (!sendRpc(core, PMU_UNIT_ACR, PMU_ACR_RPC_BOOTSTRAP_FALCON,
                 &rpc, sizeof(rpc), 0U, PMU_RPC_FLAGS_SYNC, &rpcStatus)) {
        NV_LOG("ERROR: PMU ACR_BOOTSTRAP_FALCON(%s id=%u) RPC failed/timeout",
               falconName ? falconName : "?", falconId);
        return false;
    }

    NV_LOG("PMU ACR_BOOTSTRAP_FALCON(%s id=%u flags=%u) completed: flcnStatus=0x%02x execNs=%u",
           falconName ? falconName : "?", falconId, flags, rpcStatus, rpc.hdr.execTimeNs);
    return (rpcStatus == 0U);
}

bool NVPascalPmuState::sendRpc(NVPascalCore &core,
                               uint8_t unitId,
                               uint8_t functionId,
                               void *rpcPayload,
                               uint16_t payloadSize,
                               uint16_t scratchSize,
                               uint8_t rpcFlags,
                               uint8_t *flcnStatusOut) {
    if (!booted || cmdqSize < sizeof(RmPmuCmdRpc) || !rpcPayload || payloadSize < sizeof(RmPmuRpcHdr)) {
        return false;
    }

    uint32_t dmemAddr   = (osHeapOff + 20U + 31U) & ~31U;
    uint32_t totalAlloc = (static_cast<uint32_t>(payloadSize) + scratchSize + 31U) & ~31U;
    if (osHeapOff == 0U || dmemAddr < osHeapOff || ((dmemAddr - osHeapOff) + totalAlloc) > osHeapSize) {
        NV_LOG("ERROR: PMU RPC alloc (%u B @ 0x%x) exceeds swManagedArea (%u B @ 0x%x)",
               totalAlloc, dmemAddr, osHeapSize, osHeapOff);
        return false;
    }

    auto *rpcHdr = static_cast<RmPmuRpcHdr *>(rpcPayload);
    rpcHdr->unitId     = unitId;
    rpcHdr->function   = functionId;
    rpcHdr->flags      = rpcFlags;
    rpcHdr->flcnStatus = 0U;
    rpcHdr->execTimeNs = 0U;

    // Preserve the 20B swManagedArea header (0xa7c66ad2...) at osHeapOff and satisfy PMU 32B DMEM alignment.
    nvPascalFalconWriteDmem(core, NV_PPWR_BASE, rpcPayload, payloadSize, dmemAddr);

    RmPmuCmdRpc cmd {};
    cmd.hdr.unitId    = unitId;
    cmd.hdr.size      = sizeof(cmd);
    cmd.hdr.ctrlFlags = 0x01U; // STATUS (matches NVDAResmanWeb 0x2071ea)
    cmd.hdr.seqId     = 0U;
    cmd.flags         = PMU_CMD_FLAGS_RPC;
    cmd.rpcFlags      = rpcFlags;
    cmd.rpcSize       = payloadSize;
    cmd.dmemAddr      = dmemAddr;

    uint32_t msgWords[8] {};
    uint8_t  msgSize = 0U;
    if (!sendRawCmd(core,
                    reinterpret_cast<uint8_t *>(&cmd),
                    sizeof(cmd),
                    0xFFU,
                    nullptr,
                    0U,
                    rpcPayload,
                    payloadSize,
                    static_cast<uint16_t>(totalAlloc),
                    reinterpret_cast<uint8_t *>(msgWords),
                    &msgSize,
                    nullptr)) {
        uint32_t cmdHeadReg = NV_PPWR_BASE + PMU_CMDQ_HEAD0 + (cmdqIdx * 4U);
        uint32_t cmdTailReg = NV_PPWR_BASE + PMU_CMDQ_TAIL0 + (cmdqIdx * 4U);
        NV_LOG("ERROR: PMU RPC(0x%02x, 0x%02x) timeout (cmdH=0x%x cmdT=0x%x msgH=0x%x msgT=0x%x)",
               unitId, functionId,
               core.regRead32(cmdHeadReg), core.regRead32(cmdTailReg),
               core.regRead32(NV_PPWR_BASE + PMU_MSGQ_HEAD0),
               core.regRead32(NV_PPWR_BASE + PMU_MSGQ_TAIL0));
        logPmuRegs(core, "rpc-timeout");
        uint32_t dbgWords[8] {};
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, dbgWords, sizeof(dbgWords), cmdqOff);
        NV_LOG("PMU_CMDQ@0x%x: %08x %08x %08x %08x %08x %08x %08x %08x",
               cmdqOff, dbgWords[0], dbgWords[1], dbgWords[2], dbgWords[3],
               dbgWords[4], dbgWords[5], dbgWords[6], dbgWords[7]);
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, dbgWords, sizeof(dbgWords), osHeapOff);
        NV_LOG("PMU_HEAP@0x%x: %08x %08x %08x %08x %08x %08x %08x %08x",
               osHeapOff, dbgWords[0], dbgWords[1], dbgWords[2], dbgWords[3],
               dbgWords[4], dbgWords[5], dbgWords[6], dbgWords[7]);
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, dbgWords, sizeof(dbgWords), dmemAddr);
        NV_LOG("PMU_RPC_DMEM@0x%x: %08x %08x %08x %08x %08x %08x %08x %08x",
               dmemAddr, dbgWords[0], dbgWords[1], dbgWords[2], dbgWords[3],
               dbgWords[4], dbgWords[5], dbgWords[6], dbgWords[7]);
        return false;
    }

    if (flcnStatusOut) {
        *flcnStatusOut = rpcHdr->flcnStatus;
    }
    return true;
}

bool NVPascalPmuState::sendRawCmd(NVPascalCore &core,
                                  uint8_t *cmdBuf,
                                  uint8_t cmdSize,
                                  uint8_t dmemPatchOff,
                                  const void *dmemIn,
                                  uint16_t dmemInLen,
                                  void *dmemOut,
                                  uint16_t dmemOutLen,
                                  uint16_t dmemAllocLen,
                                  uint8_t *msgOut,
                                  uint8_t *msgSizeOut,
                                  uint32_t *dmemAddrOut) {
    if (!booted || !cmdBuf || cmdSize < 4U || cmdSize > 48U || cmdqSize < cmdSize) {
        return false;
    }

    uint32_t dmemAddr = (osHeapOff + 20U + 31U) & ~31U;
    uint32_t reqBytes = dmemAllocLen;
    if (dmemInLen > reqBytes) {
        reqBytes = dmemInLen;
    }
    if (dmemOutLen > reqBytes) {
        reqBytes = dmemOutLen;
    }
    uint32_t totalAlloc = (reqBytes + 31U) & ~31U;
    if (reqBytes > 0U &&
        (osHeapOff == 0U || dmemAddr < osHeapOff || ((dmemAddr - osHeapOff) + totalAlloc) > osHeapSize)) {
        NV_LOG("ERROR: PMU CMD DMEM alloc (%u B @ 0x%x) exceeds swManagedArea (%u B @ 0x%x)",
               totalAlloc, dmemAddr, osHeapSize, osHeapOff);
        return false;
    }
    if (dmemAddrOut) {
        *dmemAddrOut = dmemAddr;
    }

    if (dmemIn && dmemInLen > 0U) {
        nvPascalFalconWriteDmem(core, NV_PPWR_BASE, dmemIn, dmemInLen, dmemAddr);
    }
    if (dmemPatchOff != 0xFFU && (static_cast<uint32_t>(dmemPatchOff) + 4U) <= cmdSize) {
        cmdBuf[dmemPatchOff + 0U] = static_cast<uint8_t>(dmemAddr & 0xFFU);
        cmdBuf[dmemPatchOff + 1U] = static_cast<uint8_t>((dmemAddr >> 8) & 0xFFU);
        cmdBuf[dmemPatchOff + 2U] = static_cast<uint8_t>((dmemAddr >> 16) & 0xFFU);
        cmdBuf[dmemPatchOff + 3U] = static_cast<uint8_t>((dmemAddr >> 24) & 0xFFU);
    }

    uint32_t cmdHeadReg = NV_PPWR_BASE + PMU_CMDQ_HEAD0 + (cmdqIdx * 4U);
    uint32_t cmdTailReg = NV_PPWR_BASE + PMU_CMDQ_TAIL0 + (cmdqIdx * 4U);
    uint32_t head       = core.regRead32(cmdHeadReg);
    uint32_t tail       = core.regRead32(cmdTailReg);

    cmdBuf[3] = seqCounter++;

    if (head >= tail && (cmdqOff + cmdqSize - head) < (static_cast<uint32_t>(cmdSize) + sizeof(RmFlcnMsgHdr))) {
        RmFlcnMsgHdr rewind {};
        rewind.unitId = 0x00U; // REWIND
        rewind.size   = sizeof(rewind);
        nvPascalFalconWriteDmem(core, NV_PPWR_BASE, &rewind, sizeof(rewind), head);
        head = cmdqOff;
    }

    nvPascalFalconWriteDmem(core, NV_PPWR_BASE, cmdBuf, cmdSize, head);
    core.regWrite32(cmdHeadReg, head + alignUp4(cmdSize));

    uint32_t msgHead = 0U;
    uint32_t msgTail = 0U;
    uint8_t  msgBuf[64] {};
    const auto *msgHdr = reinterpret_cast<const RmFlcnMsgHdr *>(msgBuf);
    for (uint32_t tries = 0U; tries < 2U; ++tries) {
        if (!waitPmuMsgq(core, 2000000U, msgHead, msgTail)) {
            return false;
        }
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, msgBuf, 32U, msgTail);
        uint8_t rdSize = msgHdr->size;
        if (rdSize > 32U && rdSize <= sizeof(msgBuf)) {
            nvPascalFalconReadDmem(core, NV_PPWR_BASE, msgBuf, alignUp4(rdSize), msgTail);
        }
        uint32_t msgTailReg = NV_PPWR_BASE + PMU_MSGQ_TAIL0;
        if (msgHdr->unitId == 0x00U) {
            core.regWrite32(msgTailReg, msgqOff);
            core.regWrite32(NV_PPWR_BASE + PMU_IRQSCLR, 0x00000040U);
            continue;
        }
        core.regWrite32(msgTailReg, msgTail + alignUp4(rdSize ? rdSize : 16U));
        core.regWrite32(NV_PPWR_BASE + PMU_IRQSCLR, 0x00000040U);
        if (msgOut) {
            uint8_t copyLen = (rdSize <= sizeof(msgBuf)) ? rdSize : static_cast<uint8_t>(sizeof(msgBuf));
            if (copyLen < sizeof(RmFlcnMsgHdr)) {
                copyLen = sizeof(RmFlcnMsgHdr);
            }
            for (uint32_t i = 0U; i < copyLen; ++i) {
                msgOut[i] = msgBuf[i];
            }
            if (msgSizeOut) {
                *msgSizeOut = copyLen;
            }
        }
        break;
    }

    if (dmemOut && dmemOutLen > 0U) {
        nvPascalFalconReadDmem(core, NV_PPWR_BASE, dmemOut, dmemOutLen, dmemAddr);
    }
    return true;
}

void NVPascalPmuState::logVbiosBitTables(NVPascalCore &core) const {
    const uint8_t *rom     = core.getVbiosData();
    uint32_t       romSize = core.getVbiosDataSize();
    if (!rom || romSize < 0x100U) {
        NV_LOG("VBIOS BIT dump skipped (no VBIOS image loaded)");
        return;
    }

    // Locate BIT signature "\xFF\xB8BIT\x00"
    uint32_t bitOff = 0U;
    for (uint32_t off = 0; off + 16U <= romSize; ++off) {
        if (rom[off] == 0xFFU && rom[off + 1] == 0xB8U &&
            rom[off + 2] == 'B' && rom[off + 3] == 'I' &&
            rom[off + 4] == 'T' && rom[off + 5] == 0x00U) {
            bitOff = off;
            break;
        }
    }
    if (bitOff == 0U) {
        NV_LOG("ERROR: BIT header not found in VBIOS (%u bytes)", romSize);
        return;
    }

    uint8_t  hdrSize    = rom[bitOff + 8];
    uint8_t  tokenSize  = rom[bitOff + 9];
    uint8_t  tokenCount = rom[bitOff + 10];
    NV_LOG("VBIOS BIT@0x%04x: hdrSize=%u tokenSize=%u tokenCount=%u",
           bitOff, hdrSize, tokenSize, tokenCount);

    for (uint32_t t = 0; t < tokenCount; ++t) {
        uint32_t tokPos = bitOff + hdrSize + (t * tokenSize);
        if (tokPos + tokenSize > romSize || tokenSize < 6U) {
            break;
        }
        uint8_t  id      = rom[tokPos + 0];
        uint8_t  dataVer = rom[tokPos + 1];
        uint16_t dataSz  = readU16(rom + tokPos + 2);
        uint16_t dataPtr = readU16(rom + tokPos + 4);
        if (id == 'C' || id == 'P' || id == 'V' || id == 'M' || id == 'T') {
            NV_LOG("  BIT '%c': ver=0x%02x ptr=0x%04x size=%u", id, dataVer, dataPtr, dataSz);
            if (static_cast<uint32_t>(dataPtr) + dataSz <= romSize) {
                uint32_t dumpWords = (dataSz + 3U) / 4U;
                if (dumpWords > 24U) {
                    dumpWords = 24U;
                }
                for (uint32_t w = 0; w < dumpWords; w += 4U) {
                    uint32_t p = dataPtr + w * 4U;
                    uint32_t w0 = (p + 4U <= romSize) ? readU32(rom + p) : 0U;
                    uint32_t w1 = (p + 8U <= romSize) ? readU32(rom + p + 4U) : 0U;
                    uint32_t w2 = (p + 12U <= romSize) ? readU32(rom + p + 8U) : 0U;
                    uint32_t w3 = (p + 16U <= romSize) ? readU32(rom + p + 12U) : 0U;
                    NV_LOG("    %c+0x%02x: %08x %08x %08x %08x", id, w * 4U, w0, w1, w2, w3);
                }
            }
        }
    }
}

void NVPascalPmuState::logClockAndPcieState(NVPascalCore &core, const char *tag) const {
    uint32_t gpcPll   = core.regRead32(0x00137000U);
    uint32_t xbarPll  = core.regRead32(0x00137020U);
    uint32_t sysPll   = core.regRead32(0x00137040U);
    uint32_t gpcNafll = core.regRead32(0x00132000U);
    uint32_t pcieCap  = core.regRead32(0x00088084U); // NV_XVE_LINK_CAP
    uint32_t pcieSta  = core.regRead32(0x00088088U); // NV_XVE_LINK_CONTROL_STATUS
    uint32_t linkSta  = (pcieSta >> 16) & 0xFFFFU;
    uint32_t linkSpd  = linkSta & 0xFU;
    uint32_t linkWid  = (linkSta >> 4) & 0x3FU;
    uint32_t maxSpd   = pcieCap & 0xFU;
    uint32_t maxWid   = (pcieCap >> 4) & 0x3FU;

    NV_LOG("CLOCK_PCIE[%s]: GPCPLL=0x%08x XBARPLL=0x%08x SYSPLL=0x%08x NAFLL=0x%08x | PCIe Gen%ux%u (cap Gen%ux%u)",
           tag, gpcPll, xbarPll, sysPll, gpcNafll, linkSpd, linkWid, maxSpd, maxWid);
}
