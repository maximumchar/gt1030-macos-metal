#ifndef NV_PASCAL_VBIOS_HPP
#define NV_PASCAL_VBIOS_HPP

#include <stddef.h>
#include <stdint.h>

// Freestanding GP108 VBIOS (PCI ROM / BIT / DCB 4.x / GPIO / I2C / TMDS) & VESA EDID 1.3/1.4 Parser

enum NVDcbOutputType : uint8_t {
    kNvDcbOutAnalog  = 0x0,
    kNvDcbOutTv      = 0x1,
    kNvDcbOutTmds    = 0x2,
    kNvDcbOutLvds    = 0x3,
    kNvDcbOutDp      = 0x6,
    kNvDcbOutEol     = 0xE,
    kNvDcbOutUnused  = 0xF,
};

enum NVConnectorType : uint8_t {
    kNvConnVga       = 0x00,
    kNvConnDviI      = 0x30,
    kNvConnDviD      = 0x31,
    kNvConnDp        = 0x46,
    kNvConnMiniDp    = 0x47,
    kNvConnHdmiA     = 0x61,
    kNvConnHdmiC     = 0x63,
    kNvConnUnknown   = 0xFF,
};

struct NVDcbOutputEntry {
    bool            valid {false};
    NVDcbOutputType type {kNvDcbOutUnused};
    uint8_t         i2cIdx {0};
    uint8_t         headsMask {0};
    uint8_t         connectorIdx {0};
    uint8_t         busIdx {0};
    uint8_t         location {0};     // 0=on-chip, 1=external
    uint8_t         orMask {0};       // SOR/DAC mask
    uint8_t         sorIdx {0};       // Decoded first bit index in orMask
    uint8_t         linkMask {0};     // DCB TMDS link mask (1=A, 2=B, 3=dual)
    bool            dualLink {false};
    uint32_t        maxFreqKHz {0};   // Link max clock in kHz
    uint32_t        rawWord0 {0};
    uint32_t        rawWord1 {0};
};

struct NVDcbConnectorEntry {
    bool            valid {false};
    uint8_t         type {kNvConnUnknown};
    uint8_t         index {0};
    uint8_t         hpdGpioTag {0xFF};
    uint8_t         dpExtIdx {0};
};

struct NVDcbGpioEntry {
    bool     valid {false};
    uint8_t  pin {0xFF};
    uint8_t  func {0xFF};
    uint8_t  stateDefault {0};
    bool     activeLow {false};
};

struct NVDcbI2cEntry {
    bool     valid {false};
    uint8_t  type {0xFF};
    uint8_t  pmgrPort {0x1F};
    uint8_t  auxCh {0x1F};
    uint16_t speedKHz {100};
    uint32_t rawWord {0};
};

struct NVPascalVpllLimits {
    bool     valid {false};
    uint8_t  ver {0};
    uint32_t reg {0};
    uint32_t refClkKHz {27000};
    uint32_t minVcoKHz {1000000};
    uint32_t maxVcoKHz {2500000};
    uint32_t minInKHz {13500};
    uint32_t maxInKHz {54000};
    uint8_t  minM {1};
    uint8_t  maxM {8};
    uint8_t  minN {8};
    uint8_t  maxN {255};
    uint8_t  minP {1};
    uint8_t  maxP {63};
};

struct NVPascalVbiosInfo {
    bool     valid {false};
    uint32_t romImageOffset {0};
    uint32_t romImageLength {0};
    uint16_t vendorId {0};
    uint16_t deviceId {0};

    bool     hasBit {false};
    uint16_t bitOffset {0};
    uint16_t bitVersion {0};
    uint32_t biosVersion {0};   // Token 'B' / 'i' version dword
    uint16_t dcbOffset {0};
    uint16_t clkTableOffset {0};
    uint16_t tmdsTableOffset {0};
    uint16_t dispTableOffset {0};

    NVPascalVpllLimits vpllLimits {};

    bool     hasDcb {false};
    uint8_t  dcbVersion {0};
    uint16_t i2cTableOffset {0};
    uint16_t gpioTableOffset {0};
    uint16_t connTableOffset {0};

    static constexpr uint32_t kMaxOutputs    = 16U;
    static constexpr uint32_t kMaxConnectors = 16U;
    static constexpr uint32_t kMaxGpios      = 32U;
    static constexpr uint32_t kMaxI2cPorts   = 16U;

    uint32_t            outputCount {0};
    NVDcbOutputEntry    outputs[kMaxOutputs] {};

    uint32_t            connectorCount {0};
    NVDcbConnectorEntry connectors[kMaxConnectors] {};

    uint32_t            gpioCount {0};
    NVDcbGpioEntry      gpios[kMaxGpios] {};

    uint32_t            i2cCount {0};
    NVDcbI2cEntry       i2cPorts[kMaxI2cPorts] {};
};

struct NVPascalTimingDesc {
    bool     valid {false};
    uint32_t pixelClockKHz {0};
    uint16_t hActive {0};
    uint16_t hBlank {0};
    uint16_t hSyncOffset {0};
    uint16_t hSyncWidth {0};
    uint16_t vActive {0};
    uint16_t vBlank {0};
    uint16_t vSyncOffset {0};
    uint16_t vSyncWidth {0};
    uint16_t widthMm {0};
    uint16_t heightMm {0};
    bool     hSyncPositive {false};
    bool     vSyncPositive {false};
    bool     interlaced {false};
    uint32_t refreshMilliHz {0};
};

struct NVPascalEdidInfo {
    bool     valid {false};
    uint16_t mfgIdBe {0};
    char     mfgName[4] {};
    uint16_t productCode {0};
    uint32_t serialNumber {0};
    uint8_t  version {0};
    uint8_t  revision {0};
    bool     digitalInput {false};
    uint8_t  bpc {8};
    uint8_t  extensionCount {0};

    bool     hasHdmiVsdb {false};
    bool     hasHdmi2HfVsdb {false};
    uint32_t maxTmdsClockKHz {0};

    static constexpr uint32_t kMaxTimings = 8U;
    uint32_t           timingCount {0};
    NVPascalTimingDesc timings[kMaxTimings] {};
};

struct NVPascalVpllConfig {
    bool     valid {false};
    uint32_t targetKHz {0};
    uint32_t actualKHz {0};
    uint32_t m {1};
    uint32_t n {1};
    uint32_t pl {1};
};

bool nvParseVbiosRom(const uint8_t *rom, size_t len, NVPascalVbiosInfo &out);
bool nvParseEdid(const uint8_t *edid, size_t len, NVPascalEdidInfo &out);
bool nvSolveVpllMnp(uint32_t targetKHz,
                    uint32_t crystalKHz,
                    NVPascalVpllConfig &out,
                    const NVPascalVpllLimits *limits = nullptr);
const char *nvDcbOutputTypeName(NVDcbOutputType type);
const char *nvConnectorTypeName(uint8_t connType);

#endif // NV_PASCAL_VBIOS_HPP
