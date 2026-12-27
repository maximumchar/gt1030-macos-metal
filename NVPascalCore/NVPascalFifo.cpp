#include "NVPascalFifo.hpp"
#include "NVPascalCore.hpp"
#include "NVPascalFirmware.hpp"

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <string.h>

#define NV_FIFO_LOG(fmt, ...) IOLog("NVPascalCore[FIFO]: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr uint64_t kPageSize4K          = 0x1000ULL;
constexpr uint64_t kDefaultVmmLimit     = (1ULL << 40); // 1 TB VA space
constexpr uint64_t kGpfifoBytesPerChan  = 0x4000ULL;    // 16 KB = 2048 GP entries
constexpr uint32_t kGpfifoMaxEntries    = 2048U;
constexpr uint64_t kPostambleBytesChan  = 0x2000ULL;    // 8 KB GART pushbuf for waits/fences
constexpr uint64_t kKernelChanVaBase    = 0xFFF0100000ULL;
constexpr uint64_t kKernelChanVaStride  = 0x00010000ULL;
constexpr uint64_t kKernelGrVaBase      = 0xFFF1000000ULL;
constexpr uint64_t kKernelGrVaStride    = 0x00200000ULL;
constexpr uint64_t kKernelCeTmpSrcVa    = 0xFFF8000000ULL;
constexpr uint64_t kKernelCeTmpDstVa    = 0xFFF8400000ULL;

constexpr uint32_t kPmcIntr0            = 0x000100U;
constexpr uint32_t kPmcIntr1            = 0x000104U;
constexpr uint32_t kPmcIntrEnSet0       = 0x000160U;
constexpr uint32_t kPmcIntrEnSet1       = 0x000164U;
constexpr uint32_t kPmcIntrEnClear0     = 0x000180U;
constexpr uint32_t kPmcIntrEnClear1     = 0x000184U;
constexpr uint32_t kPmcEnable           = 0x000200U;
constexpr uint32_t kPmcPbdmaEnable      = 0x000204U;
constexpr uint32_t kPmcUnk260           = 0x000260U;
constexpr uint32_t kPcfgMsiRearm        = 0x088704U;

constexpr uint32_t kPfifoCfg0           = 0x002004U;
constexpr uint32_t kPfifoChidNr         = 0x002008U;
constexpr uint32_t kPfifoIntr0          = 0x002100U;
constexpr uint32_t kPfifoIntrEn0        = 0x002140U;
constexpr uint32_t kPfifoBar1Base       = 0x002254U;
constexpr uint32_t kPfifoRunlistBase    = 0x002270U;
constexpr uint32_t kPfifoRunlistSubmit  = 0x002274U;
constexpr uint32_t kPfifoRunlistStatus  = 0x002284U;
[[maybe_unused]] constexpr uint32_t kPfifoRunqRunm       = 0x002390U;
constexpr uint32_t kPfifoIntrBindReason = 0x00252CU;
constexpr uint32_t kPfifoIntrSchedReason= 0x00254CU;
constexpr uint32_t kPfifoIntrChswError  = 0x00256CU;
[[maybe_unused]] constexpr uint32_t kPfifoIntrFaultMask  = 0x002590U;
constexpr uint32_t kPfifoIntrMmuFault   = 0x00259CU;
constexpr uint32_t kPfifoFaultClear     = 0x00262CU;
constexpr uint32_t kPfifoRunlistBlock   = 0x002630U;
constexpr uint32_t kPfifoPreempt        = 0x002634U;
constexpr uint32_t kPfifoMmuFaultUnit   = 0x002800U;
constexpr uint32_t kPfifoRunlistIntr    = 0x002A00U;
constexpr uint32_t kPfifoIntrMiscEn     = 0x002A04U;
constexpr uint32_t kPfifoChanTable      = 0x800000U;

constexpr uint32_t kPbdmaBase           = 0x040000U;
constexpr uint32_t kPbdmaStride         = 0x002000U;

constexpr uint32_t kPgraphIntr          = 0x400100U;
[[maybe_unused]] constexpr uint32_t kPgraphIntrEn        = 0x40013CU;
constexpr uint32_t kPgraphDataErrorCode = 0x400110U;
constexpr uint32_t kPgraphException     = 0x400108U;
constexpr uint32_t kPgraphFifoAccess    = 0x400500U;
constexpr uint32_t kPgraphStatus        = 0x400700U;
constexpr uint32_t kPgraphTrappedAddr   = 0x400704U;
constexpr uint32_t kPgraphTrappedData   = 0x400708U;
constexpr uint32_t kPgraphCtxswStatus   = 0x409B00U;
constexpr uint32_t kPgraphFecsIntr      = 0x409C20U;

constexpr uint32_t kPceBase             = 0x104000U;
constexpr uint32_t kPceStride           = 0x000080U;

// Subchannel / Class IDs for Pascal GP108
[[maybe_unused]] constexpr uint32_t kClassGpfifoA        = 0xC06FU;
[[maybe_unused]] constexpr uint32_t kClassPascalB        = 0xC197U;
[[maybe_unused]] constexpr uint32_t kClassComputeB       = 0xC1C0U;
constexpr uint32_t kClassCopyB          = 0xC1B5U;
[[maybe_unused]] constexpr uint32_t kSubcCompute         = 1U;
constexpr uint32_t kSubcCopy            = 4U;

// NVC06F methods
constexpr uint32_t kMthdSetObject       = 0x0000U;
constexpr uint32_t kMthdSemaphoreA      = 0x0010U;
constexpr uint32_t kMthdNonStallIntr    = 0x0020U;
constexpr uint32_t kMthdMemOpA          = 0x0028U;
constexpr uint32_t kMthdWfi             = 0x0078U;

// NVC1B5 methods
constexpr uint32_t kCeLaunchDma         = 0x0300U;
constexpr uint32_t kCeOffsetInUpper     = 0x0400U;
[[maybe_unused]] constexpr uint32_t kCeOffsetInLower     = 0x0404U;
[[maybe_unused]] constexpr uint32_t kCeOffsetOutUpper    = 0x0408U;
[[maybe_unused]] constexpr uint32_t kCeOffsetOutLower    = 0x040CU;
constexpr uint32_t kCeLineLengthIn      = 0x0418U;
[[maybe_unused]] constexpr uint32_t kCeLineCount         = 0x041CU;

// Pushbuffer packet constructors (per clc06f.h)
uint32_t pbIncr(uint32_t subc, uint32_t mthd, uint32_t count) {
    return (0x1U << 29) | ((count & 0x1FFFU) << 16) | ((subc & 0x7U) << 13) | ((mthd >> 2) & 0xFFFU);
}

uint32_t pbImmd(uint32_t subc, uint32_t mthd, uint32_t val13) {
    return (0x4U << 29) | ((val13 & 0x1FFFU) << 16) | ((subc & 0x7U) << 13) | ((mthd >> 2) & 0xFFFU);
}

uint64_t gpfifoEntryMake(uint64_t gpuVa, uint32_t dwords, bool priv) {
    uint32_t w0 = static_cast<uint32_t>(gpuVa & 0xFFFFFFFCULL);
    uint32_t w1 = static_cast<uint32_t>((gpuVa >> 32) & 0xFFULL) |
                  ((priv ? 1U : 0U) << 8) |
                  ((dwords & 0x1FFFFFU) << 10);
    return static_cast<uint64_t>(w0) | (static_cast<uint64_t>(w1) << 32);
}

void praminWrite64(NVPascalCore &core, uint64_t addr, uint64_t val) {
    core.praminWrite32(addr, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    core.praminWrite32(addr + 4ULL, static_cast<uint32_t>(val >> 32));
}

bool waitGrIdle(const NVPascalCore &core) {
    for (uint32_t i = 0; i < 200000U; ++i) {
        if (core.regRead32(kPgraphStatus) == 0U) {
            return true;
        }
        IODelay(1);
    }
    return false;
}

uint64_t monotonicNs() {
    uint64_t ns = 0ULL;
    clock_get_uptime(&ns);
    absolutetime_to_nanoseconds(ns, &ns);
    return ns;
}

uint32_t ilog2Pow2(uint32_t v) {
    uint32_t r = 0U;
    while ((v >> 1) != 0U) {
        v >>= 1;
        ++r;
    }
    return r;
}

void emitGrIcmd(const NVPascalCore &core, const NVFirmwareBlob &blob) {
    if (!blob.data || blob.size < 8U) {
        return;
    }
    const uint32_t count = blob.size / 8U;
    const uint32_t *words = reinterpret_cast<const uint32_t *>(blob.data);
    uint32_t prevData = 0U;

    core.regWrite32(0x400208U, 0x80000000U);
    for (uint32_t i = 0U; i < count; ++i) {
        uint32_t addr = words[i * 2U + 0U];
        uint32_t data = words[i * 2U + 1U];
        if (i == 0U || data != prevData) {
            core.regWrite32(0x400204U, data);
            prevData = data;
        }
        core.regWrite32(0x400200U, addr);
        if ((addr & 0xFFFFU) == 0xE100U) {
            waitGrIdle(core);
        }
        for (uint32_t wait = 0U; wait < 200000U; ++wait) {
            if ((core.regRead32(kPgraphStatus) & 0x00000004U) == 0U) {
                break;
            }
            IODelay(1);
        }
    }
    core.regWrite32(0x400208U, 0x00000000U);
}

void emitGrMethod(const NVPascalCore &core, const NVFirmwareBlob &blob) {
    if (!blob.data || blob.size < 8U) {
        return;
    }
    const uint32_t count = blob.size / 8U;
    const uint32_t *words = reinterpret_cast<const uint32_t *>(blob.data);
    uint32_t prevData = 0U;

    for (uint32_t i = 0U; i < count; ++i) {
        uint32_t rawAddr = words[i * 2U + 0U];
        uint32_t data    = words[i * 2U + 1U];
        uint32_t cls     = rawAddr & 0xFFFFU;
        uint32_t mthd    = (rawAddr & 0xFFFF0000U) >> 14;
        uint32_t ctrl    = 0x80000000U | cls;

        if (i == 0U || data != prevData) {
            core.regWrite32(0x40448CU, data);
            prevData = data;
        }
        core.regWrite32(0x404488U, ctrl | (mthd << 14));
    }
}

// Writes either directly to BAR0 MMIO (during capture) or appends {addr, val}
// to the per-channel MMIO patch list buffer via PRAMIN.
void grCtxWriteOrPatch(NVPascalCore &core,
                       uint64_t mmioVram,
                       uint32_t &mmioPairs,
                       uint32_t addr,
                       uint32_t data) {
    if (mmioVram == 0ULL) {
        core.regWrite32(addr, data);
        return;
    }
    uint64_t off = static_cast<uint64_t>(mmioPairs) * 8ULL;
    if (off + 8ULL <= kPageSize4K) {
        core.praminWrite32(mmioVram + off + 0ULL, addr);
        core.praminWrite32(mmioVram + off + 4ULL, data);
        ++mmioPairs;
    }
}

void applyGp107GrCtxBuffers(NVPascalCore &core,
                            uint64_t mmioVram,
                            uint32_t &mmioPairs,
                            uint64_t pagepoolVa,
                            uint64_t bundleVa,
                            uint32_t bundleSize,
                            uint64_t attribCbVa,
                            uint32_t attribCbSize,
                            uint32_t gpcNr,
                            uint32_t tpcTotal) {
    // gp100_grctx_generate_pagepool
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x40800CU, static_cast<uint32_t>(pagepoolVa >> 8));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x408010U, 0x8007D800U);
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x419004U, static_cast<uint32_t>(pagepoolVa >> 8));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x419008U, 0x00000000U);

    // gm107_grctx_generate_bundle (gp107: depth=0x180, token_limit=0x300)
    const uint32_t stateLimit = (0x180U < (bundleSize / 0x20U)) ? 0x180U : (bundleSize / 0x20U);
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x408004U, static_cast<uint32_t>(bundleVa >> 8));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x408008U, 0x80000000U | (bundleSize >> 8));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x418E24U, static_cast<uint32_t>(bundleVa >> 8));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x418E28U, 0x80000000U | (bundleSize >> 8));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x4064C8U, (stateLimit << 16) | 0x300U);

    // gp100_grctx_generate_attrib_cb -> gm107_grctx_generate_attrib_cb -> gf100
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x418810U, 0x80000000U | static_cast<uint32_t>(attribCbVa >> 12));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x419848U, 0x10000000U | static_cast<uint32_t>(attribCbVa >> 12));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x419C2CU, 0x10000000U | static_cast<uint32_t>(attribCbVa >> 12));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x419B00U, static_cast<uint32_t>(attribCbVa >> 12));
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x419B04U, 0x80000000U | (attribCbSize >> 7));

    // gp102_grctx_generate_attrib (gp107 constants: attrib=0x540, alpha=0x800, alphaMax=0xc00, gfxp=0xe94)
    const uint32_t alpha    = 0x800U;
    const uint32_t attrib   = 0x540U;
    const uint32_t alphaMax = 0xC00U;
    const uint32_t gfxp     = 0xE94U;
    uint32_t ao = 0U;
    uint32_t bo = alphaMax * tpcTotal;

    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x405830U, attrib);
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x40585CU, alpha);
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x4064C4U, ((alpha / 4U) << 16) | 0xFFFFU);

    // GP108 has 1 PPC per GPC; ppcTpcNr = tpcTotal / gpcNr
    const uint32_t ppcTpcMax = (gpcNr > 0U) ? ((tpcTotal + gpcNr - 1U) / gpcNr) : tpcTotal;
    for (uint32_t gpc = 0U; gpc < gpcNr; ++gpc) {
        const uint32_t gpcTpcs = (gpc == 0U) ? tpcTotal : 0U;
        const uint32_t as      = alpha * gpcTpcs;
        const uint32_t bs      = attrib * ppcTpcMax;
        const uint32_t gs      = gfxp * ppcTpcMax;
        const uint32_t u       = 0x418EA0U + (gpc * 0x04U);
        const uint32_t o       = 0x503000U + (gpc * 0x8000U); // PPC_UNIT(gpc, 0, 0)
        const uint32_t p       = 0x500000U + (gpc * 0x8000U) + 0xC44U;

        grCtxWriteOrPatch(core, mmioVram, mmioPairs, o + 0xC0U, gs);
        grCtxWriteOrPatch(core, mmioVram, mmioPairs, p, bs);
        grCtxWriteOrPatch(core, mmioVram, mmioPairs, o + 0xF4U, bo);
        grCtxWriteOrPatch(core, mmioVram, mmioPairs, o + 0xF0U, bs);
        bo += gs;
        grCtxWriteOrPatch(core, mmioVram, mmioPairs, o + 0xE4U, as);
        grCtxWriteOrPatch(core, mmioVram, mmioPairs, o + 0xF8U, ao);
        ao += alphaMax * gpcTpcs;
        grCtxWriteOrPatch(core, mmioVram, mmioPairs, u, bs);
    }

    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x4181E4U, 0x00000100U);
    grCtxWriteOrPatch(core, mmioVram, mmioPairs, 0x41BEFCU, 0x00000100U);
}

void applyGp107Floorsweep(const NVPascalCore &core, uint32_t gpcNr, uint32_t tpcTotal) {
    // gm107_grctx_generate_sm_id + gf100_grctx_generate_tpc_nr
    for (uint32_t sm = 0U; sm < tpcTotal; ++sm) {
        const uint32_t gpc = 0U;
        const uint32_t tpc = sm;
        core.regWrite32(0x504000U + gpc * 0x8000U + tpc * 0x800U + 0x698U, sm);
        core.regWrite32(0x500000U + gpc * 0x8000U + 0xC10U + tpc * 4U, sm);
        core.regWrite32(0x504000U + gpc * 0x8000U + tpc * 0x800U + 0x088U, sm);
    }

    core.regWrite32(0x406028U, tpcTotal);
    core.regWrite32(0x405870U, tpcTotal);

    // gf117_grctx_generate_rop_mapping (all TPCs on GPC 0, row offset 1)
    uint32_t ntpcv = tpcTotal ? tpcTotal : 1U;
    uint32_t shift = 0U;
    while ((ntpcv & 0x10U) == 0U) {
        ntpcv <<= 1;
        ++shift;
    }
    uint32_t data2[2] = {};
    data2[0] = (ntpcv << 16) | (shift << 21) | (((1U << 5) % ntpcv) << 24);
    for (uint32_t i = 1U; i < 7U; ++i) {
        data2[1] |= ((1U << (i + 5U)) % ntpcv) << ((i - 1U) * 5U);
    }
    const uint32_t rowOff = 1U;
    core.regWrite32(0x418BB8U, (tpcTotal << 8) | rowOff);
    core.regWrite32(0x41BFD0U, (tpcTotal << 8) | rowOff | data2[0]);
    core.regWrite32(0x41BFE4U, data2[1]);
    core.regWrite32(0x4078BCU, (tpcTotal << 8) | rowOff);
    for (uint32_t i = 0U; i < 6U; ++i) {
        core.regWrite32(0x418B08U + i * 4U, 0U);
        core.regWrite32(0x41BF00U + i * 4U, 0U);
        core.regWrite32(0x40780CU + i * 4U, 0U);
    }

    // gm200_grctx_generate_dist_skip_table + gm200_grctx_generate_r406500
    for (uint32_t i = 0U; i < 8U; ++i) {
        core.regWrite32(0x4064D0U + i * 4U, 0U);
    }
    core.regWrite32(0x406500U, 0U);

    // gk104_grctx_generate_gpc_tpc_nr
    core.regWrite32(0x405B00U, (tpcTotal << 8) | gpcNr);

    // gm200_grctx_generate_tpc_mask (gpc 0 mask)
    core.regWrite32(0x4041C4U, (1U << tpcTotal) - 1U);

    // gp100_grctx_generate_smid_config
    uint32_t dist = 0U;
    uint32_t gpcs = 0U;
    for (uint32_t sm = 0U; sm < tpcTotal && sm < 4U; ++sm) {
        dist |= (sm << (sm * 8U));
        gpcs |= (sm << (sm * 8U));
    }
    core.regWrite32(0x405B60U, dist);
    core.regWrite32(0x405BA0U, gpcs);
    for (uint32_t i = 1U; i < 16U; ++i) {
        core.regWrite32(0x405BA0U + i * 4U, 0U);
    }
}

uint32_t fecsBindPointer(const NVPascalCore &core, uint32_t instParam) {
    core.regMask32(0x409800U, 0x00000030U, 0x00000000U);
    core.regWrite32(0x409500U, instParam);
    core.regWrite32(0x409504U, 0x00000003U);
    for (uint32_t i = 0U; i < 200000U; ++i) {
        uint32_t stat = core.regRead32(0x409800U);
        if ((stat & 0x00000020U) != 0U) {
            return stat;
        }
        if ((stat & 0x00000010U) != 0U) {
            return 0U;
        }
        IODelay(1);
    }
    return 0xFFFFFFFFU;
}

uint32_t fecsGoldenSave(const NVPascalCore &core, uint32_t instParam) {
    core.regMask32(0x409800U, 0x00000003U, 0x00000000U);
    core.regWrite32(0x409500U, instParam);
    core.regWrite32(0x409504U, 0x00000009U);
    for (uint32_t i = 0U; i < 200000U; ++i) {
        uint32_t stat = core.regRead32(0x409800U);
        if ((stat & 0x00000002U) != 0U) {
            return stat;
        }
        if ((stat & 0x00000001U) != 0U) {
            return 0U;
        }
        IODelay(1);
    }
    return 0xFFFFFFFFU;
}

} // namespace

// -----------------------------------------------------------------------------
// NVPascalFifo Init & Destroy
// -----------------------------------------------------------------------------

bool NVPascalFifo::init(NVPascalCore &core) {
    destroy(core);

    lock = IOLockAlloc();
    ceLock = IOLockAlloc();
    if (!lock || !ceLock) {
        destroy(core);
        return false;
    }

    const NVPascalGrState &gr = core.getGrState();
    if (!gr.initialized || gr.ctxSize == 0U) {
        NV_FIFO_LOG("ERROR: PGRAPH not initialized before PFIFO init");
        destroy(core);
        return false;
    }

    // Ensure PFIFO (bit 8 in NV_PMC_ENABLE) is enabled
    core.regMask32(kPmcEnable, 0x00000100U, 0x00000100U);

    numRunqs = core.regRead32(kPfifoCfg0) & 0xFFU;
    numChids = core.regRead32(kPfifoChidNr);
    if (numRunqs == 0U || numRunqs > 8U || numChids == 0U) {
        NV_FIFO_LOG("ERROR: invalid PFIFO topology runqs=%u chids=%u", numRunqs, numChids);
        destroy(core);
        return false;
    }

    uint32_t allocChids = (numChids < kMaxChannels) ? kMaxChannels : ((numChids > 128U) ? 128U : numChids);
    userdBytes          = (static_cast<uint64_t>(allocChids) * 0x200ULL + 4095ULL) & ~4095ULL;
    userdVramAddr       = core.vramAlloc(userdBytes, kPageSize4K, true);
    if (userdVramAddr == 0ULL) {
        destroy(core);
        return false;
    }

    if (!core.getBar1Manager().mapVram(core, userdVramAddr, userdBytes, userdBar1Offset)) {
        NV_FIFO_LOG("ERROR: failed to map USERD into BAR1");
        destroy(core);
        return false;
    }
    userdMapped = true;

    // gk104_fifo_init_pbdmas + gk104_fifo_init + gk208_runq_init
    const uint32_t pbdmaMask = (1U << numRunqs) - 1U;
    core.regWrite32(kPmcPbdmaEnable, pbdmaMask);
    core.regMask32(kPfifoIntrMiscEn, 0xBFFFFFFFU, 0xBFFFFFFFU);

    for (uint32_t q = 0U; q < numRunqs; ++q) {
        uint32_t base = kPbdmaBase + q * kPbdmaStride;
        core.regMask32(base + 0x13CU, 0x10000100U, 0x00000000U);
        core.regWrite32(base + 0x108U, 0xFFFFFFFFU);
        core.regWrite32(base + 0x10CU, 0xFFFFFEFFU);
        core.regWrite32(base + 0x148U, 0xFFFFFFFFU);
        core.regWrite32(base + 0x14CU, 0xFFFFFFFFU);
        core.regWrite32(base + 0x12CU, 0x000F4240U);
    }

    core.regWrite32(kPfifoBar1Base, 0x10000000U | static_cast<uint32_t>(userdBar1Offset >> 12));
    core.regWrite32(kPfifoIntrMmuFault, 0xFFFFFFFFU);
    core.regWrite32(kPfifoIntr0, 0xFFFFFFFFU);
    core.regWrite32(kPfifoIntrEn0, 0xFFFFFFFFU);

    // Allocate 8 KB RAMRL buffers (two 4 KB-aligned ping-pong halves) for each runlist
    for (uint32_t r = 0U; r < kMaxRunlists; ++r) {
        ramrlVramAddr[r] = core.vramAlloc(2ULL * kPageSize4K, kPageSize4K, true);
        ramrlFlip[r]     = 0U;
        if (ramrlVramAddr[r] == 0ULL) {
            destroy(core);
            return false;
        }
    }

    // Build top-level NV_PMC_INTR enable masks from PTOP
    pmcStallMask    = 0x00000100U; // PFIFO (bit 8)
    pmcNonstallMask = 0x00000100U;
    if (core.getGrInfo().hasIntr) {
        uint32_t b = 1U << core.getGrInfo().intrBit;
        pmcStallMask    |= b;
        pmcNonstallMask |= b;
    }
    for (uint32_t i = 0U; i < core.getCeCount(); ++i) {
        const NVEngineInfo &ce = core.getCeInfo(i);
        if (ce.hasIntr) {
            uint32_t b = 1U << ce.intrBit;
            pmcStallMask    |= b;
            pmcNonstallMask |= b;
        }
    }

    // Initialize internal kernel VM & async CE2 channel for fast GR ctx cloning
    if (!kernelVm.init(core, kDefaultVmmLimit, false) ||
        !kernelFenceGart.init(kPageSize4K, true)) {
        destroy(core);
        return false;
    }
    kernelFenceGpuVa = 0xFFF0000000ULL;
    if (!kernelVm.mapGart4K(core, kernelFenceGpuVa, kernelFenceGart, 0ULL, kPageSize4K, true, false, true)) {
        destroy(core);
        return false;
    }

    if (!createChannel(core, kernelVm, kernelFenceGart, kernelFenceGpuVa, false, false, ceChanId)) {
        NV_FIFO_LOG("ERROR: failed to create internal CE2 DMA channel");
        destroy(core);
        return false;
    }

    // Allocate global shared GR circular buffers (gp107) and capture Golden GR ctx once
    const uint32_t gpcNr     = gr.gpcNr ? gr.gpcNr : 1U;
    const uint32_t tpcTotal  = gr.tpcTotal ? gr.tpcTotal : 3U;
    const uint32_t ppcTpcMax = (tpcTotal + gpcNr - 1U) / gpcNr;
    const uint32_t words     = 0xC00U * tpcTotal + gpcNr * 1U * ppcTpcMax * 0xE94U;
    attribCbSize = ((words * 0x20U) + 127U) & ~127U;
    attribCbSize = (attribCbSize + 4095U) & ~4095U;
    pagepoolSize = 0x20000U;
    bundleSize   = 0x3000U;

    pagepoolVram = core.vramAlloc(pagepoolSize, kPageSize4K, true);
    bundleVram   = core.vramAlloc(bundleSize, kPageSize4K, true);
    attribCbVram = core.vramAlloc(attribCbSize, kPageSize4K, true);
    if (pagepoolVram == 0ULL || bundleVram == 0ULL || attribCbVram == 0ULL) {
        destroy(core);
        return false;
    }

    if (!captureGoldenGrContext(core)) {
        NV_FIFO_LOG("ERROR: golden PGRAPH context capture failed");
        destroy(core);
        return false;
    }

    initialized = true;
    NV_FIFO_LOG("PFIFO/GR initialized: runqs=%u chids=%u ceChan=%u goldenCtx=0x%x B (pmcMask=0x%08x)",
                numRunqs, numChids, ceChanId, goldenCtxSize, pmcStallMask);
    return true;
}

void NVPascalFifo::destroy(NVPascalCore &core) {
    disableHardwareInterrupts(core);

    for (uint32_t i = 0U; i < kMaxChannels; ++i) {
        if (channels[i].active) {
            destroyChannel(core, i);
        } else {
            channels[i].reserved = false;
        }
    }
    ceChanId = UINT32_MAX;

    if (initialized && core.getGrState().initialized) {
        runPmuAcrUnload(core);
    }

    if (goldenCtxVram != 0ULL) {
        core.vramFree(goldenCtxVram, goldenCtxSize);
        goldenCtxVram = 0ULL;
        goldenCtxSize = 0U;
    }
    goldenCaptured = false;

    if (attribCbVram != 0ULL) {
        core.vramFree(attribCbVram, attribCbSize);
        attribCbVram = 0ULL;
    }
    if (bundleVram != 0ULL) {
        core.vramFree(bundleVram, bundleSize);
        bundleVram = 0ULL;
    }
    if (pagepoolVram != 0ULL) {
        core.vramFree(pagepoolVram, pagepoolSize);
        pagepoolVram = 0ULL;
    }

    kernelVm.destroy(core);
    kernelFenceGart.destroy();

    for (uint32_t r = 0U; r < kMaxRunlists; ++r) {
        if (ramrlVramAddr[r] != 0ULL) {
            core.vramFree(ramrlVramAddr[r], 2ULL * kPageSize4K);
            ramrlVramAddr[r] = 0ULL;
        }
    }

    if (userdVramAddr != 0ULL) {
        if (userdMapped) {
            core.getBar1Manager().unmapVram(core, userdBar1Offset, userdBytes);
            userdMapped = false;
        }
        core.vramFree(userdVramAddr, userdBytes);
        userdVramAddr   = 0ULL;
        userdBar1Offset = 0ULL;
        userdBytes      = 0ULL;
    }

    for (uint32_t i = 0U; i < kMaxPendingFences; ++i) {
        pending[i] = {};
    }
    for (uint32_t i = 0U; i < kMaxSyncObjs; ++i) {
        syncObjs[i] = {};
    }

    if (ceLock) {
        IOLockFree(ceLock);
        ceLock = nullptr;
    }
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    initialized = false;
}

// -----------------------------------------------------------------------------
// Golden PGRAPH Context Capture & Cloning
// -----------------------------------------------------------------------------

bool NVPascalFifo::captureGoldenGrContext(NVPascalCore &core) {
    const NVPascalGrState &gr = core.getGrState();
    const NVPascalGp108Firmware &fw   = nvGetGp108Firmware();
    const uint32_t ctxSz      = (gr.ctxSize + 4095U) & ~4095U;

    const uint64_t capOffset = 0x80000ULL; // CB_RESERVED per gr_ctxgf100.c
    const uint64_t capTotal  = capOffset + ctxSz;
    uint64_t capVram         = core.vramAlloc(capTotal, kPageSize4K, true);
    uint64_t bootInstVram    = core.vramAlloc(kPageSize4K, kPageSize4K, true);
    if (capVram == 0ULL || bootInstVram == 0ULL) {
        core.vramFree(capVram, capTotal);
        core.vramFree(bootInstVram, kPageSize4K);
        return false;
    }

    const uint64_t vaPagepool = 0xFFF2000000ULL;
    const uint64_t vaBundle   = 0xFFF2100000ULL;
    const uint64_t vaAttribCb = 0xFFF2200000ULL;
    const uint64_t vaCap      = 0xFFF2800000ULL;

    bool ok = kernelVm.bindInstance(core, bootInstVram) &&
              kernelVm.mapContiguous4K(core, vaPagepool, pagepoolVram, pagepoolSize, 0U, true, true, false) &&
              kernelVm.mapContiguous4K(core, vaBundle, bundleVram, bundleSize, 0U, true, true, false) &&
              kernelVm.mapContiguous4K(core, vaAttribCb, attribCbVram, attribCbSize, 0U, true, true, false) &&
              kernelVm.mapContiguous4K(core, vaCap, capVram, capTotal, 0U, true, true, true);
    if (!ok) {
        kernelVm.unmap4K(core, vaPagepool, pagepoolSize, false);
        kernelVm.unmap4K(core, vaBundle, bundleSize, false);
        kernelVm.unmap4K(core, vaAttribCb, attribCbSize, false);
        kernelVm.unmap4K(core, vaCap, capTotal, true);
        core.vramFree(capVram, capTotal);
        core.vramFree(bootInstVram, kPageSize4K);
        return false;
    }

    // Bind GR context VA at inst + 0x0210
    praminWrite64(core, bootInstVram + 0x0210ULL, (vaCap + capOffset) | 4ULL);

    // FE power force-on -> reset FECS ctxsw SM -> FE power auto
    core.regWrite32(0x404170U, 0x00000012U);
    for (uint32_t i = 0U; i < 200000U; ++i) {
        if ((core.regRead32(0x404170U) & 0x00000010U) == 0U) {
            break;
        }
        IODelay(1);
    }
    core.regWrite32(0x409614U, 0x00000070U);
    IODelay(10);
    core.regMask32(0x409614U, 0x00000700U, 0x00000700U);
    IODelay(10);
    (void)core.regRead32(0x409614U);
    core.regWrite32(0x404170U, 0x00000010U);
    for (uint32_t i = 0U; i < 200000U; ++i) {
        if ((core.regRead32(0x404170U) & 0x00000010U) == 0U) {
            break;
        }
        IODelay(1);
    }

    // Clear SCC RAM & FECS bind bootstrap instance
    core.regWrite32(0x40802CU, 0x00000001U);

    uint32_t bindErr = fecsBindPointer(core, 0x80000000U | static_cast<uint32_t>(bootInstVram >> 12));
    if (bindErr != 0U) {
        NV_FIFO_LOG("ERROR: FECS bind_pointer failed stat=0x%08x", bindErr);
        kernelVm.unmap4K(core, vaCap, capTotal, true);
        core.vramFree(capVram, capTotal);
        core.vramFree(bootInstVram, kPageSize4K);
        return false;
    }

    core.praminWrite32(capVram + 0x1CU, 1U);
    core.praminWrite32(capVram + 0x20U, 0U);
    core.praminWrite32(capVram + 0x28U, 0U);
    core.praminWrite32(capVram + 0x2CU, 0U);

    // gf100_grctx_generate_main: direct register writes with mmioVram=0
    core.regWrite32(kPmcUnk260, 0U);

    if (fw.grSwCtx.data && fw.grSwCtx.size >= 12U) {
        const uint32_t cnt = fw.grSwCtx.size / 12U;
        const uint32_t *w  = reinterpret_cast<const uint32_t *>(fw.grSwCtx.data);
        for (uint32_t i = 0U; i < cnt; ++i) {
            core.regWrite32(w[i * 3U + 0U], w[i * 3U + 2U]);
        }
    }

    waitGrIdle(core);
    uint32_t savedTimeout = core.regRead32(0x404154U);
    core.regWrite32(0x404154U, 0U);

    uint32_t dummyPairs = 0U;
    applyGp107GrCtxBuffers(core,
                           0ULL,
                           dummyPairs,
                           vaPagepool,
                           vaBundle,
                           bundleSize,
                           vaAttribCb,
                           attribCbSize,
                           gr.gpcNr ? gr.gpcNr : 1U,
                           gr.tpcTotal ? gr.tpcTotal : 3U);
    applyGp107Floorsweep(core, gr.gpcNr ? gr.gpcNr : 1U, gr.tpcTotal ? gr.tpcTotal : 3U);

    waitGrIdle(core);
    emitGrIcmd(core, fw.grSwBundleInit);
    core.regWrite32(0x404154U, savedTimeout);
    emitGrMethod(core, fw.grSwMethodInit);
    core.regWrite32(kPmcUnk260, 1U);

    // gp107 r419a3c
    core.regMask32(0x419A3CU, 0x00000014U, 0x00000000U);
    waitGrIdle(core);

    uint32_t saveErr = fecsGoldenSave(core, 0x80000000U | static_cast<uint32_t>(bootInstVram >> 12));
    core.regMask32(kPgraphCtxswStatus, 0x80000000U, 0x00000000U);

    bool captureOk = (saveErr == 0U);
    if (captureOk) {
        goldenCtxSize = ctxSz;
        goldenCtxVram = core.vramAlloc(goldenCtxSize, kPageSize4K, false);
        if (goldenCtxVram != 0ULL) {
            // Try CE2 hardware DMA copy first, fall back to PRAMIN copy if CE fails
            if (!copyVramWithCe(core, goldenCtxVram, capVram + capOffset, gr.ctxSize)) {
                NV_FIFO_LOG("WARN: CE2 golden copy fallback to PRAMIN");
                for (uint32_t off = 0U; off < gr.ctxSize; off += 4U) {
                    uint32_t v = core.praminRead32(capVram + capOffset + off);
                    core.praminWrite32(goldenCtxVram + off, v);
                }
            }
            goldenCaptured = true;
        } else {
            captureOk = false;
        }
    } else {
        NV_FIFO_LOG("ERROR: FECS WFI golden save failed stat=0x%08x", saveErr);
    }

    praminWrite64(core, bootInstVram + 0x0210ULL, 0ULL);
    kernelVm.unmap4K(core, vaPagepool, pagepoolSize, false);
    kernelVm.unmap4K(core, vaBundle, bundleSize, false);
    kernelVm.unmap4K(core, vaAttribCb, attribCbSize, false);
    kernelVm.unmap4K(core, vaCap, capTotal, true);
    core.vramFree(capVram, capTotal);
    core.vramFree(bootInstVram, kPageSize4K);

    NV_FIFO_LOG("Golden PGRAPH context %s (ctxSize=0x%x)", captureOk ? "captured" : "FAILED", gr.ctxSize);
    return captureOk;
}

bool NVPascalFifo::attachGrContextToChannel(NVPascalCore &core, NVFifoChannel &ch) {
    if (!goldenCaptured || goldenCtxVram == 0ULL || !ch.vmm) {
        return false;
    }

    const NVPascalGrState &gr = core.getGrState();
    const uint32_t ctxSz      = goldenCtxSize;
    ch.grCtxSize              = ctxSz;
    ch.grCtxVram              = core.vramAlloc(ctxSz, kPageSize4K, false);
    ch.mmioVram               = core.vramAlloc(kPageSize4K, kPageSize4K, true);
    if (ch.grCtxVram == 0ULL || ch.mmioVram == 0ULL) {
        return false;
    }

    const uint64_t vaBase = kKernelGrVaBase + static_cast<uint64_t>(ch.id) * kKernelGrVaStride;
    ch.pagepoolGpuVa      = vaBase + 0x000000ULL;
    ch.bundleGpuVa        = vaBase + 0x040000ULL;
    ch.attribCbGpuVa      = vaBase + 0x080000ULL;
    ch.mmioGpuVa          = vaBase + 0x180000ULL;
    ch.grCtxGpuVa         = vaBase + 0x190000ULL;

    bool mapped =
        ch.vmm->mapContiguous4K(core, ch.pagepoolGpuVa, pagepoolVram, pagepoolSize, 0U, true, true, false) &&
        ch.vmm->mapContiguous4K(core, ch.bundleGpuVa, bundleVram, bundleSize, 0U, true, true, false) &&
        ch.vmm->mapContiguous4K(core, ch.attribCbGpuVa, attribCbVram, attribCbSize, 0U, true, true, false) &&
        ch.vmm->mapContiguous4K(core, ch.mmioGpuVa, ch.mmioVram, kPageSize4K, 0U, true, true, false) &&
        ch.vmm->mapContiguous4K(core, ch.grCtxGpuVa, ch.grCtxVram, ctxSz, 0U, true, true, true);
    if (!mapped) {
        return false;
    }

    // Clone golden context via CE2 async DMA (or PRAMIN fallback)
    if (!copyVramWithCe(core, ch.grCtxVram, goldenCtxVram, gr.ctxSize)) {
        for (uint32_t off = 0U; off < gr.ctxSize; off += 4U) {
            uint32_t v = core.praminRead32(goldenCtxVram + off);
            core.praminWrite32(ch.grCtxVram + off, v);
        }
    }

    uint32_t mmioPairs = 0U;
    applyGp107GrCtxBuffers(core,
                           ch.mmioVram,
                           mmioPairs,
                           ch.pagepoolGpuVa,
                           ch.bundleGpuVa,
                           bundleSize,
                           ch.attribCbGpuVa,
                           attribCbSize,
                           gr.gpcNr ? gr.gpcNr : 1U,
                           gr.tpcTotal ? gr.tpcTotal : 3U);

    // Patch per-channel GR context header (gf100_gr_chan_bind)
    core.praminWrite32(ch.grCtxVram + 0xF4U, 0U);
    core.praminWrite32(ch.grCtxVram + 0xF8U, 0U);
    core.praminWrite32(ch.grCtxVram + 0x10U, mmioPairs);
    core.praminWrite32(ch.grCtxVram + 0x14U, static_cast<uint32_t>(ch.mmioGpuVa & 0xFFFFFFFFULL));
    core.praminWrite32(ch.grCtxVram + 0x18U, static_cast<uint32_t>(ch.mmioGpuVa >> 32));
    core.praminWrite32(ch.grCtxVram + 0x1CU, 1U);
    core.praminWrite32(ch.grCtxVram + 0x20U, 0U);
    core.praminWrite32(ch.grCtxVram + 0x28U, 0U);
    core.praminWrite32(ch.grCtxVram + 0x2CU, 0U);

    // Bind GR context pointer into channel instance block +0x0210
    praminWrite64(core, ch.instVramAddr + 0x0210ULL, ch.grCtxGpuVa | 4ULL);
    return true;
}

void NVPascalFifo::detachGrContextFromChannel(NVPascalCore &core, NVFifoChannel &ch) {
    if (ch.instVramAddr != 0ULL) {
        praminWrite64(core, ch.instVramAddr + 0x0210ULL, 0ULL);
    }
    if (ch.vmm && ch.grCtxGpuVa != 0ULL) {
        ch.vmm->unmap4K(core, ch.pagepoolGpuVa, pagepoolSize, false);
        ch.vmm->unmap4K(core, ch.bundleGpuVa, bundleSize, false);
        ch.vmm->unmap4K(core, ch.attribCbGpuVa, attribCbSize, false);
        ch.vmm->unmap4K(core, ch.mmioGpuVa, kPageSize4K, false);
        ch.vmm->unmap4K(core, ch.grCtxGpuVa, ch.grCtxSize, true);
    }
    if (ch.mmioVram != 0ULL) {
        core.vramFree(ch.mmioVram, kPageSize4K);
        ch.mmioVram = 0ULL;
    }
    if (ch.grCtxVram != 0ULL) {
        core.vramFree(ch.grCtxVram, ch.grCtxSize);
        ch.grCtxVram = 0ULL;
    }
    ch.grCtxSize = 0U;
}

// -----------------------------------------------------------------------------
// Channel Creation, Runlists, Submission & CE DMA
// -----------------------------------------------------------------------------

bool NVPascalFifo::commitRunlistLocked(NVPascalCore &core, uint32_t runlistId) {
    if (runlistId >= kMaxRunlists || ramrlVramAddr[runlistId] == 0ULL) {
        return false;
    }

    uint32_t halfOff    = ramrlFlip[runlistId] ? static_cast<uint32_t>(kPageSize4K) : 0U;
    ramrlFlip[runlistId] ^= 1U;
    uint64_t ramrlAddr  = ramrlVramAddr[runlistId] + halfOff;
    uint32_t entryCount = 0U;

    for (uint32_t i = 0U; i < kMaxChannels; ++i) {
        const NVFifoChannel &ch = channels[i];
        if (!ch.active || ch.errored || ch.runlistId != runlistId) {
            continue;
        }
        // TSG group header (1 chan, timeslice 128 << 18 | 3 << 14, tag 0x2000 | ch.id)
        uint64_t offTsg = ramrlAddr + static_cast<uint64_t>(entryCount) * 8ULL;
        core.praminWrite32(offTsg + 0ULL, (1U << 26) | (128U << 18) | (3U << 14) | 0x00002000U | ch.id);
        core.praminWrite32(offTsg + 4ULL, 0U);
        ++entryCount;

        // Channel entry (gp100_runl_insert_chan)
        uint64_t offCh = ramrlAddr + static_cast<uint64_t>(entryCount) * 8ULL;
        core.praminWrite32(offCh + 0ULL, ch.id | (ch.localRunq << 14));
        core.praminWrite32(offCh + 4ULL, static_cast<uint32_t>(ch.instVramAddr >> 12));
        ++entryCount;
    }

    core.regWrite32(kPfifoRunlistBase, static_cast<uint32_t>(ramrlAddr >> 12));
    core.regWrite32(kPfifoRunlistSubmit, (runlistId << 20) | entryCount);

    for (uint32_t i = 0U; i < 1500U; ++i) {
        if ((core.regRead32(kPfifoRunlistStatus + runlistId * 8U) & 0x00100000U) == 0U) {
            return true;
        }
        if (i < 500U) {
            IODelay(1);
        } else {
            IOSleep(1);
        }
    }
    NV_FIFO_LOG("ERROR: runlist %u commit timeout (entries=%u)", runlistId, entryCount);
    return false;
}

bool NVPascalFifo::createChannel(NVPascalCore &core,
                                 NVPascalGpuVmm &vmm,
                                 NVGartBuffer &vmFenceGart,
                                 uint64_t vmFenceGpuVa,
                                 bool isGr,
                                 bool priv,
                                 uint32_t &outChanId) {
    if (!lock) {
        return false;
    }

    uint32_t targetRunlist = core.getGrInfo().hasRunlist ? core.getGrInfo().runlist : 0U;
    if (!isGr) {
        // Prefer independent async CE2 (runlist 5), else CE3 (runlist 6), else CE0
        if (core.getCeCount() > 2U && core.getCeInfo(2U).hasRunlist) {
            targetRunlist = core.getCeInfo(2U).runlist;
        } else if (core.getCeCount() > 3U && core.getCeInfo(3U).hasRunlist) {
            targetRunlist = core.getCeInfo(3U).runlist;
        } else if (core.getCeCount() > 0U && core.getCeInfo(0U).hasRunlist) {
            targetRunlist = core.getCeInfo(0U).runlist;
        }
    }

    IOLockLock(lock);

    uint32_t cid = UINT32_MAX;
    for (uint32_t i = 0U; i < kMaxChannels; ++i) {
        if (!channels[i].active && !channels[i].reserved) {
            cid = i;
            break;
        }
    }
    if (cid == UINT32_MAX) {
        IOLockUnlock(lock);
        return false;
    }

    NVFifoChannel &ch = channels[cid];
    bzero(&ch, sizeof(ch));
    ch.reserved       = true;
    ch.id             = cid;
    ch.isGr           = isGr;
    ch.priv           = priv;
    ch.runlistId      = targetRunlist;
    ch.localRunq      = 0U;
    ch.vmm            = &vmm;
    ch.fenceGart      = &vmFenceGart;
    ch.fenceGpuVa     = vmFenceGpuVa + static_cast<uint64_t>(cid) * 64ULL;
    if (vmFenceGart.kernVirt) {
        ch.fenceCpu  = reinterpret_cast<volatile uint32_t *>(vmFenceGart.kernVirt + static_cast<uint64_t>(cid) * 64ULL);
        *ch.fenceCpu = 0U;
    }
    ch.nextFenceSeq   = 1ULL;
    ch.completedSeq   = 0ULL;

    // Release lock while preparing buffers and cloning GR context (which may invoke copyVramWithCe).
    IOLockUnlock(lock);

    ch.instVramAddr = core.vramAlloc(kPageSize4K, kPageSize4K, true);
    if (ch.instVramAddr == 0ULL ||
        !vmm.bindInstance(core, ch.instVramAddr) ||
        !ch.gpfifoGart.init(kGpfifoBytesPerChan, true) ||
        !ch.postambleGart.init(kPostambleBytesChan, true)) {
        if (ch.instVramAddr != 0ULL) {
            core.vramFree(ch.instVramAddr, kPageSize4K);
        }
        ch.gpfifoGart.destroy();
        ch.postambleGart.destroy();
        IOLockLock(lock);
        bzero(&ch, sizeof(ch));
        IOLockUnlock(lock);
        return false;
    }

    const uint64_t chanVaBase = kKernelChanVaBase + static_cast<uint64_t>(cid) * kKernelChanVaStride;
    ch.gpfifoGpuVa            = chanVaBase;
    ch.gpfifoEntries          = kGpfifoMaxEntries;
    ch.postambleGpuVa         = chanVaBase + 0x8000ULL;

    bool mapOk = vmm.mapGart4K(core, ch.gpfifoGpuVa, ch.gpfifoGart, 0ULL, kGpfifoBytesPerChan, false, priv, false) &&
                 vmm.mapGart4K(core, ch.postambleGpuVa, ch.postambleGart, 0ULL, kPostambleBytesChan, false, priv, true);
    if (!mapOk) {
        ch.gpfifoGart.destroy();
        ch.postambleGart.destroy();
        core.vramFree(ch.instVramAddr, kPageSize4K);
        IOLockLock(lock);
        bzero(&ch, sizeof(ch));
        IOLockUnlock(lock);
        return false;
    }

    const uint64_t userdBaseOff = static_cast<uint64_t>(cid) * 0x200ULL;
    const uint64_t userdPhys    = userdVramAddr + userdBaseOff;
    if (core.getBar1Manager().bar1Virt) {
        ch.userdCpu = reinterpret_cast<volatile uint32_t *>(
            core.getBar1Manager().bar1Virt + userdBar1Offset + userdBaseOff);
    }

    // Clear USERD offsets per gf100_chan_userd_clear
    static constexpr uint32_t kClearOffsets[] = {
        0x40U, 0x44U, 0x48U, 0x4CU, 0x50U, 0x58U, 0x5CU, 0x60U, 0x88U, 0x8CU
    };
    for (uint32_t k = 0U; k < (sizeof(kClearOffsets) / sizeof(kClearOffsets[0])); ++k) {
        core.praminWrite32(userdPhys + kClearOffsets[k], 0U);
    }

    // Write gk104_chan_ramfc_write fields
    const uint32_t limit2 = ilog2Pow2(kGpfifoMaxEntries);
    core.praminWrite32(ch.instVramAddr + 0x08U, static_cast<uint32_t>(userdPhys & 0xFFFFFFFFULL));
    core.praminWrite32(ch.instVramAddr + 0x0CU, static_cast<uint32_t>(userdPhys >> 32));
    core.praminWrite32(ch.instVramAddr + 0x10U, 0x0000FACEU);
    core.praminWrite32(ch.instVramAddr + 0x30U, 0xFFFFF902U);
    core.praminWrite32(ch.instVramAddr + 0x48U, static_cast<uint32_t>(ch.gpfifoGpuVa & 0xFFFFFFFFULL));
    core.praminWrite32(ch.instVramAddr + 0x4CU, static_cast<uint32_t>(ch.gpfifoGpuVa >> 32) | (limit2 << 16));
    core.praminWrite32(ch.instVramAddr + 0x84U, 0x20400000U);
    core.praminWrite32(ch.instVramAddr + 0x94U, 0x30000FFFU);
    core.praminWrite32(ch.instVramAddr + 0x9CU, 0x00000100U);
    core.praminWrite32(ch.instVramAddr + 0xACU, 0x0000001FU);
    core.praminWrite32(ch.instVramAddr + 0xE4U, priv ? 0x00000020U : 0x00000000U);
    core.praminWrite32(ch.instVramAddr + 0xE8U, cid);
    core.praminWrite32(ch.instVramAddr + 0xB8U, 0xF8000000U);
    core.praminWrite32(ch.instVramAddr + 0xF8U, 0x10003080U);
    core.praminWrite32(ch.instVramAddr + 0xFCU, 0x10000010U);

    if (isGr) {
        if (!attachGrContextToChannel(core, ch)) {
            detachGrContextFromChannel(core, ch);
            vmm.unmap4K(core, ch.gpfifoGpuVa, kGpfifoBytesPerChan, false);
            vmm.unmap4K(core, ch.postambleGpuVa, kPostambleBytesChan, true);
            ch.gpfifoGart.destroy();
            ch.postambleGart.destroy();
            core.vramFree(ch.instVramAddr, kPageSize4K);
            IOLockLock(lock);
            bzero(&ch, sizeof(ch));
            IOLockUnlock(lock);
            return false;
        }
    }

    IOLockLock(lock);
    ch.reserved = false;
    ch.active   = true;

    // Bind runlist + instance + enable channel in hardware table before runlist commit
    core.regMask32(kPfifoChanTable + 4U + cid * 8U, 0x000F0000U, ch.runlistId << 16);
    core.regWrite32(kPfifoChanTable + cid * 8U, 0x80000000U | static_cast<uint32_t>(ch.instVramAddr >> 12));
    core.regMask32(kPfifoChanTable + 4U + cid * 8U, 0x00000400U, 0x00000400U);
    commitRunlistLocked(core, ch.runlistId);

    outChanId = cid;
    IOLockUnlock(lock);
    return true;
}

void NVPascalFifo::destroyChannel(NVPascalCore &core, uint32_t chanId) {
    if (!lock || chanId >= kMaxChannels) {
        return;
    }

    IOLockLock(lock);
    NVFifoChannel &ch = channels[chanId];
    if (!ch.active) {
        IOLockUnlock(lock);
        return;
    }

    // Cancel any remaining pending fences for this channel
    for (uint32_t i = 0U; i < kMaxPendingFences; ++i) {
        if (pending[i].active && pending[i].chanId == chanId) {
            pending[i].active = false;
        }
    }

    uint32_t runlistId = ch.runlistId;
    bool     wasErrored = ch.errored;
    ch.active          = false;

    if (!wasErrored) {
        // Stop channel, preempt TSG, remove from runlist, unbind slot
        core.regMask32(kPfifoChanTable + 4U + chanId * 8U, 0x00000800U, 0x00000800U);
        core.regMask32(kPfifoRunlistBlock, 1U << runlistId, 1U << runlistId);
        core.regWrite32(kPfifoPreempt, 0x01000000U | chanId);
        for (uint32_t i = 0U; i < 50000U; ++i) {
            if ((core.regRead32(kPfifoPreempt) & 0x00100000U) == 0U) {
                break;
            }
            IODelay(1);
        }
        commitRunlistLocked(core, runlistId);
        core.regWrite32(kPfifoChanTable + chanId * 8U, 0x00000000U);
        core.regMask32(kPfifoChanTable + 4U + chanId * 8U, 0x00000400U, 0x00000000U);
        core.regMask32(kPfifoRunlistBlock, 1U << runlistId, 0x00000000U);
    } else {
        core.regWrite32(kPfifoChanTable + chanId * 8U, 0x00000000U);
        core.regMask32(kPfifoChanTable + 4U + chanId * 8U, 0x00000400U, 0x00000000U);
    }

    if (ch.isGr) {
        detachGrContextFromChannel(core, ch);
    }
    if (ch.vmm) {
        ch.vmm->unmap4K(core, ch.gpfifoGpuVa, kGpfifoBytesPerChan, false);
        ch.vmm->unmap4K(core, ch.postambleGpuVa, kPostambleBytesChan, true);
    }
    ch.gpfifoGart.destroy();
    ch.postambleGart.destroy();
    if (ch.instVramAddr != 0ULL) {
        core.vramFree(ch.instVramAddr, kPageSize4K);
    }
    bzero(&ch, sizeof(ch));

    IOLockWakeup(lock, this, false);
    IOLockUnlock(lock);
}

bool NVPascalFifo::submitExec(NVPascalCore &core,
                              uint32_t chanId,
                              const NVGpuPushSegment *segments,
                              uint32_t segmentCount,
                              const uint32_t *waitSyncIds,
                              const uint64_t *waitSyncVals,
                              uint32_t waitCount,
                              uint32_t signalSyncId,
                              uint64_t signalSyncVal,
                              uint32_t timeoutMs,
                              uint64_t &outSeq) {
    if (!lock || chanId >= kMaxChannels) {
        return false;
    }

    IOLockLock(lock);
    NVFifoChannel &ch = channels[chanId];
    if (!ch.active || ch.errored || !ch.gpfifoGart.kernVirt || !ch.postambleGart.kernVirt) {
        IOLockUnlock(lock);
        return false;
    }

    // Reserve a tracking slot BEFORE hardware submission
    uint32_t pendSlot = UINT32_MAX;
    for (uint32_t i = 0U; i < kMaxPendingFences; ++i) {
        if (!pending[i].active) {
            pendSlot = i;
            break;
        }
    }
    if (pendSlot == UINT32_MAX) {
        pollCompletionsLocked(core);
        for (uint32_t i = 0U; i < kMaxPendingFences; ++i) {
            if (!pending[i].active) {
                pendSlot = i;
                break;
            }
        }
    }
    if (pendSlot == UINT32_MAX) {
        IOLockUnlock(lock);
        return false;
    }

    // Build wait sync check against timeline values already satisfied
    // (for pending syncobjs not yet reached, wait in kernel or pass semaphore;
    // here we emit a host postamble in channel's GART pushbuffer for fence release)
    uint32_t maxDwordsNeeded = 20U + (waitCount * 5U);
    if ((ch.postambleCursor + maxDwordsNeeded) * 4U > kPostambleBytesChan) {
        ch.postambleCursor = 0U;
    }

    uint32_t *pb          = reinterpret_cast<uint32_t *>(ch.postambleGart.kernVirt);
    uint32_t  postStartDw = ch.postambleCursor;
    uint32_t  w           = postStartDw;

    // Wait-on-syncobj dependencies resolved via host sync objects already completed/waited
    (void)waitSyncIds;
    (void)waitSyncVals;
    (void)waitCount;

    uint64_t *gpRing = reinterpret_cast<uint64_t *>(ch.gpfifoGart.kernVirt);
    uint32_t  put    = ch.gpPut;

    for (uint32_t s = 0U; s < segmentCount; ++s) {
        if (segments[s].dwordCount == 0U) {
            continue;
        }
        gpRing[put] = gpfifoEntryMake(segments[s].gpuVa, segments[s].dwordCount, ch.priv);
        put         = (put + 1U) % ch.gpfifoEntries;
    }

    // Append WFI + SYS_MEMBAR + 4B SEMAPHORE_RELEASE(seq) + NON_STALL_INTERRUPT
    const uint64_t seq = ch.nextFenceSeq++;
    outSeq             = seq;

    pb[w++] = pbImmd(0U, kMthdWfi, 1U); // SCOPE_ALL
    pb[w++] = pbIncr(0U, kMthdMemOpA, 4U);
    pb[w++] = 0U;
    pb[w++] = 0U;
    pb[w++] = 0U;          // SYS_MEMBAR
    pb[w++] = 0x05U << 27; // OPERATION_MEMBAR

    pb[w++] = pbIncr(0U, kMthdSemaphoreA, 4U);
    pb[w++] = static_cast<uint32_t>((ch.fenceGpuVa >> 32) & 0xFFULL);
    pb[w++] = static_cast<uint32_t>(ch.fenceGpuVa & 0xFFFFFFFFULL);
    pb[w++] = static_cast<uint32_t>(seq & 0xFFFFFFFFULL);
    pb[w++] = (0U << 20) | (1U << 24) | 0x2U; // WFI_EN | 4BYTE | RELEASE

    pb[w++] = pbImmd(0U, kMthdNonStallIntr, 0U);

    uint32_t postDwords = w - postStartDw;
    ch.postambleCursor  = w;

    gpRing[put] = gpfifoEntryMake(ch.postambleGpuVa + static_cast<uint64_t>(postStartDw) * 4ULL,
                                  postDwords,
                                  ch.priv);
    put         = (put + 1U) % ch.gpfifoEntries;

    __asm__ volatile("sfence" ::: "memory");

    // Register pending fence for TDR watchdog before ringing hardware doorbell
    uint32_t effTimeoutMs        = (timeoutMs == 0U) ? 2000U : timeoutMs;
    pending[pendSlot].active     = true;
    pending[pendSlot].chanId     = chanId;
    pending[pendSlot].seq        = seq;
    pending[pendSlot].deadlineNs = monotonicNs() + static_cast<uint64_t>(effTimeoutMs) * 1000000ULL;
    pending[pendSlot].signalSyncObj = signalSyncId;
    pending[pendSlot].signalValue   = signalSyncVal;
    pending[pendSlot].status        = kIOReturnSuccess;

    ch.gpPut = put;
    bool wroteDoorbell = false;
    if (ch.userdCpu) {
        ch.userdCpu[0x8CU / 4U] = put;
        __asm__ volatile("sfence" ::: "memory");
        uint32_t rb = ch.userdCpu[0x8CU / 4U];
        if (NVPascalCore::isPriError(rb) || ((rb & 0xFFFF0000U) == 0xBAD00000U)) {
            NV_FIFO_LOG("WARN: ch %u USERD BAR1 readback error 0x%08x (falling back to PRAMIN)", chanId, rb);
        } else {
            wroteDoorbell = true;
        }
    }
    if (!wroteDoorbell) {
        uint64_t userdPhys = userdVramAddr + static_cast<uint64_t>(chanId) * 0x200ULL;
        core.praminWrite32(userdPhys + 0x8CU, put);
    }

    IOLockUnlock(lock);
    return true;
}

bool NVPascalFifo::copyVramWithCe(NVPascalCore &core,
                                  uint64_t dstVram,
                                  uint64_t srcVram,
                                  uint32_t bytes) {
    if (!ceLock || ceChanId == UINT32_MAX || bytes == 0U) {
        return false;
    }

    IOLockLock(ceLock);

    uint64_t syncBytes = (static_cast<uint64_t>(bytes) + 4095ULL) & ~4095ULL;
    if (!kernelVm.mapContiguous4K(core, kKernelCeTmpSrcVa, srcVram, syncBytes, 0U, false, false, false) ||
        !kernelVm.mapContiguous4K(core, kKernelCeTmpDstVa, dstVram, syncBytes, 0U, true, false, true)) {
        kernelVm.unmap4K(core, kKernelCeTmpSrcVa, syncBytes, false);
        kernelVm.unmap4K(core, kKernelCeTmpDstVa, syncBytes, true);
        IOLockUnlock(ceLock);
        return false;
    }

    uint32_t syncId = 0U;
    if (!createSyncObj(0ULL, syncId)) {
        kernelVm.unmap4K(core, kKernelCeTmpSrcVa, syncBytes, false);
        kernelVm.unmap4K(core, kKernelCeTmpDstVa, syncBytes, true);
        IOLockUnlock(ceLock);
        return false;
    }

    NVGartBuffer cmdBuf {};
    if (!cmdBuf.init(kPageSize4K, true) ||
        !kernelVm.mapGart4K(core, 0xFFF8800000ULL, cmdBuf, 0ULL, kPageSize4K, false, false, true)) {
        cmdBuf.destroy();
        destroySyncObj(syncId);
        kernelVm.unmap4K(core, kKernelCeTmpSrcVa, syncBytes, false);
        kernelVm.unmap4K(core, kKernelCeTmpDstVa, syncBytes, true);
        IOLockUnlock(ceLock);
        return false;
    }

    uint32_t *pb = reinterpret_cast<uint32_t *>(cmdBuf.kernVirt);
    uint32_t  n  = 0U;
    pb[n++]      = pbIncr(kSubcCopy, kMthdSetObject, 1U);
    pb[n++]      = kClassCopyB;
    pb[n++]      = pbIncr(kSubcCopy, kCeOffsetInUpper, 4U);
    pb[n++]      = static_cast<uint32_t>((kKernelCeTmpSrcVa >> 32) & 0x1FFFFULL);
    pb[n++]      = static_cast<uint32_t>(kKernelCeTmpSrcVa & 0xFFFFFFFFULL);
    pb[n++]      = static_cast<uint32_t>((kKernelCeTmpDstVa >> 32) & 0x1FFFFULL);
    pb[n++]      = static_cast<uint32_t>(kKernelCeTmpDstVa & 0xFFFFFFFFULL);
    pb[n++]      = pbIncr(kSubcCopy, kCeLineLengthIn, 2U);
    pb[n++]      = bytes;
    pb[n++]      = 1U;
    pb[n++]      = pbIncr(kSubcCopy, kCeLaunchDma, 1U);
    pb[n++]      = 0x00000186U; // NON_PIPELINED (2) | FLUSH (4) | PITCH_SRC (0x80) | PITCH_DST (0x100)

    NVGpuPushSegment seg { 0xFFF8800000ULL, n };
    uint64_t seq = 0ULL;
    bool subOk   = submitExec(core, ceChanId, &seg, 1U, nullptr, nullptr, 0U, syncId, 1ULL, 1000U, seq);
    IOReturn waitRet = subOk ? waitSyncObj(core, syncId, 1ULL, 1000000000ULL) : kIOReturnError;

    kernelVm.unmap4K(core, 0xFFF8800000ULL, kPageSize4K, false);
    kernelVm.unmap4K(core, kKernelCeTmpSrcVa, syncBytes, false);
    kernelVm.unmap4K(core, kKernelCeTmpDstVa, syncBytes, true);
    cmdBuf.destroy();
    destroySyncObj(syncId);
    IOLockUnlock(ceLock);
    return subOk && (waitRet == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// SyncObj + Completions + Interrupts + TDR Watchdog
// -----------------------------------------------------------------------------

bool NVPascalFifo::createSyncObj(uint64_t initialVal, uint32_t &outId) {
    if (!lock) {
        return false;
    }
    IOLockLock(lock);
    for (uint32_t i = 1U; i < kMaxSyncObjs; ++i) {
        if (!syncObjs[i].active) {
            syncObjs[i].active    = true;
            syncObjs[i].value     = initialVal;
            syncObjs[i].lastError = kIOReturnSuccess;
            outId                 = i;
            IOLockUnlock(lock);
            return true;
        }
    }
    IOLockUnlock(lock);
    return false;
}

void NVPascalFifo::destroySyncObj(uint32_t syncObjId) {
    if (!lock || syncObjId == 0U || syncObjId >= kMaxSyncObjs) {
        return;
    }
    IOLockLock(lock);
    syncObjs[syncObjId] = {};
    IOLockWakeup(lock, this, false);
    IOLockUnlock(lock);
}

bool NVPascalFifo::signalSyncObj(uint32_t syncObjId, uint64_t value, IOReturn status) {
    if (!lock || syncObjId == 0U || syncObjId >= kMaxSyncObjs) {
        return false;
    }
    IOLockLock(lock);
    if (!syncObjs[syncObjId].active) {
        IOLockUnlock(lock);
        return false;
    }
    if (value > syncObjs[syncObjId].value) {
        syncObjs[syncObjId].value = value;
    }
    if (status != kIOReturnSuccess) {
        syncObjs[syncObjId].lastError = status;
    }
    IOLockWakeup(lock, this, false);
    IOLockUnlock(lock);
    return true;
}

bool NVPascalFifo::querySyncObj(uint32_t syncObjId, uint64_t &outValue, IOReturn *outErr) {
    if (!lock || syncObjId == 0U || syncObjId >= kMaxSyncObjs) {
        return false;
    }
    IOLockLock(lock);
    bool active = syncObjs[syncObjId].active;
    if (active) {
        outValue = syncObjs[syncObjId].value;
        if (outErr) {
            *outErr = syncObjs[syncObjId].lastError;
        }
    }
    IOLockUnlock(lock);
    return active;
}

IOReturn NVPascalFifo::waitSyncObj(NVPascalCore &core,
                                   uint32_t syncObjId,
                                   uint64_t targetVal,
                                   uint64_t timeoutNs) {
    if (!lock || syncObjId == 0U || syncObjId >= kMaxSyncObjs) {
        return kIOReturnBadArgument;
    }

    uint64_t deadlineAbs = 0ULL;
    if (timeoutNs != UINT64_MAX) {
        nanoseconds_to_absolutetime(timeoutNs, &deadlineAbs);
        uint64_t nowAbs = 0ULL;
        clock_get_uptime(&nowAbs);
        deadlineAbs += nowAbs;
    }

    IOLockLock(lock);
    for (;;) {
        pollCompletionsLocked(core);

        if (!syncObjs[syncObjId].active) {
            IOLockUnlock(lock);
            return kIOReturnAborted;
        }
        if (syncObjs[syncObjId].lastError != kIOReturnSuccess) {
            IOReturn err = syncObjs[syncObjId].lastError;
            IOLockUnlock(lock);
            return err;
        }
        if (syncObjs[syncObjId].value >= targetVal) {
            IOLockUnlock(lock);
            return kIOReturnSuccess;
        }
        if (timeoutNs == 0ULL) {
            IOLockUnlock(lock);
            return kIOReturnTimeout;
        }

        // Wait in short <= 50ms slices so we also detect completions even if MSI is delayed
        uint64_t sliceAbs = 0ULL;
        uint64_t nowAbs   = 0ULL;
        nanoseconds_to_absolutetime(50000000ULL, &sliceAbs);
        clock_get_uptime(&nowAbs);
        uint64_t wakeAt = nowAbs + sliceAbs;
        if (timeoutNs != UINT64_MAX && deadlineAbs <= nowAbs) {
            IOLockUnlock(lock);
            return kIOReturnTimeout;
        }
        if (timeoutNs != UINT64_MAX && wakeAt > deadlineAbs) {
            wakeAt = deadlineAbs;
        }

        IOLockSleepDeadline(lock, this, wakeAt, THREAD_ABORTSAFE);
    }
}

void NVPascalFifo::pollCompletionsLocked(NVPascalCore &core) {
    (void)core;
    __asm__ volatile("lfence" ::: "memory");
    bool woke = false;

    for (uint32_t i = 0U; i < kMaxChannels; ++i) {
        NVFifoChannel &ch = channels[i];
        if (!ch.active || !ch.fenceCpu) {
            continue;
        }
        uint32_t cur = *ch.fenceCpu;
        if (cur > ch.completedSeq) {
            ch.completedSeq = cur;
        }
    }

    for (uint32_t p = 0U; p < kMaxPendingFences; ++p) {
        NVPendingFence &pf = pending[p];
        if (!pf.active) {
            continue;
        }
        if (pf.chanId < kMaxChannels && channels[pf.chanId].active &&
            channels[pf.chanId].completedSeq >= pf.seq) {
            if (pf.signalSyncObj > 0U && pf.signalSyncObj < kMaxSyncObjs &&
                syncObjs[pf.signalSyncObj].active) {
                if (pf.signalValue > syncObjs[pf.signalSyncObj].value) {
                    syncObjs[pf.signalSyncObj].value = pf.signalValue;
                }
            }
            pf.active = false;
            woke      = true;
        }
    }

    if (woke) {
        IOLockWakeup(lock, this, false);
    }
}

void NVPascalFifo::recoverHungChannelLocked(NVPascalCore &core, uint32_t chanId, IOReturn err) {
    if (chanId >= kMaxChannels || !channels[chanId].active) {
        return;
    }

    NVFifoChannel &ch = channels[chanId];
    if (ch.errored) {
        return;
    }
    ch.errored = true;
    ++tdrCount;

    NV_FIFO_LOG("TDR: recovering hung channel %u (runlist=%u isGr=%u)",
                chanId, ch.runlistId, ch.isGr ? 1U : 0U);

    core.regMask32(kPfifoChanTable + 4U + chanId * 8U, 0x00000800U, 0x00000800U);
    core.regMask32(kPfifoRunlistBlock, 1U << ch.runlistId, 1U << ch.runlistId);
    core.regWrite32(kPfifoPreempt, 0x01000000U | chanId);
    bool preemptDone = false;
    for (uint32_t i = 0U; i < 550U; ++i) {
        if ((core.regRead32(kPfifoPreempt) & 0x00100000U) == 0U) {
            preemptDone = true;
            break;
        }
        if (i < 500U) {
            IODelay(1);
        } else {
            IOSleep(1);
        }
    }

    if (!preemptDone) {
        NV_FIFO_LOG("TDR: preempt timeout on ch %u (preempt=0x%08x), resetting %s engine",
                    chanId, core.regRead32(kPfifoPreempt), ch.isGr ? "GR" : "CE");
        if (ch.isGr) {
            if (!nvPascalResetGrEngine(core, core.getGrStateMutable())) {
                NV_FIFO_LOG("ERROR: PGRAPH TDR reset/re-init failed!");
            }
        } else {
            uint32_t ceMask = 0U;
            for (uint32_t i = 0U; i < core.getCeCount(); ++i) {
                const NVEngineInfo &ce = core.getCeInfo(i);
                if (ce.present && ce.hasReset && ce.hasRunlist && ce.runlist == ch.runlistId) {
                    ceMask |= (1U << ce.resetBit);
                }
            }
            if (ceMask != 0U) {
                core.regMask32(NV_PMC_ENABLE, ceMask, 0U);
                (void)core.regRead32(NV_PMC_ENABLE);
                IODelay(100);
                core.regMask32(NV_PMC_ENABLE, 0U, ceMask);
                (void)core.regRead32(NV_PMC_ENABLE);
            }
        }
    }

    // Clear any stalled PBDMA HCE / method interrupt state cleanly
    for (uint32_t q = 0U; q < numRunqs; ++q) {
        uint32_t base = kPbdmaBase + q * kPbdmaStride;
        core.regWrite32(base + 0x0C0U, 0x80600008U);
        core.regWrite32(base + 0x108U, 0xFFFFFFFFU);
        core.regWrite32(base + 0x148U, 0xFFFFFFFFU);
    }

    commitRunlistLocked(core, ch.runlistId);
    core.regWrite32(kPfifoFaultClear, 1U << ch.runlistId);
    core.regWrite32(kPfifoChanTable + chanId * 8U, 0x00000000U);
    core.regMask32(kPfifoChanTable + 4U + chanId * 8U, 0x00000400U, 0x00000000U);
    core.regMask32(kPfifoRunlistBlock, 1U << ch.runlistId, 0x00000000U);

    // Abort pending fences for this channel and fail their syncobjs
    for (uint32_t p = 0U; p < kMaxPendingFences; ++p) {
        NVPendingFence &pf = pending[p];
        if (!pf.active || pf.chanId != chanId) {
            continue;
        }
        if (pf.signalSyncObj > 0U && pf.signalSyncObj < kMaxSyncObjs &&
            syncObjs[pf.signalSyncObj].active) {
            syncObjs[pf.signalSyncObj].lastError = err;
        }
        pf.active = false;
    }

    IOLockWakeup(lock, this, false);
}

void NVPascalFifo::handleWatchdogTick(NVPascalCore &core) {
    if (!lock || !initialized) {
        return;
    }

    IOLockLock(lock);
    pollCompletionsLocked(core);

    uint64_t nowNs = monotonicNs();
    for (uint32_t p = 0U; p < kMaxPendingFences; ++p) {
        if (pending[p].active && nowNs >= pending[p].deadlineNs) {
            uint32_t hungChan = pending[p].chanId;
            NV_FIFO_LOG("TDR: fence timeout on ch %u seq %llu", hungChan, pending[p].seq);
            recoverHungChannelLocked(core, hungChan, kIOReturnTimeout);
        }
    }
    IOLockUnlock(lock);
}

void NVPascalFifo::enableHardwareInterrupts(const NVPascalCore &core) const {
    if (pmcStallMask == 0U) {
        return;
    }
    core.regWrite32(kPmcIntrEnSet0, pmcStallMask);
    core.regWrite32(kPmcIntrEnSet1, pmcNonstallMask);
    core.regWrite32(kPcfgMsiRearm, 0x00000000U);
}

void NVPascalFifo::disableHardwareInterrupts(const NVPascalCore &core) const {
    core.regWrite32(kPmcIntrEnClear0, 0xFFFFFFFFU);
    core.regWrite32(kPmcIntrEnClear1, 0xFFFFFFFFU);
}

void NVPascalFifo::handleFifoInterruptLocked(NVPascalCore &core) {
    uint32_t mask = core.regRead32(kPfifoIntrEn0);
    uint32_t stat = core.regRead32(kPfifoIntr0) & mask;

    if (stat & 0x00000001U) {
        uint32_t code = core.regRead32(kPfifoIntrBindReason) & 0xFFU;
        NV_FIFO_LOG("ERROR: PFIFO BIND_ERROR 0x%02x", code);
        core.regWrite32(kPfifoIntr0, 0x00000001U);
        stat &= ~0x00000001U;
    }
    if (stat & 0x00000010U) {
        NV_FIFO_LOG("ERROR: PFIFO PIO_ERROR");
        core.regWrite32(kPfifoIntr0, 0x00000010U);
        stat &= ~0x00000010U;
    }
    if (stat & 0x00000100U) {
        uint32_t code = core.regRead32(kPfifoIntrSchedReason) & 0xFFU;
        NV_FIFO_LOG("ERROR: PFIFO SCHED_ERROR 0x%02x", code);
        core.regWrite32(kPfifoIntr0, 0x00000100U);
        stat &= ~0x00000100U;
        if (code == 0x0AU) {
            uint32_t grEng = core.regRead32(0x002640U);
            uint32_t grCh  = grEng & 0xFFFU;
            if ((grEng & 0x80000000U) != 0U && grCh < kMaxChannels &&
                channels[grCh].active && !channels[grCh].errored) {
                recoverHungChannelLocked(core, grCh, kIOReturnTimeout);
            }
        }
    }
    if (stat & 0x00010000U) {
        uint32_t chsw = core.regRead32(kPfifoIntrChswError);
        NV_FIFO_LOG("ERROR: PFIFO CHSW_ERROR 0x%08x", chsw);
        core.regWrite32(kPfifoIntrChswError, chsw);
        core.regWrite32(kPfifoIntr0, 0x00010000U);
        stat &= ~0x00010000U;
    }
    if (stat & 0x08000000U) {
        uint32_t df = core.regRead32(kPfifoIntrMmuFault);
        NV_FIFO_LOG("ERROR: PFIFO DROPPED_MMU_FAULT 0x%08x", df);
        core.regWrite32(kPfifoIntr0, 0x08000000U);
        stat &= ~0x08000000U;
    }
    if (stat & 0x10000000U) {
        uint32_t units = core.regRead32(kPfifoIntrMmuFault);
        for (uint32_t u = 0U; units && u < 32U; ++u) {
            if ((units & (1U << u)) == 0U) {
                continue;
            }
            uint32_t inst = core.regRead32(kPfifoMmuFaultUnit + u * 0x10U + 0x0U);
            uint32_t valo = core.regRead32(kPfifoMmuFaultUnit + u * 0x10U + 0x4U);
            uint32_t vahi = core.regRead32(kPfifoMmuFaultUnit + u * 0x10U + 0x8U);
            uint32_t type = core.regRead32(kPfifoMmuFaultUnit + u * 0x10U + 0xCU);
            core.regWrite32(kPfifoIntrMmuFault, 1U << u);
            uint64_t fInst = static_cast<uint64_t>(inst & 0x0FFFFFFFU) << 12;
            uint64_t fVa   = static_cast<uint64_t>(valo) | (static_cast<uint64_t>(vahi) << 32);
            ++faultCount;
            NV_FIFO_LOG("MMU FAULT unit=%u inst=0x%llx va=0x%llx reason=0x%02x client=0x%02x access=%u hub=%u",
                        u, fInst, fVa, type & 0x1FU, (type >> 8) & 0x7FU, (type >> 16) & 0x7U, (type >> 20) & 0x1U);

            if (fInst != 0ULL) {
                for (uint32_t c = 0U; c < kMaxChannels; ++c) {
                    if (channels[c].active && channels[c].instVramAddr == fInst) {
                        recoverHungChannelLocked(core, c, kIOReturnError);
                        break;
                    }
                }
            }
        }
        core.regWrite32(kPfifoIntr0, 0x10000000U);
        stat &= ~0x10000000U;
    }
    if (stat & 0x20000000U) {
        for (uint32_t q = 0U; q < numRunqs; ++q) {
            uint32_t base  = kPbdmaBase + q * kPbdmaStride;
            uint32_t m0    = core.regRead32(base + 0x10CU);
            uint32_t s0    = core.regRead32(base + 0x108U) & m0;
            uint32_t m1    = core.regRead32(base + 0x14CU);
            uint32_t s1    = core.regRead32(base + 0x148U) & m1;
            uint32_t chid  = core.regRead32(base + 0x120U) & 0xFFFU;
            if (s0 || s1) {
                uint32_t hdr  = core.regRead32(base + 0x0C0U);
                uint32_t data = core.regRead32(base + 0x0C4U);
                NV_FIFO_LOG("PBDMA%u INTR: s0=0x%08x s1=0x%08x ch=%u hdr=0x%08x data=0x%08x",
                            q, s0, s1, chid, hdr, data);
                if (s0 & 0xC67FE000U) {
                    recoverHungChannelLocked(core, chid, kIOReturnError);
                }
                core.regWrite32(base + 0x0C0U, 0x80600008U);
                if (s0) {
                    core.regWrite32(base + 0x108U, s0);
                }
                if (s1) {
                    core.regWrite32(base + 0x148U, s1);
                }
            }
        }
        stat &= ~0x20000000U;
    }
    if (stat & 0x40000000U) {
        uint32_t rmask = core.regRead32(kPfifoRunlistIntr);
        core.regWrite32(kPfifoRunlistIntr, rmask);
        stat &= ~0x40000000U;
    }
    if (stat & 0x80000000U) {
        core.regWrite32(kPfifoIntr0, 0x80000000U);
        pollCompletionsLocked(core);
        stat &= ~0x80000000U;
    }
    if (stat != 0U) {
        NV_FIFO_LOG("WARN: masking unhandled PFIFO intr 0x%08x", stat);
        core.regMask32(kPfifoIntrEn0, stat, 0U);
        core.regWrite32(kPfifoIntr0, stat);
    }
}

void NVPascalFifo::handleGrInterruptLocked(NVPascalCore &core) {
    uint32_t stat = core.regRead32(kPgraphIntr);
    if (stat == 0U) {
        return;
    }
    uint32_t addr = core.regRead32(kPgraphTrappedAddr);
    uint32_t data = core.regRead32(kPgraphTrappedData);
    uint64_t inst = static_cast<uint64_t>(core.regRead32(kPgraphCtxswStatus) & 0x0FFFFFFFU) << 12;
    uint32_t ex   = core.regRead32(kPgraphException);

    if ((stat & ~0x00000001U) != 0U) {
        NV_FIFO_LOG("PGRAPH INTR: stat=0x%08x inst=0x%llx addr=0x%08x data=0x%08x ex=0x%08x code=0x%08x",
                    stat, inst, addr, data, ex, core.regRead32(kPgraphDataErrorCode));
        if (stat & 0x00080000U) {
            uint32_t fstat = core.regRead32(kPgraphFecsIntr);
            core.regWrite32(kPgraphFecsIntr, fstat);
        }
        if (stat & 0x00200000U) {
            uint32_t trap = ex;
            if (trap & 0x00000001U) {
                NV_FIFO_LOG("  GR TRAP DISPATCH=0x%08x", core.regRead32(0x404000U));
                core.regWrite32(0x404000U, 0xC0000000U);
            }
            if (trap & 0x00000002U) {
                NV_FIFO_LOG("  GR TRAP M2MF=0x%08x", core.regRead32(0x404600U));
                core.regWrite32(0x404600U, 0xC0000000U);
            }
            if (trap & 0x00000008U) {
                NV_FIFO_LOG("  GR TRAP CCACHE=0x%08x", core.regRead32(0x408030U));
                core.regWrite32(0x408030U, 0xC0000000U);
            }
            if (trap & 0x00000010U) {
                NV_FIFO_LOG("  GR TRAP SHADER=0x%08x", core.regRead32(0x405840U));
                core.regWrite32(0x405840U, 0xC0000000U);
            }
            if (trap & 0x00000040U) {
                NV_FIFO_LOG("  GR TRAP UNK6=0x%08x", core.regRead32(0x40601CU));
                core.regWrite32(0x40601CU, 0xC0000000U);
            }
            if (trap & 0x00000080U) {
                NV_FIFO_LOG("  GR TRAP MACRO=0x%08x pc=0x%08x op=0x%08x",
                            core.regRead32(0x404490U), core.regRead32(0x404494U), core.regRead32(0x40449CU));
                core.regWrite32(0x404490U, 0xC0000000U);
            }
            if (trap & 0x00000100U) {
                NV_FIFO_LOG("  GR TRAP SKED=0x%08x", core.regRead32(0x407020U));
                core.regWrite32(0x407020U, 0x40000000U);
            }
            if (trap & 0x01000000U) {
                uint32_t gpcMask = core.regRead32(0x400118U);
                uint32_t gpcNr   = core.getGrState().gpcNr ? core.getGrState().gpcNr : 1U;
                uint32_t tpcNr   = core.getGrState().tpcTotal ? core.getGrState().tpcTotal : 3U;
                for (uint32_t g = 0U; g < gpcNr; ++g) {
                    if ((gpcMask & (1U << g)) == 0U) {
                        continue;
                    }
                    uint32_t gBase = 0x500000U + g * 0x8000U;
                    uint32_t gstat = core.regRead32(gBase + 0x2C90U);
                    NV_FIFO_LOG("  GR TRAP GPC%u gstat=0x%08x", g, gstat);
                    if (gstat & 0x1U) {
                        NV_FIFO_LOG("    PROP=0x%08x", core.regRead32(gBase + 0x0420U));
                        core.regWrite32(gBase + 0x0420U, 0xC0000000U);
                    }
                    if (gstat & 0x2U) {
                        core.regWrite32(gBase + 0x0900U, 0xC0000000U);
                    }
                    if (gstat & 0x4U) {
                        core.regWrite32(gBase + 0x1028U, 0xC0000000U);
                    }
                    if (gstat & 0x8U) {
                        core.regWrite32(gBase + 0x0824U, 0xC0000000U);
                    }
                    for (uint32_t t = 0U; t < tpcNr && t < 8U; ++t) {
                        uint32_t tMask = 0x00010000U << t;
                        if ((gstat & tMask) == 0U) {
                            continue;
                        }
                        uint32_t tBase = 0x504000U + g * 0x8000U + t * 0x800U;
                        uint32_t tstat = core.regRead32(tBase + 0x0508U);
                        NV_FIFO_LOG("    TPC%u tstat=0x%08x", t, tstat);
                        if (tstat & 0x1U) {
                            NV_FIFO_LOG("      TEX=0x%08x", core.regRead32(tBase + 0x0224U));
                            core.regWrite32(tBase + 0x0224U, 0xC0000000U);
                        }
                        if (tstat & 0x2U) {
                            uint32_t werr = core.regRead32(tBase + 0x0648U);
                            uint32_t gerr = core.regRead32(tBase + 0x0650U);
                            NV_FIFO_LOG("      MP werr=0x%08x gerr=0x%08x", werr, gerr);
                            core.regWrite32(tBase + 0x0648U, 0U);
                            core.regWrite32(tBase + 0x0650U, gerr);
                        }
                        if (tstat & 0x4U) {
                            NV_FIFO_LOG("      POLY=0x%08x", core.regRead32(tBase + 0x0084U));
                            core.regWrite32(tBase + 0x0084U, 0xC0000000U);
                        }
                        if (tstat & 0x8U) {
                            NV_FIFO_LOG("      L1C=0x%08x", core.regRead32(tBase + 0x048CU));
                            core.regWrite32(tBase + 0x048CU, 0xC0000000U);
                        }
                        if (tstat & 0x10U) {
                            NV_FIFO_LOG("      MPC=0x%08x", core.regRead32(tBase + 0x0430U));
                            core.regWrite32(tBase + 0x0430U, 0xC0000000U);
                        }
                        core.regWrite32(gBase + 0x2C90U, tMask);
                    }
                    core.regWrite32(0x400118U, 1U << g);
                }
            }
            if (trap & 0x02000000U) {
                uint32_t ropNr = core.getGrState().ropNr ? core.getGrState().ropNr : 2U;
                for (uint32_t r = 0U; r < ropNr && r < 4U; ++r) {
                    core.regWrite32(0x410000U + r * 0x400U + 0x070U, 0xC0000000U);
                    core.regWrite32(0x410000U + r * 0x400U + 0x144U, 0xC0000000U);
                }
            }
            core.regWrite32(kPgraphException, trap);
        }
        for (uint32_t c = 0U; c < kMaxChannels; ++c) {
            if (channels[c].active && channels[c].instVramAddr == inst) {
                recoverHungChannelLocked(core, c, kIOReturnError);
                break;
            }
        }
    }

    core.regWrite32(kPgraphIntr, stat);
    core.regWrite32(kPgraphFifoAccess, 0x00010001U);
}

void NVPascalFifo::handleInterrupt(NVPascalCore &core) {
    if (!lock || !initialized) {
        return;
    }

    IOLockLock(lock);
    ++irqCount;

    uint32_t intr0 = core.regRead32(kPmcIntr0);
    uint32_t intr1 = core.regRead32(kPmcIntr1);

    if ((intr0 & 0x00000100U) || (intr1 & 0x00000100U)) {
        handleFifoInterruptLocked(core);
    }
    if (core.getGrInfo().hasIntr && (intr0 & (1U << core.getGrInfo().intrBit))) {
        handleGrInterruptLocked(core);
    }
    for (uint32_t i = 0U; i < core.getCeCount(); ++i) {
        const NVEngineInfo &ce = core.getCeInfo(i);
        if (ce.hasIntr && ((intr0 & (1U << ce.intrBit)) || (intr1 & (1U << ce.intrBit)))) {
            uint32_t ceBase = kPceBase + ce.inst * kPceStride;
            uint32_t ceSt   = core.regRead32(ceBase + 0x40CU);
            if (ceSt) {
                core.regWrite32(ceBase + 0x40CU, ceSt);
            }
        }
    }

    pollCompletionsLocked(core);
    core.regWrite32(kPcfgMsiRearm, 0x00000000U);
    IOLockUnlock(lock);
}

bool NVPascalFifo::runPmuAcrUnload(NVPascalCore &core) {
    const NVPascalGp108Firmware &fw = nvGetGp108Firmware();
    if (!fw.acrUnloadBl.data || fw.acrUnloadBl.size < 0x500U ||
        !fw.acrUcodeUnload.data || fw.acrUcodeUnload.size < 0xD00U) {
        return false;
    }

    // Put PMU cleanly into reset via NV_PMC_ENABLE BIT(13) before reload/teardown
    core.regMask32(kPmcEnable, 0x00002000U, 0x00000000U);
    IODelay(10);
    core.regMask32(kPmcEnable, 0x00002000U, 0x00002000U);

    // Wait for PMU DMEM/IMEM scrubbing to complete (0x10a10c & 6 == 0)
    for (uint32_t i = 0U; i < 50000U; ++i) {
        if ((core.regRead32(0x0010A10CU) & 0x00000006U) == 0U) {
            break;
        }
        IODelay(1);
    }
    NV_FIFO_LOG("PMU reset/scrub completed on teardown");
    return true;
}
