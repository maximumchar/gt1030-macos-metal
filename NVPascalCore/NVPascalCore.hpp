#ifndef NV_PASCAL_CORE_HPP
#define NV_PASCAL_CORE_HPP

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include "NVPascalAcr.hpp"
#include "NVPascalPmu.hpp"
#include "NVPascalFifo.hpp"
#include "NVPascalGr.hpp"
#include "NVPascalMemory.hpp"

// Pascal (GP108) BAR0 MMIO Register Offsets
enum : uint32_t {
    // PMC (Master Control)
    NV_PMC_BOOT_0                  = 0x00000000U, // Chip architecture & stepping (expect 0x138000a1)
    NV_PMC_BOOT_1                  = 0x00000004U, // Endian & boot config
    NV_PMC_INTR_0                  = 0x00000100U, // Top-level interrupt status
    NV_PMC_INTR_EN_0               = 0x00000140U, // Top-level interrupt enable
    NV_PMC_ENABLE                  = 0x00000200U, // Engine power/reset mask (PFIFO, PGRAPH, PDISP, CE)

    // PBUS / PRAMIN / PCFG
    NV_PBUS_BAR0_WINDOW            = 0x00001700U, // Controls 1 MB PRAMIN sliding window at 0x700000
    NV_PBUS_BAR0_WINDOW_BASE_MASK  = 0x00FFFFFFU, // Bits [23:0]: physical address >> 16 (64 KB aligned)
    NV_PBUS_BAR0_WINDOW_TARGET_SHIFT = 24U,       // Bits [25:24]: target aperture
    NV_PBUS_BAR0_WINDOW_TARGET_VID   = 0x0U,      // Local VRAM (VID_MEM)
    NV_PBUS_BAR0_WINDOW_TARGET_SYS_COH = 0x2U,    // Coherent system memory

    NV_PCFG_BASE                   = 0x00088000U, // Relocated PCI config mirror on Maxwell/Pascal
    NV_PCFG_PCI_NV_0               = 0x00088000U, // PCI Vendor/Device ID mirror (expect 0x1d0110de)
    NV_PCFG_PCI_NV_1               = 0x00088004U, // PCI Command/Status mirror

    // PTOP (Topology) & Fuse Floorsweep
    NV_FUSE_STATUS_OPT_GPC         = 0x00021C1CU, // Disabled/floorswept GPC mask
    NV_FUSE_STATUS_OPT_TPC_GPC_BASE = 0x00021C38U, // Disabled TPC mask per GPC (+ 4 * gpc)
    NV_PTOP_SCAL_NUM_GPCS          = 0x00022430U, // Max GPC count
    NV_PTOP_SCAL_NUM_TPC_PER_GPC   = 0x00022434U, // Max TPC count per GPC
    NV_PTOP_SCAL_NUM_FBPAS         = 0x00022438U, // Max FBPA (memory partition) count
    NV_PTOP_SCAL_NUM_CES           = 0x0002243CU, // Max Copy Engine count (architecture-dependent)
    NV_PTOP_HW_MISC_DISABLE        = 0x00022500U, // Hardware-disabled engine flags
    NV_PTOP_DEVICE_INFO_BASE       = 0x00022700U, // Device topology table entries (up to 64 * 4B)
    NV_PTOP_DEVICE_INFO_COUNT      = 64U,

    // PFB / MMU / WPR
    NV_PFB_PRI_MMU_CTRL                = 0x00100C80U, // MMU TLB invalidate / status
    NV_PFB_PRI_MMU_INVALIDATE_PDB      = 0x00100CB8U, // PDB low 32 bits
    NV_PFB_PRI_MMU_WPR_INFO            = 0x00100CD4U, // WPR region query (write index 2/3, read addr >> 8)
    NV_PFB_PRI_MMU_INVALIDATE          = 0x00100CBCU, // Trigger TLB invalidate
    NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE  = 0x00100CE0U, // VRAM range (lower_mag, lower_scale, ECC)
    NV_PFB_PRI_MMU_INVALIDATE_PDB_HI   = 0x00100CECU, // PDB high 32 bits

    // PBUS BAR1/BAR2 Bind Blocks
    NV_PBUS_BAR1_BLOCK                 = 0x00001704U,
    NV_PBUS_BAR_BIND_STATUS            = 0x00001710U,
    NV_PBUS_BAR2_BLOCK                 = 0x00001714U,

    // PEXTDEV (Straps)
    NV_PEXTDEV_BOOT_0              = 0x00101000U, // Hardware straps (crystal freq, RAM type, ROM)

    // PTRIM (Clocks & PLLs)
    NV_PTRIM_SYS_GPCPLL_CFG        = 0x00137000U, // Core GPCPLL config (bit 0 = enable)
    NV_PTRIM_SYS_GPCPLL_COEFF      = 0x00137004U, // Core GPCPLL coefficients (M/N/P)
    NV_PTRIM_SYS_XBARPLL_CFG       = 0x00137020U, // Crossbar PLL config
    NV_PTRIM_SYS_XBARPLL_COEFF     = 0x00137024U, // Crossbar PLL coefficients
    NV_PTRIM_SYS_SYSPLL_CFG        = 0x00137040U, // System PLL config
    NV_PTRIM_SYS_SYSPLL_COEFF      = 0x00137044U, // System PLL coefficients
    NV_PTRIM_SYS_LTCPLL_CFG        = 0x001370E0U, // L2/LTC PLL config
    NV_PTRIM_SYS_LTCPLL_COEFF      = 0x001370E4U, // L2/LTC PLL coefficients
    NV_PTRIM_SYS_SEL_VCO           = 0x00137100U, // VCO vs bypass clock select
    NV_PTRIM_SYS_OUT_LDIV_BASE     = 0x00137120U, // Linear divider outputs (+ 4 * idx)
    NV_PTRIM_SYS_ALT_LDIV_BASE     = 0x00137140U, // Alternate divider outputs (+ 4 * idx)
    NV_PTRIM_SYS_GPC2CLK_OUT       = 0x00137250U, // GPC2CLK output divider/mux

    // PGRAPH (0x400000) Core Control & Status
    NV_PGRAPH_INTR                     = 0x00400100U,
    NV_PGRAPH_EXCEPTION                = 0x00400108U,
    NV_PGRAPH_STATUS                   = 0x00400700U,
    NV_PGRAPH_TRAPPED_ADDR             = 0x00400704U,
    NV_PGRAPH_TRAPPED_DATA_LOW         = 0x00400708U,
    NV_PGRAPH_TRAPPED_DATA_HIGH        = 0x0040070CU,

    // PROM / PRAMIN / PDISP VBIOS Shadow
    NV_PROM_BASE                   = 0x00300000U, // ROM / VBIOS direct MMIO window
    NV_PROM_MAX_SIZE               = 0x00100000U, // 1 MB max PROM span
    NV_PDISP_VGA_WORKSPACE_BASE    = 0x00619F04U, // VBIOS shadow workspace pointer in VRAM
    NV_PRAMIN_BASE                 = 0x00700000U, // 1 MB sliding VRAM aperture
    NV_PRAMIN_SIZE                 = 0x00100000U,
    NV_PRAMIN_ALIGN                = 0x00010000U, // 64 KB BAR0_WINDOW alignment
};

struct NVEngineInfo {
    bool     present {false};
    uint32_t type    {0};
    uint32_t inst    {0};
    uint32_t priBase {0};
    uint32_t resetBit {0};
    bool     hasReset {false};
    uint32_t intrBit {0};
    bool     hasIntr {false};
    uint32_t faultId {0};
    bool     hasFault {false};
    uint32_t runlist {0};
    bool     hasRunlist {false};
};

class NVPascalCore : public IOService {
    OSDeclareDefaultStructors(NVPascalCore)

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    void free() override;

    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

    // BAR0 MMIO Register Helpers
    uint32_t regRead32(uint32_t offset) const;
    void     regWrite32(uint32_t offset, uint32_t value) const;
    uint32_t regMask32(uint32_t offset, uint32_t clearMask, uint32_t setMask) const;
    bool     regWaitMask32(uint32_t offset,
                           uint32_t mask,
                           uint32_t expected,
                           uint32_t timeoutUs = 100000U) const;

    // PRAMIN (1 MB BAR0 Sliding VRAM Window) Helpers
    bool     setPraminWindow(uint64_t vramAddr, uint64_t *windowBaseOut = nullptr);
    uint32_t praminRead32(uint64_t vramAddr);
    void     praminWrite32(uint64_t vramAddr, uint32_t value);
    bool     praminReadBytes(uint64_t vramAddr, void *dst, size_t len);
    bool     praminWriteBytes(uint64_t vramAddr, const void *src, size_t len);
    IOLock  *getMmuFlushLock() const { return fMmuFlushLock; }

    // Memory & VRAM Allocators (M2.3 bump -> M3 coalescing free-list)
    uint64_t vramAlloc(uint64_t size, uint64_t align = 4096ULL, bool zeroFill = true);
    void     vramFree(uint64_t addr, uint64_t size);
    bool     vramInitDynamicAllocator();
    uint64_t vramAvailableBytes() const;
    uint64_t getVramSizeBytes() const { return fVramSizeBytes; }
    uint64_t getVramAllocCursor() const { return fVramAllocCeiling; }

    // BAR1 / BAR2 & Engine Topology Accessors
    IOPCIDevice         *getPciDevice() const { return fPciDevice; }
    volatile uint8_t    *getBar2Virt() const { return fBar2Virt; }
    IOByteCount          getBar2Len()  const { return fBar2Len; }
    NVBar1Manager       &getBar1Manager() { return fBar1; }
    const NVBar1Manager &getBar1Manager() const { return fBar1; }
    NVPascalFifo        &getFifo() { return fFifo; }
    const NVPascalFifo  &getFifo() const { return fFifo; }
    const NVPascalGrState &getGrState() const { return fGrState; }
    NVPascalGrState       &getGrStateMutable() { return fGrState; }
    const NVPascalPmuState &getPmu() const { return fPmu; }
    NVPascalPmuState       &getPmuMutable() { return fPmu; }
    const NVSec2Queues    &getSec2Queues() const { return fSec2Queues; }

    virtual IOReturn newUserClient(task_t owningTask,
                                   void *securityID,
                                   UInt32 type,
                                   OSDictionary *properties,
                                   IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    IOReturn callPlatformFunction(const OSSymbol *functionName,
                                  bool waitForFunction,
                                  void *param1,
                                  void *param2,
                                  void *param3,
                                  void *param4) APPLE_KEXT_OVERRIDE;
    const NVEngineInfo  &getGrInfo()   const { return fGrInfo; }
    const NVEngineInfo  &getSec2Info() const { return fSec2Info; }
    const NVEngineInfo  &getCeInfo(uint32_t idx) const {
        return fCeInfo[(idx < 4U) ? idx : 0U];
    }
    uint32_t getCeCount() const { return fCeCount; }
    uint32_t getChipset() const { return fChipset; }
    const uint8_t *getVbiosData() const { return fVbiosData; }
    uint32_t       getVbiosDataSize() const { return fVbiosDataSize; }

    void dumpFaultStatus(const char *tag) const;
    static bool isPriError(uint32_t val);

private:

    // M2.1 Hardware Probes
    bool probeCoreAndConfig();
    void probeVramSize();
    void probeVbios();
    void probeTopology();
    void probeClocksAndPrivMasks();
    bool verifyEmbeddedFirmware();

    // VBIOS Parsing Helper (reads from PRAMIN shadow or PCI Expansion ROM BAR4)
    bool     vbiosReadBytes(IOMemoryMap *romMap, bool fromPramin, uint64_t baseOffset, uint32_t relOffset, void *dst, size_t len);
    void     inspectVbiosImage(const char *sourceName, IOMemoryMap *romMap, bool fromPramin, uint64_t baseOffset);

    // PLL Helper & Teardown
    bool setPraminWindowLocked(uint64_t vramAddr, uint64_t *windowBaseOut = nullptr);
    void logPllDomain(const char *name, uint32_t cfgOffset, uint32_t coeffOffset, uint32_t refKHz) const;
    void releaseEventSources();
    void releaseResources();

    static void interruptOccurred(OSObject *owner, IOInterruptEventSource *src, int count);
    static void watchdogTimeout(OSObject *owner, IOTimerEventSource *timer);

    IOPCIDevice *fPciDevice {nullptr};
    IOMemoryMap *fBar0Map   {nullptr};
    IOMemoryMap *fBar2Map   {nullptr};

    volatile uint8_t *fBar0Virt {nullptr};
    IOByteCount       fBar0Len  {0};
    volatile uint8_t *fBar2Virt {nullptr};
    IOByteCount       fBar2Len  {0};

    uint64_t      fPraminWindowBase {~0ULL};
    IOSimpleLock *fPraminLock       {nullptr};
    IOLock       *fMmuFlushLock     {nullptr};
    uint64_t fVramSizeBytes    {0};
    uint64_t fVramAllocFloor   {0x02000000ULL}; // Keep first 32 MB reserved for UEFI GOP
    uint64_t fVramAllocCeiling {0};
    uint64_t fVbiosShadowAddr  {0};
    uint8_t *fVbiosData        {nullptr};
    uint32_t fVbiosDataSize    {0};
    uint32_t fChipset          {0};
    uint32_t fCrystalKHz       {27000U};
    uint32_t fMaxGpcs          {0};
    uint32_t fMaxTpcPerGpc     {0};
    uint32_t fNumFbpas         {0};
    uint32_t fMaxStage         {4U};
    bool     fBar2Bound        {false};
    bool     fAcrBooted        {false};
    bool     fPmuBooted        {false};
    bool     fGrInitialized    {false};

    NVEngineInfo fGrInfo   {};
    NVEngineInfo fSec2Info {};
    NVEngineInfo fCeInfo[4]{};
    uint32_t     fCeCount  {0};

    NVRangeAllocator        fVramHeap {};
    NVBar1Manager           fBar1 {};
    NVSec2Queues            fSec2Queues {};
    NVPascalPmuState        fPmu {};
    NVPascalGrState         fGrState {};
    NVPascalFifo            fFifo {};
    IOWorkLoop             *fWorkLoop {nullptr};
    IOInterruptEventSource *fIntrSource {nullptr};
    IOTimerEventSource     *fWatchdogTimer {nullptr};
    bool                    fBar1Bound {false};
    bool                    fFifoInitialized {false};
    bool                    fSuspended {false};
};

#endif // NV_PASCAL_CORE_HPP
