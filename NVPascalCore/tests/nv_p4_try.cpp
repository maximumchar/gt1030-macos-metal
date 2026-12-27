#include "../NVPascalUapi.hpp"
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

    bool phase4Try(const NVPhase4TryIn &in, NVPhase4TryOut *out) const {
        size_t outSize = sizeof(*out);
        kern_return_t kr = IOConnectCallStructMethod(
            conn_, kNvUcPhase4Try, &in, sizeof(in), out, &outSize);
        return kr == KERN_SUCCESS && outSize >= sizeof(*out);
    }

private:
    io_connect_t conn_ {IO_OBJECT_NULL};
};

void printPcieState(const char *tag, uint8_t cap, uint32_t linkCap, uint16_t ctl, uint16_t sta, uint16_t ctl2) {
    uint32_t maxSpd = linkCap & 0xFU;
    uint32_t maxW   = (linkCap >> 4U) & 0x3FU;
    uint32_t curSpd = sta & 0xFU;
    uint32_t curW   = (sta >> 4U) & 0x3FU;
    uint32_t tgtSpd = ctl2 & 0xFU;
    std::printf(
        "  %-12s cap=0x%02x LinkCap=0x%08x (Gen%u x%u) Ctl=0x%04x Sta=0x%04x (Gen%u x%u) Ctl2=0x%04x (TgtGen%u)\n",
        tag, cap, linkCap, maxSpd, maxW, ctl, sta, curSpd, curW, ctl2, tgtSpd);
}

void cmdInfo(NvClient &c) {
    NVPhase4TryIn in {};
    in.mode = kNvPhase4ModePcieInfo;
    NVPhase4TryOut out {};
    if (!c.phase4Try(in, &out)) {
        std::fprintf(stderr, "kNvUcPhase4Try(INFO) failed\n");
        std::exit(1);
    }
    std::printf("=== PCIe Topology Link State ===\n");
    printPcieState("RP05",        out.rpCapOff,  out.rpLinkCap,  out.rpLinkCtlBefore,  out.rpLinkStaBefore,  out.rpLinkCtl2Before);
    printPcieState("PXSX(4:0:0)", out.gpuCapOff, out.gpuLinkCap, out.gpuLinkCtlBefore, out.gpuLinkStaBefore, out.gpuLinkCtl2Before);
    std::printf("  %-12s cap=0x%02x Sta=0x%04x (Gen%u x%u) Ctl2=0x%04x (TgtGen%u)\n",
                "HDA(4:0:1)", out.hdaCapOff, out.hdaLinkSta, out.hdaLinkSta & 0xFU,
                (out.hdaLinkSta >> 4U) & 0x3FU, out.hdaLinkCtl2, out.hdaLinkCtl2 & 0xFU);
    std::printf("  NV_PMC_BOOT_0 = 0x%08x\n", out.pmcBoot0After);

    struct RegRange { const char *name; uint32_t off; };
    const RegRange regs[] = {
        {"NV_PCFG_DEV_ID",     0x088000U},
        {"NV_PCFG_PCIE_LCTL",  0x088088U},
        {"NV_PCFG_PCIE_LCTL2", 0x0880A8U},
        {"NV_XP_PL_LNK_CFG_0", 0x08C040U},
        {"NV_XP_PEX_PLL_CTL",  0x08C060U},
        {"GPCPLL_CFG",         0x137000U},
        {"GPCPLL_COEFF",       0x137004U},
        {"XBARPLL_CFG",        0x137020U},
        {"XBARPLL_COEFF",      0x137024U},
        {"SYSPLL_CFG",         0x137040U},
        {"SYSPLL_COEFF",       0x137044U},
        {"SPPLL0_CFG",         0x137080U},
        {"SPPLL0_COEFF",       0x137084U},
        {"SPPLL1_CFG",         0x1370A0U},
        {"SPPLL1_COEFF",       0x1370A4U},
        {"LTCPLL_CFG",         0x1370E0U},
        {"LTCPLL_COEFF",       0x1370E4U},
        {"SEL_VCO",            0x137100U},
        {"OUT_LDIV_0",         0x137120U},
        {"ALT_LDIV_0",         0x137140U},
        {"ALT_LDIV_1",         0x137144U},
        {"ALT_LDIV_2",         0x137148U},
        {"ALT_LDIV_7",         0x13715CU},
        {"GPC2CLK_OUT",        0x137250U},
        {"XBAR_OUT",           0x13726CU},
        {"SYS_OUT",            0x137270U},
        {"LTC_OUT",            0x137310U},
        {"PTRIM_330",          0x137330U},
        {"PTRIM_PLM_3EC",      0x1373ECU},
        {"PTRIM_PLM_F30",      0x137F30U},
        {"PTRIM_PLM_F34",      0x137F34U},
        {"MPLL_CFG",           0x132000U},
        {"REFMPLL_CFG",        0x132020U},
        {"PPWR_FALCON_SCTL",   0x10A240U},
    };
    std::printf("\n=== BAR0 Registers ===\n");
    for (const auto &r : regs) {
        uint32_t v = 0;
        if (c.regRead(r.off, &v)) {
            std::printf("  %-20s [0x%06x] = 0x%08x\n", r.name, r.off, v);
        } else {
            std::printf("  %-20s [0x%06x] = <unreadable>\n", r.name, r.off);
        }
    }
}

void cmdPcieGen2(NvClient &c, uint32_t targetSpeed) {
    NVPhase4TryIn in {};
    in.mode = kNvPhase4ModePcieRetrain;
    in.flags = targetSpeed;
    NVPhase4TryOut out {};
    if (!c.phase4Try(in, &out)) {
        std::fprintf(stderr, "kNvUcPhase4Try(PCIE_RETRAIN) failed\n");
        std::exit(1);
    }
    std::printf("=== PCIe Link Retrain (Target Gen%u) status=%u NV_PMC_BOOT_0=0x%08x ===\n",
                targetSpeed, out.status, out.pmcBoot0After);
    printPcieState("RP05 before", out.rpCapOff,  out.rpLinkCap,  out.rpLinkCtlBefore,  out.rpLinkStaBefore,  out.rpLinkCtl2Before);
    printPcieState("RP05 after",  out.rpCapOff,  out.rpLinkCap,  out.rpLinkCtlAfter,   out.rpLinkStaAfter,   out.rpLinkCtl2After);
    printPcieState("PXSX before", out.gpuCapOff, out.gpuLinkCap, out.gpuLinkCtlBefore, out.gpuLinkStaBefore, out.gpuLinkCtl2Before);
    printPcieState("PXSX after",  out.gpuCapOff, out.gpuLinkCap, out.gpuLinkCtlAfter,  out.gpuLinkStaAfter,  out.gpuLinkCtl2After);
    std::printf("  HDA(4:0:1) Sta=0x%04x Ctl2=0x%04x\n", out.hdaLinkSta, out.hdaLinkCtl2);
}

void cmdPtrimProbe(NvClient &c) {
    struct ProbeItem {
        const char *name;
        uint32_t    off;
        uint32_t    testMask; // XOR with current value, then restore immediately
    };
    const ProbeItem items[] = {
        {"XBARPLL_COEFF", 0x137024U, 0x00000100U}, // disabled PLL coeff bit
        {"SYSPLL_COEFF",  0x137044U, 0x00000100U}, // disabled PLL coeff bit
        {"LTCPLL_COEFF",  0x1370E4U, 0x00000100U}, // disabled PLL coeff bit
        {"SPPLL0_COEFF",  0x137084U, 0x00000000U}, // read-only check first? skip flip on active SPPLL0
        {"ALT_LDIV_0",    0x137140U, 0x00000202U}, // safe divider step probe (0x06 -> 0x04) + restore
        {"ALT_LDIV_2",    0x137148U, 0x00000202U},
        {"ALT_LDIV_7",    0x13715CU, 0x00000202U},
        {"OUT_LDIV_0",    0x137120U, 0x00000001U},
        {"SEL_VCO",       0x137100U, 0x00000000U}, // test same-val write
        {"MPLL_COEFF",    0x132004U, 0x00000100U},
    };
    std::printf("=== Safe PTRIM CPU-Writeability Probe (flags=1 auto-restore) ===\n");
    for (const auto &it : items) {
        uint32_t cur = 0;
        if (!c.regRead(it.off, &cur)) {
            continue;
        }
        NVPhase4TryIn in {};
        in.mode      = kNvPhase4ModePtrimWrite;
        in.regOffset = it.off;
        in.writeVal  = cur ^ it.testMask;
        in.flags     = 1U; // auto-restore
        NVPhase4TryOut out {};
        if (!c.phase4Try(in, &out)) {
            std::printf("  %-15s [0x%06x] call failed\n", it.name, it.off);
            continue;
        }
        bool writable = (it.testMask != 0U) && (out.regAfter == in.writeVal);
        std::printf("  %-15s [0x%06x] before=0x%08x wrote=0x%08x after=0x%08x writable=%s boot0=0x%08x\n",
                    it.name, it.off, out.regBefore, in.writeVal, out.regAfter,
                    writable ? "YES" : "NO", out.pmcBoot0After);
    }
}

void cmdPtrimWrite(NvClient &c, uint32_t off, uint32_t val, bool restore) {
    NVPhase4TryIn in {};
    in.mode      = kNvPhase4ModePtrimWrite;
    in.regOffset = off;
    in.writeVal  = val;
    in.flags     = restore ? 1U : 0U;
    NVPhase4TryOut out {};
    if (!c.phase4Try(in, &out)) {
        std::fprintf(stderr, "kNvUcPhase4Try(PTRIM_WRITE 0x%06x) rejected\n", off);
        std::exit(1);
    }
    std::printf("  [0x%06x] before=0x%08x wrote=0x%08x after=0x%08x restored=%s boot0=0x%08x status=%u\n",
                off, out.regBefore, val, out.regAfter, restore ? "YES" : "NO",
                out.pmcBoot0After, out.status);
}

void cmdRegRead(NvClient &c, uint32_t off, uint32_t count) {
    for (uint32_t i = 0U; i < count; ++i) {
        uint32_t addr = off + i * 4U;
        uint32_t val = 0;
        if (c.regRead(addr, &val)) {
            std::printf("  [0x%06x] = 0x%08x\n", addr, val);
        } else {
            std::printf("  [0x%06x] = <err>\n", addr);
        }
    }
}

} // namespace

int main(int argc, char **argv) {
    NvClient c;
    if (!c.open()) {
        std::fprintf(stderr, "Failed to open NVPascalCore user client\n");
        return 1;
    }
    if (argc < 2 || std::strcmp(argv[1], "--info") == 0) {
        cmdInfo(c);
        return 0;
    }
    if (std::strcmp(argv[1], "--pcie-gen2") == 0) {
        uint32_t spd = (argc >= 3) ? static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 0)) : 2U;
        cmdPcieGen2(c, spd);
        return 0;
    }
    if (std::strcmp(argv[1], "--ptrim-probe") == 0) {
        cmdPtrimProbe(c);
        return 0;
    }
    if (std::strcmp(argv[1], "--ptrim-write") == 0 && argc >= 4) {
        uint32_t off = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 16));
        uint32_t val = static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 16));
        bool keep = (argc >= 5 && std::strcmp(argv[4], "--keep") == 0);
        cmdPtrimWrite(c, off, val, !keep);
        return 0;
    }
    if (std::strcmp(argv[1], "--reg-read") == 0 && argc >= 3) {
        uint32_t off = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 16));
        uint32_t cnt = (argc >= 4) ? static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 0)) : 1U;
        cmdRegRead(c, off, cnt);
        return 0;
    }
    std::fprintf(stderr,
                 "Usage:\n"
                 "  %s --info\n"
                 "  %s --pcie-gen2 [targetSpeed=2]\n"
                 "  %s --ptrim-probe\n"
                 "  %s --ptrim-write <hex_off> <hex_val> [--keep]\n"
                 "  %s --reg-read <hex_off> [count]\n",
                 argv[0], argv[0], argv[0], argv[0], argv[0]);
    return 1;
}
