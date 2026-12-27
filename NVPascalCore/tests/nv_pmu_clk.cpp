#include "../NVPascalUapi.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static io_connect_t openPascalCore() {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("NVPascalCore"));
    io_connect_t conn = IO_OBJECT_NULL;
    if (svc) {
        IOServiceOpen(svc, mach_task_self(), 0, &conn);
        IOObjectRelease(svc);
    }
    return conn;
}

static bool pmuRpc(io_connect_t conn, uint8_t unit, uint8_t fn,
                   const void *inPayload, uint16_t payloadSz,
                   uint16_t scratchSz, NVPmuRpcOut &out) {
    NVPmuRpcIn in {};
    in.unitId      = unit;
    in.functionId  = fn;
    in.rpcFlags    = 0x01U;
    in.payloadSize = payloadSz;
    in.scratchSize = scratchSz;
    if (inPayload && payloadSz > 0U && payloadSz <= NVPmuRpcIn::kMaxRpcBytes) {
        memcpy(in.payload, inPayload, payloadSz);
    }
    size_t outSz = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(
        conn, kNvUcPmuRpc, &in, sizeof(in), &out, &outSz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "kNvUcPmuRpc kr=0x%x\n", kr);
        return false;
    }
    return out.rpcOk != 0U;
}

static bool pmuCmd(io_connect_t conn, const uint8_t *cmdBuf, uint8_t cmdSize,
                   uint8_t dmemPatchOff, const void *dmemIn, uint16_t dmemInLen,
                   uint16_t dmemOutLen, uint16_t dmemAllocLen, NVPmuCmdOut &out) {
    NVPmuCmdIn in {};
    in.cmdSize      = cmdSize;
    in.dmemPatchOff = dmemPatchOff;
    in.dmemInLen    = dmemInLen;
    in.dmemOutLen   = dmemOutLen;
    in.dmemAllocLen = dmemAllocLen;
    if (cmdBuf && cmdSize <= NVPmuCmdIn::kMaxCmdBytes) {
        memcpy(in.cmd, cmdBuf, cmdSize);
    }
    if (dmemIn && dmemInLen > 0U && dmemInLen <= NVPmuCmdIn::kMaxDmemBytes) {
        memcpy(in.dmemIn, dmemIn, dmemInLen);
    }
    size_t outSz = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(
        conn, kNvUcPmuCmd, &in, sizeof(in), &out, &outSz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "kNvUcPmuCmd kr=0x%x\n", kr);
        return false;
    }
    return out.ok != 0U;
}

static bool ssRw(io_connect_t conn, uint32_t offset, void *buf, uint32_t len, bool write) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    uint32_t done = 0U;
    while (done < len) {
        uint32_t chunk = len - done;
        if (chunk > NVSuperSurfRwIn::kMaxChunk) {
            chunk = NVSuperSurfRwIn::kMaxChunk;
        }
        NVSuperSurfRwIn in {};
        in.offset = offset + done;
        in.length = chunk;
        in.write  = write ? 1U : 0U;
        if (write) {
            memcpy(in.data, p + done, chunk);
        }
        NVSuperSurfRwOut out {};
        size_t outSz = sizeof(out);
        kern_return_t kr = IOConnectCallStructMethod(
            conn, kNvUcSuperSurfRw, &in, sizeof(in), &out, &outSz);
        if (kr != KERN_SUCCESS || out.bytesDone == 0U) {
            fprintf(stderr, "kNvUcSuperSurfRw off=0x%x kr=0x%x\n", offset + done, kr);
            return false;
        }
        if (!write) {
            memcpy(p + done, out.data, out.bytesDone);
        }
        done += out.bytesDone;
    }
    return true;
}

static bool dumpVbios(io_connect_t conn, const char *outPath) {
    std::vector<uint8_t> rom;
    uint32_t offset = 0U;
    uint32_t total  = 0U;
    do {
        NVVbiosReadIn  in {offset, NVVbiosReadOut::kMaxChunk};
        NVVbiosReadOut out {};
        size_t         outSz = sizeof(out);
        kern_return_t  kr    = IOConnectCallStructMethod(
            conn, kNvUcVbiosRead, &in, sizeof(in), &out, &outSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "kNvUcVbiosRead failed kr=0x%x\n", kr);
            return false;
        }
        total = out.totalSize;
        if (out.bytesRead == 0U) {
            break;
        }
        rom.insert(rom.end(), out.data, out.data + out.bytesRead);
        offset += out.bytesRead;
    } while (offset < total);

    FILE *fp = fopen(outPath, "wb");
    if (!fp) {
        fprintf(stderr, "fopen(%s) failed\n", outPath);
        return false;
    }
    fwrite(rom.data(), 1, rom.size(), fp);
    fclose(fp);
    printf("Saved %zu / %u bytes VBIOS to %s\n", rom.size(), total, outPath);
    return !rom.empty();
}

int main(int argc, char **argv) {
    io_connect_t conn = openPascalCore();
    if (!conn) {
        fprintf(stderr, "Failed to open NVPascalCore\n");
        return 1;
    }

    if (argc >= 3 && strcmp(argv[1], "--dump-vbios") == 0) {
        bool ok = dumpVbios(conn, argv[2]);
        IOServiceClose(conn);
        return ok ? 0 : 2;
    }

    if (argc >= 3 && strcmp(argv[1], "--reg") == 0) {
        auto regRead = [&](uint32_t off) -> uint32_t {
            uint64_t in = off, outVal = 0ULL;
            uint32_t cnt = 1U;
            if (IOConnectCallScalarMethod(conn, kNvUcRegRead, &in, 1U, &outVal, &cnt) != KERN_SUCCESS || cnt < 1U) {
                return 0xDEAD0000U;
            }
            return static_cast<uint32_t>(outVal);
        };
        for (int i = 2; i < argc; ++i) {
            uint32_t base = static_cast<uint32_t>(strtoul(argv[i], nullptr, 0));
            uint32_t count = 1U;
            if (const char *colon = strchr(argv[i], ':')) {
                count = static_cast<uint32_t>(strtoul(colon + 1, nullptr, 0));
            }
            for (uint32_t k = 0U; k < count; ++k) {
                uint32_t addr = base + k * 4U;
                printf("0x%06x = 0x%08x\n", addr, regRead(addr));
            }
        }
        IOServiceClose(conn);
        return 0;
    }

    if (argc >= 3 && strcmp(argv[1], "--nafll-set") == 0) {
        uint32_t mhz = static_cast<uint32_t>(strtoul(argv[2], nullptr, 0));
        uint32_t uv  = (argc >= 4) ? static_cast<uint32_t>(strtoul(argv[3], nullptr, 0)) : 950000U;
        uint8_t cmd[NVPmuCmdIn::kMaxCmdBytes] {};
        cmd[0] = 0x0DU; cmd[1] = 0x30U; cmd[2] = 0x01U; cmd[4] = 0x01U;
        uint16_t dmemSz = 0x110U;
        memcpy(cmd + 8U, &dmemSz, 2);
        uint8_t nafllSet[0x110U] {};
        nafllSet[0] = 0x00U; nafllSet[8] = 0x01U;
        uint32_t dom = 1U, khz = mhz * 1000U;
        memcpy(nafllSet + 0x0CU, &dom, 4);
        memcpy(nafllSet + 0x10U, &khz, 4);
        nafllSet[0x1DU] = 0x02U;
        nafllSet[0xFCU] = 0x01U;
        memcpy(nafllSet + 0x104U, &uv, 4);
        NVPmuCmdOut out {};
        bool ok = pmuCmd(conn, cmd, 0x30U, 0x0CU, nafllSet, sizeof(nafllSet), 0U, sizeof(nafllSet), out);
        uint64_t in = 0x132A58U, outVal = 0ULL; uint32_t cnt = 1U;
        IOConnectCallScalarMethod(conn, kNvUcRegRead, &in, 1U, &outVal, &cnt);
        printf("NAFLL_SET(%u MHz, %u uV): ok=%d w0=0x%08x swfreq(0x132a58)=0x%08llx\n",
               mhz, uv, ok ? 1 : 0, *reinterpret_cast<uint32_t *>(out.dmemOut), outVal);
        IOServiceClose(conn);
        return ok ? 0 : 6;
    }

    if (argc >= 4 && strcmp(argv[1], "--ss-peek") == 0) {
        uint32_t off = static_cast<uint32_t>(strtoul(argv[2], nullptr, 0));
        uint32_t len = static_cast<uint32_t>(strtoul(argv[3], nullptr, 0));
        std::vector<uint32_t> words((len + 3U) / 4U, 0U);
        if (!ssRw(conn, off, words.data(), static_cast<uint32_t>(words.size() * 4U), false)) {
            IOServiceClose(conn);
            return 2;
        }
        for (size_t i = 0; i < words.size(); i += 4) {
            printf("SS+0x%05x: %08x %08x %08x %08x\n",
                   off + static_cast<uint32_t>(i * 4U),
                   words[i],
                   (i + 1 < words.size()) ? words[i + 1] : 0U,
                   (i + 2 < words.size()) ? words[i + 2] : 0U,
                   (i + 3 < words.size()) ? words[i + 3] : 0U);
        }
        IOServiceClose(conn);
        return 0;
    }

    if (argc >= 2 && strcmp(argv[1], "--unlock") == 0) {
        const char *romArg = (argc >= 3) ? argv[2] : nullptr;

        auto rd16 = [](const uint8_t *p) -> uint16_t {
            uint16_t v = 0;
            memcpy(&v, p, 2);
            return v;
        };
        auto rd32 = [](const uint8_t *p) -> uint32_t {
            uint32_t v = 0;
            memcpy(&v, p, 4);
            return v;
        };
        auto wr16 = [](uint8_t *p, uint16_t v) { memcpy(p, &v, 2); };
        auto wr32 = [](uint8_t *p, uint32_t v) { memcpy(p, &v, 4); };

        // 1. Acquire VBIOS (from file argument if given, else live kNvUcVbiosRead).
        static constexpr uint32_t kMaxRomBytes = 512U * 1024U;
        uint8_t *rom = static_cast<uint8_t *>(calloc(1U, kMaxRomBytes));
        uint32_t romLen = 0U;
        if (!rom) {
            fprintf(stderr, "unlock: OOM allocating VBIOS buffer\n");
            IOServiceClose(conn);
            return 2;
        }
        if (romArg != nullptr) {
            FILE *fp = fopen(romArg, "rb");
            if (!fp) {
                fprintf(stderr, "unlock: cannot open VBIOS file %s\n", romArg);
                free(rom);
                IOServiceClose(conn);
                return 2;
            }
            romLen = static_cast<uint32_t>(fread(rom, 1U, kMaxRomBytes, fp));
            fclose(fp);
        } else {
            uint32_t off = 0U;
            while (off < kMaxRomBytes) {
                NVVbiosReadIn vin {};
                NVVbiosReadOut vout {};
                vin.offset = off;
                vin.length = NVVbiosReadOut::kMaxChunk;
                size_t outSz = sizeof(vout);
                kern_return_t kr = IOConnectCallStructMethod(
                    conn, kNvUcVbiosRead, &vin, sizeof(vin), &vout, &outSz);
                if (kr != KERN_SUCCESS || vout.bytesRead == 0U) {
                    fprintf(stderr, "unlock: kNvUcVbiosRead failed at 0x%x kr=0x%x\n", off, kr);
                    free(rom);
                    IOServiceClose(conn);
                    return 2;
                }
                uint32_t cp = vout.bytesRead;
                if (off + cp > kMaxRomBytes) cp = kMaxRomBytes - off;
                memcpy(rom + off, vout.data, cp);
                off += cp;
                romLen = off;
                if (vout.totalSize > 0U && off >= vout.totalSize) break;
                if (off >= kMaxRomBytes) break;
            }
        }
        printf("[unlock] VBIOS loaded: %u bytes (%s)\n", romLen, romArg ? romArg : "kNvUcVbiosRead");

        // 2. Parse PCI Expansion ROM layout & BIT header.
        uint32_t rom0End = 0xEC00U;
        uint32_t efiLen  = 0x10800U;
        if (romLen >= 0x40U && rom[0] == 0x55U && rom[1] == 0xAAU) {
            uint32_t cur = 0U;
            uint32_t detectedRom0 = 0U;
            uint32_t detectedEfi  = 0U;
            for (int seg = 0; seg < 8 && cur + 0x20U <= romLen; ++seg) {
                if (rom[cur] != 0x55U || rom[cur + 1] != 0xAAU) break;
                uint16_t pcirOff = rd16(rom + cur + 0x18U);
                if (cur + pcirOff + 0x18U > romLen) break;
                const uint8_t *pcir = rom + cur + pcirOff;
                if (pcir[0] != 'P' || pcir[1] != 'C' || pcir[2] != 'I' || pcir[3] != 'R') break;
                uint32_t imgBytes = static_cast<uint32_t>(rd16(pcir + 0x10U)) * 512U;
                uint8_t  codeType = pcir[0x14U];
                uint8_t  lastInd  = pcir[0x15U];
                if (codeType == 0x00U && detectedRom0 == 0U) {
                    detectedRom0 = imgBytes;
                } else if (codeType == 0x03U && detectedEfi == 0U) {
                    detectedEfi = imgBytes;
                }
                if (imgBytes == 0U || (lastInd & 0x80U) != 0U) break;
                cur += imgBytes;
            }
            if (detectedRom0 > 0U && detectedEfi > 0U) {
                rom0End = detectedRom0;
                efiLen  = detectedEfi;
            }
        }
        auto vbPtr = [&](uint32_t raw) -> uint32_t {
            if (raw == 0U) return 0U;
            return (raw >= rom0End) ? (raw + efiLen) : raw;
        };

        uint32_t bitOff = 0U;
        for (uint32_t o = 0U; o + 16U < romLen && o < 0x4000U; ++o) {
            if (rom[o] == 0xFFU && rom[o + 1U] == 0xB8U &&
                rom[o + 2U] == 'B' && rom[o + 3U] == 'I' &&
                rom[o + 4U] == 'T' && rom[o + 5U] == 0x00U) {
                bitOff = o;
                break;
            }
        }
        if (bitOff == 0U) {
            fprintf(stderr, "unlock: BIT header not found in VBIOS\n");
            free(rom);
            IOServiceClose(conn);
            return 2;
        }
        uint8_t bitHdrSz = rom[bitOff + 8U];
        uint8_t bitTokSz = rom[bitOff + 9U];
        uint8_t bitCnt   = rom[bitOff + 10U];
        uint16_t bitCOff = 0U, bitCSz = 0U;
        uint16_t bitPOff = 0U, bitPSz = 0U;
        for (uint8_t i = 0U; i < bitCnt; ++i) {
            uint32_t t = bitOff + bitHdrSz + static_cast<uint32_t>(i) * bitTokSz;
            if (t + 6U > romLen) break;
            if (rom[t] == 'C') { bitCSz = rd16(rom + t + 2U); bitCOff = rd16(rom + t + 4U); }
            if (rom[t] == 'P') { bitPSz = rd16(rom + t + 2U); bitPOff = rd16(rom + t + 4U); }
        }
        if (bitCOff == 0U || bitPOff == 0U) {
            fprintf(stderr, "unlock: missing BIT 'C'/'P' tokens (C=0x%x P=0x%x)\n", bitCOff, bitPOff);
            free(rom);
            IOServiceClose(conn);
            return 2;
        }
        auto bitC32 = [&](uint16_t off) -> uint32_t {
            if (off + 4U > bitCSz || bitCOff + off + 4U > romLen) return 0U;
            return vbPtr(rd32(rom + bitCOff + off));
        };
        auto bitP32 = [&](uint16_t off) -> uint32_t {
            if (off + 4U > bitPSz || bitPOff + off + 4U > romLen) return 0U;
            return vbPtr(rd32(rom + bitPOff + off));
        };
        printf("[unlock] BIT@0x%x rom0End=0x%x efiLen=0x%x C@0x%x P@0x%x\n",
               bitOff, rom0End, efiLen, bitCOff, bitPOff);

        // 3. Allocate & read existing SuperSurface so early/PMGR region [0..0x4cf8] is preserved.
        uint32_t ssTotal = 0x285C8U;
        {
            NVSuperSurfRwIn  sin {};
            NVSuperSurfRwOut sout {};
            sin.offset = 0U;
            sin.length = 16U;
            sin.write  = 0U;
            size_t outSz = sizeof(sout);
            if (IOConnectCallStructMethod(conn, kNvUcSuperSurfRw, &sin, sizeof(sin), &sout, &outSz) == KERN_SUCCESS &&
                sout.totalSize >= 0x285C8U) {
                ssTotal = sout.totalSize;
            }
        }
        uint8_t *ss = static_cast<uint8_t *>(calloc(1U, ssTotal));
        if (!ss) {
            fprintf(stderr, "unlock: OOM allocating SuperSurface (%u B)\n", ssTotal);
            free(rom);
            IOServiceClose(conn);
            return 2;
        }
        for (uint32_t off = 0U; off < 0x04CF8U && off < ssTotal; off += NVSuperSurfRwIn::kMaxChunk) {
            uint32_t len = NVSuperSurfRwIn::kMaxChunk;
            if (off + len > 0x04CF8U) len = 0x04CF8U - off;
            if (!ssRw(conn, off, ss + off, len, false)) {
                fprintf(stderr, "unlock: warning: initial ssRw read failed at 0x%x\n", off);
                break;
            }
        }

        // Track metadata for BOARDOBJGRP SET submission.
        struct GrpPacket {
            const char *name;
            uint8_t  unitId;
            uint8_t  cmdType;
            uint8_t  classId;
            uint8_t  grpType;    // 1 = E32/match dmem[0]
            uint32_t ssOff;
            uint32_t ssSize;
            uint16_t hdrSz;
            uint16_t stride;
            uint8_t  objSlots;
            uint8_t  maskWords;  // 1 for E32 (dmemSz=0x10), 8 for E255 (dmemSz=0x28)
            uint32_t objMask[8];
        };

        auto writeGrpHdr = [&](const GrpPacket &g) {
            if (g.ssOff + g.ssSize > ssTotal || g.hdrSz < 8U) return;
            uint8_t *h = ss + g.ssOff;
            // ss is calloc-zeroed; preserve extended header bytes (>= 4 + 4*maskWords).
            h[0] = g.grpType;
            h[1] = 0x00U;
            h[2] = g.objSlots;
            h[3] = 0x00U;
            uint32_t bytes = static_cast<uint32_t>(g.maskWords) * 4U;
            if (4U + bytes <= g.hdrSz) {
                memcpy(h + 4U, g.objMask, bytes);
            }
        };

        // 4A. Populate VFE_VAR (0x27598), VFE_EQU (0x26b78), VFE_AUX (0x27188).
        GrpPacket gVfeVar { "VFE_VAR", 0x0EU, 0x00U, 0x00U, 1U, 0x27598U, 0x0410U, 0x10U, 0x20U, 0U, 1U, {} };
        if (uint32_t tbl = bitP32(0x68U)) {
            uint8_t hsz = rom[tbl + 1U], esz = rom[tbl + 2U], cnt = rom[tbl + 3U];
            uint32_t base = tbl + hsz;
            uint8_t slots = 0U;
            for (uint8_t i = 0U; i < cnt && i < 32U && base + (i + 1U) * esz <= romLen; ++i) {
                uint8_t *dst = ss + gVfeVar.ssOff + gVfeVar.hdrSz + i * gVfeVar.stride;
                dst[0] = 0x01U; // RM_PMU_VFE_VAR_TYPE_SINGLE_SENSED_TEMP (safe non-trapping)
                // dst[1..5] = dep var indices (0x23d77 traps via 0x1ea6f if != 0xFF before PERF)
                dst[1] = 0xFFU;
                dst[2] = 0xFFU;
                dst[3] = 0xFFU;
                dst[4] = 0xFFU;
                dst[5] = 0xFFU;
                dst[6] = 0x00U;
                dst[7] = 0x00U; // vfeEquIdx = 0 (checked at 0x24146)
                dst[8] = 0x00U;
                gVfeVar.objMask[0] |= (1U << i);
                slots = i + 1U;
            }
            if (slots == 0U) {
                gVfeVar.objMask[0] = 1U;
                slots = 1U;
                uint8_t *dst = ss + gVfeVar.ssOff + gVfeVar.hdrSz;
                dst[0] = 0x01U; dst[1] = 0xFFU; dst[2] = 0xFFU; dst[3] = 0xFFU;
                dst[4] = 0xFFU; dst[5] = 0xFFU; dst[7] = 0x00U;
            }
            gVfeVar.objSlots = slots;
        }
        writeGrpHdr(gVfeVar);

        GrpPacket gVfeEqu { "VFE_EQU", 0x0EU, 0x00U, 0x01U, 1U, 0x26B78U, 0x0610U, 0x10U, 0x30U, 0U, 1U, {} };
        if (uint32_t tbl = bitP32(0x6CU)) {
            uint8_t hsz = rom[tbl + 1U], esz = rom[tbl + 2U], cnt = rom[tbl + 3U];
            uint32_t base = tbl + hsz;
            uint8_t slots = 0U;
            for (uint8_t i = 0U; i < cnt && i < 32U && base + (i + 1U) * esz <= romLen; ++i) {
                const uint8_t *e = rom + base + i * esz;
                if (i > 0U && e[0] == 0x00U) continue; // skip empty trailing equ entries
                uint8_t *dst = ss + gVfeEqu.ssOff + gVfeEqu.hdrSz + i * gVfeEqu.stride;
                // PMU VFE_EQU_QUADRATIC (0x03 -> 0x243c9) avoids COMPARE's DMEM[0x1d30] trap
                dst[0] = 0x03U;
                dst[1] = i;
                dst[2] = 0x00U; // varIdx = 0
                dst[3] = 0xFFU;
                wr32(dst + 0x04U, 0U);
                wr32(dst + 0x08U, 0U);          // outRangeMin = 0
                wr32(dst + 0x0CU, 0x00100000U); // outRangeMax
                wr32(dst + 0x10U, 0U);          // skip 0x1c8f
                wr32(dst + 0x14U, 0U);
                wr32(dst + 0x18U, 0U);
                wr32(dst + 0x1CU, 1U);          // non-zero divisor at 0x24408
                gVfeEqu.objMask[0] |= (1U << i);
                slots = i + 1U;
            }
            if (slots == 0U) {
                gVfeEqu.objMask[0] = 1U;
                slots = 1U;
                uint8_t *dst = ss + gVfeEqu.ssOff + gVfeEqu.hdrSz;
                dst[0] = 0x03U; dst[3] = 0xFFU; wr32(dst + 0x0CU, 0x00100000U); wr32(dst + 0x1CU, 1U);
            }
            gVfeEqu.objSlots = slots;
        }
        writeGrpHdr(gVfeEqu);

        GrpPacket gVfeAux { "VFE_AUX", 0x0EU, 0x00U, 0x02U, 1U, 0x27188U, 0x0410U, 0x10U, 0x20U, 0U, 1U, {} };
        if (uint32_t tbl = bitP32(0x70U)) {
            uint8_t hsz = rom[tbl + 1U], esz = rom[tbl + 2U], cnt = rom[tbl + 3U];
            uint32_t base = tbl + hsz;
            uint8_t slots = 0U;
            for (uint8_t i = 0U; i < cnt && i < 32U && base + (i + 1U) * esz <= romLen; ++i) {
                uint8_t *dst = ss + gVfeAux.ssOff + gVfeAux.hdrSz + i * gVfeAux.stride;
                dst[0] = 0x01U; // type 0x01 -> 0x248d1 -> 0x2d86 (zero traps)
                dst[1] = 0x00U; // varIdx0 = 0
                dst[2] = 0x00U; // varIdx1 = 0
                dst[3] = 0x00U;
                gVfeAux.objMask[0] |= (1U << i);
                slots = i + 1U;
            }
            if (slots == 0U) { gVfeAux.objMask[0] = 1U; slots = 1U; ss[gVfeAux.ssOff + gVfeAux.hdrSz] = 0x01U; }
            gVfeAux.objSlots = slots;
        }
        writeGrpHdr(gVfeAux);

        // 4B. Populate VOLT_RAIL (0x5108), VOLT_DEV (0x4cf8), VOLT_POL (0x5528), VOLT_03 (0x5318).
        GrpPacket gVoltRail { "VOLT_RAIL", 0x14U, 0x02U, 0x00U, 1U, 0x05108U, 0x0210U, 0x10U, 0x10U, 1U, 1U, { 1U } };
        {
            uint8_t *dst = ss + gVoltRail.ssOff + gVoltRail.hdrSz;
            dst[0] = 0x01U; // VOLT_RAIL type in {0x01, 0x41}
            dst[1] = 0x00U;
            dst[2] = 0x00U; // voltDevIdxDefault = 0
            dst[3] = 0xFFU; // relLimitVfeEquIdx = 0xff
            dst[4] = 0xFFU; // altRelLimitVfeEquIdx = 0xff
            dst[5] = 0xFFU; // ovLimitVfeEquIdx = 0xff
            wr32(dst + 8U, 950000U); // bootVoltageuV = 950 mV safe default
        }
        writeGrpHdr(gVoltRail);

        GrpPacket gVoltDev { "VOLT_DEV", 0x14U, 0x02U, 0x01U, 1U, 0x04CF8U, 0x0410U, 0x10U, 0x20U, 1U, 1U, { 1U } };
        {
            uint8_t *dst = ss + gVoltDev.ssOff + gVoltDev.hdrSz;
            dst[0] = 0x01U; // VOLT_DEV_PWM (only 0x01 accepted by PMU 0x8f18)
            dst[1] = 0x00U; // idx 0
            wr16(dst + 0x02U, 0x0000U);  // D[obj+0x4] scale/offset
            wr16(dst + 0x04U, 0x0000U);  // D[obj+0x6] offset
            wr32(dst + 0x08U, 600000U);  // voltageMinuV (D[obj+0x8])
            wr32(dst + 0x0CU, 1200000U); // voltageMaxuV (D[obj+0xc])
            dst[0x10U] = 0x00U;          // railIdx / PWM pin (< 1, traps at 0x8f93 otherwise)
            dst[0x11U] = 0x00U;          // pwmSource = 0 (THERM_VID0_PWM 0x17a0)
        }
        writeGrpHdr(gVoltDev);

        GrpPacket gVoltPol { "VOLT_POL", 0x14U, 0x02U, 0x02U, 1U, 0x05528U, 0x0A10U, 0x10U, 0x50U, 1U, 1U, { 1U } };
        {
            uint8_t *dst = ss + gVoltPol.ssOff + gVoltPol.hdrSz;
            dst[0] = 0x04U; // VOLT_POLICY_SINGLE_RAIL (only 0x04 accepted by PMU 0x8fcc)
            dst[1] = 0x00U;
            dst[2] = 0x00U; // railIdx = 0
            wr32(dst + 0x04U, 200U); // settleTimeUs
            wr32(dst + 0x08U, 200U);
        }
        writeGrpHdr(gVoltPol);

        GrpPacket gVolt03 { "VOLT_03", 0x14U, 0x02U, 0x03U, 1U, 0x05318U, 0x0210U, 0x10U, 0x10U, 1U, 1U, { 1U } };
        {
            uint8_t *dst = ss + gVolt03.ssOff + gVolt03.hdrSz;
            dst[0] = 0x01U;
            dst[1] = 0x00U;
        }
        writeGrpHdr(gVolt03);

        // 4C. Populate CLK:
        //   PMU DMEM[0xbafc..0xbb3c] exact order:
        //     [0] CLK_DOMAIN   (0x06768, hdr=0x30, stride=0x50, E32) -> 0x25573
        //     [1] CLK_PROG     (0x07bc8, hdr=0x30, stride=0x60, E255)-> 0x257af
        //     [2] ADC_DEVICE   (0x06358, hdr=0x10, stride=0x20, E32) -> 0x1fa5b
        //     [3] NAFLL_DEVICE (0x077a8, hdr=0x20, stride=0x20, E32) -> 0x1f973
        //     [4] CLK_VF_POINT (0x0db98, hdr=0x30, stride=0x10, E255)-> 0x259dd
        //     [5] CLK_FREQ_CTRL(0x07198, hdr=0x10, stride=0x30, E32) -> 0x25b36
        GrpPacket gClkDom { "CLK_DOM", 0x0DU, 0x00U, 0x00U, 1U, 0x06768U, 0x0A30U, 0x30U, 0x50U, 0U, 1U, {} };
        {
            uint8_t *hdr = ss + gClkDom.ssOff;
            wr16(hdr + 0x10U, 0U);   // cntrSamplingPeriodms (0 = skip periodic timer)
            hdr[0x12U] = 0x01U;      // DMEM[0x197c+0x72]: enable NAFLL/VF curve lookups
            hdr[0x13U] = 0x00U;      // DMEM[0x197c+0x73]
            hdr[0x14U] = 0x01U;      // DMEM[0x197c+0x74]: required by 0x1e597 for NAFLL eval
            hdr[0x15U] = 0x01U;      // DMEM[0x197c+0x75]: required by 0x1e5aa for NAFLL eval
            hdr[0x16U] = 0x01U;      // DMEM[0x197c+0x76]: voltRailsMax = 1 (>=1 for 0x1e473)

            // Slot 0 = GPC2CLK (3X_MASTER = 0x04, clkDomain=0x00000001 matching NAFLL_DEV[0])
            uint8_t *dst = ss + gClkDom.ssOff + gClkDom.hdrSz;
            dst[0x00U] = 0x04U;             // CLK_DOMAIN_3X_MASTER (0x25752; 0x05 is 3X_SLAVE)
            dst[0x01U] = 0x00U;
            wr32(dst + 0x04U, 0x00000001U); // domain = GPC2CLK
            wr32(dst + 0x08U, 0x00000001U); // apiDomain (must match NAFLL_DEV[0x08..0x0b])
            dst[0x0CU] = 0x00U;             // perfDomainGrpIdx
            dst[0x10U] = 0x01U;             // bNoiseAwareCapable = 1
            dst[0x14U] = 0x00U;             // clkProgIdxFirst
            dst[0x15U] = 0x00U;             // clkProgIdxLast
            wr32(dst + 0x20U, 0U);          // no clkDom delta
            wr16(dst + 0x24U, 0U);
            gClkDom.objMask[0] = 0x01U;
            gClkDom.objSlots   = 1U;
        }
        writeGrpHdr(gClkDom);

        GrpPacket gClkProg { "CLK_PROG", 0x0DU, 0x00U, 0x01U, 2U, 0x07BC8U, 0x5FD0U, 0x30U, 0x60U, 0U, 8U, {} };
        uint8_t vfCount = 16U;
        {
            uint8_t *hdr = ss + gClkProg.ssOff;
            hdr[0x24U] = 0x01U; // DMEM[0x197c+0xb0] vfEntryCount
            hdr[0x25U] = 0x01U; // DMEM[0x197c+0xb1] slaveEntryCount

            uint8_t *dst = ss + gClkProg.ssOff + gClkProg.hdrSz;
            dst[0x00U] = 0x02U;             // CLK_PROG_1X_MASTER (0x25913 -> 0x25865 -> 0x2583b)
            dst[0x01U] = 0x02U;             // source = NAFLL (0x02, required by 0x1e5b1 & 0x22c7e)
            wr16(dst + 0x02U, 1468U);       // freqMaxMHz
            dst[0x06U] = 0x00U;
            dst[0x07U] = 0x00U;             // vfEntries[0].vfeEquIdx = 0
            dst[0x08U] = 0xFFU;             // vfEntries[0].gainVfeEquIdx = unused
            dst[0x09U] = 0x00U;             // vfEntries[0].vfIdxFirst = 0
            dst[0x0AU] = vfCount - 1U;      // vfEntries[0].vfIdxLast = 15
            wr32(dst + 0x18U, 0U);
            wr32(dst + 0x1CU, 0U);
            wr32(dst + 0x30U, 0U);          // D[obj+0x1c] freqDelta.type = 0 (STATIC; >=2 traps 0x21947!)
            wr32(dst + 0x34U, 0U);          // D[obj+0x20] freqDelta.data = 0
            wr32(dst + 0x38U, 0U);
            gClkProg.objMask[0] = 0x01U;
            gClkProg.objSlots   = 1U;
        }
        writeGrpHdr(gClkProg);

        GrpPacket gAdc { "ADC_DEV", 0x0DU, 0x00U, 0x02U, 1U, 0x06358U, 0x0410U, 0x10U, 0x20U, 0U, 1U, {} };
        {
            ss[gAdc.ssOff + 0x08U] = 0x00U; // bDisable = 0
            // DMEM[0x60] maps ADC ids {0=SYS(0x136e90), 3=GPC0(0x1e0290), 9=GPCS(0x132a90), 10=HOST(0x136eb0)}
            uint8_t *dst = ss + gAdc.ssOff + gAdc.hdrSz;
            dst[0x00U] = 0x01U;             // ADC_V10 (0x1fa92 checks 0x01)
            dst[0x01U] = 0x09U;             // id = 0x09 (GPCS ADC @ 0x132a90)
            dst[0x02U] = 0x00U;             // overrideMode = 0
            wr32(dst + 0x04U, 0x00000001U); // nafllsMask = bit 0 (NAFLL_DEV[0])
            wr32(dst + 0x08U, 10000U);      // step / cal
            wr32(dst + 0x0CU, 450000U);     // minVolt / offset
            gAdc.objMask[0] = 0x01U;
            gAdc.objSlots   = 1U;
        }
        writeGrpHdr(gAdc);

        GrpPacket gNafll { "NAFLL_DEV", 0x0DU, 0x00U, 0x03U, 1U, 0x077A8U, 0x0420U, 0x20U, 0x20U, 0U, 1U, {} };
        {
            uint8_t *hdr = ss + gNafll.ssOff;
            wr32(hdr + 0x08U, 0x00000001U); // lutDeviceMask[0] (checked at 0x204f5 in NAFLL_LOAD!)
            wr32(hdr + 0x0CU, 25000U);      // stepSizeuV (25 mV * 15 = 375 mV)
            wr32(hdr + 0x10U, 650000U);     // lutMinVoltageuV -> spans 650..1025 mV covering gVfPt
            hdr[0x14U] = 0x10U;             // numLutEntries = 16 (>=2 for 0x1f9db!)
            wr16(hdr + 0x16U, 405U);        // dvcoMinFreqMHz

            uint8_t *dst = ss + gNafll.ssOff + gNafll.hdrSz;
            dst[0x00U] = 0x01U;             // NAFLL_V10
            dst[0x01U] = 0x09U;             // id = 0x09 (GPCS NAFLL @ 0x132a40, bit 9 in 0x3FD)
            dst[0x02U] = 0x01U;             // mdiv = 1
            dst[0x03U] = 0x00U;             // adcIdxLogic = 0 (ADC_DEV[0])
            dst[0x04U] = 0xFFU;             // adcIdxSram = unused
            dst[0x05U] = 0x00U;             // voltRailIdx = 0
            wr16(dst + 0x06U, 27U);         // inputFreqMHz = 27 MHz XTAL (mdiv=1 in 0x132A04 -> 1227/27 = 45 = 0x2D)
            wr32(dst + 0x08U, 0x00000001U); // clkDomain = GPC2CLK (matched by 0x1fd30 & 0x1feaf!)
            wr16(dst + 0x0EU, 0x000FU);     // skip LUT_CFG write during SET; programmed in LOAD
            dst[0x10U] = 0x02U;             // regimeId = FFR (0x02)
            wr16(dst + 0x12U, 405U);        // initial freqMHz
            dst[0x14U] = 0xFFU;             // dvcoMinFreqVfeEquIdx = 0xFF (skip VFE lookup in 0x1ffc3)
            dst[0x15U] = 0x00U;             // freqCtrlIdx = 0 (matched by 0x21ecd -> 0x21eee in SET CLK_FREQ_CTRL)
            wr32(dst + 0x18U, 0x00000001U); // lutDeviceMask[0] (checked at 0x2030a & 0x203ff in 0x202b5!)
            gNafll.objMask[0] = 0x01U;
            gNafll.objSlots   = 1U;
        }
        writeGrpHdr(gNafll);

        GrpPacket gVfPt { "CLK_VF_PT", 0x0DU, 0x00U, 0x04U, 2U, 0x0DB98U, 0x1020U, 0x30U, 0x10U, 0U, 8U, {} };
        {
            for (uint8_t i = 0U; i < vfCount; ++i) {
                uint8_t *dst = ss + gVfPt.ssOff + gVfPt.hdrSz + i * gVfPt.stride;
                dst[0] = 0x01U; // CLK_VF_POINT_VOLT (required by NAFLL_LOAD 0x231b8 -> 0x231c5)
                dst[1] = 0x00U; // vfeEquIdx = 0 (evaluates freqMHz(uV) during 0x1e798 cache)
                dst[2] = 0xFFU; // sourceVoltageVfeEquIdx = 0xFF (use sourceVoltageuV directly)
                wr32(dst + 0x04U, 650000U + static_cast<uint32_t>(i) * 25000U); // D[obj+0x10] sourceVoltageuV [650..1025 mV]
                wr32(dst + 0x08U, 0U); // D[obj+0x14] freqDelta.type = 0
                wr32(dst + 0x0CU, 0U); // D[obj+0x18] voltDelta = 0
                gVfPt.objMask[i >> 5U] |= (1U << (i & 31U));
            }
            gVfPt.objSlots = vfCount;
        }
        writeGrpHdr(gVfPt);

        GrpPacket gFreqCtrl { "CLK_FREQ_CTRL", 0x0DU, 0x00U, 0x05U, 1U, 0x07198U, 0x0610U, 0x10U, 0x30U, 0U, 1U, {} };
        if (uint32_t tbl = bitC32(0x18U)) {
            uint8_t hsz = rom[tbl + 1U], esz = rom[tbl + 2U], cnt = rom[tbl + 3U];
            uint32_t base = tbl + hsz;
            uint8_t slots = 0U;
            for (uint8_t i = 0U; i < cnt && i < gNafll.objSlots && i < 32U && base + (i + 1U) * esz <= romLen; ++i) {
                const uint8_t *e = rom + base + i * esz;
                if (e[0] == 0x00U || (gNafll.objMask[0] & (1U << i)) == 0U) continue; // match NAFLL slot
                uint8_t *dst = ss + gFreqCtrl.ssOff + gFreqCtrl.hdrSz + i * gFreqCtrl.stride;
                dst[0] = 0x01U; // PMU FREQ_CTRL allows 0x01 only
                dst[1] = (e[1] != 0x04U && e[1] <= 0x0AU) ? e[1] : i;
                dst[2] = e[2];
                dst[3] = 0x00U;
                wr32(dst + 0x08U, (1U << i));
                gFreqCtrl.objMask[0] |= (1U << i);
                slots = i + 1U;
            }
            if (slots == 0U) { gFreqCtrl.objMask[0] = 1U; slots = 1U; ss[gFreqCtrl.ssOff + gFreqCtrl.hdrSz] = 0x01U; }
            gFreqCtrl.objSlots = slots;
        }
        writeGrpHdr(gFreqCtrl);

        // 4D. Populate PERF: PSTATE (0x14628 = DMEM[0x1d38+0x74] VFE_VAR), VPSTATE (0x12618 = VFE_EQU), PERF_GRP (0x15838).
        GrpPacket gPstate { "PSTATE", 0x13U, 0x03U, 0x00U, 1U, 0x14628U, 0x1210U, 0x10U, 0x90U, 0U, 1U, {} };
        {
            // Slot 0: VFE_VAR SINGLE_CALLER_SPECIFIED (0x09 -> 0x1ddfc/0x1f249) for 0x1e810 CLK_VF_POINT_VOLT cache.
            uint8_t *v0 = ss + gPstate.ssOff + gPstate.hdrSz;
            v0[0] = 0x09U;
            v0[1] = 0x00U;
            wr32(v0 + 0x04U, 0x00000000U); // outRangeMin = 0.0f
            wr32(v0 + 0x08U, 0x49F42400U); // outRangeMax = 2000000.0f
            v0[0x30U] = 0x00U;             // overrideMode = NONE

            // Slot 1: VFE_VAR SINGLE_GLOBALLY_SPECIFIED (0x07 -> 0x1df3a/0x1f14b) constant 1.0f for CHANGE_SEQ_SET.
            uint8_t *v1 = v0 + gPstate.stride;
            v1[0] = 0x07U;
            v1[1] = 0x01U;
            wr32(v1 + 0x04U, 0x3F800000U); // 1.0f
            wr32(v1 + 0x08U, 0x3F800000U); // 1.0f
            v1[0x30U] = 0x01U;             // overrideMode = SET
            wr32(v1 + 0x34U, 0x3F800000U); // 1.0f

            gPstate.objMask[0] = 0x03U;
            gPstate.objSlots   = 2U;
        }
        writeGrpHdr(gPstate);
        ss[gPstate.ssOff + 0x08U] = 100U; // 0x1ddb8->0x1ddbb sets D[0x1d38+0x80]=100ms (0 halts 0x1a3b at 0x1a55!)

        GrpPacket gVpstate { "VPSTATE", 0x13U, 0x03U, 0x01U, 2U, 0x12618U, 0x2010U, 0x30U, 0x20U, 0U, 8U, {} };
        {
            // Slot 0: QUADRATIC (0x03) mapping sourceVoltageuV [650..1025 mV] -> freqMHz [405..1468] (outputType=1 FREQ_MHZ).
            uint8_t *e0 = ss + gVpstate.ssOff + gVpstate.hdrSz;
            e0[0] = 0x03U;
            e0[1] = 0x00U;                 // varIdx = 0 (caller-specified uV)
            e0[2] = 0xFFU;                 // equIdxNext = 0xFF (terminal)
            e0[3] = 0x01U;                 // outputType = 1 (FREQ_MHZ, checked at 0x1eab0)
            wr32(e0 + 0x04U, 0x00000000U); // outRangeMin = 0.0f
            wr32(e0 + 0x08U, 0x44FA0000U); // outRangeMax = 2000.0f
            wr32(e0 + 0x0CU, 0xC4B3B111U); // c0 = -1437.5333f
            wr32(e0 + 0x10U, 0x3B39C5D1U); // c1 = 0.0028346667f
            wr32(e0 + 0x14U, 0x00000000U); // c2 = 0.0f

            // Slot 1: constant 1.0f with outputType=2 for CHANGE_SEQ_SET.
            uint8_t *e1 = e0 + gVpstate.stride;
            e1[0] = 0x03U;
            e1[1] = 0x01U;                 // varIdx = 1 (global 1.0f)
            e1[2] = 0xFFU;                 // equIdxNext = 0xFF
            e1[3] = 0x02U;                 // outputType = 2 (matches csSet[10]=2)
            wr32(e1 + 0x04U, 0x3F800000U); // 1.0f
            wr32(e1 + 0x08U, 0x3F800000U); // 1.0f
            wr32(e1 + 0x0CU, 0x3F800000U); // c0 = 1.0f

            gVpstate.objMask[0] = 0x03U;
            gVpstate.objSlots   = 2U;
        }
        writeGrpHdr(gVpstate);

        GrpPacket gPerfGrp { "PERF_GRP", 0x13U, 0x03U, 0x02U, 2U, 0x15838U, 0x10F30U, 0x40U, 0x110U, 1U, 8U, { 1U } };
        {
            uint8_t *dst = ss + gPerfGrp.ssOff + gPerfGrp.hdrSz;
            dst[0] = 0x03U; // PERF_GRP must be 0x03 (0x02 explicitly traps at 0x1f5c7!)
            dst[1] = 0x00U;
        }
        writeGrpHdr(gPerfGrp);

        // 5. Upload SuperSurface [0x04CF8 .. ssTotal] via kNvUcSuperSurfRw(write=1).
        printf("[unlock] Uploading SuperSurface 0x04CF8..0x%X (%u B) ...\n", ssTotal, ssTotal - 0x04CF8U);
        for (uint32_t off = 0x04CF8U; off < ssTotal; off += NVSuperSurfRwIn::kMaxChunk) {
            uint32_t len = NVSuperSurfRwIn::kMaxChunk;
            if (off + len > ssTotal) len = ssTotal - off;
            if (!ssRw(conn, off, ss + off, len, true)) {
                fprintf(stderr, "unlock: SuperSurface write failed at 0x%x\n", off);
                free(ss);
                free(rom);
                IOServiceClose(conn);
                return 3;
            }
        }
        free(ss);
        free(rom);
        printf("[unlock] SuperSurface upload OK.\n");

        auto submitGrpSet = [&](const GrpPacket &g) -> bool {
            uint8_t  cmd[NVPmuCmdIn::kMaxCmdBytes] {};
            uint8_t  dmemIn[64] {};
            uint16_t dmemSz = (g.maskWords == 1U) ? 0x10U : 0x28U;
            cmd[0] = g.unitId;
            cmd[1] = 0x30U;
            cmd[2] = 0x01U;
            cmd[4] = g.cmdType;
            cmd[7] = g.classId;
            wr16(cmd + 8U, dmemSz);

            dmemIn[0] = g.grpType;
            dmemIn[1] = 0x00U;
            dmemIn[2] = g.objSlots;
            memcpy(dmemIn + 4U, g.objMask, static_cast<size_t>(g.maskWords) * 4U);

            NVPmuCmdOut out {};
            bool ok = pmuCmd(conn, cmd, 0x30U, 0x0CU, dmemIn, dmemSz, 0U, dmemSz, out);
            printf("[unlock] SET %-13s (u=0x%02x t=0x%02x c=0x%02x slots=%u mask0=0x%x): ok=%d msg[u=0x%02x t=0x%02x m4=0x%08x]\n",
                   g.name, g.unitId, g.cmdType, g.classId, g.objSlots, g.objMask[0],
                   ok ? 1 : 0, out.msgUnitId, out.msgType, rd32(out.msg + 4U));
            return ok;
        };

        auto runRpc = [&](const char *lbl, uint8_t unit, uint8_t fn,
                          const uint8_t *payload, uint16_t payloadSz) -> bool {
            uint8_t buf[NVPmuRpcIn::kMaxRpcBytes] {};
            if (payload && payloadSz > 12U && payloadSz <= NVPmuRpcIn::kMaxRpcBytes) {
                memcpy(buf + 12U, payload + 12U, payloadSz - 12U);
            }
            NVPmuRpcOut out {};
            bool ok = pmuRpc(conn, unit, fn, buf, payloadSz, 0U, out);
            printf("[unlock] RPC %-16s (u=0x%02x fn=0x%02x sz=0x%x): ok=%d flcnStatus=0x%02x\n",
                   lbl, unit, fn, payloadSz, ok ? 1 : 0, out.flcnStatus);
            return ok && (out.flcnStatus == 0x00U);
        };

        auto runUnitCmd = [&](const char *lbl, uint8_t unit, uint8_t cmdType, uint8_t classId,
                              const uint8_t *dmemIn, uint16_t dmemSz, NVPmuCmdOut &out) -> bool {
            uint8_t cmd[NVPmuCmdIn::kMaxCmdBytes] {};
            cmd[0] = unit;
            cmd[1] = 0x30U;
            cmd[2] = 0x01U;
            cmd[4] = cmdType;
            cmd[7] = classId;
            wr16(cmd + 8U, dmemSz);
            bool ok = pmuCmd(conn, cmd, 0x30U, 0x0CU, dmemIn, dmemSz, 0U, dmemSz, out);
            printf("[unlock] CMD %-16s (u=0x%02x t=0x%02x c=0x%02x sz=0x%x): ok=%d msg[u=0x%02x t=0x%02x m4=0x%08x m8=0x%08x] w0=0x%08x\n",
                   lbl, unit, cmdType, classId, dmemSz, ok ? 1 : 0,
                   out.msgUnitId, out.msgType, rd32(out.msg + 4U), rd32(out.msg + 8U), rd32(out.dmemOut));
            return ok;
        };

        auto regRead = [&](uint32_t off) -> uint32_t {
            uint64_t in = off, outVal = 0ULL;
            uint32_t cnt = 1U;
            if (IOConnectCallScalarMethod(conn, kNvUcRegRead, &in, 1U, &outVal, &cnt) != KERN_SUCCESS || cnt < 1U) {
                return 0xDEAD0000U;
            }
            return static_cast<uint32_t>(outVal);
        };
        auto dumpClkRegs = [&](const char *tag) {
            printf("[unlock] regs(%s): GPCS_NAFLL(coeff=0x%08x swfreq=0x%08x a50=0x%08x a54=0x%08x lut=0x%08x,0x%08x) GPC_BCAST(844=0x%08x,854=0x%08x,860=0x%08x,8b0=0x%08x) GPC_ADC(0x%08x,0x%08x) PTRIM(sel=0x%08x,330=0x%08x) MPLL(0x%08x,0x%08x) PWM=0x%08x TEMP=0x%08x LINK=0x%08x\n",
                   tag, regRead(0x132A04U), regRead(0x132A58U), regRead(0x132A50U), regRead(0x132A54U), regRead(0x132A40U), regRead(0x132A44U),
                   regRead(0x132844U), regRead(0x132854U), regRead(0x132860U), regRead(0x1328B0U),
                   regRead(0x132A90U), regRead(0x132A94U),
                   regRead(0x137100U), regRead(0x137330U),
                   regRead(0x132000U), regRead(0x132004U), regRead(0x0200D8U), regRead(0x020400U), regRead(0x088088U));
        };
        dumpClkRegs("before");

        // 6. Dispatch sequence: VFE -> VFE_LOAD -> VOLT -> VOLT_LOAD -> CLK -> ADC_LOAD -> NAFLL_LOAD -> CLK_LOAD -> PERF -> NAFLL_FREQ_SET -> CHANGE_SEQ.
        const GrpPacket order[] = {
            gVfeVar, gVfeEqu, gVfeAux,
            gVoltRail, gVoltDev, gVoltPol, gVolt03,
            gClkDom, gClkProg, gAdc, gNafll, gVfPt, gFreqCtrl,
            gPstate, gVpstate, gPerfGrp
        };
        bool seqOk = true;
        for (size_t idx = 0U; idx < 3U; ++idx) {
            if (!submitGrpSet(order[idx])) { seqOk = false; break; }
        }
        if (seqOk) {
            // VFE_LOAD: unit=0x0e, cmd[4]=0x01, dmemIn[0]=0x00 -> calls 0x23bed, sets DMEM[0x1fdc]=1
            uint8_t vfeLoad[16] {};
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("VFE_LOAD", 0x0EU, 0x01U, 0x00U, vfeLoad, sizeof(vfeLoad), cmdOut);
        }
        if (seqOk) {
            for (size_t idx = 3U; idx < 7U; ++idx) {
                if (!submitGrpSet(order[idx])) { seqOk = false; break; }
            }
        }
        if (seqOk) {
            uint8_t voltLoad[16] {};
            voltLoad[12] = 0x01U;
            seqOk = runRpc("VOLT_LOAD", 0x14U, 0x02U, voltLoad, sizeof(voltLoad));
        }
        if (seqOk) {
            for (size_t idx = 7U; idx < 16U; ++idx) {
                if (!submitGrpSet(order[idx])) { seqOk = false; break; }
            }
        }
        if (seqOk) {
            // PERF init cmdType=0x00 (0x213ba)
            uint8_t perfInit[0x100U] {};
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("PERF_INIT", 0x13U, 0x00U, 0x00U, perfInit, sizeof(perfInit), cmdOut);
        }
        if (seqOk) {
            // ADC_LOAD: unit=0x0d, cmd[4]=0x01, dmemIn[0]=0x01, dmemIn[4]=0x02 -> 0x20888
            uint8_t adcLoad[16] {};
            adcLoad[0] = 0x01U;
            adcLoad[4] = 0x02U;
            wr32(adcLoad + 8U, 0x00000018U); // bit4=calibrate (0x2088a), bit3=enable (0x208ce)
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("ADC_LOAD", 0x0DU, 0x01U, 0x00U, adcLoad, sizeof(adcLoad), cmdOut);
        }
        if (seqOk) {
            // VFE_CACHE_RUN (0x1ec9d -> 0x1ebae -> 0x1e254): caches gVfPt freqMHz(uV) & programs NAFLL LUTs (0x20457).
            uint8_t vfeRun[16] {};
            vfeRun[0] = 0x01U;
            vfeRun[4] = 0x01U;
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("VFE_CACHE_RUN", 0x13U, 0x02U, 0x00U, vfeRun, sizeof(vfeRun), cmdOut);
        }
        if (seqOk) {
            // NAFLL_LOAD: unit=0x0d, cmd[4]=0x01, dmemIn[0]=0x01, dmemIn[4]=0x01 -> 0x204c4
            uint8_t nafllLoad[16] {};
            nafllLoad[0] = 0x01U;
            nafllLoad[4] = 0x01U;
            wr32(nafllLoad + 8U, 0x00000001U); // bit0=load LUTs (0x204c6)
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("NAFLL_LOAD", 0x0DU, 0x01U, 0x00U, nafllLoad, sizeof(nafllLoad), cmdOut);
        }
        if (seqOk) {
            // CLK_LOAD: unit=0x0d, cmd[4]=0x01, dmemIn[0]=0x01, dmemIn[4]=0x03 -> 0x27156
            uint8_t clkLoad[16] {};
            clkLoad[0]  = 0x01U;
            clkLoad[4]  = 0x03U;
            wr32(clkLoad + 8U, 0x00000001U);
            clkLoad[12] = 0x01U;
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("CLK_LOAD", 0x0DU, 0x01U, 0x00U, clkLoad, sizeof(clkLoad), cmdOut);
        }
        if (seqOk) {
            // Direct CLK NAFLL freq program: unit=0x0d, cmd[4]=0x01, dmemIn[0]=0x00 -> 0x21c38 -> 0x20eb8($r10=dmemIn+4)
            // $r1 = dmemIn+4: count @ +0x04 (dmemIn+0x08), entries[12*20B] @ +0x08 (dmemIn+0x0C),
            // voltList ($r2=$r1+0xF8 = dmemIn+0xFC) header @ +0xFC, rails[0].voltageuV @ +0x104 (0x20e01).
            uint8_t nafllSet[0x110U] {};
            nafllSet[0] = 0x00U;
            nafllSet[8] = 0x01U;                     // numNaflls = 1 (0x20ee1)
            wr32(nafllSet + 0x0CU + 0x00U, 0x00000001U); // clkDomain = GPC2CLK
            wr32(nafllSet + 0x0CU + 0x04U, 1227000U);    // targetFreqkHz -> div 1000 = 1227 MHz (0x20ddb)
            wr32(nafllSet + 0x0CU + 0x08U, 0x00000000U); // flags = 0
            nafllSet[0x0CU + 0x10U] = 0x00U;
            nafllSet[0x0CU + 0x11U] = 0x02U;             // regimeIdOverride = 2 (FFR)
            nafllSet[0xFCU] = 0x01U;                     // voltList numRails = 1
            wr32(nafllSet + 0x104U, 950000U);            // voltList[0] = 950 mV (0x20e01)
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("NAFLL_SET_1227", 0x0DU, 0x01U, 0x00U, nafllSet, sizeof(nafllSet), cmdOut);
        }
        if (seqOk) {
            // CHANGE_SEQ_SET_CHANGE: unit=0x13, cmd[4]=0x02, dmemIn[0]=0x02, dmemIn+4 -> 0x1ed25 -> 0x1eb6e
            uint8_t csSet[0x188U] {};
            csSet[0] = 0x02U;
            wr32(csSet + 4U, 0x00000001U);        // clkDomMask = slot 0 (GPC2CLK)
            csSet[8U + 0U] = 0x01U;               // equIdx = 1 (gVpstate[1] constant 1.0f, outputType=2)
            csSet[8U + 1U] = 0x00U;               // numVfEntries = 0 (use 0x1f2d1)
            csSet[8U + 2U] = 0x02U;               // regimeId != 0 (0 returns 0x37 at 0x1eab4!)
            wr32(csSet + 8U + 4U, 1227000U);      // targetFreqkHz = 1227 MHz P0 boost
            NVPmuCmdOut cmdOut {};
            seqOk = runUnitCmd("CHANGE_SEQ_SET", 0x13U, 0x02U, 0x00U, csSet, sizeof(csSet), cmdOut);
        }
        dumpClkRegs("after");

        // 7. Best-effort PCIe Gen2/Gen3 retrain probe via kNvUcPhase4Try.
        NVPhase4TryIn  p4In {};
        NVPhase4TryOut p4Out {};
        p4In.mode  = kNvPhase4ModePcieRetrain;
        p4In.flags = 2U; // target Gen2 first
        size_t p4OutSz = sizeof(p4Out);
        kern_return_t krP4 = IOConnectCallStructMethod(
            conn, kNvUcPhase4Try, &p4In, sizeof(p4In), &p4Out, &p4OutSz);
        printf("[unlock] Phase4 PCIe Retrain(Gen2): kr=0x%x status=%u rpSta=0x%04x->0x%04x gpuSta=0x%04x->0x%04x\n",
               krP4, p4Out.status, p4Out.rpLinkStaBefore, p4Out.rpLinkStaAfter,
               p4Out.gpuLinkStaBefore, p4Out.gpuLinkStaAfter);

        IOServiceClose(conn);
        return seqOk ? 0 : 5;
    }

    if (argc >= 5 && strcmp(argv[1], "--rpc") == 0) {
        uint8_t  unit = static_cast<uint8_t>(strtoul(argv[2], nullptr, 0));
        uint8_t  fn   = static_cast<uint8_t>(strtoul(argv[3], nullptr, 0));
        uint16_t sz   = static_cast<uint16_t>(strtoul(argv[4], nullptr, 0));
        uint8_t  buf[NVPmuRpcIn::kMaxRpcBytes] {};
        for (int i = 5; i < argc; ++i) {
            uint32_t off = static_cast<uint32_t>((i - 5) * 4);
            if (off + 4U <= sz && off + 4U <= sizeof(buf)) {
                uint32_t w = static_cast<uint32_t>(strtoul(argv[i], nullptr, 0));
                memcpy(buf + off, &w, 4U);
            }
        }
        NVPmuRpcOut out {};
        bool ok = pmuRpc(conn, unit, fn, buf, sz, 0U, out);
        printf("RPC(0x%02x, 0x%02x, sz=0x%x): ok=%d flcnStatus=0x%02x words:",
               unit, fn, sz, ok ? 1 : 0, out.flcnStatus);
        for (uint32_t i = 0; i + 4U <= out.payloadSize && i < 64U; i += 4U) {
            uint32_t w = 0;
            memcpy(&w, out.payload + i, 4);
            printf(" %08x", w);
        }
        printf("\n");
        IOServiceClose(conn);
        return ok ? 0 : 3;
    }

    if (argc >= 7 && strcmp(argv[1], "--cmd") == 0) {
        uint8_t  unit    = static_cast<uint8_t>(strtoul(argv[2], nullptr, 0));
        uint8_t  cmdSz   = static_cast<uint8_t>(strtoul(argv[3], nullptr, 0));
        uint8_t  cmdType = static_cast<uint8_t>(strtoul(argv[4], nullptr, 0));
        uint8_t  classId = static_cast<uint8_t>(strtoul(argv[5], nullptr, 0));
        uint16_t dmemSz  = static_cast<uint16_t>(strtoul(argv[6], nullptr, 0));
        uint8_t  cmd[NVPmuCmdIn::kMaxCmdBytes] {};
        cmd[0] = unit;
        cmd[1] = cmdSz;
        cmd[2] = 0x01U;
        cmd[4] = cmdType;
        cmd[7] = classId;
        std::vector<uint8_t> dmemIn(dmemSz, 0U);
        if (dmemSz > 0U) {
            cmd[8] = static_cast<uint8_t>(dmemSz & 0xFFU);
            cmd[9] = static_cast<uint8_t>((dmemSz >> 8) & 0xFFU);
            for (int i = 7; i < argc; ++i) {
                uint32_t off = static_cast<uint32_t>((i - 7) * 4);
                if (off + 4U <= dmemSz) {
                    uint32_t w = static_cast<uint32_t>(strtoul(argv[i], nullptr, 0));
                    memcpy(dmemIn.data() + off, &w, 4U);
                }
            }
        }
        NVPmuCmdOut out {};
        bool ok = pmuCmd(conn, cmd, cmdSz,
                         (dmemSz > 0U) ? 0x0CU : 0xFFU,
                         (dmemSz > 0U) ? dmemIn.data() : nullptr, dmemSz,
                         0U, dmemSz, out);
        printf("CMD(u=0x%02x, sz=0x%x, t=0x%02x, c=0x%02x, dmem=0x%x): ok=%d dmemAddr=0x%x msg[u=0x%02x sz=%u t=0x%02x]:",
               unit, cmdSz, cmdType, classId, dmemSz, ok ? 1 : 0, out.dmemAddr,
               out.msgUnitId, out.msgSize, out.msgType);
        for (uint32_t i = 0; i + 4U <= out.msgSize && i < 32U; i += 4U) {
            uint32_t w = 0;
            memcpy(&w, out.msg + i, 4);
            printf(" %08x", w);
        }
        printf("\n");
        IOServiceClose(conn);
        return ok ? 0 : 4;
    }

    if (argc >= 4 && strcmp(argv[1], "--ptrim-w") == 0) {
        NVPhase4TryIn  in { kNvPhase4ModePtrimWrite, static_cast<uint32_t>(strtoul(argv[2], nullptr, 0)),
                            static_cast<uint32_t>(strtoul(argv[3], nullptr, 0)), 0U };
        NVPhase4TryOut out {};
        size_t         osz = sizeof(out);
        kern_return_t  kr  = IOConnectCallStructMethod(conn, kNvUcPhase4Try, &in, sizeof(in), &out, &osz);
        printf("ptrim-w 0x%06x -> 0x%08x: kr=0x%x status=%u before=0x%08x after=0x%08x boot0=0x%08x\n",
               in.regOffset, in.writeVal, kr, out.status, out.regBefore, out.regAfter, out.pmcBoot0After);
        IOServiceClose(conn);
        return (kr == KERN_SUCCESS && out.status == 0U) ? 0 : 1;
    }

    if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
        struct StatusGrp {
            const char *name;
            uint8_t     classId;
            uint32_t    ssOff;
            uint32_t    hdrSz;
            uint32_t    readBytes;
        };
        static constexpr StatusGrp kGroups[] = {
            { "CLK_DOMAIN",    0x00U, 0x0EFC8U, 0x30U, 0x60U },
            { "NAFLL_DEV",     0x03U, 0x0EBB8U, 0x20U, 0x60U },
            { "CLK_FREQ_CTRL", 0x05U, 0x0F1D8U, 0x20U, 0x60U },
        };
        for (const StatusGrp &g : kGroups) {
            uint8_t hdr[0x30U] {};
            hdr[0] = 0x01U; // E32
            hdr[2] = 0x01U; // objSlots = 1
            hdr[4] = 0x01U; // objMask[0] = 1
            ssRw(conn, g.ssOff, hdr, g.hdrSz, true);

            uint8_t cmd[NVPmuCmdIn::kMaxCmdBytes] {};
            uint8_t dmemIn[0x10U] {};
            cmd[0] = 0x0DU;
            cmd[1] = 0x30U;
            cmd[2] = 0x01U;
            cmd[4] = 0x02U; // GET_STATUS
            cmd[7] = g.classId;
            cmd[8] = 0x10U;
            dmemIn[0] = 0x01U;
            dmemIn[2] = 0x01U;
            dmemIn[4] = 0x01U;

            NVPmuCmdOut out {};
            bool ok = pmuCmd(conn, cmd, 0x30U, 0x0CU, dmemIn, sizeof(dmemIn), 0U, sizeof(dmemIn), out);
            uint32_t m4 = 0U, w0 = 0U;
            memcpy(&m4, out.msg + 4U, 4U);
            memcpy(&w0, out.dmemOut, 4U);
            printf("GET_STATUS %-13s (c=0x%02x ss=0x%05x): ok=%d m4=0x%08x w0=0x%08x\n",
                   g.name, g.classId, g.ssOff, ok ? 1 : 0, m4, w0);

            std::vector<uint8_t> buf(g.readBytes, 0U);
            if (ssRw(conn, g.ssOff, buf.data(), g.readBytes, false)) {
                for (uint32_t off = 0U; off < g.readBytes; off += 16U) {
                    printf("  +0x%02x:", off);
                    for (uint32_t k = 0U; k < 16U && off + k + 4U <= g.readBytes; k += 4U) {
                        uint32_t w = 0U;
                        memcpy(&w, buf.data() + off + k, 4U);
                        printf(" %08x", w);
                    }
                    printf("  |");
                    for (uint32_t k = 0U; k < 16U && off + k + 4U <= g.readBytes; k += 4U) {
                        uint32_t w = 0U;
                        memcpy(&w, buf.data() + off + k, 4U);
                        printf(" %u", w);
                    }
                    printf("\n");
                }
            }
        }
        IOServiceClose(conn);
        return 0;
    }

    fprintf(stderr,
            "Usage:\n"
            "  %s --dump-vbios <out.rom>\n"
            "  %s --reg <hex_off[:cnt]> ...\n"
            "  %s --ptrim-w <hex_off> <hex_val>\n"
            "  %s --nafll-set <MHz> [uV]\n"
            "  %s --status\n"
            "  %s --ss-peek <off> <len>\n"
            "  %s --rpc <unit> <fn> <sz> [w0 ...]\n"
            "  %s --cmd <unit> <cmdSz> <cmdType> <classId> <dmemSz> [w0 ...]\n"
            "  %s --unlock [vbios.rom]\n",
            argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0]);
    IOServiceClose(conn);
    return 1;
}
