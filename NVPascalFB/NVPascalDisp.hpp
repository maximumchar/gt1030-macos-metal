#ifndef NV_PASCAL_DISP_HPP
#define NV_PASCAL_DISP_HPP

#include <stddef.h>
#include <stdint.h>
#include "NVPascalVbios.hpp"

// GP108 PDISP / PMGR / PRAMIN Hardware Constants & Register Helpers
enum : uint32_t {
    NV_DISP_PBUS_BAR0_WINDOW       = 0x00001700U,
    NV_DISP_PBUS_BAR1_BLOCK        = 0x00001704U,
    NV_DISP_FB_FLUSH               = 0x00070000U,
    NV_DISP_PRAMIN_BASE            = 0x00700000U,

    NV_DISP_PDISP_BASE             = 0x00610000U,
    NV_DISP_PDISP_INST             = 0x00610010U,
    NV_DISP_PDISP_CAP_HEADS        = 0x00610018U,
    NV_DISP_PDISP_INTR_0           = 0x00610088U,
    NV_DISP_PDISP_INTR_CH_EN       = 0x00610090U,
    NV_DISP_PDISP_FE_CLASSES       = 0x0061009CU,
    NV_DISP_PDISP_INTR_ERR_EN      = 0x006100A0U,
    NV_DISP_PDISP_INTR_SV          = 0x006100ACU,
    NV_DISP_PDISP_INTR_EN          = 0x006100B0U,
    NV_DISP_PDISP_SV_ACK           = 0x006101D0U,
    NV_DISP_PDISP_SV_HEAD_MASK     = 0x006101D4U,
    NV_DISP_PDISP_CHAN_CTL_BASE    = 0x00610490U,
    NV_DISP_PDISP_CHAN_PUSH_BASE   = 0x00611494U,
    NV_DISP_PDISP_TOP_CAPS         = 0x00612004U,
    NV_DISP_PDISP_HEAD_RGCLK_BASE  = 0x00612200U,
    NV_DISP_PDISP_SOR_CLK_BASE     = 0x00612300U,
    NV_DISP_PDISP_VBIOS_HANDOFF    = 0x006194E8U,
    NV_DISP_PDISP_VGA_BASE         = 0x00619F04U,
    NV_DISP_PDISP_CHAN_PUT_BASE    = 0x00640000U,
    NV_DISP_PDISP_CHAN_GET_BASE    = 0x00640004U,

    // PMGR GPIO & I2C base offsets (GF119+/GP108)
    NV_DISP_PMGR_I2C0_CFG          = 0x0000E100U,
    NV_DISP_PMGR_I2C_STRIDE        = 0x00000020U,
    NV_DISP_PMGR_I2C_OVERRIDE_OFF  = 0x0000D014U, // gf119_i2c_bus bit-bang addr base
    NV_DISP_PMGR_I2C_OVERRIDE_STR  = 0x00000020U,
    NV_DISP_PMGR_HYBRID_PAD_CTL    = 0x0000D970U, // gm200_i2c_pad_mode (+ aux * 0x50)
    NV_DISP_PMGR_HYBRID_PAD_CFG    = 0x0000D97CU, // bit 0 = power down / off
    NV_DISP_PMGR_HYBRID_PAD_STR    = 0x00000050U,
    NV_DISP_PMGR_GPIO_CTRL_BASE    = 0x0000D610U, // gf119_gpio (+ pin * 4), bit 14 = sense

    // Well-known EVO Core Channel ContextDMA handles inside disp->inst RAMHT
    NV_DISP_HANDLE_VRAM_ISO        = 0xB0000001U,
    NV_DISP_HANDLE_SYNC_NTFY       = 0xB0000002U,
    NV_DISP_INST_BYTES             = 0x00010000U,
    NV_DISP_RAMHT_BYTES            = 0x00001000U,
    NV_DISP_RAMHT_BITS             = 9U,
    NV_DISP_DMAOBJ_VRAM_OFF        = 0x00001000U,
    NV_DISP_DMAOBJ_SYNC_OFF        = 0x00001100U,
};

struct NVPascalDispRegs {
    bool     hasDisplayEngine {false};
    uint32_t capHeadsRaw {0};
    uint32_t vgaWorkspaceReg {0};
    uint64_t vgaWorkspaceVram {0};
    bool     vgaWorkspaceValid {false};
};

struct NVPascalDispModeSpec {
    uint32_t width {1920U};
    uint32_t height {1080U};
    uint32_t hBlank {280U};
    uint32_t hSyncOffset {88U};
    uint32_t hSyncWidth {44U};
    uint32_t vBlank {45U};
    uint32_t vSyncOffset {4U};
    uint32_t vSyncWidth {5U};
    bool     hSyncPositive {true};
    bool     vSyncPositive {true};
    uint32_t pixelClockKHz {148500U};
    uint64_t fbVramPhys {0};
    uint32_t fbPitchBytes {7680U};
};

struct NVPascalEvoRaster {
    uint32_t hActive {0};
    uint32_t hSyncEnd {0};
    uint32_t hBlankEnd {0};
    uint32_t hBlankStart {0};
    uint32_t vActive {0};
    uint32_t vSyncEnd {0};
    uint32_t vBlankEnd {0};
    uint32_t vBlankStart {0};
    uint32_t vBlank2Start {1U};
    uint32_t vBlank2End {0U};
};

struct NVPascalDispHwState {
    bool                 initialized {false};
    uint8_t              headIdx {0U};
    uint8_t              sorIdx {0U};
    uint8_t              linkMask {2U}; // 1=single-A, 2=single-B, 3=dual
    bool                 isHdmi {true};
    uint64_t             vramApertureSize {0x80000000ULL};
    uint64_t             instVramPhys {0};
    uint64_t             pushVramPhys {0};
    uint64_t             syncVramPhys {0};
    volatile uint32_t   *pushCpu {nullptr};
    volatile uint32_t   *syncCpu {nullptr};
    uint32_t             pushMaxDwords {1000U};
    uint32_t             pushPutDwords {0U};
    NVPascalVpllLimits   vpllLimits {};
};

// Hardware-agnostic PDISP instance table & EVO NV907D pushbuffer builders (also offline unit-tested)
bool nvDispBuildInstTable(uint8_t *instBuf64K,
                          size_t instBufSize,
                          uint64_t vramApertureBytes,
                          uint64_t syncVramPhys);
void nvDispComputeEvoRaster(const NVPascalDispModeSpec &mode, NVPascalEvoRaster &out);
uint32_t nvDispEncodeCoreModesetPush(uint32_t *dstDwords,
                                     uint32_t maxDwords,
                                     uint8_t headIdx,
                                     uint8_t sorIdx,
                                     uint8_t linkMask,
                                     const NVPascalDispModeSpec &mode,
                                     uint32_t syncHandle,
                                     uint32_t isoHandle);

#ifdef KERNEL
class IOPCIDevice;
class IOMemoryMap;

bool nvDispProbeHardware(volatile uint8_t *bar0, uint32_t bar0Len, NVPascalDispRegs &out);
bool nvDispReadVbiosFromBar0OrRom(volatile uint8_t *bar0,
                                  uint32_t bar0Len,
                                  IOPCIDevice *pci,
                                  NVPascalVbiosInfo &vbiosOut,
                                  const char *&sourceOut);

// Low-level PMGR DDC/I2C & GPIO HPD control
void nvDispI2cInitPort(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, uint8_t auxCh);
bool nvDispI2cReadLines(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, bool &sclHigh, bool &sdaHigh);
void nvDispI2cDriveLines(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t port, bool sclOut, bool sdaOut);
bool nvDispI2cReadEdid(volatile uint8_t *bar0,
                       uint32_t bar0Len,
                       uint8_t port,
                       uint8_t auxCh,
                       uint8_t *edidOut256,
                       size_t &edidLenOut);
bool nvDispGpioSense(volatile uint8_t *bar0, uint32_t bar0Len, uint8_t pin, bool activeLow);

// GP108 PDISP + EVO Core bringup & Supervisor modeset execution
bool nvDispInitEngine(volatile uint8_t *bar0, uint32_t bar0Len, NVPascalDispHwState &state);
bool nvDispDetachSorForRetrain(volatile uint8_t *bar0,
                               uint32_t bar0Len,
                               NVPascalDispHwState &state);
bool nvDispModeset(volatile uint8_t *bar0,
                   uint32_t bar0Len,
                   NVPascalDispHwState &state,
                   const NVPascalDispModeSpec &mode,
                   NVPascalVpllConfig &vpllOut,
                   uint32_t &lastSvFlagsOut,
                   bool forceRetrain = false);
bool nvDispFlipScanoutOffset(volatile uint8_t *bar0,
                             uint32_t bar0Len,
                             NVPascalDispHwState &state,
                             uint64_t newFbVramPhys);
#endif // KERNEL

#endif // NV_PASCAL_DISP_HPP
