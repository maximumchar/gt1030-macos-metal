#include "../NVPascalUapi.hpp"
#include "../../NVPascalFB/NVPascalVbios.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

class NvClient {
public:
    bool open() {
        CFMutableDictionaryRef match = IOServiceMatching("NVPascalCore");
        if (!match) {
            return false;
        }
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (svc == IO_OBJECT_NULL) {
            return false;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0U, &conn_);
        IOObjectRelease(svc);
        return kr == KERN_SUCCESS && conn_ != IO_OBJECT_NULL;
    }

    ~NvClient() {
        if (conn_ != IO_OBJECT_NULL) {
            IOServiceClose(conn_);
        }
    }

    bool regRead(uint32_t offset, uint32_t *valOut) const {
        uint64_t in = offset;
        uint64_t out = 0ULL;
        uint32_t outCnt = 1U;
        kern_return_t kr = IOConnectCallScalarMethod(conn_, kNvUcRegRead, &in, 1U, &out, &outCnt);
        if (kr != KERN_SUCCESS || outCnt < 1U) {
            return false;
        }
        *valOut = static_cast<uint32_t>(out);
        return true;
    }

    bool readVbios(std::vector<uint8_t> &romOut) const {
        romOut.clear();
        NVVbiosReadIn in { 0U, NVVbiosReadOut::kMaxChunk };
        NVVbiosReadOut out {};
        size_t outSz = sizeof(out);
        if (IOConnectCallStructMethod(conn_, kNvUcVbiosRead, &in, sizeof(in), &out, &outSz) != KERN_SUCCESS ||
            out.totalSize == 0U || out.bytesRead == 0U) {
            return false;
        }
        romOut.resize(out.totalSize);
        uint32_t copied = (out.bytesRead <= out.totalSize) ? out.bytesRead : out.totalSize;
        std::memcpy(romOut.data(), out.data, copied);

        uint32_t off = copied;
        while (off < out.totalSize) {
            in.offset = off;
            in.length = NVVbiosReadOut::kMaxChunk;
            outSz = sizeof(out);
            if (IOConnectCallStructMethod(conn_, kNvUcVbiosRead, &in, sizeof(in), &out, &outSz) != KERN_SUCCESS ||
                out.bytesRead == 0U) {
                break;
            }
            uint32_t rem = out.totalSize - off;
            uint32_t n = (out.bytesRead < rem) ? out.bytesRead : rem;
            std::memcpy(romOut.data() + off, out.data, n);
            off += n;
        }
        return off == out.totalSize;
    }

private:
    io_connect_t conn_ {IO_OBJECT_NULL};
};

} // namespace

int main(int argc, char **argv) {
    const char *dumpPath = (argc >= 2) ? argv[1] : "/tmp/gp108_vbios.rom";
    NvClient c;
    if (!c.open()) {
        std::fprintf(stderr, "Failed to open NVPascalCore user client\n");
        return 1;
    }

    uint32_t pmcBoot0 = 0, pmcEn = 0, pmcIntr0 = 0, pmcIntrEn0 = 0;
    c.regRead(0x000000U, &pmcBoot0);
    c.regRead(0x000100U, &pmcIntr0);
    c.regRead(0x000140U, &pmcIntrEn0);
    c.regRead(0x000200U, &pmcEn);
    std::printf("=== PMC ===\n");
    std::printf("  BOOT_0=0x%08x ENABLE=0x%08x (PDISP=%u) INTR_0=0x%08x INTR_EN_0=0x%08x\n",
                pmcBoot0, pmcEn, (pmcEn >> 30) & 1U, pmcIntr0, pmcIntrEn0);

    std::printf("\n=== PMGR I2C Bit-Bang (0xD014 + i*0x20) ===\n");
    for (uint32_t i = 0; i < 12U; ++i) {
        uint32_t v = 0;
        if (c.regRead(0x00D014U + i * 0x20U, &v)) {
            std::printf("  i2c[%2u] [0x%06x] = 0x%08x (scl=%u sda=%u)\n",
                        i, 0x00D014U + i * 0x20U, v, (v >> 4) & 1U, (v >> 5) & 1U);
        }
    }

    std::printf("\n=== PMGR Hybrid Pads (0xD970 + i*0x50) ===\n");
    for (uint32_t i = 0; i < 8U; ++i) {
        uint32_t ctl = 0, cfg = 0;
        if (c.regRead(0x00D970U + i * 0x50U, &ctl) && c.regRead(0x00D97CU + i * 0x50U, &cfg)) {
            std::printf("  aux[%u] ctl=0x%08x cfg=0x%08x\n", i, ctl, cfg);
        }
    }

    std::vector<uint8_t> rom;
    if (!c.readVbios(rom)) {
        std::fprintf(stderr, "kNvUcVbiosRead failed\n");
        return 1;
    }

    if (FILE *fp = std::fopen(dumpPath, "wb")) {
        std::fwrite(rom.data(), 1, rom.size(), fp);
        std::fclose(fp);
        std::printf("\nDumped %zu bytes of live VBIOS to %s\n", rom.size(), dumpPath);
    }

    NVPascalVbiosInfo vb {};
    if (!nvParseVbiosRom(rom.data(), rom.size(), vb)) {
        std::fprintf(stderr, "nvParseVbiosRom failed on live VBIOS!\n");
        return 1;
    }

    std::printf("\n=== Live GP108 VBIOS Parsed ===\n");
    std::printf("  PCI=%04x:%04x imgOff=0x%x imgLen=%u BIOS=0x%08x BIT=0x%04x (v%04x) DCB=0x%04x (v%02x)\n",
                vb.vendorId, vb.deviceId, vb.romImageOffset, vb.romImageLength,
                vb.biosVersion, vb.bitOffset, vb.bitVersion, vb.dcbOffset, vb.dcbVersion);
    std::printf("  clkOff=0x%04x tmdsOff=0x%04x dispOff=0x%04x\n",
                vb.clkTableOffset, vb.tmdsTableOffset, vb.dispTableOffset);

    if (vb.vpllLimits.valid) {
        std::printf("  VPLL0 limits (ver=0x%02x): reg=0x%06x ref=%u kHz VCO=[%u..%u] In=[%u..%u] M=[%u..%u] N=[%u..%u] P=[%u..%u]\n",
                    vb.vpllLimits.ver, vb.vpllLimits.reg, vb.vpllLimits.refClkKHz,
                    vb.vpllLimits.minVcoKHz, vb.vpllLimits.maxVcoKHz,
                    vb.vpllLimits.minInKHz, vb.vpllLimits.maxInKHz,
                    vb.vpllLimits.minM, vb.vpllLimits.maxM,
                    vb.vpllLimits.minN, vb.vpllLimits.maxN,
                    vb.vpllLimits.minP, vb.vpllLimits.maxP);
    } else {
        std::printf("  VPLL0 limits: <not found in BIT 'C' ver=0x%02x reg=0x%06x>\n",
                    vb.vpllLimits.ver, vb.vpllLimits.reg);
    }

    std::printf("\n=== DCB Connectors (%u) ===\n", vb.connectorCount);
    for (uint32_t i = 0; i < vb.connectorCount; ++i) {
        const auto &cn = vb.connectors[i];
        std::printf("  conn[%u]: type=0x%02x (%s) hpdGpioTag=%u dpExtIdx=%u\n",
                    cn.index, cn.type, nvConnectorTypeName(cn.type), cn.hpdGpioTag, cn.dpExtIdx);
    }

    std::printf("\n=== DCB Outputs (%u) ===\n", vb.outputCount);
    for (uint32_t i = 0; i < vb.outputCount; ++i) {
        const auto &o = vb.outputs[i];
        std::printf("  out[%u]: %-11s orMask=0x%x sor=%u heads=0x%x i2cIdx=%u connIdx=%u maxFreq=%u kHz w0=0x%08x w1=0x%08x\n",
                    i, nvDcbOutputTypeName(o.type), o.orMask, o.sorIdx, o.headsMask,
                    o.i2cIdx, o.connectorIdx, o.maxFreqKHz, o.rawWord0, o.rawWord1);
    }

    std::printf("\n=== DCB I2C Table (%u) ===\n", vb.i2cCount);
    for (uint32_t i = 0; i < vb.i2cCount; ++i) {
        const auto &e = vb.i2cPorts[i];
        std::printf("  i2c[%u]: valid=%u type=0x%02x pmgrPort=%u auxCh=%u speed=%u kHz raw=0x%08x\n",
                    i, e.valid ? 1U : 0U, e.type, e.pmgrPort, e.auxCh, e.speedKHz, e.rawWord);
    }

    std::printf("\n=== DCB GPIO Table (%u) ===\n", vb.gpioCount);
    for (uint32_t i = 0; i < vb.gpioCount; ++i) {
        const auto &g = vb.gpios[i];
        uint32_t regVal = 0;
        c.regRead(0x00D610U + static_cast<uint32_t>(g.pin) * 4U, &regVal);
        std::printf("  gpio[%u]: pin=%u func=0x%02x def=%u actLow=%u reg[0x%06x]=0x%08x\n",
                    i, g.pin, g.func, g.stateDefault, g.activeLow ? 1U : 0U,
                    0x00D610U + static_cast<uint32_t>(g.pin) * 4U, regVal);
    }

    return 0;
}
