#include "../NVPascalUapi.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Pushbuffer packet helper (NVC06F)
constexpr uint32_t pbIncr(uint32_t subc, uint32_t mthd, uint32_t count) {
    return (0x1U << 29) | ((count & 0x1FFFU) << 16) | ((subc & 0x7U) << 13) | ((mthd >> 2) & 0xFFFU);
}

class NvClient {
public:
    bool open() {
        CFMutableDictionaryRef match = IOServiceMatching("NVPascalCore");
        if (!match) {
            return false;
        }
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (svc == MACH_PORT_NULL) {
            std::fprintf(stderr, "ERROR: NVPascalCore service not found in IORegistry\n");
            return false;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn_);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS) {
            std::fprintf(stderr, "ERROR: IOServiceOpen failed: 0x%x\n", kr);
            return false;
        }
        return true;
    }

    ~NvClient() {
        if (conn_ != MACH_PORT_NULL) {
            IOServiceClose(conn_);
            conn_ = MACH_PORT_NULL;
        }
    }

    bool getParam(NVGetParamOut &out) {
        size_t sz = sizeof(out);
        kern_return_t kr = IOConnectCallStructMethod(conn_, kNvUcGetParam, nullptr, 0, &out, &sz);
        return kr == KERN_SUCCESS;
    }

    bool boNew(uint64_t size, uint32_t flags, NVBoNewOut &out, void **mappedCpu = nullptr) {
        NVBoNewIn in {};
        in.sizeBytes  = size;
        in.alignBytes = 4096ULL;
        in.flags      = flags;
        size_t outSz  = sizeof(out);
        kern_return_t kr = IOConnectCallStructMethod(conn_, kNvUcBoNew, &in, sizeof(in), &out, &outSz);
        if (kr != KERN_SUCCESS) {
            return false;
        }
        if (mappedCpu) {
            mach_vm_address_t addr = 0;
            mach_vm_size_t    len  = 0;
            kr = IOConnectMapMemory64(conn_, out.boHandle, mach_task_self(), &addr, &len, kIOMapAnywhere);
            if (kr != KERN_SUCCESS) {
                boClose(out.boHandle);
                return false;
            }
            *mappedCpu = reinterpret_cast<void *>(addr);
        }
        return true;
    }

    void boUnmapAndClose(uint32_t boHandle, void *mappedCpu) {
        if (mappedCpu) {
            IOConnectUnmapMemory64(conn_, boHandle, mach_task_self(),
                                   reinterpret_cast<mach_vm_address_t>(mappedCpu));
        }
        boClose(boHandle);
    }

    void boClose(uint32_t boHandle) {
        uint64_t s = boHandle;
        IOConnectCallScalarMethod(conn_, kNvUcBoClose, &s, 1, nullptr, nullptr);
    }

    bool vmInit(NVVmInitOut &out) {
        NVVmInitIn in {};
        in.limitBytes = 0ULL;
        size_t outSz  = sizeof(out);
        return IOConnectCallStructMethod(conn_, kNvUcVmInit, &in, sizeof(in), &out, &outSz) == KERN_SUCCESS;
    }

    bool vmDestroy(uint32_t vmHandle) {
        uint64_t s = vmHandle;
        return IOConnectCallScalarMethod(conn_, kNvUcVmDestroy, &s, 1, nullptr, nullptr) == KERN_SUCCESS;
    }

    bool vmBind(uint32_t vmHandle, uint32_t boHandle, uint64_t gpuVa, uint64_t sizeBytes, bool writeable = true) {
        NVVmBindIn in {};
        in.vmHandle  = vmHandle;
        in.boHandle  = boHandle;
        in.gpuVa     = gpuVa;
        in.boOffset  = 0ULL;
        in.sizeBytes = sizeBytes;
        in.flags     = kNvVmBindOpMap | (writeable ? kNvVmBindWriteable : 0U);
        return IOConnectCallStructMethod(conn_, kNvUcVmBind, &in, sizeof(in), nullptr, nullptr) == KERN_SUCCESS;
    }

    bool channelInit(uint32_t vmHandle, uint32_t engine, NVChannelInitOut &out) {
        NVChannelInitIn in {};
        in.vmHandle  = vmHandle;
        in.engine    = engine;
        size_t outSz = sizeof(out);
        return IOConnectCallStructMethod(conn_, kNvUcChannelInit, &in, sizeof(in), &out, &outSz) == KERN_SUCCESS;
    }

    bool channelDestroy(uint32_t chanHandle) {
        uint64_t s = chanHandle;
        return IOConnectCallScalarMethod(conn_, kNvUcChannelDestroy, &s, 1, nullptr, nullptr) == KERN_SUCCESS;
    }

    bool syncObjCreate(uint32_t &outId, uint64_t initVal = 0ULL) {
        uint64_t out = 0ULL;
        uint32_t cnt = 1U;
        if (IOConnectCallScalarMethod(conn_, kNvUcSyncObjCreate, &initVal, 1, &out, &cnt) != KERN_SUCCESS) {
            return false;
        }
        outId = static_cast<uint32_t>(out);
        return true;
    }

    void syncObjDestroy(uint32_t syncId) {
        uint64_t s = syncId;
        IOConnectCallScalarMethod(conn_, kNvUcSyncObjDestroy, &s, 1, nullptr, nullptr);
    }

    bool syncObjWait(uint32_t syncId, uint64_t targetVal, uint64_t timeoutNs, NVSyncObjWaitOut &out) {
        NVSyncObjWaitIn in {};
        in.syncObjId = syncId;
        in.targetVal = targetVal;
        in.timeoutNs = timeoutNs;
        size_t outSz = sizeof(out);
        return IOConnectCallStructMethod(conn_, kNvUcSyncObjWait, &in, sizeof(in), &out, &outSz) == KERN_SUCCESS;
    }

    bool execSingle(uint32_t chanHandle,
                    uint64_t pushGpuVa,
                    uint32_t dwords,
                    uint32_t signalSyncId,
                    uint64_t signalVal,
                    uint32_t timeoutMs,
                    uint64_t &outSeq) {
        NVExecIn in {};
        in.chanHandle             = chanHandle;
        in.segmentCount           = 1U;
        in.segments[0].gpuVa      = pushGpuVa;
        in.segments[0].dwordCount = dwords;
        in.signalSyncId           = signalSyncId;
        in.signalSyncVal          = signalVal;
        in.timeoutMs              = timeoutMs;

        NVExecOut out {};
        size_t outSz = sizeof(out);
        if (IOConnectCallStructMethod(conn_, kNvUcExec, &in, sizeof(in), &out, &outSz) != KERN_SUCCESS) {
            return false;
        }
        outSeq = out.fenceSeq;
        return true;
    }

    bool regRead(uint32_t offset, uint32_t &valOut) {
        uint64_t in     = offset;
        uint64_t out    = 0ULL;
        uint32_t outCnt = 1U;
        if (IOConnectCallScalarMethod(conn_, kNvUcRegRead, &in, 1, &out, &outCnt) != KERN_SUCCESS ||
            outCnt < 1U) {
            return false;
        }
        valOut = static_cast<uint32_t>(out);
        return true;
    }

private:
    io_connect_t conn_ {MACH_PORT_NULL};
};

// Test 1: Hardware parameters & M3 readiness
bool testGetParam(NvClient &nv) {
    NVGetParamOut p {};
    if (!nv.getParam(p)) {
        std::fprintf(stderr, "[FAIL] GET_PARAM failed\n");
        return false;
    }
    std::printf("[PASS] GET_PARAM: chipset=0x%x gpc=%u tpc=%u ce=%u goldenCtx=0x%x runqs=%u chids=%u vram=%llu/%llu MB irqs=%llu faults=%llu tdr=%llu\n",
                p.chipset, p.gpcCount, p.tpcCount, p.ceCount, p.goldenCtxSize,
                p.numRunqs, p.numChids,
                p.vramFreeBytes >> 20, p.vramTotalBytes >> 20,
                p.irqCount, p.faultCount, p.tdrCount);
    return (p.chipset == 0x138U) && (p.goldenCtxSize > 0U);
}

// Test 2: Copy Engine (0xC1B5) GART -> VRAM -> GART DMA Roundtrip
bool testCeDmaBlit(NvClient &nv) {
    constexpr uint64_t kCopyBytes = 65536ULL; // 64 KB
    constexpr uint64_t kVaPush    = 0x0001000000ULL;
    constexpr uint64_t kVaSrc     = 0x0001100000ULL;
    constexpr uint64_t kVaVram    = 0x0001200000ULL;
    constexpr uint64_t kVaDst     = 0x0001300000ULL;

    NVVmInitOut vm {};
    if (!nv.vmInit(vm)) {
        std::fprintf(stderr, "[FAIL] CE: vmInit failed\n");
        return false;
    }

    NVBoNewOut pushBo {}, srcBo {}, vramBo {}, dstBo {};
    void *pushCpu = nullptr, *srcCpu = nullptr, *vramCpu = nullptr, *dstCpu = nullptr;

    if (!nv.boNew(4096ULL, kNvBoFlagGart, pushBo, &pushCpu) ||
        !nv.boNew(kCopyBytes, kNvBoFlagGart, srcBo, &srcCpu) ||
        !nv.boNew(kCopyBytes, kNvBoFlagVram, vramBo, &vramCpu) ||
        !nv.boNew(kCopyBytes, kNvBoFlagGart, dstBo, &dstCpu)) {
        std::fprintf(stderr, "[FAIL] CE: boNew/map failed\n");
        return false;
    }

    if (!nv.vmBind(vm.vmHandle, pushBo.boHandle, kVaPush, 4096ULL, false) ||
        !nv.vmBind(vm.vmHandle, srcBo.boHandle, kVaSrc, kCopyBytes, false) ||
        !nv.vmBind(vm.vmHandle, vramBo.boHandle, kVaVram, kCopyBytes, true) ||
        !nv.vmBind(vm.vmHandle, dstBo.boHandle, kVaDst, kCopyBytes, true)) {
        std::fprintf(stderr, "[FAIL] CE: vmBind failed\n");
        return false;
    }

    uint32_t *srcWords = static_cast<uint32_t *>(srcCpu);
    uint32_t *dstWords = static_cast<uint32_t *>(dstCpu);
    for (uint32_t i = 0U; i < (kCopyBytes / 4U); ++i) {
        srcWords[i] = 0xA5000000U ^ (i * 2654435761U);
        dstWords[i] = 0U;
    }

    NVChannelInitOut ch {};
    uint32_t syncId = 0U;
    if (!nv.channelInit(vm.vmHandle, kNvEngineCe, ch) || !nv.syncObjCreate(syncId, 0ULL)) {
        std::fprintf(stderr, "[FAIL] CE: channelInit/syncObjCreate failed\n");
        return false;
    }

    uint32_t *pb = static_cast<uint32_t *>(pushCpu);
    uint32_t n = 0U;
    // Subchannel 4 -> PASCAL_DMA_COPY_B (0xC1B5)
    pb[n++] = pbIncr(4U, 0x0000U, 1U);
    pb[n++] = 0xC1B5U;

    // Pass 1: GART src -> VRAM
    pb[n++] = pbIncr(4U, 0x0400U, 4U);
    pb[n++] = static_cast<uint32_t>(kVaSrc >> 32);
    pb[n++] = static_cast<uint32_t>(kVaSrc & 0xFFFFFFFFULL);
    pb[n++] = static_cast<uint32_t>(kVaVram >> 32);
    pb[n++] = static_cast<uint32_t>(kVaVram & 0xFFFFFFFFULL);
    pb[n++] = pbIncr(4U, 0x0418U, 2U);
    pb[n++] = static_cast<uint32_t>(kCopyBytes);
    pb[n++] = 1U;
    pb[n++] = pbIncr(4U, 0x0300U, 1U);
    pb[n++] = 0x00000186U; // NON_PIPELINED | FLUSH | PITCH_SRC | PITCH_DST

    // Pass 2: VRAM -> GART dst
    pb[n++] = pbIncr(4U, 0x0400U, 4U);
    pb[n++] = static_cast<uint32_t>(kVaVram >> 32);
    pb[n++] = static_cast<uint32_t>(kVaVram & 0xFFFFFFFFULL);
    pb[n++] = static_cast<uint32_t>(kVaDst >> 32);
    pb[n++] = static_cast<uint32_t>(kVaDst & 0xFFFFFFFFULL);
    pb[n++] = pbIncr(4U, 0x0418U, 2U);
    pb[n++] = static_cast<uint32_t>(kCopyBytes);
    pb[n++] = 1U;
    pb[n++] = pbIncr(4U, 0x0300U, 1U);
    pb[n++] = 0x00000186U;

    uint64_t seq = 0ULL;
    NVSyncObjWaitOut wout {};
    if (!nv.execSingle(ch.chanHandle, kVaPush, n, syncId, 1ULL, 2000U, seq) ||
        !nv.syncObjWait(syncId, 1ULL, 2000000000ULL, wout) ||
        wout.waitStatus != 0) {
        std::fprintf(stderr, "[FAIL] CE: exec/wait failed (status=0x%x)\n", wout.waitStatus);
        return false;
    }

    bool match = (std::memcmp(srcCpu, dstCpu, kCopyBytes) == 0);
    // Also verify BAR1 CPU readback of the intermediate VRAM BO
    uint32_t bar1Sample = static_cast<volatile uint32_t *>(vramCpu)[0];
    bool bar1Ok = (bar1Sample == srcWords[0]);

    nv.channelDestroy(ch.chanHandle);
    nv.syncObjDestroy(syncId);
    nv.boUnmapAndClose(dstBo.boHandle, dstCpu);
    nv.boUnmapAndClose(vramBo.boHandle, vramCpu);
    nv.boUnmapAndClose(srcBo.boHandle, srcCpu);
    nv.boUnmapAndClose(pushBo.boHandle, pushCpu);
    nv.vmDestroy(vm.vmHandle);

    if (!match || !bar1Ok) {
        std::fprintf(stderr, "[FAIL] CE: data mismatch (dmaMatch=%d bar1Word0=0x%08x expect=0x%08x)\n",
                     match ? 1 : 0, bar1Sample, srcWords[0]);
        return false;
    }

    std::printf("[PASS] CE DMA Blit (0xC1B5): 64 KB GART->VRAM->GART + BAR1 readback verified (hwChan=%u seq=%llu)\n",
                ch.hwChanId, seq);
    return true;
}

// Test 3: PGRAPH Compute Dispatch (0xC1C0 PASCAL_COMPUTE_B, SM 6.1 SASS)
bool testComputeDispatch(NvClient &nv) {
    constexpr uint64_t kVaPush  = 0x0002000000ULL;
    constexpr uint64_t kVaProg  = 0x0002100000ULL;
    constexpr uint64_t kVaQmd   = 0x0002200000ULL;
    constexpr uint64_t kVaConst = 0x0002300000ULL;
    constexpr uint64_t kVaOut   = 0x0002400000ULL;

    NVVmInitOut vm {};
    if (!nv.vmInit(vm)) {
        std::fprintf(stderr, "[FAIL] COMPUTE: vmInit failed\n");
        return false;
    }

    NVBoNewOut pushBo {}, progBo {}, qmdBo {}, constBo {}, outBo {};
    void *pushCpu = nullptr, *progCpu = nullptr, *qmdCpu = nullptr, *constCpu = nullptr, *outCpu = nullptr;

    if (!nv.boNew(4096ULL, kNvBoFlagGart, pushBo, &pushCpu) ||
        !nv.boNew(4096ULL, kNvBoFlagGart, progBo, &progCpu) ||
        !nv.boNew(4096ULL, kNvBoFlagGart, qmdBo, &qmdCpu) ||
        !nv.boNew(4096ULL, kNvBoFlagGart, constBo, &constCpu) ||
        !nv.boNew(4096ULL, kNvBoFlagGart, outBo, &outCpu)) {
        std::fprintf(stderr, "[FAIL] COMPUTE: boNew failed\n");
        return false;
    }

    if (!nv.vmBind(vm.vmHandle, pushBo.boHandle, kVaPush, 4096ULL, false) ||
        !nv.vmBind(vm.vmHandle, progBo.boHandle, kVaProg, 4096ULL, false) ||
        !nv.vmBind(vm.vmHandle, qmdBo.boHandle, kVaQmd, 4096ULL, true) ||
        !nv.vmBind(vm.vmHandle, constBo.boHandle, kVaConst, 4096ULL, false) ||
        !nv.vmBind(vm.vmHandle, outBo.boHandle, kVaOut, 4096ULL, true)) {
        std::fprintf(stderr, "[FAIL] COMPUTE: vmBind failed\n");
        return false;
    }

    // SM 6.1 (Pascal GP108) 2-bundle SASS kernel:
    //   LDC.64 R0, c[0x0][0x20]   ; load 64-bit output VA from CB0+0x20
    //   MOV32I R2, 0x1337C0DE     ; load magic value
    //   STG.E  [R0], R2           ; store magic value to [R0:R1]
    //   EXIT                      ; terminate warp
    constexpr uint64_t kSchedSerial   = 0x001FBC00FDE007EFULL;
    constexpr uint64_t kSchedLdWait0  = 0x003FBC00FDE0070FULL; // slot0(LDC): wr_bar=0, slot2(STG): wait_bar=0x01
    uint64_t *code = static_cast<uint64_t *>(progCpu);
    code[0] = kSchedLdWait0;
    code[1] = 0xEF9500000207FF00ULL;                         // LDC.64 R0, c[0x0][0x20]
    code[2] = 0x010000000007F002ULL | (0x1337C0DEULL << 20); // MOV32I R2, 0x1337C0DE (lanes=0xF)
    code[3] = 0xEEDC200000070002ULL;                         // STG.E [R0], R2 (bit 45 = .E 64-bit addr, offset = 0)
    code[4] = kSchedSerial;
    code[5] = 0xE30000000007000FULL;                         // EXIT
    code[6] = 0x50B0000000070F00ULL;                         // NOP
    code[7] = 0x50B0000000070F00ULL;                         // NOP

    // Constant Buffer 0: store 64-bit destination VA at offset 0x20
    uint64_t *cb0 = static_cast<uint64_t *>(constCpu);
    cb0[0x20 / 8] = kVaOut;

    // Populate NVC1C0_QMDV02_01 (256 bytes = 64 DWORDs, per clc1c0qmd.h)
    uint32_t *qmd = static_cast<uint32_t *>(qmdCpu);
    std::memset(qmd, 0, 256);
    qmd[4]  = (1U << 6);                                                   // SM_GLOBAL_CACHING_ENABLE (bit 134)
    qmd[5]  = (1U << 29) | (1U << 30) | (1U << 31);                        // INVALIDATE_SHADER_DATA | INSTRUCTION | CONSTANT
    qmd[8]  = 0U;                                                          // PROGRAM_OFFSET = 0
    qmd[11] = (1U << 14) | (1U << 16);                                     // RELEASE_MEMBAR_FE_SYSMEMBAR | CWD_MEMBAR_L1_SYSMEMBAR
    qmd[12] = 1U;                                                          // CTA_RASTER_WIDTH = 1
    qmd[13] = 1U;                                                          // CTA_RASTER_HEIGHT = 1
    qmd[14] = 1U;                                                          // CTA_RASTER_DEPTH = 1
    qmd[18] = 0x21U | (1U << 16);                                          // QMDV02_01 (MAJOR=2, VER=1) | THREAD_DIM0=1
    qmd[19] = 1U | (1U << 16);                                             // THREAD_DIM1=1 | THREAD_DIM2=1
    qmd[20] = 0x01U;                                                       // CONSTANT_BUFFER_VALID(0)
    qmd[30] = (8U << 24);                                                  // REGISTER_COUNT = 8 (bits 991:984)
    qmd[31] = (0x61U << 24);                                               // SASS_VERSION = 0x61 (bits 1023:1016)
    qmd[32] = static_cast<uint32_t>(kVaConst & 0xFFFFFFFFULL);             // CONSTANT_BUFFER_ADDR_LOWER(0)
    qmd[33] = static_cast<uint32_t>((kVaConst >> 32) & 0x1FFFFULL) |       // CONSTANT_BUFFER_ADDR_UPPER(0)
              (1U << 18) |                                                 // CONSTANT_BUFFER_INVALIDATE(0)
              ((256U >> 4) << 19);                                         // CONSTANT_BUFFER_SIZE_SHIFTED4(0)

    NVChannelInitOut ch {};
    uint32_t syncId = 0U;
    if (!nv.channelInit(vm.vmHandle, kNvEngineGr, ch) || !nv.syncObjCreate(syncId, 0ULL)) {
        std::fprintf(stderr, "[FAIL] COMPUTE: channelInit/syncObjCreate failed\n");
        return false;
    }

    uint32_t *pb = static_cast<uint32_t *>(pushCpu);
    uint32_t n = 0U;
    // Bind PASCAL_B (3D) on subc 0, PASCAL_COMPUTE_B (0xC1C0) on subc 1, PASCAL_DMA_COPY_B on subc 4
    pb[n++] = pbIncr(0U, 0x0000U, 1U);
    pb[n++] = 0xC197U;
    pb[n++] = pbIncr(1U, 0x0000U, 1U);
    pb[n++] = 0xC1C0U;
    pb[n++] = pbIncr(4U, 0x0000U, 1U);
    pb[n++] = 0xC1B5U;

    // Configure SPA 6.1, program region, shared/local windows, cache invalidation, and launch QMD
    pb[n++] = pbIncr(1U, 0x0310U, 1U); // NVC1C0_SET_SPA_VERSION
    pb[n++] = 0x0601U;

    pb[n++] = pbIncr(1U, 0x1608U, 2U); // NVC1C0_SET_PROGRAM_REGION_A/B
    pb[n++] = static_cast<uint32_t>(kVaProg >> 32);
    pb[n++] = static_cast<uint32_t>(kVaProg & 0xFFFFFFFFULL);

    pb[n++] = pbIncr(1U, 0x02A0U, 2U); // NVC1C0_SET_SHADER_SHARED_MEMORY_WINDOW_A/B
    pb[n++] = 0x000000F0U;
    pb[n++] = 0x00000000U;

    pb[n++] = pbIncr(1U, 0x07B0U, 2U); // NVC1C0_SET_SHADER_LOCAL_MEMORY_WINDOW_A/B
    pb[n++] = 0x000000F1U;
    pb[n++] = 0x00000000U;

    pb[n++] = pbIncr(1U, 0x0790U, 2U); // NVC1C0_SET_SHADER_LOCAL_MEMORY_A/B
    pb[n++] = 0U;
    pb[n++] = 0U;

    pb[n++] = pbIncr(1U, 0x02E4U, 3U); // NVC1C0_SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A/B/C
    pb[n++] = 0U;
    pb[n++] = 0U;
    pb[n++] = 0x10U;

    pb[n++] = pbIncr(1U, 0x1698U, 1U); // NVC1C0_INVALIDATE_SHADER_CACHES_NO_WFI
    pb[n++] = 0x00001011U;

    pb[n++] = pbIncr(1U, 0x02B4U, 1U); // NVC1C0_SEND_PCAS_A
    pb[n++] = static_cast<uint32_t>(kVaQmd >> 8);
    pb[n++] = pbIncr(1U, 0x02BCU, 1U); // NVC1C0_SEND_SIGNALING_PCAS_B
    pb[n++] = 0x00000003U;             // SCHEDULE_TRUE (bit 1) | INVALIDATE_TRUE (bit 0)

    uint64_t seq = 0ULL;
    NVSyncObjWaitOut wout {};
    if (!nv.execSingle(ch.chanHandle, kVaPush, n, syncId, 1ULL, 2000U, seq) ||
        !nv.syncObjWait(syncId, 1ULL, 2000000000ULL, wout) ||
        wout.waitStatus != 0) {
        std::fprintf(stderr, "[FAIL] COMPUTE: exec/wait failed (status=0x%x)\n", wout.waitStatus);
        return false;
    }

    uint32_t resultWord = static_cast<volatile uint32_t *>(outCpu)[0];

    nv.channelDestroy(ch.chanHandle);
    nv.syncObjDestroy(syncId);
    nv.boUnmapAndClose(outBo.boHandle, outCpu);
    nv.boUnmapAndClose(constBo.boHandle, constCpu);
    nv.boUnmapAndClose(qmdBo.boHandle, qmdCpu);
    nv.boUnmapAndClose(progBo.boHandle, progCpu);
    nv.boUnmapAndClose(pushBo.boHandle, pushCpu);
    nv.vmDestroy(vm.vmHandle);

    if (resultWord != 0x1337C0DEU) {
        std::fprintf(stderr, "[FAIL] COMPUTE: unexpected output 0x%08x (expected 0x1337C0DE)\n", resultWord);
        return false;
    }

    std::printf("[PASS] Compute Dispatch (0xC1C0 SM 6.1): shader wrote 0x%08x (hwChan=%u seq=%llu)\n",
                resultWord, ch.hwChanId, seq);
    return true;
}

// Test 4: TDR Watchdog Timeout & Clean Recovery
bool testTdrRecovery(NvClient &nv) {
    constexpr uint64_t kVaPush    = 0x0003000000ULL;
    constexpr uint64_t kVaScratch = 0x0003100000ULL;

    NVVmInitOut vm {};
    if (!nv.vmInit(vm)) {
        std::fprintf(stderr, "[FAIL] TDR: vmInit failed\n");
        return false;
    }

    NVBoNewOut pushBo {}, scratchBo {};
    void *pushCpu = nullptr, *scratchCpu = nullptr;
    if (!nv.boNew(4096ULL, kNvBoFlagGart, pushBo, &pushCpu) ||
        !nv.boNew(4096ULL, kNvBoFlagGart, scratchBo, &scratchCpu)) {
        std::fprintf(stderr, "[FAIL] TDR: boNew failed\n");
        return false;
    }
    nv.vmBind(vm.vmHandle, pushBo.boHandle, kVaPush, 4096ULL, false);
    nv.vmBind(vm.vmHandle, scratchBo.boHandle, kVaScratch, 4096ULL, true);

    // Deliberate semaphore ACQUIRE on scratch value 0x99999999 (never written -> clean stall)
    uint32_t *pb = static_cast<uint32_t *>(pushCpu);
    uint32_t n = 0U;
    pb[n++] = pbIncr(0U, 0x0010U, 4U); // NVC06F_SEMAPHOREA
    pb[n++] = static_cast<uint32_t>(kVaScratch >> 32);
    pb[n++] = static_cast<uint32_t>(kVaScratch & 0xFFFFFFFFULL);
    pb[n++] = 0x99999999U;
    pb[n++] = 0x00000001U;             // OPERATION_ACQUIRE (stalls until value >= 0x99999999)

    NVChannelInitOut ch {};
    uint32_t syncId = 0U;
    nv.channelInit(vm.vmHandle, kNvEngineCe, ch);
    nv.syncObjCreate(syncId, 0ULL);

    uint64_t seq = 0ULL;
    NVSyncObjWaitOut wout {};
    nv.execSingle(ch.chanHandle, kVaPush, n, syncId, 1ULL, 300U, seq);
    nv.syncObjWait(syncId, 1ULL, 2000000000ULL, wout);

    nv.channelDestroy(ch.chanHandle);
    nv.syncObjDestroy(syncId);
    nv.boUnmapAndClose(scratchBo.boHandle, scratchCpu);
    nv.boUnmapAndClose(pushBo.boHandle, pushCpu);
    nv.vmDestroy(vm.vmHandle);

    if (wout.waitStatus == 0) {
        std::fprintf(stderr, "[FAIL] TDR: expected timeout error, got success\n");
        return false;
    }

    NVGetParamOut post {};
    nv.getParam(post);
    std::printf("[PASS] TDR Recovery: stalled channel recovered cleanly (waitStatus=0x%x tdrCount=%llu)\n",
                wout.waitStatus, post.tdrCount);
    return true;
}

bool dumpRegs(NvClient &nv, int argc, char **argv) {
    static const struct {
        uint32_t    addr;
        const char *name;
    } kDefaultRegs[] = {
        { 0x00002640U, "PFIFO_ENG_STAT(GR)" },
        { 0x00400700U, "PGRAPH_STATUS" },
        { 0x0040060CU, "PGRAPH_GRBUS_IDLE" },
        { 0x00137000U, "PTRIM_GPCPLL_CFG" },
        { 0x00137020U, "PTRIM_SYSPLL_CFG" },
        { 0x00137040U, "PTRIM_XBARPLL_CFG" },
        { 0x00137200U, "PTRIM_SEL_VCO" },
        { 0x00137250U, "PTRIM_GPC2CLK_OUT" },
        { 0x001373ECU, "PTRIM_GPC_PLM_0" },
        { 0x0000E000U, "PMGR_0" },
        { 0x0000E100U, "PMGR_I2C0_CFG" },
        { 0x00610018U, "PDISP_0018" },
        { 0x0061009CU, "PDISP_009C" },
        { 0x00610200U, "PDISP_CTRL" },
        { 0x00610300U, "PDISP_CORE_CTL" },
        { 0x00610380U, "PDISP_HEAD0" },
        { 0x00619F04U, "PDISP_VGA_WS_BASE" },
        { 0x0061C004U, "PDISP_SOR0" },
        { 0x0061E004U, "PDISP_SOR1" },
        { 0x00640000U, "PDISP_CHN_CTL_0" },
        { 0x00640004U, "PDISP_CHN_0004" },
    };

    if (argc > 2) {
        for (int i = 2; i < argc; ++i) {
            uint32_t addr = static_cast<uint32_t>(std::strtoul(argv[i], nullptr, 0));
            uint32_t val  = 0U;
            if (nv.regRead(addr, val)) {
                std::printf("0x%06x = 0x%08x\n", addr, val);
            } else {
                std::fprintf(stderr, "0x%06x = <ERR>\n", addr);
            }
        }
        return true;
    }

    for (const auto &r : kDefaultRegs) {
        uint32_t val = 0U;
        if (nv.regRead(r.addr, val)) {
            std::printf("%-20s (0x%06x) = 0x%08x\n", r.name, r.addr, val);
        } else {
            std::printf("%-20s (0x%06x) = <ERR>\n", r.name, r.addr);
        }
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    NvClient nv;
    if (!nv.open()) {
        return 1;
    }

    if (argc >= 2 && std::strcmp(argv[1], "--regs") == 0) {
        return dumpRegs(nv, argc, argv) ? 0 : 1;
    }

    if (!testGetParam(nv))        return 2;
    if (!testCeDmaBlit(nv))       return 3;
    if (!testComputeDispatch(nv)) return 4;
    if (!testTdrRecovery(nv))     return 5;
    if (!testCeDmaBlit(nv))       return 6; // Confirm hardware stays healthy post-TDR

    std::printf("\n=== ALL M3 VERIFICATION GATES PASSED ===\n");
    return 0;
}
