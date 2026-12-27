#include "NVPascalDisp.hpp"

#include <string.h>

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#endif

namespace {

inline uint32_t evoHdrMthd(uint32_t mthd, uint32_t cnt) {
    // cl507c.h: METHOD_COUNT in 27:18, METHOD_OFFSET (mthd >> 2) in 11:2 => (mthd & 0x0FFC)
    return ((cnt & 0x3FFU) << 18) | (mthd & 0x0FFCU);
}

inline void writeLe32(uint8_t *dst, size_t off, uint32_t v) {
    memcpy(dst + off, &v, 4U);
}

void writeDmaObjVram(uint8_t *instBuf, uint32_t objOff, uint64_t start, uint64_t limit) {
    // gf119_dmaobj_bind: flags0 = NV_MEM_TARGET_VRAM (0x9), start >> 8, limit >> 8
    writeLe32(instBuf, objOff + 0x00U, 0x00000009U);
    writeLe32(instBuf, objOff + 0x04U, static_cast<uint32_t>(start >> 8));
    writeLe32(instBuf, objOff + 0x08U, static_cast<uint32_t>(limit >> 8));
    writeLe32(instBuf, objOff + 0x0CU, 0x00000000U);
    writeLe32(instBuf, objOff + 0x10U, 0x00000000U);
    writeLe32(instBuf, objOff + 0x14U, 0x00000000U);
}

bool insertRamhtEntry(uint8_t *instBuf, uint32_t chid, uint32_t handle, uint32_t objOff) {
    // core_ramht.c + gf119_disp_dmac_bind: 512 slots (bits=9), context = (chid<<27) | (objOff<<9) | 1
    constexpr uint32_t kMask  = (1U << NV_DISP_RAMHT_BITS) - 1U;
    constexpr uint32_t kSlots = (1U << NV_DISP_RAMHT_BITS);
    uint32_t h = handle;
    uint32_t hash = 0U;
    while (h != 0U) {
        hash ^= (h & kMask);
        h >>= NV_DISP_RAMHT_BITS;
    }
    hash ^= (chid << (NV_DISP_RAMHT_BITS - 4U));
    hash &= kMask;

    uint32_t slot = hash;
    for (uint32_t probe = 0U; probe < kSlots; ++probe) {
        uint32_t existingHandle = 0U;
        uint32_t existingCtx    = 0U;
        size_t   off            = static_cast<size_t>(slot) * 8U;
        memcpy(&existingHandle, instBuf + off + 0U, 4U);
        memcpy(&existingCtx, instBuf + off + 4U, 4U);
        if (existingHandle == 0U && existingCtx == 0U) {
            uint32_t ctx = ((chid & 0x1FU) << 27) | ((objOff & 0xFFFFU) << 9) | 0x00000001U;
            writeLe32(instBuf, off + 0U, handle);
            writeLe32(instBuf, off + 4U, ctx);
            return true;
        }
        slot = (slot + 1U) & kMask;
    }
    return false;
}

#ifdef KERNEL

inline uint32_t dispRd32(volatile uint8_t *bar0, uint32_t bar0Len, uint32_t off) {
    if (!bar0 || off + 4U > bar0Len) {
        return 0xBADF5040U;
    }
    return *reinterpret_cast<volatile const uint32_t *>(bar0 + off);
}

inline void dispWr32(volatile uint8_t *bar0, uint32_t bar0Len, uint32_t off, uint32_t val) {
    if (!bar0 || off + 4U > bar0Len) {
        return;
    }
    *reinterpret_cast<volatile uint32_t *>(bar0 + off) = val;
}

inline void dispMask32(volatile uint8_t *bar0, uint32_t bar0Len, uint32_t off, uint32_t mask, uint32_t val) {
    uint32_t cur = dispRd32(bar0, bar0Len, off);
    dispWr32(bar0, bar0Len, off, (cur & ~mask) | (val & mask));
}

inline bool isPriErr(uint32_t v) {
    return (v & 0xFFFF0000U) == 0xBADF0000U;
}

bool waitRegMaskEq(volatile uint8_t *bar0,
                   uint32_t bar0Len,
                   uint32_t off,
                   uint32_t mask,
                   uint32_t wantVal,
                   uint32_t timeoutMs) {
    for (uint32_t ms = 0U; ms < timeoutMs; ++ms) {
        uint32_t v = dispRd32(bar0, bar0Len, off);
        if ((v & mask) == wantVal) {
            return true;
        }
        IODelay(1000U);
    }
    return (dispRd32(bar0, bar0Len, off) & mask) == wantVal;
}

void fbFlush(volatile uint8_t *bar0, uint32_t bar0Len) {
    dispWr32(bar0, bar0Len, NV_DISP_FB_FLUSH, 0x00000001U);
    (void)waitRegMaskEq(bar0, bar0Len, NV_DISP_FB_FLUSH, 0x00000002U, 0x00000000U, 200U);
}

uint32_t xlatVbiosReg(uint32_t rawReg, uint8_t headIdx, uint8_t sorIdx, uint8_t linkMask) {
    uint32_t reg = rawReg & ~0x00000003U;
    if ((reg & 0x80000000U) != 0U) {
        reg += static_cast<uint32_t>(headIdx) * 0x800U;
        reg &= ~0x80000000U;
    }
    if ((reg & 0x40000000U) != 0U) {
        reg += static_cast<uint32_t>(sorIdx) * 0x800U;
        reg &= ~0x40000000U;
        if ((reg & 0x20000000U) != 0U) {
            if (linkMask == 2U) {
                reg += 0x80U;
            }
            reg &= ~0x20000000U;
        }
    }
    return reg;
}

void runGp108SorOnInt2(volatile uint8_t *bar0,
                       uint32_t bar0Len,
                       uint8_t headIdx,
                       uint8_t sorIdx,
                       uint8_t linkMask,
                       uint32_t pixelClockKHz) {
    auto wr = [&](uint32_t rawReg, uint32_t val) {
        dispWr32(bar0, bar0Len, xlatVbiosReg(rawReg, headIdx, sorIdx, linkMask), val);
    };
    auto msk = [&](uint32_t rawReg, uint32_t keepMask, uint32_t orVal) {
        uint32_t r = xlatVbiosReg(rawReg, headIdx, sorIdx, linkMask);
        dispWr32(bar0, bar0Len, r, (dispRd32(bar0, bar0Len, r) & keepMask) | orVal);
    };

    if (pixelClockKHz < 165010U) {
        // GP108 VBIOS TMDS sublink OnInt2 <165 MHz (0x5850)
        wr(0x6061c118U, 0x34343434U);
        wr(0x6061c11cU, 0x00000034U);
        wr(0x4061c198U, 0x34343434U);
        wr(0x4061c19cU, 0x00000034U);
        wr(0x6061c120U, 0x00000000U);
        wr(0x4061c1a0U, 0x00000000U);
        msk(0x4061c144U, 0x00FFFFFFU, 0x44000000U);
        msk(0x4061c1c4U, 0x00FFFFFFU, 0x44000000U);
        msk(0x4061c138U, 0xFFFFF00CU, 0x00000442U);
        wr(0x4061c00cU, 0x05050000U);
        wr(0x4061c010U, 0x00000D00U);
        wr(0x4061c1b8U, 0x48000500U);
        wr(0x4061c014U, 0x00020000U);
        wr(0x4061c018U, 0x00245AF8U);
    } else {
        // GP108 VBIOS TMDS sublink OnInt2 >=165 MHz (0x588b)
        wr(0x6061c118U, 0x3F3F3F3FU);
        wr(0x6061c11cU, 0x0000003FU);
        wr(0x4061c198U, 0x3F3F3F3FU);
        wr(0x4061c19cU, 0x0000003FU);
        wr(0x6061c120U, 0x0A0A0A0AU);
        wr(0x4061c1a0U, 0x0A0A0A0AU);
        msk(0x4061c144U, 0x00FFFFFFU, 0x34000000U);
        msk(0x4061c1c4U, 0x00FFFFFFU, 0x34000000U);
        msk(0x4061c138U, 0xFFFFF00CU, 0x00000442U);
        wr(0x4061c00cU, 0x05050000U);
        wr(0x4061c010U, 0x00000D00U);
        wr(0x4061c1b8U, 0x38000500U);
        wr(0x4061c014U, 0x00020000U);
        wr(0x4061c018U, 0x00245888U);
    }
    IODelay(50U);
    wr(0x4061c138U, 0x38000440U);
    msk(0x40612300U, 0xFFFCFFFFU, 0x00030000U);
    msk(0x4061c1b0U, 0xFF7FFFFFU, 0x00000000U);

    // Macro 0x4518: SOR lane calibration sequence gated by 0x612408 bit 7
    dispMask32(bar0, bar0Len, 0x00612488U, 0x00000020U, 0x00000000U);
    static const uint32_t kCalBits[3] = { 0x00000800U, 0x00000400U, 0x00000200U };
    for (uint32_t b : kCalBits) {
        dispMask32(bar0, bar0Len, 0x00612408U, 0x00000F00U, b);
        IODelay(100U);
        if ((dispRd32(bar0, bar0Len, 0x00612408U) & 0x00000080U) == 0x00000080U) {
            dispMask32(bar0, bar0Len, 0x00612408U, b, 0x00000000U);
        }
    }

    // 0x58e0 + 0x51eb + 0x59ec SOR/PAD lane table
    msk(0x6061c130U, 0xFFFF0FFFU, 0x00004000U);
    msk(0x4061c1b0U, 0xFFFF0FFFU, 0x00004000U);
    static const uint32_t kSeq59ec[16] = {
        0x1F0B0000U, 0x060A0000U, 0x06080000U, 0x06042000U,
        0x00008000U, 0x00008000U, 0x00008000U, 0x00008000U,
        0x00002000U, 0x1F002000U, 0x1F0C0000U, 0x1F0A0000U,
        0x1F0B8000U, 0x1F0B8000U, 0x1F0B8000U, 0x1F0B8000U,
    };
    for (uint32_t i = 0U; i < 16U; ++i) {
        wr(0x4061c040U + i * 4U, kSeq59ec[i]);
    }
    msk(0x4061c130U, 0xFFBFF0FFU, 0x00400600U);
    msk(0x4061c1b0U, 0xFF3FF0FFU, 0x00C00600U);
    msk(0x40612300U, 0xFCFFFFFFU, 0x00000000U);
    msk(0x4061c1b8U, 0x7FFFFFFFU, 0x80000000U);
}

void runGp108SorOnInt3(volatile uint8_t *bar0,
                       uint32_t bar0Len,
                       uint8_t headIdx,
                       uint8_t sorIdx,
                       uint8_t linkMask) {
    uint32_t waitReg = xlatVbiosReg(0x4061c030U, headIdx, sorIdx, linkMask);
    (void)waitRegMaskEq(bar0, bar0Len, waitReg, 0x10000000U, 0x00000000U, 500U);
    uint32_t r10c = xlatVbiosReg(0x4061c10cU, headIdx, sorIdx, linkMask);
    dispWr32(bar0, bar0Len, r10c, dispRd32(bar0, bar0Len, r10c) & 0xFFFFFFFEU);
    uint32_t r600 = xlatVbiosReg(0x80616600U, headIdx, sorIdx, linkMask);
    dispWr32(bar0, bar0Len, r600, dispRd32(bar0, bar0Len, r600) & 0xFFFFFFFEU);
}

void programHdmiAvi(volatile uint8_t *bar0,
                    uint32_t bar0Len,
                    uint8_t headIdx,
                    const NVPascalDispModeSpec &mode) {
    const uint32_t hoff    = static_cast<uint32_t>(headIdx) * 0x800U;
    const uint32_t hdmiOff = static_cast<uint32_t>(headIdx) * 0x400U;
    const uint8_t  rekey   = 56U;
    uint32_t maxAc = (mode.hBlank > rekey + 18U) ? ((mode.hBlank - rekey - 18U) / 32U) : 4U;
    if (maxAc > 31U) maxAc = 31U;

    // gk104_sor_hdmi_ctrl
    dispMask32(bar0, bar0Len, 0x006900C0U + hdmiOff, 0x00000001U, 0x00000000U);
    dispWr32(bar0, bar0Len, 0x006900CCU + hdmiOff, 0x00000010U);
    dispMask32(bar0, bar0Len, 0x006900C0U + hdmiOff, 0x00000001U, 0x00000001U);
    dispWr32(bar0, bar0Len, 0x00690080U + hdmiOff, 0x82000000U);
    dispMask32(bar0, bar0Len, 0x00616798U + hoff, 0x401F007FU,
               0x40000000U | (maxAc << 16) | rekey);

    // Build standard 17-byte CTA-861 AVI InfoFrame (RGB Full Range, VIC=16 for 1080p60)
    uint8_t raw[17] {};
    raw[0] = 0x82U; // AVI InfoFrame type
    raw[1] = 0x02U; // version 2
    raw[2] = 13U;   // payload length
    raw[4] = 0x10U; // RGB, Active Format Info valid
    raw[5] = 0x28U; // ITU709/none + 16:9 aspect ratio, same as coded
    raw[6] = 0x08U; // Full RGB range (Q=2 -> bits 3:2 = 2 -> 0x08)
    raw[7] = (mode.width == 1920U && mode.height == 1080U &&
              mode.pixelClockKHz >= 148000U && mode.pixelClockKHz <= 149000U) ? 16U : 0U;
    uint32_t sum = 0U;
    for (uint32_t i = 0U; i < 17U; ++i) {
        if (i != 3U) sum += raw[i];
    }
    raw[3] = static_cast<uint8_t>((256U - (sum & 0xFFU)) & 0xFFU);

    uint32_t header  = static_cast<uint32_t>(raw[0]) | (static_cast<uint32_t>(raw[1]) << 8) |
                       (static_cast<uint32_t>(raw[2]) << 16);
    uint32_t sp0Low  = static_cast<uint32_t>(raw[3]) | (static_cast<uint32_t>(raw[4]) << 8) |
                       (static_cast<uint32_t>(raw[5]) << 16) | (static_cast<uint32_t>(raw[6]) << 24);
    uint32_t sp0High = static_cast<uint32_t>(raw[7]) | (static_cast<uint32_t>(raw[8]) << 8) |
                       (static_cast<uint32_t>(raw[9]) << 16);
    uint32_t sp1Low  = static_cast<uint32_t>(raw[10]) | (static_cast<uint32_t>(raw[11]) << 8) |
                       (static_cast<uint32_t>(raw[12]) << 16) | (static_cast<uint32_t>(raw[13]) << 24);
    uint32_t sp1High = static_cast<uint32_t>(raw[14]) | (static_cast<uint32_t>(raw[15]) << 8) |
                       (static_cast<uint32_t>(raw[16]) << 16);

    dispMask32(bar0, bar0Len, 0x00690000U + hdmiOff, 0x00000001U, 0x00000000U);
    dispWr32(bar0, bar0Len, 0x00690008U + hdmiOff, header);
    dispWr32(bar0, bar0Len, 0x0069000CU + hdmiOff, sp0Low);
    dispWr32(bar0, bar0Len, 0x00690010U + hdmiOff, sp0High);
    dispWr32(bar0, bar0Len, 0x00690014U + hdmiOff, sp1Low);
    dispWr32(bar0, bar0Len, 0x00690018U + hdmiOff, sp1High);
    dispMask32(bar0, bar0Len, 0x00690000U + hdmiOff, 0x00000001U, 0x00000001U);
}

bool readPraminVram(volatile uint8_t *bar0, uint32_t bar0Len, uint64_t vramBase, uint8_t *dst, size_t len) {
    if (!bar0 || !dst || len == 0U) {
        return false;
    }
    size_t done = 0;
    while (done < len) {
        uint64_t addr   = vramBase + done;
        uint64_t win64k = addr & ~0xFFFFULL;
        uint32_t off    = static_cast<uint32_t>(addr & 0xFFFFULL);
        dispWr32(bar0, bar0Len, NV_DISP_PBUS_BAR0_WINDOW,
                 static_cast<uint32_t>((win64k >> 16) & 0x00FFFFFFULL));
        (void)dispRd32(bar0, bar0Len, NV_DISP_PBUS_BAR0_WINDOW);

        size_t avail = 0x100000U - off;
        size_t chunk = len - done;
        if (chunk > avail) {
            chunk = avail;
        }
        for (size_t i = 0; i + 4U <= chunk; i += 4U) {
            uint32_t dw = dispRd32(bar0, bar0Len, NV_DISP_PRAMIN_BASE + off + static_cast<uint32_t>(i));
            memcpy(dst + done + i, &dw, 4U);
        }
        size_t rem = chunk & 3U;
        if (rem != 0U) {
            size_t tailOff = chunk - rem;
            uint32_t dw = dispRd32(bar0, bar0Len, NV_DISP_PRAMIN_BASE + off + static_cast<uint32_t>(tailOff));
            memcpy(dst + done + tailOff, &dw, rem);
        }
        done += chunk;
    }
    return true;
}

#endif // KERNEL

} // namespace

bool nvDispBuildInstTable(uint8_t *instBuf64K,
                          size_t instBufSize,
                          uint64_t vramApertureBytes,
                          uint64_t syncVramPhys) {
    if (!instBuf64K || instBufSize < NV_DISP_INST_BYTES || vramApertureBytes < 0x1000U) {
        return false;
    }
    memset(instBuf64K, 0, NV_DISP_INST_BYTES);
    writeDmaObjVram(instBuf64K, NV_DISP_DMAOBJ_VRAM_OFF, 0ULL, vramApertureBytes - 1ULL);
    writeDmaObjVram(instBuf64K, NV_DISP_DMAOBJ_SYNC_OFF, syncVramPhys, syncVramPhys + 0x0FFFULL);
    if (!insertRamhtEntry(instBuf64K, 0U, NV_DISP_HANDLE_VRAM_ISO, NV_DISP_DMAOBJ_VRAM_OFF)) {
        return false;
    }
    if (!insertRamhtEntry(instBuf64K, 0U, NV_DISP_HANDLE_SYNC_NTFY, NV_DISP_DMAOBJ_SYNC_OFF)) {
        return false;
    }
    return true;
}

void nvDispComputeEvoRaster(const NVPascalDispModeSpec &mode, NVPascalEvoRaster &out) {
    out = NVPascalEvoRaster{};
    out.hActive     = mode.width + mode.hBlank;
    out.hSyncEnd    = (mode.hSyncWidth > 0U) ? (mode.hSyncWidth - 1U) : 0U;
    out.hBlankEnd   = (mode.hBlank > mode.hSyncOffset) ? (mode.hBlank - mode.hSyncOffset - 1U) : out.hSyncEnd;
    out.hBlankStart = out.hBlankEnd + mode.width;

    out.vActive     = mode.height + mode.vBlank;
    out.vSyncEnd    = (mode.vSyncWidth > 0U) ? (mode.vSyncWidth - 1U) : 0U;
    out.vBlankEnd   = (mode.vBlank > mode.vSyncOffset) ? (mode.vBlank - mode.vSyncOffset - 1U) : out.vSyncEnd;
    out.vBlankStart = out.vBlankEnd + mode.height;
    out.vBlank2End  = 0U;
    out.vBlank2Start= 1U;
}

uint32_t nvDispEncodeCoreModesetPush(uint32_t *dstDwords,
                                     uint32_t maxDwords,
                                     uint8_t headIdx,
                                     uint8_t sorIdx,
                                     uint8_t linkMask,
                                     const NVPascalDispModeSpec &mode,
                                     uint32_t syncHandle,
                                     uint32_t isoHandle) {
    if (!dstDwords || maxDwords < 72U) {
        return 0U;
    }
    NVPascalEvoRaster r {};
    nvDispComputeEvoRaster(mode, r);

    uint32_t n = 0U;
    auto push1 = [&](uint32_t mthd, uint32_t data) {
        dstDwords[n++] = evoHdrMthd(mthd, 1U);
        dstDwords[n++] = data;
    };
    const uint32_t hOff  = static_cast<uint32_t>(headIdx) * 0x300U;
    const uint32_t pHz   = mode.pixelClockKHz * 1000U;
    const uint32_t pitch = (mode.fbPitchBytes >> 8) << 8;

    // Notifier context + Core ISO surface (A8R8G8B8 pitch) + raster + clock + SOR control + Update
    push1(0x0088U, syncHandle); // SET_CONTEXT_DMA_NOTIFIER

    // NV907D_HEAD_SET_OFFSET .. VIEWPORT
    push1(0x0460U + hOff, static_cast<uint32_t>(mode.fbVramPhys >> 8)); // HEAD_SET_OFFSET
    push1(0x0468U + hOff, (mode.height << 16) | (mode.width & 0xFFFFU)); // HEAD_SET_SIZE
    push1(0x046CU + hOff, 0x01000000U | (pitch & 0x001FFF00U)); // HEAD_SET_STORAGE (PITCH)
    push1(0x0470U + hOff, (0xCF00U)); // HEAD_SET_PARAMS: A8R8G8B8 (0xCF << 8) | X1_AA | LINEAR
    push1(0x0474U + hOff, isoHandle); // HEAD_SET_CONTEXT_DMAS_ISO
    push1(0x04B0U + hOff, 0x00000000U); // HEAD_SET_VIEWPORT_POINT_IN (0,0)
    push1(0x04B8U + hOff, (mode.height << 16) | (mode.width & 0xFFFFU)); // VIEWPORT_SIZE_IN
    push1(0x04C0U + hOff, (mode.height << 16) | (mode.width & 0xFFFFU)); // VIEWPORT_SIZE_OUT
    push1(0x04C4U + hOff, (mode.height << 16) | (mode.width & 0xFFFFU)); // VIEWPORT_SIZE_OUT_MIN
    push1(0x04C8U + hOff, (mode.height << 16) | (mode.width & 0xFFFFU)); // VIEWPORT_SIZE_OUT_MAX

    // Raster timing (head907d_mode)
    push1(0x0410U + hOff, 0x00000000U); // OVERSCAN_COLOR
    push1(0x0414U + hOff, (r.vActive << 16) | (r.hActive & 0x7FFFU)); // RASTER_SIZE
    push1(0x0418U + hOff, (r.vSyncEnd << 16) | (r.hSyncEnd & 0x7FFFU)); // RASTER_SYNC_END
    push1(0x041CU + hOff, (r.vBlankEnd << 16) | (r.hBlankEnd & 0x7FFFU)); // RASTER_BLANK_END
    push1(0x0420U + hOff, (r.vBlankStart << 16) | (r.hBlankStart & 0x7FFFU)); // RASTER_BLANK_START
    push1(0x0424U + hOff, (r.vBlank2End << 16) | (r.vBlank2Start & 0x7FFFU)); // RASTER_VERT_BLANK2
    push1(0x042CU + hOff, 0x00000000U); // DEFAULT_BASE_COLOR

    // Pixel clock (CLK_CUSTOM = 2 << 20)
    push1(0x0450U + hOff, pHz & 0x7FFFFFFFU); // HEAD_SET_PIXEL_CLOCK_FREQUENCY
    push1(0x0454U + hOff, 0x00200000U); // HEAD_SET_PIXEL_CLOCK_CONFIGURATION (CLK_CUSTOM)
    push1(0x0458U + hOff, pHz & 0x7FFFFFFFU); // HEAD_SET_PIXEL_CLOCK_FREQUENCY_MAX

    // Output resource (BPP_24_444 = 5 << 6), sync polarities, scaler 1-tap, procamp RGB VESA
    uint32_t outRes = (5U << 6);
    if (!mode.hSyncPositive) outRes |= (1U << 3);
    if (!mode.vSyncPositive) outRes |= (1U << 4);
    push1(0x0404U + hOff, outRes); // HEAD_SET_CONTROL_OUTPUT_RESOURCE
    push1(0x0408U + hOff, 0x31EC6000U | (static_cast<uint32_t>(headIdx) << 25)); // HEAD_SET_CONTROL
    push1(0x0440U + hOff, 0x00000000U); // HEAD_SET_BASE_LUT_LO (disabled)
    push1(0x0448U + hOff, 0x00000000U); // HEAD_SET_OUTPUT_LUT_LO (disabled)
    push1(0x045CU + hOff, 0x00000000U); // HEAD_SET_CONTEXT_DMA_LUT (none)
    push1(0x0490U + hOff, 0x00000000U); // HEAD_SET_DITHER_CONTROL (disabled)
    push1(0x0494U + hOff, 0x00000000U); // HEAD_SET_CONTROL_OUTPUT_SCALER (1 tap)
    push1(0x0498U + hOff, 0x00040000U); // HEAD_SET_PROCAMP (RGB VESA, SAT_COS=0x400 = 1.0x chroma)
    push1(0x04D0U + hOff, 0x00000000U); // HEAD_SET_BASE_CHANNEL_USAGE_BOUNDS (Core scanout)

    // SOR_SET_CONTROL(sor): owner head bit + TMDS protocol (1=single-A, 2=single-B, 5=dual)
    uint32_t sorProto = (linkMask == 3U) ? 5U : ((linkMask == 2U) ? 2U : 1U);
    push1(0x0200U + static_cast<uint32_t>(sorIdx) * 0x20U,
          ((1U << headIdx) & 0x0FU) | ((sorProto & 0x0FU) << 8));

    // Notifier write at offset 0 + UPDATE + Disable notifier
    push1(0x0084U, 0x80000000U); // SET_NOTIFIER_CONTROL: NOTIFY=ENABLE, MODE=WRITE, OFFSET=0
    push1(0x0080U, 0x00000000U); // NV507D_UPDATE
    push1(0x0084U, 0x00000000U); // SET_NOTIFIER_CONTROL: NOTIFY=DISABLE
    return n;
}

#ifdef KERNEL

bool nvDispProbeHardware(volatile uint8_t *bar0, uint32_t bar0Len, NVPascalDispRegs &out) {
    out = NVPascalDispRegs{};
    if (!bar0 || bar0Len < (NV_DISP_PDISP_VGA_BASE + 4U)) {
        return false;
    }

    uint32_t caps = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CAP_HEADS);
    uint32_t vga  = dispRd32(bar0, bar0Len, NV_DISP_PDISP_VGA_BASE);
    out.capHeadsRaw      = caps;
    out.vgaWorkspaceReg  = vga;
    out.hasDisplayEngine = !isPriErr(caps);
    if (!isPriErr(vga) && (vga & 0x8U) != 0U) {
        out.vgaWorkspaceValid = true;
        out.vgaWorkspaceVram  = static_cast<uint64_t>(vga & ~0xFFU) << 8;
    }
    return out.hasDisplayEngine;
}

bool nvDispReadVbiosFromBar0OrRom(volatile uint8_t *bar0,
                                  uint32_t bar0Len,
                                  IOPCIDevice *pci,
                                  NVPascalVbiosInfo &vbiosOut,
                                  const char *&sourceOut) {
    vbiosOut  = NVPascalVbiosInfo{};
    sourceOut = "none";

    constexpr size_t kRomBufSize = 131072U; // 128 KB sufficient for x86 + BIT + DCB tables
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(kRomBufSize));
    if (!buf) {
        return false;
    }

    bool ok = false;
    NVPascalDispRegs regs {};
    nvDispProbeHardware(bar0, bar0Len, regs);

    // 1. Primary path: UEFI GOP PRAMIN VBIOS shadow
    if (regs.vgaWorkspaceValid && regs.vgaWorkspaceVram != 0ULL) {
        memset(buf, 0, kRomBufSize);
        if (readPraminVram(bar0, bar0Len, regs.vgaWorkspaceVram, buf, kRomBufSize) &&
            nvParseVbiosRom(buf, kRomBufSize, vbiosOut)) {
            sourceOut = "PRAMIN-VGA";
            ok        = true;
        }
    }

    // 2. Fallback path: PCI Expansion ROM (BAR4 / index 4 on GP108)
    if (!ok && pci) {
        uint32_t romBarCfg = pci->configRead32(kIOPCIConfigExpansionROMBase);
        bool     romWasEn  = (romBarCfg & 0x1U) != 0U;
        if (!romWasEn && (romBarCfg & 0xFFFFF800U) != 0U) {
            pci->configWrite32(kIOPCIConfigExpansionROMBase, romBarCfg | 0x1U);
        }

        UInt32 mapCount = pci->getDeviceMemoryCount();
        for (UInt32 idx = 3U; idx < mapCount && !ok; ++idx) {
            IODeviceMemory *mem = pci->getDeviceMemoryWithIndex(idx);
            if (!mem || mem->getLength() < 4096U) {
                continue;
            }
            IOMemoryMap *romMap = pci->mapDeviceMemoryWithIndex(idx);
            if (!romMap) {
                continue;
            }
            size_t len = static_cast<size_t>(romMap->getLength());
            if (len > kRomBufSize) {
                len = kRomBufSize;
            }
            const volatile uint8_t *src = reinterpret_cast<const volatile uint8_t *>(romMap->getVirtualAddress());
            if (src) {
                for (size_t i = 0; i < len; ++i) {
                    buf[i] = src[i];
                }
                if (nvParseVbiosRom(buf, len, vbiosOut)) {
                    sourceOut = "PCI-ROM-BAR4";
                    ok        = true;
                }
            }
            romMap->release();
        }

        if (!romWasEn) {
            pci->configWrite32(kIOPCIConfigExpansionROMBase, romBarCfg);
        }
    }

    IOFreeData(buf, kRomBufSize);
    return ok;
}

void nvDispI2cInitPort(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, uint8_t auxCh) {
    if (!bar0) {
        return;
    }
    if (auxCh < 8U) {
        uint32_t base = static_cast<uint32_t>(auxCh) * NV_DISP_PMGR_HYBRID_PAD_STR;
        uint32_t ctl  = dispRd32(bar0, bar0Len, NV_DISP_PMGR_HYBRID_PAD_CTL + base);
        if (!isPriErr(ctl)) {
            dispWr32(bar0, bar0Len, NV_DISP_PMGR_HYBRID_PAD_CTL + base,
                     (ctl & ~0x0000C003U) | 0x0000C001U);
        }
        uint32_t cfg = dispRd32(bar0, bar0Len, NV_DISP_PMGR_HYBRID_PAD_CFG + base);
        if (!isPriErr(cfg)) {
            dispWr32(bar0, bar0Len, NV_DISP_PMGR_HYBRID_PAD_CFG + base, cfg & ~0x00000001U);
        }
    }
    if (port < 16U) {
        dispWr32(bar0, bar0Len,
                 NV_DISP_PMGR_I2C_OVERRIDE_OFF + static_cast<uint32_t>(port) * NV_DISP_PMGR_I2C_OVERRIDE_STR,
                 0x00000007U);
    }
}

bool nvDispI2cReadLines(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, bool &sclHigh, bool &sdaHigh) {
    if (!bar0 || port >= 16U) {
        return false;
    }
    uint32_t reg = dispRd32(bar0, bar0Len, NV_DISP_PMGR_I2C_OVERRIDE_OFF + static_cast<uint32_t>(port) * NV_DISP_PMGR_I2C_OVERRIDE_STR);
    if (isPriErr(reg)) {
        return false;
    }
    sclHigh = (reg & 0x00000010U) != 0U;
    sdaHigh = (reg & 0x00000020U) != 0U;
    return true;
}

void nvDispI2cDriveLines(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, bool sclOut, bool sdaOut) {
    if (!bar0 || port >= 16U) {
        return;
    }
    uint32_t off = NV_DISP_PMGR_I2C_OVERRIDE_OFF + static_cast<uint32_t>(port) * NV_DISP_PMGR_I2C_OVERRIDE_STR;
    uint32_t cur = dispRd32(bar0, bar0Len, off);
    if (isPriErr(cur)) {
        return;
    }
    // gf119_i2c_bus: bit 0 = SCL, bit 1 = SDA, bit 2 = bit-bang enable
    uint32_t next = (cur & ~0x00000003U) | 0x00000004U;
    if (sclOut) next |= 0x00000001U;
    if (sdaOut) next |= 0x00000002U;
    dispWr32(bar0, bar0Len, off, next);
}

namespace {

bool i2cWaitSclHigh(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port) {
    for (uint32_t i = 0U; i < 100U; ++i) {
        bool scl = true, sda = true;
        if (!nvDispI2cReadLines(bar0, bar0Len, port, scl, sda)) {
            return false;
        }
        if (scl) {
            return true;
        }
        IODelay(5U);
    }
    return false;
}

bool i2cStart(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, bool repeated) {
    if (repeated) {
        nvDispI2cDriveLines(bar0, bar0Len, port, false, true);
        IODelay(5U);
    }
    nvDispI2cDriveLines(bar0, bar0Len, port, true, true);
    if (!i2cWaitSclHigh(bar0, bar0Len, port)) {
        return false;
    }
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, true, false);
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, false, false);
    IODelay(5U);
    return true;
}

void i2cStop(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port) {
    nvDispI2cDriveLines(bar0, bar0Len, port, false, false);
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, true, false);
    (void)i2cWaitSclHigh(bar0, bar0Len, port);
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, true, true);
    IODelay(5U);
}

bool i2cWriteByte(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, uint8_t byteVal) {
    for (int bit = 7; bit >= 0; --bit) {
        bool sdaBit = ((byteVal >> bit) & 1U) != 0U;
        nvDispI2cDriveLines(bar0, bar0Len, port, false, sdaBit);
        IODelay(5U);
        nvDispI2cDriveLines(bar0, bar0Len, port, true, sdaBit);
        if (!i2cWaitSclHigh(bar0, bar0Len, port)) {
            return false;
        }
        IODelay(5U);
        nvDispI2cDriveLines(bar0, bar0Len, port, false, sdaBit);
    }
    // Release SDA for slave ACK on 9th clock pulse
    nvDispI2cDriveLines(bar0, bar0Len, port, false, true);
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, true, true);
    if (!i2cWaitSclHigh(bar0, bar0Len, port)) {
        return false;
    }
    IODelay(5U);
    bool scl = true, sda = true;
    (void)nvDispI2cReadLines(bar0, bar0Len, port, scl, sda);
    nvDispI2cDriveLines(bar0, bar0Len, port, false, true);
    IODelay(5U);
    return !sda; // ACK = SDA pulled low
}

bool i2cReadByte(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, bool sendAck, uint8_t &outVal) {
    uint8_t acc = 0U;
    nvDispI2cDriveLines(bar0, bar0Len, port, false, true);
    for (int bit = 7; bit >= 0; --bit) {
        IODelay(5U);
        nvDispI2cDriveLines(bar0, bar0Len, port, true, true);
        if (!i2cWaitSclHigh(bar0, bar0Len, port)) {
            return false;
        }
        IODelay(5U);
        bool scl = true, sda = true;
        (void)nvDispI2cReadLines(bar0, bar0Len, port, scl, sda);
        if (sda) {
            acc |= static_cast<uint8_t>(1U << bit);
        }
        nvDispI2cDriveLines(bar0, bar0Len, port, false, true);
    }
    bool ackLine = !sendAck; // low = ACK, high = NACK
    nvDispI2cDriveLines(bar0, bar0Len, port, false, ackLine);
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, true, ackLine);
    if (!i2cWaitSclHigh(bar0, bar0Len, port)) {
        return false;
    }
    IODelay(5U);
    nvDispI2cDriveLines(bar0, bar0Len, port, false, true);
    IODelay(5U);
    outVal = acc;
    return true;
}

bool i2cReadEdidBlock(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, uint8_t offset, uint8_t *dst128) {
    bool ok = i2cStart(bar0, bar0Len, port, false) &&
              i2cWriteByte(bar0, bar0Len, port, 0xA0U) &&
              i2cWriteByte(bar0, bar0Len, port, offset) &&
              i2cStart(bar0, bar0Len, port, true) &&
              i2cWriteByte(bar0, bar0Len, port, 0xA1U);
    if (ok) {
        for (uint32_t i = 0U; i < 128U; ++i) {
            if (!i2cReadByte(bar0, bar0Len, port, i < 127U, dst128[i])) {
                ok = false;
                break;
            }
        }
    }
    i2cStop(bar0, bar0Len, port);
    return ok;
}

} // namespace

bool nvDispI2cReadEdid(volatile uint8_t *bar0,
                       uint32_t bar0Len,
                       uint8_t port,
                       uint8_t auxCh,
                       uint8_t *edidOut256,
                       size_t &edidLenOut) {
    edidLenOut = 0U;
    if (!bar0 || !edidOut256 || port >= 16U) {
        return false;
    }
    nvDispI2cInitPort(bar0, bar0Len, port, auxCh);
    IODelay(50U);

    bool baseOk = false;
    for (uint32_t attempt = 0U; attempt < 3U && !baseOk; ++attempt) {
        if (attempt > 0U) {
            nvDispI2cInitPort(bar0, bar0Len, port, auxCh);
            IODelay(200U);
        }
        baseOk = i2cReadEdidBlock(bar0, bar0Len, port, 0x00U, edidOut256);
        if (baseOk) {
            uint32_t sum = 0U;
            for (uint32_t i = 0U; i < 128U; ++i) sum += edidOut256[i];
            if ((sum & 0xFFU) != 0U) baseOk = false;
        }
    }
    if (!baseOk) {
        nvDispI2cInitPort(bar0, bar0Len, port, auxCh);
        return false;
    }

    edidLenOut = 128U;
    if (edidOut256[126] > 0U) {
        uint8_t *ext = edidOut256 + 128U;
        if (i2cReadEdidBlock(bar0, bar0Len, port, 128U, ext)) {
            uint32_t extSum = 0U;
            for (uint32_t i = 0U; i < 128U; ++i) extSum += ext[i];
            if ((extSum & 0xFFU) == 0U) {
                edidLenOut = 256U;
            }
        }
    }
    nvDispI2cInitPort(bar0, bar0Len, port, auxCh);
    return true;
}

bool nvDispGpioSense(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t pin, bool activeLow) {
    if (!bar0 || pin >= 32U) {
        return false;
    }
    uint32_t reg = dispRd32(bar0, bar0Len, NV_DISP_PMGR_GPIO_CTRL_BASE + static_cast<uint32_t>(pin) * 4U);
    if (isPriErr(reg)) {
        return false;
    }
    bool high = (reg & 0x00004000U) != 0U;
    return activeLow ? !high : high;
}

bool nvDispInitEngine(volatile uint8_t *bar0, uint32_t bar0Len, NVPascalDispHwState &state) {
    if (!bar0 || bar0Len < 0x00650000U || state.instVramPhys == 0ULL || state.pushVramPhys == 0ULL) {
        return false;
    }

    // gf119_disp_init: copy HW head/dac/sor caps into EVO cap shadow registers
    uint32_t topCaps  = dispRd32(bar0, bar0Len, NV_DISP_PDISP_TOP_CAPS);
    uint32_t headMask = topCaps & 0x0000000FU;
    uint32_t dacMask  = (topCaps & 0x000000F0U) >> 4;
    uint32_t sorMask  = (topCaps & 0x0000FF00U) >> 8;

    dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_EN, 0x00000000U);

    for (uint32_t h = 0U; h < 4U; ++h) {
        if ((headMask & (1U << h)) == 0U) continue;
        uint32_t hoff = h * 0x800U;
        dispWr32(bar0, bar0Len, 0x006101B4U + hoff, dispRd32(bar0, bar0Len, 0x00616104U + hoff));
        dispWr32(bar0, bar0Len, 0x006101B8U + hoff, dispRd32(bar0, bar0Len, 0x00616108U + hoff));
        dispWr32(bar0, bar0Len, 0x006101BCU + hoff, dispRd32(bar0, bar0Len, 0x0061610CU + hoff));
    }
    for (uint32_t d = 0U; d < 4U; ++d) {
        if ((dacMask & (1U << d)) == 0U) continue;
        dispWr32(bar0, bar0Len, 0x006101C0U + d * 0x800U, dispRd32(bar0, bar0Len, 0x0061A000U + d * 0x800U));
    }
    for (uint32_t s = 0U; s < 8U; ++s) {
        if ((sorMask & (1U << s)) == 0U) continue;
        dispWr32(bar0, bar0Len, 0x006301C4U + s * 0x800U, dispRd32(bar0, bar0Len, 0x0061C000U + s * 0x800U));
    }

    // Steal display control from VBIOS/GOP if supervisor bit 8 or handoff bit 0 is set
    if ((dispRd32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV) & 0x00000100U) != 0U ||
        (dispRd32(bar0, bar0Len, NV_DISP_PDISP_VBIOS_HANDOFF) & 0x00000001U) != 0U) {
        dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV, 0x00000100U);
        dispMask32(bar0, bar0Len, NV_DISP_PDISP_VBIOS_HANDOFF, 0x00000001U, 0x00000000U);
        if (!waitRegMaskEq(bar0, bar0Len, NV_DISP_PDISP_VBIOS_HANDOFF, 0x00000002U, 0x00000000U, 2000U)) {
            return false;
        }
    }

    // Deactivate active Core channel (gf119_disp_core_fini) when taking over from UEFI GOP
    if ((dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE) & 0x001E0003U) != 0U) {
        dispMask32(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE, 0x00001010U, 0x00000000U);
        dispMask32(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE, 0x00000003U, 0x00000000U);
        (void)waitRegMaskEq(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE, 0x001E0000U, 0x00000000U, 2000U);
    }

    // Clear any stale supervisor flags or per-head supervisor masks left by VBIOS/GOP
    for (uint32_t h = 0U; h < 4U; ++h) {
        if ((headMask & (1U << h)) == 0U) continue;
        dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + h * 0x800U, 0x00000000U);
    }
    uint32_t staleSv = dispRd32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV);
    if (staleSv != 0U) {
        dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV, staleSv);
        if ((staleSv & 0x00000007U) != 0U) {
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_ACK, 0x80000000U);
        }
    }

    // Point PDISP at inst/RAMHT/dmaobj table (4 KB-based << 4 => phys >> 8, OR 9)
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_INST, static_cast<uint32_t>((state.instVramPhys >> 8) | 9ULL));
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_CH_EN, 0x00000000U);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_ERR_EN, 0x00000000U);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_EN, 0x00000307U);

    // Disable underflow reporting per head
    for (uint32_t h = 0U; h < 4U; ++h) {
        if ((headMask & (1U << h)) == 0U) continue;
        dispMask32(bar0, bar0Len, 0x00616308U + h * 0x800U, 0x00000111U, 0x00000010U);
    }

    // gp102_disp_core_init (ctrl = 0)
    uint32_t pushParam = 0x00000001U | static_cast<uint32_t>(state.pushVramPhys >> 8);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUSH_BASE + 0U, pushParam);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUSH_BASE + 4U, 0x00010000U);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUSH_BASE + 8U, 0x00000001U);
    dispMask32(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE, 0x00000010U, 0x00000010U);
    state.pushPutDwords = 0U;
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUT_BASE, 0x00000000U);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE, 0x01000013U);

    if (!waitRegMaskEq(bar0, bar0Len, NV_DISP_PDISP_CHAN_CTL_BASE, 0x80000000U, 0x00000000U, 2000U)) {
        return false;
    }

    state.initialized = true;
    return true;
}

bool nvDispDetachSorForRetrain(volatile uint8_t *bar0,
                               uint32_t bar0Len,
                               NVPascalDispHwState &state) {
    if (!state.initialized || !bar0 || !state.pushCpu || !state.syncCpu) {
        return false;
    }

    if (state.pushPutDwords + 16U >= state.pushMaxDwords) {
        uint32_t getBytes = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
        if (getBytes == 0U && state.pushPutDwords > 0U) {
            (void)waitRegMaskEq(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE, 0x00000FFCU,
                                state.pushPutDwords * 4U, 200U);
        }
        state.pushCpu[state.pushPutDwords] = 0x20000000U; // JUMP(0)
        state.pushPutDwords = 0U;
    }

    const uint32_t sorMthd = 0x0200U + static_cast<uint32_t>(state.sorIdx) * 0x20U;
    const uint32_t cmds[10] = {
        evoHdrMthd(0x0088U, 1U), NV_DISP_HANDLE_SYNC_NTFY,
        evoHdrMthd(sorMthd, 1U), 0x00000000U, // detach SOR owner & protocol so next UPDATE retrains
        evoHdrMthd(0x0084U, 1U), 0x80000000U,
        evoHdrMthd(0x0080U, 1U), 0x00000000U, // NV507D_UPDATE
        evoHdrMthd(0x0084U, 1U), 0x00000000U,
    };

    state.syncCpu[0] = 0x00000000U;
    const uint32_t startDw = state.pushPutDwords;
    for (uint32_t i = 0U; i < 10U; ++i) {
        state.pushCpu[startDw + i] = cmds[i];
    }
    state.pushPutDwords = startDw + 10U;

    fbFlush(bar0, bar0Len);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUT_BASE, state.pushPutDwords * 4U);

    const uint32_t svHeadOff = static_cast<uint32_t>(state.headIdx) * 0x800U;
    const uint32_t headMask  = dispRd32(bar0, bar0Len, NV_DISP_PDISP_TOP_CAPS) & 0x0FU;
    uint32_t seenSv = 0U;
    bool ok = false;
    for (uint32_t ms = 0U; ms < 500U; ++ms) {
        uint32_t sv = dispRd32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV) & 0x00000007U;
        if (sv != 0U) {
            seenSv |= sv;
            (void)dispRd32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + svHeadOff);
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV, sv);
            for (uint32_t h = 0U; h < 4U; ++h) {
                if ((headMask & (1U << h)) != 0U) {
                    dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + h * 0x800U, 0x00000000U);
                }
            }
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_ACK, 0x80000000U);
        }
        uint32_t getBytes = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
        bool ntfyDone = (state.syncCpu[0] & 0x00000001U) != 0U;
        if (getBytes == (state.pushPutDwords * 4U) && (ntfyDone || (seenSv & 0x04U) != 0U)) {
            ok = true;
            break;
        }
        IODelay(1000U);
    }
    IODelay(2000U);
    return ok;
}

bool nvDispModeset(volatile uint8_t *bar0,
                   uint32_t bar0Len,
                   NVPascalDispHwState &state,
                   const NVPascalDispModeSpec &mode,
                   NVPascalVpllConfig &vpllOut,
                   uint32_t &lastSvFlagsOut,
                   bool forceRetrain) {
    lastSvFlagsOut = 0U;
    if (!state.initialized || !bar0 || !state.pushCpu || !state.syncCpu || mode.fbVramPhys == 0ULL) {
        return false;
    }

    if (forceRetrain) {
        (void)nvDispDetachSorForRetrain(bar0, bar0Len, state);
    }

    if (!nvSolveVpllMnp(mode.pixelClockKHz, 0U, vpllOut,
                        state.vpllLimits.valid ? &state.vpllLimits : nullptr)) {
        return false;
    }

    // Route SOR -> pad link and ensure SOR power is on before Core UPDATE
    const uint32_t moff = static_cast<uint32_t>(state.sorIdx) * 0x100U;
    const uint32_t sorVal = static_cast<uint32_t>(state.sorIdx) + 1U;
    uint32_t linkBit = (state.linkMask == 2U) ? 1U : 0U;
    if ((state.linkMask & 1U) != 0U) {
        dispMask32(bar0, bar0Len, 0x00612308U + moff, 0x0000001FU, (linkBit << 4) | sorVal);
        ++linkBit;
    }
    if ((state.linkMask & 2U) != 0U) {
        dispMask32(bar0, bar0Len, 0x00612388U + moff, 0x0000001FU, (linkBit << 4) | sorVal);
    }

    // nv50_sor_power(normal=true, pu=true)
    const uint32_t soff = static_cast<uint32_t>(state.sorIdx) * 0x800U;
    (void)waitRegMaskEq(bar0, bar0Len, 0x0061C004U + soff, 0x80000000U, 0x00000000U, 500U);
    dispMask32(bar0, bar0Len, 0x0061C004U + soff, 0x80000001U, 0x80000001U);
    (void)waitRegMaskEq(bar0, bar0Len, 0x0061C004U + soff, 0x80000000U, 0x00000000U, 500U);
    (void)waitRegMaskEq(bar0, bar0Len, 0x0061C030U + soff, 0x10000000U, 0x00000000U, 500U);

    if (state.isHdmi) {
        programHdmiAvi(bar0, bar0Len, state.headIdx, mode);
        uint32_t scdcCtrl = (mode.pixelClockKHz > 340000U) ? 0x03U : 0x00U;
        dispMask32(bar0, bar0Len, 0x0061C5BCU + soff, 0x00000003U, scdcCtrl);
    }

    // Wrap ring cleanly if near end
    if (state.pushPutDwords + 96U >= state.pushMaxDwords) {
        uint32_t getBytes = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
        if (getBytes == 0U && state.pushPutDwords > 0U) {
            (void)waitRegMaskEq(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE, 0x00000FFCU,
                                state.pushPutDwords * 4U, 200U);
        }
        state.pushCpu[state.pushPutDwords] = 0x20000000U; // JUMP(0)
        state.pushPutDwords = 0U;
    }

    uint32_t localCmds[96] {};
    uint32_t nDwords = nvDispEncodeCoreModesetPush(localCmds,
                                                   96U,
                                                   state.headIdx,
                                                   state.sorIdx,
                                                   state.linkMask,
                                                   mode,
                                                   NV_DISP_HANDLE_SYNC_NTFY,
                                                   NV_DISP_HANDLE_VRAM_ISO);
    if (nDwords == 0U) {
        return false;
    }

    // Clear completion notifier dword before kicking pushbuffer
    state.syncCpu[0] = 0x00000000U;
    const uint32_t startDw = state.pushPutDwords;
    for (uint32_t i = 0U; i < nDwords; ++i) {
        state.pushCpu[startDw + i] = localCmds[i];
    }
    state.pushPutDwords = startDw + nDwords;

    fbFlush(bar0, bar0Len);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUT_BASE, state.pushPutDwords * 4U);

    // Service EVO Supervisor 1 -> 2 -> 3 transitions triggered by NV507D_UPDATE
    const uint32_t svHeadOff = static_cast<uint32_t>(state.headIdx) * 0x800U;
    const uint32_t vpllReg = (state.vpllLimits.valid && state.vpllLimits.reg != 0U)
                                 ? state.vpllLimits.reg
                                 : 0x00614140U;
    uint32_t seenMask = 0U;
    for (uint32_t ms = 0U; ms < 2000U; ++ms) {
        uint32_t sv = dispRd32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV) & 0x00000007U;
        if (sv != 0U) {
            seenMask |= sv;
            (void)dispRd32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + svHeadOff);
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV, sv);
            if ((sv & 0x01U) != 0U) {
                // Supervisor 1: pre-modeset ack
            } else if ((sv & 0x02U) != 0U) {
                // Supervisor 2.1: gf100_devinit_pll_set on VPLL0 (0x614140) and ensure PLL ENABLE=1
                uint32_t vreg = vpllReg + static_cast<uint32_t>(state.headIdx) * 0x800U;
                dispMask32(bar0, bar0Len, vreg + 0x0CU, 0x00000100U, 0x00000100U);
                dispWr32(bar0, bar0Len, vreg + 0x04U,
                         ((vpllOut.pl & 0x3FU) << 16) | ((vpllOut.n & 0xFFU) << 8) | (vpllOut.m & 0xFFU));
                dispWr32(bar0, bar0Len, vreg + 0x10U, 0x00000000U);
                dispMask32(bar0, bar0Len, vreg + 0x00U, 0x00000001U, 0x00000001U);
                (void)waitRegMaskEq(bar0, bar0Len, vreg + 0x00U, 0x00020000U, 0x00020000U, 50U);
                IODelay(200U);

                // Supervisor 2.2: OnInt2 + head rgclk (rgdiv=0 for TMDS) + gf119_sor_clock
                runGp108SorOnInt2(bar0, bar0Len, state.headIdx, state.sorIdx,
                                  state.linkMask, vpllOut.actualKHz);
                dispMask32(bar0, bar0Len,
                           NV_DISP_PDISP_HEAD_RGCLK_BASE + static_cast<uint32_t>(state.headIdx) * 0x800U,
                           0x0000000FU, 0x00000000U);
                uint32_t highSpeed = (vpllOut.actualKHz > 340000U) ? 1U : 0U;
                uint32_t speed     = highSpeed ? 0x14U : 0x0AU;
                uint32_t div1      = (state.linkMask == 3U) ? 1U : 0U;
                uint32_t div2      = (state.linkMask == 3U || highSpeed) ? 1U : 0U;
                dispMask32(bar0, bar0Len, NV_DISP_PDISP_SOR_CLK_BASE + soff,
                           0x007C0707U, (speed << 18) | (div2 << 8) | div1);
            } else if ((sv & 0x04U) != 0U) {
                // Supervisor 3.0: OnInt3
                runGp108SorOnInt3(bar0, bar0Len, state.headIdx, state.sorIdx, state.linkMask);
            }

            uint32_t headMask = dispRd32(bar0, bar0Len, NV_DISP_PDISP_TOP_CAPS) & 0x0FU;
            for (uint32_t h = 0U; h < 4U; ++h) {
                if ((headMask & (1U << h)) != 0U) {
                    dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + h * 0x800U, 0x00000000U);
                }
            }
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_ACK, 0x80000000U);
        }

        uint32_t getBytes = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
        bool ntfyDone = (state.syncCpu[0] & 0x00000001U) != 0U;
        if (getBytes == (state.pushPutDwords * 4U) && ((seenMask & 0x04U) != 0U || ntfyDone)) {
            lastSvFlagsOut = seenMask;
            return true;
        }
        IODelay(1000U);
    }

    lastSvFlagsOut = seenMask;
    uint32_t finalGet = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
    return finalGet == (state.pushPutDwords * 4U);
}

bool nvDispFlipScanoutOffset(volatile uint8_t *bar0,
                             uint32_t bar0Len,
                             NVPascalDispHwState &state,
                             uint64_t newFbVramPhys) {
    if (!bar0 || !state.initialized || !state.pushCpu || !state.syncCpu || newFbVramPhys == 0ULL) {
        return false;
    }

    if (state.pushPutDwords + 16U >= state.pushMaxDwords) {
        uint32_t getBytes = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
        if (getBytes == 0U && state.pushPutDwords > 0U) {
            (void)waitRegMaskEq(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE, 0x00000FFCU,
                                state.pushPutDwords * 4U, 20U);
        }
        state.pushCpu[state.pushPutDwords] = 0x20000000U; // JUMP(0)
        state.pushPutDwords = 0U;
    }

    const uint32_t hOff = static_cast<uint32_t>(state.headIdx) * 0x300U;
    const uint32_t cmds[10] = {
        evoHdrMthd(0x0088U, 1U), NV_DISP_HANDLE_SYNC_NTFY,
        evoHdrMthd(0x0460U + hOff, 1U), static_cast<uint32_t>(newFbVramPhys >> 8),
        evoHdrMthd(0x0084U, 1U), 0x80000000U,
        evoHdrMthd(0x0080U, 1U), 0x00000000U,
        evoHdrMthd(0x0084U, 1U), 0x00000000U,
    };

    state.syncCpu[0] = 0x00000000U;
    const uint32_t startDw = state.pushPutDwords;
    for (uint32_t i = 0U; i < 10U; ++i) {
        state.pushCpu[startDw + i] = cmds[i];
    }
    state.pushPutDwords = startDw + 10U;

    fbFlush(bar0, bar0Len);
    dispWr32(bar0, bar0Len, NV_DISP_PDISP_CHAN_PUT_BASE, state.pushPutDwords * 4U);

    for (uint32_t us = 0U; us < 2000U; us += 10U) {
        uint32_t sv = dispRd32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV) & 0x00000007U;
        if (sv != 0U) {
            const uint32_t svHeadOff = static_cast<uint32_t>(state.headIdx) * 0x800U;
            (void)dispRd32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + svHeadOff);
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_INTR_SV, sv);
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_HEAD_MASK + svHeadOff, 0x00000000U);
            dispWr32(bar0, bar0Len, NV_DISP_PDISP_SV_ACK, 0x80000000U);
        }
        uint32_t getBytes = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
        bool ntfyDone = (state.syncCpu[0] & 0x00000001U) != 0U;
        if (getBytes == (state.pushPutDwords * 4U) || ntfyDone) {
            return true;
        }
        IODelay(10U);
    }

    uint32_t finalGet = dispRd32(bar0, bar0Len, NV_DISP_PDISP_CHAN_GET_BASE) & 0xFFCU;
    return finalGet == (state.pushPutDwords * 4U);
}

#endif // KERNEL
