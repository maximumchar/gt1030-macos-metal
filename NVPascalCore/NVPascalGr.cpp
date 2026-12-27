#include "NVPascalGr.hpp"
#include "NVPascalAcr.hpp"
#include "NVPascalCore.hpp"
#include "NVPascalFirmware.hpp"

#define NV_LOG(fmt, ...) IOLog("NVPascalCore: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr uint32_t kGpcMax = 8U;

inline uint32_t gpcBcast(uint32_t r) { return 0x00418000U + r; }
inline uint32_t ropUnit(uint32_t u, uint32_t r) { return 0x00410000U + (u * 0x400U) + r; }
inline uint32_t gpcUnit(uint32_t g, uint32_t r) { return 0x00500000U + (g * 0x8000U) + r; }
inline uint32_t ppcUnit(uint32_t g, uint32_t p, uint32_t r) {
    return 0x00503000U + (g * 0x8000U) + (p * 0x200U) + r;
}
inline uint32_t tpcUnit(uint32_t g, uint32_t t, uint32_t r) {
    return 0x00504000U + (g * 0x8000U) + (t * 0x800U) + r;
}

inline uint32_t readU32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void falconStartV1(NVPascalCore &core, uint32_t base) {
    uint32_t cpuctl = core.regRead32(base + 0x100U);
    if ((cpuctl & 0x40U) != 0U) {
        core.regWrite32(base + 0x130U, 0x2U);
    } else {
        core.regWrite32(base + 0x100U, 0x2U);
    }
}

bool waitGrIdle(NVPascalCore &core) {
    constexpr uint32_t kTimeoutMs = 2000U;
    for (uint32_t ms = 0; ms < kTimeoutMs; ++ms) {
        uint32_t grStatus  = core.regRead32(NV_PGRAPH_STATUS);
        uint32_t pmcEn     = core.regRead32(NV_PMC_ENABLE);
        bool     grEnabled = (pmcEn & 0x00001000U) != 0U;
        bool     fifoEn    = (pmcEn & 0x00000100U) != 0U;
        bool     grBusy    = (grStatus != 0U) || ((core.regRead32(0x0040060CU) & 0x1U) != 0U);
        // NV_PFIFO_ENGINE_STATUS(0): bit 31 = ENGINE_BUSY, bit 15 = CTXSW (bits [11:0] are CHID)
        bool     ctxswBusy = fifoEn && ((core.regRead32(0x00002640U) & 0x80008000U) != 0U);
        if (!grEnabled || (!grBusy && !ctxswBusy)) {
            return true;
        }
        if (ms == 0U) {
            IODelay(100);
        } else {
            IOSleep(1);
        }
    }
    NV_LOG("ERROR: PGRAPH waitGrIdle timeout (STATUS=0x%08x 40060C=0x%08x 2640=0x%08x PMC_EN=0x%08x)",
           core.regRead32(NV_PGRAPH_STATUS), core.regRead32(0x0040060CU),
           core.regRead32(0x00002640U), core.regRead32(NV_PMC_ENABLE));
    return false;
}

bool fecsDiscoverSize(NVPascalCore &core, uint32_t mthd, const char *label, uint32_t &sizeOut) {
    core.regWrite32(0x00409800U, 0x00000000U);
    core.regWrite32(0x00409500U, 0x00000000U);
    core.regWrite32(0x00409504U, mthd);

    for (uint32_t i = 0; i < 2000U; ++i) {
        uint32_t val = core.regRead32(0x00409800U);
        if (val != 0U) {
            sizeOut = val;
            return true;
        }
        if (i < 10U) {
            IODelay(50);
        } else {
            IOSleep(1);
        }
    }
    NV_LOG("ERROR: FECS discover %s (mthd=0x%x) timeout", label, mthd);
    return false;
}

void computeTiles(uint32_t gpcNr,
                  const uint32_t *tpcNr,
                  uint32_t tpcMax,
                  uint32_t tpcTotal,
                  uint8_t *tileOut,
                  uint32_t &rowOffsetOut) {
    static constexpr uint8_t kPrimes[] = {
        3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61
    };

    switch (tpcTotal) {
    case 15: rowOffsetOut = 6U; break;
    case 14: rowOffsetOut = 5U; break;
    case 13: rowOffsetOut = 2U; break;
    case 11: rowOffsetOut = 7U; break;
    case 10: rowOffsetOut = 6U; break;
    case  7:
    case  5: rowOffsetOut = 1U; break;
    case  3: rowOffsetOut = 2U; break;
    case  2:
    case  1: rowOffsetOut = 1U; break;
    default:
        rowOffsetOut = 3U;
        for (size_t i = 0; i < sizeof(kPrimes); ++i) {
            if ((tpcTotal % kPrimes[i]) != 0U) {
                rowOffsetOut = kPrimes[i];
                break;
            }
        }
        break;
    }

    if (gpcNr == 0U || tpcTotal == 0U || tpcTotal > 64U || tpcMax == 0U) {
        return;
    }

    uint8_t gpcMap[kGpcMax] {};
    for (uint32_t i = 0; i < gpcNr; ++i) {
        gpcMap[i] = static_cast<uint8_t>(i);
    }

    bool sorted = false;
    while (!sorted) {
        sorted = true;
        for (uint32_t i = 0; i + 1U < gpcNr; ++i) {
            if (tpcNr[gpcMap[i + 1U]] > tpcNr[gpcMap[i]]) {
                uint8_t tmp    = gpcMap[i];
                gpcMap[i]      = gpcMap[i + 1U];
                gpcMap[i + 1U] = tmp;
                sorted         = false;
            }
        }
    }

    int32_t mulFactor = static_cast<int32_t>(gpcNr * tpcMax);
    mulFactor         = (mulFactor & 1) ? 2 : 1;
    int32_t commDenom = static_cast<int32_t>(gpcNr * tpcMax) * mulFactor;
    if (commDenom <= 0) {
        return;
    }

    int32_t initFrac[kGpcMax] {};
    int32_t runErr[kGpcMax] {};
    for (uint32_t i = 0; i < gpcNr; ++i) {
        initFrac[i] = static_cast<int32_t>(tpcNr[gpcMap[i]] * gpcNr) * mulFactor;
        int32_t err = static_cast<int32_t>(i * tpcMax) * mulFactor - (commDenom / 2);
        runErr[i]   = initFrac[i] + err;
    }

    constexpr uint32_t kMaxTileIters = 256U;
    for (uint32_t idx = 0, iter = 0; idx < tpcTotal && iter < kMaxTileIters; ++iter) {
        for (uint32_t j = 0; j < gpcNr && idx < tpcTotal; ++j) {
            if ((runErr[j] * 2) >= commDenom) {
                tileOut[idx++] = gpcMap[j];
                runErr[j]     += initFrac[j] - commDenom;
            } else {
                runErr[j]     += initFrac[j];
            }
        }
    }
}

void initZcull(NVPascalCore &core,
               uint32_t gpcNr,
               const uint32_t *tpcNr,
               uint32_t tpcTotal,
               const uint8_t *tile,
               uint32_t rowOffset) {
    if (gpcNr == 0U || tpcTotal == 0U) {
        return;
    }

    uint32_t magicgpc918 = (0x00800000U + tpcTotal - 1U) / tpcTotal;
    uint32_t tileNr      = (tpcTotal + 31U) & ~31U;
    uint8_t  bank[kGpcMax] {};

    for (uint32_t i = 0; i < tileNr; i += 8U) {
        uint32_t data = 0U;
        for (uint32_t j = 0U; j < 8U && (i + j) < tpcTotal; ++j) {
            uint8_t g = tile[i + j];
            if (g < kGpcMax) {
                data |= static_cast<uint32_t>(bank[g]) << (j * 4U);
                ++bank[g];
            }
        }
        core.regWrite32(gpcBcast(0x0980U + ((i / 8U) * 4U)), data);
    }

    for (uint32_t g = 0U; g < gpcNr; ++g) {
        core.regWrite32(gpcUnit(g, 0x0914U), (rowOffset << 8) | tpcNr[g]);
        core.regWrite32(gpcUnit(g, 0x0910U), 0x00040000U | tpcTotal);
        core.regWrite32(gpcUnit(g, 0x0918U), magicgpc918);
    }
    core.regWrite32(gpcBcast(0x3FD4U), magicgpc918);
}

bool initGrHardware(NVPascalCore &core,
                    NVPascalGrState &grOut,
                    bool initialBoot) {
    grOut = {};
    const NVEngineInfo &grInfo = core.getGrInfo();
    uint32_t grRstBit = grInfo.hasReset ? grInfo.resetBit : 12U;

    if (initialBoot) {
        // 1. Bring Copy Engines (CE) out of reset in NV_PMC_ENABLE
        uint32_t ceMask = 0U;
        for (uint32_t i = 0U; i < core.getCeCount(); ++i) {
            const NVEngineInfo &ce = core.getCeInfo(i);
            if (ce.present && ce.hasReset) {
                ceMask |= (1U << ce.resetBit);
            }
        }
        if (ceMask != 0U) {
            core.regMask32(NV_PMC_ENABLE, 0U, ceMask);
            (void)core.regRead32(NV_PMC_ENABLE);
            NV_LOG("CE engines out of reset (mask=0x%08x, NV_PMC_ENABLE=0x%08x)",
                   ceMask, core.regRead32(NV_PMC_ENABLE));
        }

        // 2. GP108 (0x138) cold/warm-boot reset: pulse-reset PFIFO (bit 8) and hold PGRAPH in reset 50 ms
        uint32_t resetMs = 50U;
        PE_parse_boot_argn("nvpascal_gr_reset_ms", &resetMs, sizeof(resetMs));
        core.regMask32(NV_PMC_ENABLE, (1U << grRstBit) | 0x00000100U, 0U);
        (void)core.regRead32(NV_PMC_ENABLE);
        if (resetMs > 0U) {
            IOSleep(resetMs);
        }
        core.regMask32(NV_PMC_ENABLE, 0U, (1U << grRstBit) | 0x00000100U);
        (void)core.regRead32(NV_PMC_ENABLE);
    } else {
        // Runtime TDR recovery: halt GR FIFO access and reset PGRAPH only (preserve PFIFO channels/CE)
        core.regMask32(0x00400500U, 0x00010001U, 0x00000000U);
        core.regMask32(NV_PMC_ENABLE, (1U << grRstBit), 0U);
        (void)core.regRead32(NV_PMC_ENABLE);
        IODelay(100);
        core.regMask32(NV_PMC_ENABLE, 0U, (1U << grRstBit));
        (void)core.regRead32(NV_PMC_ENABLE);
    }

    // 3. Program PGRAPH static state & upload gp108/gr/sw_nonctx.bin
    core.regMask32(0x00400500U, 0x00010001U, 0x00000000U);

    // gm200_gr_init_gpc_mmu
    core.regWrite32(0x00418880U, core.regRead32(NV_PFB_PRI_MMU_CTRL) & 0xF0001FFFU);
    core.regWrite32(0x00418890U, 0x00000000U);
    core.regWrite32(0x00418894U, 0x00000000U);
    core.regWrite32(0x004188B4U, core.regRead32(0x00100CC8U));
    core.regWrite32(0x004188B8U, core.regRead32(0x00100CCCU));
    core.regWrite32(0x004188B0U, core.regRead32(0x00100CC4U));

    const NVPascalGp108Firmware &fw = nvGetGp108Firmware();
    uint32_t nonctxCount = fw.grSwNonctx.size / 8U;
    for (uint32_t i = 0U; i < nonctxCount; ++i) {
        const uint8_t *ent = fw.grSwNonctx.data + (i * 8U);
        core.regWrite32(readU32(ent), readU32(ent + 4U));
    }
    NV_LOG("PGRAPH uploaded %u sw_nonctx register entries", nonctxCount);

    if (!waitGrIdle(core)) {
        core.dumpFaultStatus("after sw_nonctx");
        return false;
    }

    uint32_t rawGpcReg = core.regRead32(0x00409604U);
    uint32_t rawRopReg = core.regRead32(0x0012006CU);
    uint32_t gpcNr     = rawGpcReg & 0x1FU;
    uint32_t ropNr     = rawRopReg & 0x0FU;
    if (NVPascalCore::isPriError(rawGpcReg) || gpcNr == 0U || gpcNr > kGpcMax) {
        NV_LOG("ERROR: invalid PGRAPH GPC count=%u (0x409604=0x%08x 0x12006c=0x%08x)",
               gpcNr, rawGpcReg, rawRopReg);
        core.dumpFaultStatus("invalid GPC count");
        return false;
    }

    uint32_t tpcNr[kGpcMax] {};
    uint32_t tpcMax   = 0U;
    uint32_t tpcTotal = 0U;
    uint32_t ppcMask[kGpcMax] {};
    for (uint32_t g = 0U; g < gpcNr; ++g) {
        uint32_t rawTpc = core.regRead32(gpcUnit(g, 0x2608U));
        uint32_t rawPpc = core.regRead32(gpcUnit(g, 0x0C30U));
        NV_LOG("PGRAPH GPC[%u]: rawTpc(0x%06x)=0x%08x rawPpc=0x%08x (0x409604=0x%08x 0x12006c=0x%08x)",
               g, gpcUnit(g, 0x2608U), rawTpc, rawPpc, rawGpcReg, rawRopReg);
        uint32_t tpcCount = rawTpc & 0x1FU;
        if (NVPascalCore::isPriError(rawTpc) || tpcCount == 0U || tpcCount > 16U) {
            NV_LOG("ERROR: invalid GPC[%u] TPC count=0x%08x (tpc=%u)", g, rawTpc, tpcCount);
            core.dumpFaultStatus("invalid TPC count");
            return false;
        }
        tpcNr[g] = tpcCount;
        if (tpcNr[g] > tpcMax) {
            tpcMax = tpcNr[g];
        }
        tpcTotal += tpcNr[g];
        if (!NVPascalCore::isPriError(rawPpc) && rawPpc != 0U) {
            ppcMask[g] |= 0x1U;
        }
    }
    if (tpcTotal == 0U || tpcTotal > 64U) {
        NV_LOG("ERROR: invalid PGRAPH total TPC count=%u", tpcTotal);
        return false;
    }

    uint8_t  tile[64] {};
    uint32_t rowOffset = 2U;
    computeTiles(gpcNr, tpcNr, tpcMax, tpcTotal, tile, rowOffset);

    // gk104_gr_init_vsc_stream_master & gf117_gr_init_zcull
    core.regWrite32(gpcUnit(0U, 0x3018U), 0x00000001U);
    initZcull(core, gpcNr, tpcNr, tpcTotal, tile, rowOffset);

    // gm200_gr_init_num_active_ltcs & gp100_gr_init_rop_active_fbps & gp102_gr_init_swdx_pes_mask
    core.regWrite32(gpcBcast(0x08ACU), core.regRead32(0x00100800U));
    core.regWrite32(gpcBcast(0x033CU), core.regRead32(0x00100804U));
    core.regMask32(0x00408850U, 0xFU, ropNr);
    core.regMask32(0x00408958U, 0xFU, ropNr);

    uint32_t pesMask = 0U;
    for (uint32_t g = 0U; g < gpcNr; ++g) {
        pesMask |= (core.regRead32(gpcUnit(g, 0x0C50U)) & 0xFU) << (g * 4U);
    }
    core.regWrite32(0x004181D0U, pesMask);

    // Enable FIFO access & configure PGRAPH / HWW exception reporting (gp107_gr)
    core.regWrite32(0x00400500U, 0x00010001U);
    core.regWrite32(0x00400100U, 0xFFFFFFFFU);
    core.regWrite32(0x0040013CU, 0xFFFFFFFFU);
    core.regWrite32(0x00400124U, 0x00000002U);
    core.regWrite32(0x00409C24U, 0x000E0002U); // gp100_gr_init_fecs_exceptions
    core.regWrite32(0x00405848U, 0xC0000000U); // gm200_gr_init_ds_hww_esr_2
    core.regMask32(0x0040584CU, 0x1U, 0x1U);
    core.regWrite32(0x00404000U, 0xC0000000U);
    core.regWrite32(0x00404600U, 0xC0000000U);
    core.regWrite32(0x00408030U, 0xC0000000U);
    core.regWrite32(0x00406018U, 0xC0000000U);
    core.regWrite32(0x00404490U, 0xC0000000U);
    core.regWrite32(0x00407020U, 0x40000000U); // gk104_gr_init_sked_hww_esr
    core.regWrite32(0x00405840U, 0xC0000000U);
    core.regWrite32(0x00405844U, 0x00FFFFFFU);

    // gf100_gr_init_419cc0 & gk104_gr_init_ppc_exceptions
    core.regMask32(0x00419CC0U, 0x8U, 0x8U);
    for (uint32_t g = 0U; g < gpcNr; ++g) {
        if ((ppcMask[g] & 0x1U) != 0U) {
            core.regWrite32(ppcUnit(g, 0U, 0x038U), 0xC0000000U);
        }
        core.regWrite32(gpcUnit(g, 0x0420U), 0xC0000000U);
        core.regWrite32(gpcUnit(g, 0x0900U), 0xC0000000U);
        core.regWrite32(gpcUnit(g, 0x1028U), 0xC0000000U);
        core.regWrite32(gpcUnit(g, 0x0824U), 0xC0000000U);

        for (uint32_t t = 0U; t < tpcNr[g]; ++t) {
            core.regWrite32(tpcUnit(g, t, 0x48CU), 0xC0000000U);
            core.regWrite32(tpcUnit(g, t, 0x508U), 0xFFFFFFFFU);
            core.regWrite32(tpcUnit(g, t, 0x50CU), 0xFFFFFFFFU);
            core.regWrite32(tpcUnit(g, t, 0x224U), 0xC0000000U); // gf100_gr_init_tex_hww_esr
            core.regWrite32(tpcUnit(g, t, 0x084U), 0xC0000000U);
            core.regWrite32(tpcUnit(g, t, 0x430U), 0xC0000000U); // gm107_gr_init_504430
            core.regWrite32(tpcUnit(g, t, 0x644U), 0x00DFFFFEU); // gp100_gr_init_shader_exceptions
            core.regWrite32(tpcUnit(g, t, 0x64CU), 0x00000105U);
        }
        core.regWrite32(gpcUnit(g, 0x2C90U), 0xFFFFFFFFU);
        core.regWrite32(gpcUnit(g, 0x2C94U), 0xFFFFFFFFU);
    }

    for (uint32_t r = 0U; r < ropNr; ++r) {
        core.regWrite32(ropUnit(r, 0x144U), 0x40000000U);
        core.regWrite32(ropUnit(r, 0x070U), 0x40000000U);
        core.regWrite32(ropUnit(r, 0x204U), 0xFFFFFFFFU);
        core.regWrite32(ropUnit(r, 0x208U), 0xFFFFFFFFU);
    }

    core.regWrite32(0x00400108U, 0xFFFFFFFFU);
    core.regWrite32(0x00400138U, 0xFFFFFFFFU);
    core.regWrite32(0x00400118U, 0xFFFFFFFFU);
    core.regWrite32(0x00400130U, 0xFFFFFFFFU);
    core.regWrite32(0x0040011CU, 0xFFFFFFFFU);
    core.regWrite32(0x00400134U, 0xFFFFFFFFU);

    // 4. Authenticate & load FECS/GPCCS via PMU ACR, then start & complete FECS handshake
    NV_LOG("PGRAPH requesting PMU ACR bootstrap for FECS & GPCCS (tpcTotal=%u ropNr=%u)",
           tpcTotal, ropNr);
    NVPascalPmuState &pmu = core.getPmuMutable();
    core.regWrite32(0x000260U, 0U);
    bool fecsLoaded  = pmu.bootstrapFalcon(core, 2U, "FECS");
    bool gpccsLoaded = fecsLoaded && pmu.bootstrapFalcon(core, 3U, "GPCCS");
    core.regWrite32(0x000260U, 1U);
    if (!fecsLoaded || !gpccsLoaded) {
        core.dumpFaultStatus("after FECS/GPCCS ACR");
        return false;
    }

    core.regWrite32(0x00409800U, 0x00000000U); // FECS_CTXSW_MAILBOX(0)
    core.regWrite32(0x0041A10CU, 0x00000000U); // GPCCS DMACTL
    core.regWrite32(0x0040910CU, 0x00000000U); // FECS DMACTL

    falconStartV1(core, 0x0041A000U); // GPCCS
    falconStartV1(core, 0x00409000U); // FECS

    if (!core.regWaitMask32(0x00409800U, 0x00000001U, 0x00000001U, 2000000U)) {
        NV_LOG("ERROR: FECS alive handshake timeout (0x409800=0x%08x FECS_CPUCTL=0x%08x GPCCS_CPUCTL=0x%08x)",
               core.regRead32(0x00409800U),
               core.regRead32(0x00409100U),
               core.regRead32(0x0041A100U));
        core.dumpFaultStatus("FECS handshake timeout");
        return false;
    }

    // Set FECS watchdog timeout and discover golden context image sizes
    core.regWrite32(0x00409800U, 0x00000000U);
    core.regWrite32(0x00409500U, 0x7FFFFFFFU);
    core.regWrite32(0x00409504U, 0x00000021U);

    uint32_t ctxSize   = 0U;
    uint32_t zcullSize = 0U;
    uint32_t pmSize    = 0U;
    if (!fecsDiscoverSize(core, 0x10U, "ctx", ctxSize) ||
        !fecsDiscoverSize(core, 0x16U, "zcull", zcullSize) ||
        !fecsDiscoverSize(core, 0x25U, "pm", pmSize)) {
        core.dumpFaultStatus("FECS size discovery");
        return false;
    }

    if (!waitGrIdle(core)) {
        core.dumpFaultStatus("final GR idle");
        return false;
    }

    uint32_t grStatus = core.regRead32(NV_PGRAPH_STATUS);
    uint32_t grIntr   = core.regRead32(NV_PGRAPH_INTR);
    uint32_t pmcIntr0 = core.regRead32(NV_PMC_INTR_0);

    NV_LOG("PGRAPH bring-up complete: GPCs=%u TPCs=%u ROPs=%u ctxSz=0x%x zcullSz=0x%x pmSz=0x%x",
           gpcNr, tpcTotal, ropNr, ctxSize, zcullSize, pmSize);
    NV_LOG("PGRAPH health: NV_PGRAPH_STATUS=0x%08x NV_PGRAPH_INTR=0x%08x NV_PMC_INTR_0=0x%08x",
           grStatus, grIntr, pmcIntr0);

    if (grStatus != 0U || grIntr != 0U) {
        core.dumpFaultStatus("non-zero PGRAPH status/intr");
        return false;
    }

    grOut.gpcNr       = gpcNr;
    grOut.tpcTotal    = tpcTotal;
    grOut.ropNr       = ropNr;
    grOut.ctxSize     = ctxSize;
    grOut.zcullSize   = zcullSize;
    grOut.pmSize      = pmSize;
    grOut.initialized = true;

    core.setProperty("nv-gr-ctx-size", ctxSize, 32);
    core.setProperty("nv-gr-zcull-size", zcullSize, 32);
    core.setProperty("nv-gr-status", grStatus, 32);
    return true;
}

} // namespace

bool nvPascalInitGrAndCe(NVPascalCore &core, NVPascalGrState &grOut) {
    return initGrHardware(core, grOut, true);
}

bool nvPascalResetGrEngine(NVPascalCore &core, NVPascalGrState &grOut) {
    NV_LOG("TDR: resetting PGRAPH engine and re-authenticating FECS/GPCCS...");
    return initGrHardware(core, grOut, false);
}
