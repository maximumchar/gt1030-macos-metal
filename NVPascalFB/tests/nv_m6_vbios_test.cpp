#include "../NVPascalVbios.hpp"
#include "../NVPascalDisp.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

namespace {

void wr16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
}

void wr32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

void testVbiosBitAndDcb41() {
    std::vector<uint8_t> rom(8192, 0);

    // Image 0 (x86 codeType 0): 4 KB, vendor 0x10DE device 0x1D01 (GP108)
    rom[0] = 0x55;
    rom[1] = 0xAA;
    wr16(&rom[0x18], 0x0040);
    std::memcpy(&rom[0x40], "PCIR", 4);
    wr16(&rom[0x44], 0x10DE);
    wr16(&rom[0x46], 0x1D01);
    wr16(&rom[0x50], 8); // 8 * 512 = 4096 B
    rom[0x54] = 0x00;    // x86
    rom[0x55] = 0x80;    // last

    // Place BIT header at 0x0200: 0xFF 0xB8 'B' 'I' 'T' 0x00
    constexpr uint16_t kBit = 0x0200;
    rom[kBit + 0] = 0xFF;
    rom[kBit + 1] = 0xB8;
    rom[kBit + 2] = 'B';
    rom[kBit + 3] = 'I';
    rom[kBit + 4] = 'T';
    rom[kBit + 5] = 0x00;
    wr16(&rom[kBit + 6], 0x0100);
    rom[kBit + 8]  = 12; // hdr size
    rom[kBit + 9]  = 6;  // token size
    rom[kBit + 10] = 3;  // token count

    // Token 0: 'i' -> version at 0x0240
    rom[kBit + 12] = 'i';
    wr16(&rom[kBit + 14], 4);
    wr16(&rom[kBit + 16], 0x0240);
    wr32(&rom[0x0240], 0x86080018U);

    // Token 1: 'D' -> pointer to DCB at 0x0300 stored at 0x0244
    rom[kBit + 18] = 'D';
    wr16(&rom[kBit + 20], 2);
    wr16(&rom[kBit + 22], 0x0244);
    wr16(&rom[0x0244], 0x0300);

    // Token 2: 'T' -> TMDS table pointer stored at 0x0246
    rom[kBit + 24] = 'T';
    wr16(&rom[kBit + 26], 2);
    wr16(&rom[kBit + 28], 0x0246);
    wr16(&rom[0x0246], 0x0400);

    // DCB 4.1 at 0x0300
    constexpr uint16_t kDcb = 0x0300;
    rom[kDcb + 0] = 0x41;
    rom[kDcb + 1] = 26;
    rom[kDcb + 2] = 3;
    rom[kDcb + 3] = 8;
    wr16(&rom[kDcb + 4], 0x0340); // i2c table
    std::memcpy(&rom[kDcb + 6], "DCBD", 4);
    wr16(&rom[kDcb + 10], 0x0360); // gpio table
    wr16(&rom[kDcb + 20], 0x0380); // connector table

    // Entry 0: TMDS (HDMI-A on SOR1, I2C 0, head mask 0x3, 600 MHz -> 60 * 10 MHz)
    uint32_t w0 = static_cast<uint32_t>(kNvDcbOutTmds) | (0U << 4) | (3U << 8) | (0U << 12) | (2U << 24);
    uint32_t w1 = 0x01U | (60U << 16);
    wr32(&rom[kDcb + 26 + 0], w0);
    wr32(&rom[kDcb + 26 + 4], w1);

    // Entry 1: TMDS (SL-DVI-D on SOR0, I2C 1, dual=0, 165 MHz default)
    wr32(&rom[kDcb + 26 + 8], static_cast<uint32_t>(kNvDcbOutTmds) | (1U << 4) | (3U << 8) | (1U << 12) | (1U << 24));
    wr32(&rom[kDcb + 26 + 12], 0x01U);

    // Entry 2: End-of-list
    wr32(&rom[kDcb + 26 + 16], static_cast<uint32_t>(kNvDcbOutEol));

    // I2C table at 0x0340 (2 entries, hdr 4B, rec 4B)
    rom[0x0340] = 0x41; rom[0x0341] = 4; rom[0x0342] = 2; rom[0x0343] = 4;
    wr32(&rom[0x0344], (0x05U << 24) | 0x00100000U | 2U); // port 2 @ 400kHz
    wr32(&rom[0x0348], (0x05U << 24) | 0U);               // port 0 @ 100kHz

    // GPIO table at 0x0360 (1 entry, hdr 4B, rec 4B): HPD on pin 14
    rom[0x0360] = 0x41; rom[0x0361] = 4; rom[0x0362] = 1; rom[0x0363] = 4;
    wr32(&rom[0x0364], (0x07U << 8) | 14U);

    // Connector table at 0x0380 (2 entries, hdr 4B, rec 4B): HDMI-A + DVI-D
    rom[0x0380] = 0x41; rom[0x0381] = 4; rom[0x0382] = 2; rom[0x0383] = 4;
    wr32(&rom[0x0384], kNvConnHdmiA | (0U << 12));
    wr32(&rom[0x0388], kNvConnDviD | (1U << 12));

    NVPascalVbiosInfo info {};
    REQUIRE(nvParseVbiosRom(rom.data(), rom.size(), info));
    REQUIRE(info.valid);
    REQUIRE(info.vendorId == 0x10DEU && info.deviceId == 0x1D01U);
    REQUIRE(info.biosVersion == 0x86080018U);
    REQUIRE(info.dcbVersion == 0x41U);
    REQUIRE(info.outputCount == 2U);
    REQUIRE(info.outputs[0].type == kNvDcbOutTmds);
    REQUIRE(info.outputs[0].sorIdx == 1U);
    REQUIRE(info.outputs[0].maxFreqKHz == 600000U);
    REQUIRE(info.outputs[1].maxFreqKHz == 165000U);
    REQUIRE(info.connectorCount == 2U);
    REQUIRE(info.connectors[0].type == kNvConnHdmiA);
    REQUIRE(info.connectors[1].type == kNvConnDviD);
    REQUIRE(info.i2cCount == 2U && info.i2cPorts[0].pmgrPort == 2U && info.i2cPorts[0].speedKHz == 400U);
    REQUIRE(info.gpioCount == 1U && info.gpios[0].pin == 14U);

    std::printf("[PASS] GP108 VBIOS BIT/DCB 4.1: outputs=%u conns=%u (%s, %s) i2c=%u gpio=%u\n",
                info.outputCount, info.connectorCount,
                nvConnectorTypeName(info.connectors[0].type),
                nvConnectorTypeName(info.connectors[1].type),
                info.i2cCount, info.gpioCount);
}

void testEdid14AndCea861() {
    uint8_t edid[256] {};
    static const uint8_t kHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    std::memcpy(&edid[0], kHdr, 8);
    // MFG "DEL" -> D=4, E=5, L=12 -> ((4<<10)|(5<<5)|12) = 0x10AC (BE)
    edid[8] = 0x10; edid[9] = 0xAC;
    wr16(&edid[10], 0xA0B1);
    wr32(&edid[12], 0x12345678);
    edid[18] = 1; edid[19] = 4; // EDID 1.4
    edid[20] = 0xA0; // digital + 8 bpc
    edid[126] = 1;   // 1 CEA-861 extension block

    // DTD 0: 1920x1080 @ 60 Hz (148.50 MHz = 14850 * 10kHz, hBlank=280, vBlank=45)
    uint8_t *dtd = &edid[54];
    wr16(&dtd[0], 14850);
    dtd[2] = 1920 & 0xFFU;
    dtd[3] = 280 & 0xFFU;
    dtd[4] = static_cast<uint8_t>(((1920 >> 8) << 4) | (280 >> 8));
    dtd[5] = 1080 & 0xFFU;
    dtd[6] = 45 & 0xFFU;
    dtd[7] = static_cast<uint8_t>(((1080 >> 8) << 4) | (45 >> 8));
    dtd[8] = 88; dtd[9] = 44; dtd[10] = (4 << 4) | 5; dtd[11] = 0;
    dtd[12] = 527 & 0xFFU; dtd[13] = 296 & 0xFFU;
    dtd[14] = static_cast<uint8_t>(((527 >> 8) << 4) | (296 >> 8));
    dtd[17] = 0x1E; // digital sep sync, +H +V

    uint8_t sum0 = 0;
    for (int i = 0; i < 127; ++i) sum0 = static_cast<uint8_t>(sum0 + edid[i]);
    edid[127] = static_cast<uint8_t>(0U - sum0);

    // Extension block 1: CEA-861 with HDMI 1.4 VSDB (300 MHz) + HF-VSDB (600 MHz)
    uint8_t *cea = &edid[128];
    cea[0] = 0x02; cea[1] = 0x03; cea[2] = 4 + 8 + 6;
    // VSDB: tag=3 len=7 -> header 0x67
    cea[4] = (3U << 5) | 7U;
    cea[5] = 0x03; cea[6] = 0x0C; cea[7] = 0x00;
    cea[11] = 60; // 60 * 5MHz = 300 MHz
    // HF-VSDB: tag=3 len=5 -> header 0x65
    cea[12] = (3U << 5) | 5U;
    cea[13] = 0xD8; cea[14] = 0x5D; cea[15] = 0xC4;
    cea[17] = 120; // 120 * 5MHz = 600 MHz

    uint8_t sum1 = 0;
    for (int i = 0; i < 127; ++i) sum1 = static_cast<uint8_t>(sum1 + cea[i]);
    cea[127] = static_cast<uint8_t>(0U - sum1);

    NVPascalEdidInfo info {};
    REQUIRE(nvParseEdid(edid, sizeof(edid), info));
    REQUIRE(info.valid);
    REQUIRE(std::strcmp(info.mfgName, "DEL") == 0);
    REQUIRE(info.bpc == 8U);
    REQUIRE(info.hasHdmiVsdb && info.hasHdmi2HfVsdb);
    REQUIRE(info.maxTmdsClockKHz == 600000U);
    REQUIRE(info.timingCount == 1U);
    REQUIRE(info.timings[0].hActive == 1920U && info.timings[0].vActive == 1080U);
    REQUIRE(info.timings[0].pixelClockKHz == 148500U);
    REQUIRE(info.timings[0].refreshMilliHz >= 59990U && info.timings[0].refreshMilliHz <= 60010U);

    // Negative test: corrupt checksum must fail cleanly
    edid[127] ^= 0x01;
    NVPascalEdidInfo badInfo {};
    REQUIRE(!nvParseEdid(edid, sizeof(edid), badInfo));

    std::printf("[PASS] EDID 1.4 + CEA-861: mfg=%s %ux%u @ %u mHz maxTmds=%u MHz (bad checksum rejected)\n",
                info.mfgName, info.timings[0].hActive, info.timings[0].vActive,
                info.timings[0].refreshMilliHz, info.maxTmdsClockKHz / 1000U);
}

void testVpllSolver() {
    const struct { uint32_t kHz; const char *label; } kModes[] = {
        { 148500U, "1080p60" },
        { 235040U, "1080p100" },
        {  74250U, "720p60" },
        { 594000U, "4K60" },
    };
    for (const auto &mode : kModes) {
        NVPascalVpllConfig cfg {};
        REQUIRE(nvSolveVpllMnp(mode.kHz, 27000U, cfg));
        REQUIRE(cfg.valid);
        uint32_t diff = (cfg.actualKHz > mode.kHz) ? (cfg.actualKHz - mode.kHz) : (mode.kHz - cfg.actualKHz);
        REQUIRE(diff * 1000ULL <= mode.kHz); // <= 0.1%
        std::printf("[PASS] GP108 VPLL (%s): target=%u kHz actual=%u kHz (M=%u N=%u PL=%u)\n",
                    mode.label, cfg.targetKHz, cfg.actualKHz, cfg.m, cfg.n, cfg.pl);
    }
    NVPascalVpllConfig bad {};
    REQUIRE(!nvSolveVpllMnp(0U, 27000U, bad));
}

void testRealGp108Vbios(const char *romPath) {
    if (!romPath) return;
    std::FILE *fp = std::fopen(romPath, "rb");
    REQUIRE(fp != nullptr);
    std::vector<uint8_t> rom(131072U, 0U);
    size_t n = std::fread(rom.data(), 1U, rom.size(), fp);
    std::fclose(fp);
    REQUIRE(n >= 60416U);

    NVPascalVbiosInfo info {};
    REQUIRE(nvParseVbiosRom(rom.data(), n, info));
    REQUIRE(info.vendorId == 0x10DEU && info.deviceId == 0x1D01U);
    REQUIRE(info.dcbOffset == 0x5389U);
    REQUIRE(info.outputCount >= 2U);
    REQUIRE(info.outputs[0].type == kNvDcbOutTmds && info.outputs[0].sorIdx == 0U && info.outputs[0].linkMask == 1U);
    REQUIRE(info.outputs[1].type == kNvDcbOutTmds && info.outputs[1].sorIdx == 0U && info.outputs[1].linkMask == 2U);
    REQUIRE(info.connectors[info.outputs[1].connectorIdx].type == kNvConnHdmiA);
    REQUIRE(info.i2cPorts[info.outputs[1].i2cIdx].valid);
    REQUIRE(info.i2cPorts[info.outputs[1].i2cIdx].pmgrPort == 5U);
    REQUIRE(info.i2cPorts[info.outputs[1].i2cIdx].auxCh == 6U);
    REQUIRE(info.vpllLimits.valid);
    REQUIRE(info.vpllLimits.reg == 0x00614140U);

    NVPascalVpllConfig c60 {}, c100 {};
    REQUIRE(nvSolveVpllMnp(148500U, 0U, c60, &info.vpllLimits));
    REQUIRE(nvSolveVpllMnp(235040U, 0U, c100, &info.vpllLimits));
    REQUIRE(c60.actualKHz == 148500U && c60.m == 1U && c60.pl >= 1U && c60.pl <= 31U);
    REQUIRE(c100.actualKHz == 234900U && c100.m == 2U && c100.n == 87U && c100.pl == 5U);
    std::printf("[PASS] Real GP108 VBIOS: dcb=0x%04x out[1]=HDMI-A(SOR0 link=%u i2c=%u->pmgr=%u aux=%u) VPLL0=0x%08x 1080p60(%u/%u/%u) 1080p100(%u/%u/%u)\n",
                info.dcbOffset, info.outputs[1].linkMask, info.outputs[1].i2cIdx,
                info.i2cPorts[info.outputs[1].i2cIdx].pmgrPort, info.i2cPorts[info.outputs[1].i2cIdx].auxCh,
                info.vpllLimits.reg, c60.m, c60.n, c60.pl, c100.m, c100.n, c100.pl);
}

void testEvoPushAndInstTable() {
    std::vector<uint8_t> inst(NV_DISP_INST_BYTES, 0U);
    REQUIRE(!nvDispBuildInstTable(inst.data(), 4096U, 0x80000000ULL, 0x7F000000ULL));
    REQUIRE(nvDispBuildInstTable(inst.data(), inst.size(), 0x80000000ULL, 0x7F000000ULL));

    // Verify both ContextDMA handles appear in the 512-entry (4 KB) RAMHT table.
    bool foundVramHandle = false;
    bool foundSyncHandle = false;
    for (uint32_t off = 0; off < NV_DISP_RAMHT_BYTES; off += 8U) {
        uint32_t h = static_cast<uint32_t>(inst[off]) |
                     (static_cast<uint32_t>(inst[off + 1U]) << 8U) |
                     (static_cast<uint32_t>(inst[off + 2U]) << 16U) |
                     (static_cast<uint32_t>(inst[off + 3U]) << 24U);
        if (h == NV_DISP_HANDLE_VRAM_ISO) {
            foundVramHandle = true;
        } else if (h == NV_DISP_HANDLE_SYNC_NTFY) {
            foundSyncHandle = true;
        }
    }
    REQUIRE(foundVramHandle && foundSyncHandle);

    // Verify 1080p60 CEA-861 raster and 1080p100 CVT-RB raster computations.
    NVPascalDispModeSpec m60 {};
    m60.width = 1920U;
    m60.height = 1080U;
    m60.hBlank = 280U;
    m60.hSyncOffset = 88U;
    m60.hSyncWidth = 44U;
    m60.vBlank = 45U;
    m60.vSyncOffset = 4U;
    m60.vSyncWidth = 5U;
    m60.pixelClockKHz = 148500U;
    m60.fbVramPhys = 0x78000000ULL;
    m60.fbPitchBytes = 7680U;

    NVPascalEvoRaster r60 {};
    nvDispComputeEvoRaster(m60, r60);
    REQUIRE(r60.hActive == 2200U && r60.hSyncEnd == 43U && r60.hBlankEnd == 191U && r60.hBlankStart == 2111U);
    REQUIRE(r60.vActive == 1125U && r60.vSyncEnd == 4U && r60.vBlankEnd == 40U && r60.vBlankStart == 1120U);

    NVPascalDispModeSpec m100 = m60;
    m100.hBlank = 160U;
    m100.hSyncOffset = 48U;
    m100.hSyncWidth = 32U;
    m100.vBlank = 50U;
    m100.vSyncOffset = 3U;
    m100.vSyncWidth = 5U;
    m100.pixelClockKHz = 235040U;

    NVPascalEvoRaster r100 {};
    nvDispComputeEvoRaster(m100, r100);
    REQUIRE(r100.hActive == 2080U && r100.hSyncEnd == 31U && r100.hBlankEnd == 111U && r100.hBlankStart == 2031U);
    REQUIRE(r100.vActive == 1130U && r100.vSyncEnd == 4U && r100.vBlankEnd == 46U && r100.vBlankStart == 1126U);

    std::vector<uint32_t> push(256U, 0U);
    const uint32_t dwords = nvDispEncodeCoreModesetPush(
        push.data(), static_cast<uint32_t>(push.size()), 0U, 0U, 2U, m60,
        NV_DISP_HANDLE_SYNC_NTFY, NV_DISP_HANDLE_VRAM_ISO);
    REQUIRE(dwords > 40U && dwords <= 256U);
    // Final methods must be NV507D_UPDATE (0x0080 in 11:2) followed by SET_NOTIFIER_CONTROL disable (0x0084 in 11:2).
    REQUIRE(push[dwords - 4U] == ((1U << 18U) | 0x0080U));
    REQUIRE(push[dwords - 2U] == ((1U << 18U) | 0x0084U));
    std::printf("[PASS] PDISP inst/RAMHT & EVO NV907D pushbuffer builder: %u dwords (r60=%ux%u r100=%ux%u)\n",
                dwords, r60.hActive, r60.vActive, r100.hActive, r100.vActive);
}

} // namespace

int main(int argc, char **argv) {
    testVbiosBitAndDcb41();
    testEdid14AndCea861();
    testVpllSolver();
    testEvoPushAndInstTable();
    if (argc > 1) {
        testRealGp108Vbios(argv[1]);
    }
    std::printf("\n=== ALL M6 VBIOS, EDID & VPLL OFFLINE TESTS PASSED ===\n");
    return 0;
}
