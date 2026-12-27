#include "../NVPascalUapi.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr uint32_t pbIncr(uint32_t subc, uint32_t mthd, uint32_t count) {
    return (0x1U << 29) | ((count & 0x1FFFU) << 16) | ((subc & 0x7U) << 13) | ((mthd >> 2) & 0xFFFU);
}

static bool uapiCall(io_connect_t c, uint32_t sel, const void *in, size_t inSz, void *out, size_t outSz) {
    size_t osz = outSz;
    return IOConnectCallStructMethod(c, sel, in, inSz, out, &osz) == KERN_SUCCESS;
}

static uint32_t regRead(io_connect_t c, uint32_t off) {
    uint64_t in = off, out = 0; uint32_t cnt = 1;
    if (IOConnectCallScalarMethod(c, kNvUcRegRead, &in, 1, &out, &cnt) != KERN_SUCCESS) return 0xDEAD0000U;
    return static_cast<uint32_t>(out);
}

int main() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVPascalCore"));
    io_connect_t c = IO_OBJECT_NULL;
    if (svc) { IOServiceOpen(svc, mach_task_self(), 0, &c); IOObjectRelease(svc); }
    if (!c) { fprintf(stderr, "No NVPascalCore\n"); return 1; }

    NVGetParamOut gp {};
    uapiCall(c, kNvUcGetParam, nullptr, 0, &gp, sizeof(gp));
    printf("NV_PERF_GATE chipset=0x%x vram=%llu/%llu MB irqs=%llu faults=%llu\n",
           gp.chipset, gp.vramFreeBytes >> 20, gp.vramTotalBytes >> 20, gp.irqCount, gp.faultCount);

    constexpr uint64_t kBufBytes = 16ULL << 20; // 16 MB
    constexpr int kIters = 20;

    NVVmInitOut vm {};
    NVVmInitIn vi {0ULL};
    if (!uapiCall(c, kNvUcVmInit, &vi, sizeof(vi), &vm, sizeof(vm))) return 2;

    auto mkBo = [&](uint64_t sz, uint32_t fl, uint64_t va, NVBoNewOut &bo, void **cpu) {
        NVBoNewIn bi {sz, 4096ULL, fl, 0};
        if (!uapiCall(c, kNvUcBoNew, &bi, sizeof(bi), &bo, sizeof(bo))) return false;
        if (cpu) {
            mach_vm_address_t a = 0; mach_vm_size_t l = 0;
            if (IOConnectMapMemory64(c, bo.boHandle, mach_task_self(), &a, &l, kIOMapAnywhere) != KERN_SUCCESS) return false;
            *cpu = reinterpret_cast<void *>(a);
        }
        NVVmBindIn vb {vm.vmHandle, bo.boHandle, va, 0ULL, sz, kNvVmBindOpMap | kNvVmBindWriteable, 0, {0,0,0}};
        return uapiCall(c, kNvUcVmBind, &vb, sizeof(vb), nullptr, 0);
    };

    NVBoNewOut pbBo {}, gartBo {}, vram1Bo {}, vram2Bo {};
    void *pbCpu = nullptr, *gartCpu = nullptr;
    if (!mkBo(65536ULL, kNvBoFlagGart, 0x1000000ULL, pbBo, &pbCpu) ||
        !mkBo(kBufBytes, kNvBoFlagGart, 0x2000000ULL, gartBo, &gartCpu) ||
        !mkBo(kBufBytes, kNvBoFlagVram, 0x4000000ULL, vram1Bo, nullptr) ||
        !mkBo(kBufBytes, kNvBoFlagVram, 0x6000000ULL, vram2Bo, nullptr)) {
        fprintf(stderr, "BO setup failed\n"); return 3;
    }
    memset(gartCpu, 0xA5, 4096);

    NVChannelInitOut ceCh {}, grCh {};
    NVChannelInitIn ciCe {vm.vmHandle, kNvEngineCe}, ciGr {vm.vmHandle, kNvEngineGr};
    if (!uapiCall(c, kNvUcChannelInit, &ciCe, sizeof(ciCe), &ceCh, sizeof(ceCh)) ||
        !uapiCall(c, kNvUcChannelInit, &ciGr, sizeof(ciGr), &grCh, sizeof(grCh))) {
        fprintf(stderr, "Channel init failed\n"); return 4;
    }

    uint64_t syncInit = 0; uint64_t syncId64 = 0; uint32_t cnt = 1;
    IOConnectCallScalarMethod(c, kNvUcSyncObjCreate, &syncInit, 1, &syncId64, &cnt);
    uint32_t syncId = static_cast<uint32_t>(syncId64);
    uint64_t seqCounter = 0;

    auto runCopyBench = [&](const char *label, uint64_t srcVa, uint64_t dstVa) {
        uint32_t *pb = static_cast<uint32_t *>(pbCpu);
        uint32_t n = 0;
        pb[n++] = pbIncr(4U, 0x0000U, 1U); pb[n++] = 0xC1B5U;
        pb[n++] = pbIncr(4U, 0x0400U, 4U);
        pb[n++] = static_cast<uint32_t>(srcVa >> 32);
        pb[n++] = static_cast<uint32_t>(srcVa);
        pb[n++] = static_cast<uint32_t>(dstVa >> 32);
        pb[n++] = static_cast<uint32_t>(dstVa);
        pb[n++] = pbIncr(4U, 0x0418U, 2U);
        pb[n++] = static_cast<uint32_t>(kBufBytes);
        pb[n++] = 1U;
        pb[n++] = pbIncr(4U, 0x0300U, 1U); pb[n++] = 0x00000186U;

        auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < kIters; ++it) {
            ++seqCounter;
            NVExecIn ex {};
            ex.chanHandle = ceCh.chanHandle; ex.segmentCount = 1;
            ex.segments[0] = {0x1000000ULL, n, 0};
            ex.signalSyncId = syncId; ex.signalSyncVal = seqCounter; ex.timeoutMs = 5000U;
            NVExecOut eo {};
            if (!uapiCall(c, kNvUcExec, &ex, sizeof(ex), &eo, sizeof(eo))) { fprintf(stderr, "exec fail\n"); return; }
            NVSyncObjWaitIn wi {syncId, 0, seqCounter, 5000000000ULL};
            NVSyncObjWaitOut wo {};
            uapiCall(c, kNvUcSyncObjWait, &wi, sizeof(wi), &wo, sizeof(wo));
        }
        auto t1 = std::chrono::steady_clock::now();
        double sec = std::chrono::duration<double>(t1 - t0).count();
        double totalGb = static_cast<double>(kBufBytes * kIters) / (1024.0 * 1024.0 * 1024.0);
        printf("%-18s: %.2f GB/s (%.2f ms/copy for %llu MB x %d)\n",
               label, totalGb / sec, (sec * 1000.0) / kIters, kBufBytes >> 20, kIters);
    };

    runCopyBench("CE GART->VRAM", 0x2000000ULL, 0x4000000ULL);
    runCopyBench("CE VRAM->GART", 0x4000000ULL, 0x2000000ULL);
    runCopyBench("CE VRAM->VRAM", 0x4000000ULL, 0x6000000ULL);

    // Light NOP / semaphore ping latency on GR queue (100 dispatches)
    {
        uint32_t *pb = static_cast<uint32_t *>(pbCpu);
        uint32_t n = 0;
        pb[n++] = pbIncr(1U, 0x0000U, 1U); pb[n++] = 0xC1C0U;
        pb[n++] = pbIncr(1U, 0x0110U, 1U); pb[n++] = 0U; // WAIT_FOR_IDLE NOP-safe on GR
        auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < 100; ++it) {
            ++seqCounter;
            NVExecIn ex {};
            ex.chanHandle = grCh.chanHandle; ex.segmentCount = 1;
            ex.segments[0] = {0x1000000ULL, n, 0};
            ex.signalSyncId = syncId; ex.signalSyncVal = seqCounter; ex.timeoutMs = 2000U;
            NVExecOut eo {};
            uapiCall(c, kNvUcExec, &ex, sizeof(ex), &eo, sizeof(eo));
            NVSyncObjWaitIn wi {syncId, 0, seqCounter, 2000000000ULL};
            NVSyncObjWaitOut wo {};
            uapiCall(c, kNvUcSyncObjWait, &wi, sizeof(wi), &wo, sizeof(wo));
        }
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        printf("%-18s: %.3f ms/submit (100x sync GR)\n", "GR sync latency", ms / 100.0);
    }

    // SM Compute clock benchmark (0xC1C0 QMD: serial NOP chain across 3 TPCs, verifies GPCCLK scaling)
    {
        NVBoNewOut progBo {}, qmdBo {}, constBo {}, outBo {};
        void *progCpu = nullptr, *qmdCpu = nullptr, *constCpu = nullptr, *outCpu = nullptr;
        if (mkBo(262144ULL, kNvBoFlagGart, 0x8000000ULL, progBo, &progCpu) &&
            mkBo(4096ULL,  kNvBoFlagGart, 0x8100000ULL, qmdBo,  &qmdCpu) &&
            mkBo(4096ULL,  kNvBoFlagGart, 0x8200000ULL, constBo,&constCpu) &&
            mkBo(4096ULL,  kNvBoFlagGart, 0x8300000ULL, outBo,  &outCpu)) {
            constexpr uint64_t kSchedSerial  = 0x001FBC00FDE007EFULL;
            constexpr uint64_t kSchedLdWait0 = 0x003FBC00FDE0070FULL;
            auto fillProg = [&](uint32_t nopBundles) {
                uint64_t *code = static_cast<uint64_t *>(progCpu);
                code[0] = kSchedLdWait0;
                code[1] = 0xEF9500000207FF00ULL;                         // LDC.64 R0, c[0x0][0x20]
                code[2] = 0x010000000007F002ULL | (0x1337C0DEULL << 20); // MOV32I R2, 0x1337C0DE
                code[3] = 0xEEDC200000070002ULL;                         // STG.E [R0], R2
                for (uint32_t b = 1U; b <= nopBundles; ++b) {
                    code[b * 4U + 0U] = kSchedSerial;
                    code[b * 4U + 1U] = 0x50B0000000070F00ULL;
                    code[b * 4U + 2U] = 0x50B0000000070F00ULL;
                    code[b * 4U + 3U] = 0x50B0000000070F00ULL;
                }
                uint32_t endB = nopBundles + 1U;
                code[endB * 4U + 0U] = kSchedSerial;
                code[endB * 4U + 1U] = 0xE30000000007000FULL; // EXIT
                code[endB * 4U + 2U] = 0x50B0000000070F00ULL;
                code[endB * 4U + 3U] = 0x50B0000000070F00ULL;
            };
            fillProg(1536U);

            static_cast<uint64_t *>(constCpu)[0x20 / 8] = 0x8300000ULL;
            uint32_t *qmd = static_cast<uint32_t *>(qmdCpu);
            std::memset(qmd, 0, 256);
            qmd[4]  = (1U << 6);
            qmd[5]  = (1U << 29) | (1U << 30) | (1U << 31);
            qmd[11] = (1U << 14) | (1U << 16);
            qmd[12] = 64U; // 64 * 16 = 1024 CTAs
            qmd[13] = 16U;
            qmd[14] = 1U;
            qmd[18] = 0x21U | (1U << 16);
            qmd[19] = 1U | (1U << 16);
            qmd[20] = 0x01U;
            qmd[30] = (8U << 24);
            qmd[31] = (0x61U << 24);
            qmd[32] = 0x08200000U;
            qmd[33] = (1U << 18) | ((256U >> 4) << 19);

            uint32_t *pb = static_cast<uint32_t *>(pbCpu);
            uint32_t n = 0;
            pb[n++] = pbIncr(1U, 0x0000U, 1U); pb[n++] = 0xC1C0U;
            pb[n++] = pbIncr(1U, 0x0310U, 1U); pb[n++] = 0x0601U;
            pb[n++] = pbIncr(1U, 0x1608U, 2U); pb[n++] = 0U; pb[n++] = 0x08000000U;
            pb[n++] = pbIncr(1U, 0x02A0U, 2U); pb[n++] = 0x000000F0U; pb[n++] = 0U;
            pb[n++] = pbIncr(1U, 0x07B0U, 2U); pb[n++] = 0x000000F1U; pb[n++] = 0U;
            pb[n++] = pbIncr(1U, 0x0790U, 2U); pb[n++] = 0U; pb[n++] = 0U;
            pb[n++] = pbIncr(1U, 0x02E4U, 3U); pb[n++] = 0U; pb[n++] = 0U; pb[n++] = 0x10U;
            pb[n++] = pbIncr(1U, 0x1698U, 1U); pb[n++] = 0x00001011U;
            pb[n++] = pbIncr(1U, 0x02B4U, 1U); pb[n++] = static_cast<uint32_t>(0x08100000ULL >> 8);
            pb[n++] = pbIncr(1U, 0x02BCU, 1U); pb[n++] = 0x00000003U;

            auto mkSlot = [](uint32_t delay, uint32_t wrBar, uint32_t rdBar, uint32_t waitMask) -> uint64_t {
                return static_cast<uint64_t>(delay & 0xFU) |
                       (static_cast<uint64_t>(wrBar & 0x7U) << 5) |
                       (static_cast<uint64_t>(rdBar & 0x7U) << 8) |
                       (static_cast<uint64_t>(waitMask & 0x3FU) << 11);
            };
            auto mkSched = [&](uint64_t s0, uint64_t s1, uint64_t s2) -> uint64_t {
                return s0 | (s1 << 21) | (s2 << 42);
            };
            auto runDispatch = [&](uint32_t cx, uint32_t cy, uint32_t thrX, uint32_t regCount, uint32_t expectedOut) -> bool {
                std::memset(qmd, 0, 256);
                qmd[4]  = (1U << 6);
                qmd[5]  = (1U << 29) | (1U << 30) | (1U << 31);
                qmd[11] = (1U << 14) | (1U << 16);
                qmd[12] = cx;
                qmd[13] = cy;
                qmd[14] = 1U;
                qmd[18] = 0x21U | (thrX << 16);
                qmd[19] = 1U | (1U << 16);
                qmd[20] = 0x01U;
                qmd[30] = (regCount << 24);
                qmd[31] = (0x61U << 24);
                qmd[32] = 0x08200000U;
                qmd[33] = (1U << 18) | ((256U >> 4) << 19);
                *static_cast<volatile uint32_t *>(outCpu) = 0U;
                static_cast<volatile uint32_t *>(outCpu)[1] = 0U;
                __asm__ volatile("sfence" ::: "memory");
                ++seqCounter;
                NVExecIn ex {};
                ex.chanHandle = grCh.chanHandle; ex.segmentCount = 1;
                ex.segments[0] = {0x1000000ULL, n, 0};
                ex.signalSyncId = syncId; ex.signalSyncVal = seqCounter; ex.timeoutMs = 5000U;
                NVExecOut eo {};
                if (!uapiCall(c, kNvUcExec, &ex, sizeof(ex), &eo, sizeof(eo))) return false;
                NVSyncObjWaitIn wi {syncId, 0, seqCounter, 5000000000ULL};
                NVSyncObjWaitOut wo {};
                uapiCall(c, kNvUcSyncObjWait, &wi, sizeof(wi), &wo, sizeof(wo));
                uint32_t got = *static_cast<volatile uint32_t *>(outCpu);
                bool okOut = (wo.waitStatus == 0 && got == expectedOut);
                if (!okOut) {
                    NVGetParamOut gpNow {};
                    uapiCall(c, kNvUcGetParam, nullptr, 0, &gpNow, sizeof(gpNow));
                    fprintf(stderr, "  [dispatch fail] waitStatus=0x%x out=0x%x (expected=0x%x) faults=%llu\n",
                            wo.waitStatus, got, expectedOut, gpNow.faultCount);
                }
                return okOut;
            };
            auto fillAluLoopProg = [&]() {
                uint64_t *code = static_cast<uint64_t *>(progCpu);
                // Group 0 (0x00): load outVa (R0:R1), loopIters (R4), init R2 = 0
                code[0]  = mkSched(mkSlot(15, 0, 7, 0), mkSlot(15, 1, 7, 0), mkSlot(1, 7, 7, 0));
                code[1]  = 0xEF9500000207FF00ULL; // LDC.64 R0, c[0x0][0x20]
                code[2]  = 0xEF9400000287FF04ULL; // LDC.U32 R4, c[0x0][0x28]
                code[3]  = 0x5C1000000FF7FF02ULL; // IADD R2, RZ, RZ
                // Group 1 (0x20): wait barriers 0|1, init R3/R5, snapshot SR_CLOCKLO -> R7 (wrBar=2)
                code[4]  = mkSched(mkSlot(1, 7, 7, 0x3), mkSlot(1, 7, 7, 0), mkSlot(15, 2, 7, 0));
                code[5]  = 0x5C1000000FF7FF03ULL; // IADD R3, RZ, RZ
                code[6]  = 0x5C1000000FF7FF05ULL; // IADD R5, RZ, RZ
                code[7]  = 0xF0C8000005070007ULL; // S2R R7, SR_CLOCKLO
                // Group 2 (0x40, loop target IP = 0x48): 3 independent ALU increments (wait bar2 on iter 0)
                code[8]  = mkSched(mkSlot(6, 7, 7, 0x4), mkSlot(6, 7, 7, 0), mkSlot(6, 7, 7, 0));
                code[9]  = 0x3810000000170303ULL; // IADD R3, R3, 1
                code[10] = 0x3810000000170505ULL; // IADD R5, R5, 1
                code[11] = 0x3810000000170606ULL; // IADD R6, R6, 1
                // Group 3 (0x60): accum combine, R2 += 1, P0 = (R2 < R4)
                code[12] = mkSched(mkSlot(6, 7, 7, 0), mkSlot(6, 7, 7, 0), mkSlot(13, 7, 7, 0));
                code[13] = 0x5C10000000570303ULL; // IADD R3, R3, R5
                code[14] = 0x3810000000170202ULL; // IADD R2, R2, 1
                code[15] = 0x5B62038000470207ULL; // ISETP.LT.U32.AND P0, PT, R2, R4, PT
                // Group 4 (0x80): @P0 BRA 0x48 (rel -72 = 0xFFFFB8), S2R R8 SR_CLOCKLO (wrBar=2), STG.E [R0], R2
                code[16] = mkSched(mkSlot(13, 7, 7, 0), mkSlot(15, 2, 7, 0), mkSlot(15, 7, 7, 0));
                code[17] = 0xE2400FFFFB80000FULL; // @P0 BRA 0x48
                code[18] = 0xF0C8000005070008ULL; // S2R R8, SR_CLOCKLO
                code[19] = 0xEEDC200000070002ULL; // STG.E [R0], R2
                // Group 5 (0xA0): wait bar2 (R8), R7 = R8 - R7, STG.E [R0+4], R7
                code[20] = mkSched(mkSlot(6, 7, 7, 0x4), mkSlot(15, 7, 7, 0), mkSlot(1, 7, 7, 0));
                code[21] = 0x5C11000000770807ULL; // IADD R7, R8, -R7
                code[22] = 0xEEDC200000470007ULL; // STG.E [R0 + 4], R7
                code[23] = 0x50B0000000070F00ULL; // NOP
                // Group 6 (0xC0): EXIT, NOP, NOP
                code[24] = 0x001FBC00FDE007EFULL; // EXIT (serial, wr/rd=none)
                code[25] = 0xE30000000007000FULL; // EXIT
                code[26] = 0x50B0000000070F00ULL; // NOP
                code[27] = 0x50B0000000070F00ULL; // NOP
            };
            auto fillVramReadProg = [&]() {
                uint64_t *code = static_cast<uint64_t *>(progCpu);
                // Group 0 (0x00): R4 = CTAID_X, R5 = TID_X, R6:R7 = vramSrcVa
                code[0]  = mkSched(mkSlot(15, 0, 7, 0), mkSlot(15, 1, 7, 0), mkSlot(15, 2, 7, 0));
                code[1]  = 0xF0C8000002570004ULL; // S2R R4, SR_CTAID_X
                code[2]  = 0xF0C8000002170005ULL; // S2R R5, SR_TID_X
                code[3]  = 0xEF9500000307FF06ULL; // LDC.64 R6, c[0x0][0x30]
                // Group 1 (0x20): R8 = (R4 << 8) + R5 (globalTid), R4 = R8 << 4 (16 B/thread)
                code[4]  = mkSched(mkSlot(6, 7, 7, 0x1), mkSlot(6, 7, 7, 0x2), mkSlot(6, 7, 7, 0));
                code[5]  = 0x3848000000870408ULL; // SHL R8, R4, 8
                code[6]  = 0x5C10000000570808ULL; // IADD R8, R8, R5
                code[7]  = 0x3848000000470804ULL; // SHL R4, R8, 4
                // Group 2 (0x40): R4:R5 = vramSrcVa + globalTid*16, R12 = passes
                code[8]  = mkSched(mkSlot(6, 7, 7, 0x4), mkSlot(6, 7, 7, 0), mkSlot(15, 0, 7, 0));
                code[9]  = (0x5C10ULL << 48) | (1ULL << 47) | (6ULL << 20) | (7ULL << 16) | (4ULL << 8) | 4ULL; // IADD.CC R4, R4, R6
                code[10] = (0x5C10ULL << 48) | (1ULL << 43) | (7ULL << 20) | (7ULL << 16) | (0xFFULL << 8) | 5ULL; // IADD.X R5, RZ, R7
                code[11] = 0xEF9400000387FF0CULL; // LDC.U32 R12, c[0x0][0x38]
                // Group 3 (0x60): R2 = 0, R13 = 0, R0:R1 = outVa
                code[12] = mkSched(mkSlot(1, 7, 7, 0), mkSlot(1, 7, 7, 0), mkSlot(15, 1, 7, 0));
                code[13] = 0x5C1000000FF7FF02ULL; // IADD R2, RZ, RZ
                code[14] = 0x5C1000000FF7FF0DULL; // IADD R13, RZ, RZ
                code[15] = 0xEF9500000207FF00ULL; // LDC.64 R0, c[0x0][0x20]
                // Group 4 (0x80, loop target IP = 0x88): LDG.E.128.CG R16, [R4], wait wrBar=2 in Group 5 before mutating R4:R5
                code[16] = mkSched(mkSlot(15, 2, 7, 0x3), mkSlot(6, 7, 7, 0), mkSlot(6, 7, 7, 0));
                code[17] = 0xEED6600000070410ULL; // LDG.E.128.CG R16, [R4]
                code[18] = 0x50B0000000070F00ULL; // NOP
                code[19] = 0x50B0000000070F00ULL; // NOP
                // Group 5 (0xA0): wait LDG bar2, R4:R5 += 1 MB, R2 += 1
                code[20] = mkSched(mkSlot(6, 7, 7, 0x4), mkSlot(6, 7, 7, 0), mkSlot(6, 7, 7, 0));
                code[21] = (0x1C00ULL << 48) | (1ULL << 52) | (0x100000ULL << 20) | (7ULL << 16) | (4ULL << 8) | 4ULL; // IADD32I.CC R4, R4, 0x100000
                code[22] = (0x5C10ULL << 48) | (1ULL << 43) | (0xFFULL << 20) | (7ULL << 16) | (5ULL << 8) | 5ULL; // IADD.X R5, R5, RZ
                code[23] = 0x3810000000170202ULL; // IADD R2, R2, 1
                // Group 6 (0xC0): R13 += R16, P0 = (R2 < R12), @P0 BRA 0x88 (next IP 0xE0, rel -88 = 0xFFFFA8)
                code[24] = mkSched(mkSlot(6, 7, 7, 0), mkSlot(13, 7, 7, 0), mkSlot(13, 7, 7, 0));
                code[25] = 0x5C10000001070D0DULL; // IADD R13, R13, R16
                code[26] = 0x5B62038000C70207ULL; // ISETP.LT.U32.AND P0, PT, R2, R12, PT
                code[27] = 0xE2400FFFFA80000FULL; // @P0 BRA 0x88
                // Group 7 (0xE0): P1 = (R8 == 0), @P1 MOV32I R14, 0x1337C0DE, @P1 STG.E [R0], R14
                code[28] = mkSched(mkSlot(13, 7, 7, 0), mkSlot(6, 7, 7, 0), mkSlot(15, 7, 7, 0));
                code[29] = 0x5B6403800FF7080FULL; // ISETP.EQ.U32.AND P1, PT, R8, RZ, PT
                code[30] = 0x010000000001F00EULL | (0x1337C0DEULL << 20); // @P1 MOV32I R14, 0x1337C0DE
                code[31] = 0xEEDC20000001000EULL; // @P1 STG.E [R0], R14
                // Group 8 (0x100): EXIT, NOP, NOP
                code[32] = 0x001FBC00FDE007EFULL;
                code[33] = 0xE30000000007000FULL; // EXIT
                code[34] = 0x50B0000000070F00ULL; // NOP
                code[35] = 0x50B0000000070F00ULL; // NOP
            };

            // 1. Icache-resident ALU loop bench (32 CTAs x 64 threads, 4k vs 16k iters)
            uint32_t *cb32 = static_cast<uint32_t *>(constCpu);
            constexpr uint32_t kLoop1x = 4000U;
            constexpr uint32_t kLoop4x = 16000U;
            cb32[0x28 / 4] = kLoop1x;
            fillAluLoopProg();
            __asm__ volatile("sfence" ::: "memory");
            bool aluOk = runDispatch(32U, 1U, 64U, 16U, kLoop1x);
            auto tAlu0 = std::chrono::steady_clock::now();
            for (int it = 0; it < 5 && aluOk; ++it) aluOk = runDispatch(32U, 1U, 64U, 16U, kLoop1x);
            auto tAlu1 = std::chrono::steady_clock::now();
            cb32[0x28 / 4] = kLoop4x;
            __asm__ volatile("sfence" ::: "memory");
            aluOk = aluOk && runDispatch(32U, 1U, 64U, 16U, kLoop4x);
            auto tAlu2 = std::chrono::steady_clock::now();
            for (int it = 0; it < 5 && aluOk; ++it) aluOk = aluOk && runDispatch(32U, 1U, 64U, 16U, kLoop4x);
            auto tAlu3 = std::chrono::steady_clock::now();
            double alu1xMs = std::chrono::duration<double, std::milli>(tAlu1 - tAlu0).count() / 5.0;
            double alu4xMs = std::chrono::duration<double, std::milli>(tAlu3 - tAlu2).count() / 5.0;
            printf("%-18s: 4k=%.2f ms, 16k=%.2f ms (ratio=%.2fx, ok=%d)\n",
                   "SM ALU loop", alu1xMs, alu4xMs, (alu1xMs > 0.0) ? (alu4xMs / alu1xMs) : 0.0, aluOk ? 1 : 0);

            // 1b. Direct SR_CLOCKLO cycle-counter vs wall-clock SM MHz probe (1 CTA x 1 thread, 100k vs 400k iters)
            if (aluOk) {
                volatile uint32_t *out32 = static_cast<volatile uint32_t *>(outCpu);
                cb32[0x28 / 4] = 100000U;
                __asm__ volatile("sfence" ::: "memory");
                bool ckOk = runDispatch(1U, 1U, 1U, 16U, 100000U);
                auto tCk0 = std::chrono::steady_clock::now();
                ckOk = ckOk && runDispatch(1U, 1U, 1U, 16U, 100000U);
                auto tCk1 = std::chrono::steady_clock::now();
                uint32_t cycA = out32[1];
                cb32[0x28 / 4] = 400000U;
                __asm__ volatile("sfence" ::: "memory");
                ckOk = ckOk && runDispatch(1U, 1U, 1U, 16U, 400000U);
                auto tCk2 = std::chrono::steady_clock::now();
                ckOk = ckOk && runDispatch(1U, 1U, 1U, 16U, 400000U);
                auto tCk3 = std::chrono::steady_clock::now();
                uint32_t cycB = out32[1];
                double msA = std::chrono::duration<double, std::milli>(tCk1 - tCk0).count();
                double msB = std::chrono::duration<double, std::milli>(tCk3 - tCk2).count();
                double dCyc = static_cast<double>(cycB - cycA);
                double dUs  = (msB - msA) * 1000.0;
                printf("%-18s: 100k=%u cyc (%.2f ms), 400k=%u cyc (%.2f ms) => %.1f MHz (ok=%d)\n",
                       "SM CLOCKLO MHz", cycA, msA, cycB, msB, (dUs > 0.0) ? (dCyc / dUs) : 0.0, ckOk ? 1 : 0);
            }

            // 2. VRAM read-bandwidth kernel (256 CTAs x 256 threads x 16 B x 16 passes = 16 MB/dispatch x 20)
            static_cast<uint64_t *>(constCpu)[0x30 / 8] = 0x4000000ULL;
            cb32[0x38 / 4] = 16U;
            fillVramReadProg();
            __asm__ volatile("sfence" ::: "memory");
            bool vramOk = runDispatch(256U, 1U, 256U, 24U, 0x1337C0DEU);
            auto tVr0 = std::chrono::steady_clock::now();
            for (int it = 0; it < kIters && vramOk; ++it) vramOk = runDispatch(256U, 1U, 256U, 24U, 0x1337C0DEU);
            auto tVr1 = std::chrono::steady_clock::now();
            double vramSec = std::chrono::duration<double>(tVr1 - tVr0).count();
            double vramGb = static_cast<double>((16ULL << 20) * kIters) / (1024.0 * 1024.0 * 1024.0);
            printf("%-18s: %.2f GB/s (%.2f ms/16MB, ok=%d)\n",
                   "VRAM read BW", (vramSec > 0.0) ? (vramGb / vramSec) : 0.0, (vramSec * 1000.0) / kIters, vramOk ? 1 : 0);

            // 3. Existing straight-line NOP bench (labeled explicitly as icache-overflow fetch+NOP)
            fillProg(1536U);
            bool ok = runDispatch(1U, 1U, 1U, 8U, 0x1337C0DEU);
            auto tA = std::chrono::steady_clock::now();
            for (int it = 0; it < 10 && ok; ++it) ok = runDispatch(1U, 1U, 1U, 8U, 0x1337C0DEU);
            auto tB = std::chrono::steady_clock::now();
            for (int it = 0; it < 10 && ok; ++it) ok = runDispatch(64U, 16U, 1U, 8U, 0x1337C0DEU);
            auto tC = std::chrono::steady_clock::now();
            double ms1 = std::chrono::duration<double, std::milli>(tB - tA).count() / 10.0;
            double msN = std::chrono::duration<double, std::milli>(tC - tB).count() / 10.0;
            fillProg(6144U);
            if (ok) ok = runDispatch(1U, 1U, 1U, 8U, 0x1337C0DEU);
            auto tD = std::chrono::steady_clock::now();
            for (int it = 0; it < 5 && ok; ++it) ok = runDispatch(64U, 16U, 1U, 8U, 0x1337C0DEU);
            auto tE = std::chrono::steady_clock::now();
            double ms4x = std::chrono::duration<double, std::milli>(tE - tD).count() / 5.0;
            printf("%-18s: 1-CTA=%.2f ms, 1024-CTA=%.2f ms, 4xNOP=%.2f ms (ok=%d)\n",
                   "SM fetch+NOP bench", ms1, msN, ms4x, ok ? 1 : 0);
        }
    }

    printf("REGS: GPCPLL=0x%08x XBARPLL=0x%08x SYSPLL=0x%08x LTCPLL=0x%08x ALT_LDIV=[0x%08x,0x%08x,0x%08x] MPLL=0x%08x REFMPLL=0x%08x\n",
           regRead(c, 0x137000), regRead(c, 0x137020), regRead(c, 0x137040), regRead(c, 0x1370e0),
           regRead(c, 0x137140), regRead(c, 0x137144), regRead(c, 0x137148),
           regRead(c, 0x132000), regRead(c, 0x132020));

    IOServiceClose(c);
    return 0;
}
