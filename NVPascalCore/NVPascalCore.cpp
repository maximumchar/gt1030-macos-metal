#include "NVPascalCore.hpp"
#include "NVPascalIOSurfaceABI.hpp"
#include "NVPascalAcr.hpp"
#include "NVPascalFirmware.hpp"
#include "NVPascalGr.hpp"
#include "NVPascalUserClient.hpp"
#include <kern/debug.h>
#include <mach/kmod.h>

#define super IOService
OSDefineMetaClassAndStructors(NVPascalCore, IOService)

#define NV_LOG(fmt, ...) IOLog("NVPascalCore: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr uint64_t kInvalidPraminWindow = ~0ULL;

// Pascal PTOP_DEVICE_INFO entry tags (bits [1:0]) per gk104_top_parse
constexpr uint32_t kTopEntryInvalid    = 0x0U;
constexpr uint32_t kTopEntryData       = 0x1U;
constexpr uint32_t kTopEntryEnum       = 0x2U;
constexpr uint32_t kTopEntryEngineType = 0x3U;

const char *ptopEngineName(uint32_t type) {
    switch (type) {
    case 0x00U: return "GR";
    case 0x01U: return "CE0";
    case 0x02U: return "CE1";
    case 0x03U: return "CE2";
    case 0x08U: return "MSPDEC";
    case 0x09U: return "MSPPP";
    case 0x0AU: return "MSVLD";
    case 0x0BU: return "MSENC";
    case 0x0CU: return "VIC";
    case 0x0DU: return "SEC2";
    case 0x0EU: return "NVENC";
    case 0x10U: return "NVDEC";
    case 0x12U: return "IOCTRL";
    case 0x13U: return "CE";
    case 0x14U: return "GSP";
    case 0x15U: return "NVJPG";
    default:    return "UNKNOWN";
    }
}

struct PllSpec {
    const char *name;
    uint32_t    cfgOffset;
    uint32_t    coeffOffset;
};

constexpr PllSpec kPascalPlls[] = {
    { "GPCPLL",  NV_PTRIM_SYS_GPCPLL_CFG,  NV_PTRIM_SYS_GPCPLL_COEFF  },
    { "XBARPLL", NV_PTRIM_SYS_XBARPLL_CFG, NV_PTRIM_SYS_XBARPLL_COEFF },
    { "SYSPLL",  NV_PTRIM_SYS_SYSPLL_CFG,  NV_PTRIM_SYS_SYSPLL_COEFF  },
    { "LTCPLL",  NV_PTRIM_SYS_LTCPLL_CFG,  NV_PTRIM_SYS_LTCPLL_COEFF  },
};

struct PrivMaskProbe {
    const char *name;
    uint32_t    offset;
};

// Inspect privilege masks across clocks/PMU/PMGR (checked via isPriError before decoding)
constexpr PrivMaskProbe kPrivMaskProbes[] = {
    { "PTRIM_GPC_PLM_PROBE_0",  0x001373ECU },
    { "PTRIM_GPC_PLM_PROBE_1",  0x00137544U },
    { "PPWR_FALCON_SCTL",       0x0010A240U },
    { "PMGR_I2C0_CFG",          0x0000E100U },
};

uint32_t fnv1a32(const uint8_t *data, uint32_t size) {
    uint32_t h = 0x811C9DC5U;
    for (uint32_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 0x01000193U;
    }
    return h;
}

uint16_t readLe16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8));
}

template <typename ReadWordFn>
bool readBytesFromAlignedWords(uint64_t startAddr, void *dst, size_t len, ReadWordFn readWord) {
    if (!dst || len == 0) {
        return len == 0;
    }

    uint8_t *out = static_cast<uint8_t *>(dst);
    size_t   pos = 0;

    while (pos < len) {
        uint64_t cur        = startAddr + pos;
        uint64_t aligned    = cur & ~3ULL;
        uint32_t word       = readWord(aligned);
        size_t   byteInWord = static_cast<size_t>(cur & 3ULL);
        size_t   avail      = 4U - byteInWord;
        size_t   chunk      = (len - pos < avail) ? (len - pos) : avail;

        for (size_t i = 0; i < chunk; ++i) {
            out[pos + i] = static_cast<uint8_t>((word >> ((byteInWord + i) * 8U)) & 0xFFU);
        }
        pos += chunk;
    }
    return true;
}

} // namespace

bool NVPascalCore::isPriError(uint32_t val) {
    return (val & 0xFFFF0000U) == 0xBADF0000U;
}

bool NVPascalCore::init(OSDictionary *dictionary) {
    if (!super::init(dictionary)) {
        return false;
    }
    fPciDevice        = nullptr;
    fBar0Map          = nullptr;
    fBar2Map          = nullptr;
    fBar0Virt         = nullptr;
    fBar0Len          = 0;
    fBar2Virt         = nullptr;
    fBar2Len          = 0;
    fPraminWindowBase = kInvalidPraminWindow;
    fPraminLock       = IOSimpleLockAlloc();
    fMmuFlushLock     = IOLockAlloc();
    if (!fPraminLock || !fMmuFlushLock) {
        if (fPraminLock) {
            IOSimpleLockFree(fPraminLock);
            fPraminLock = nullptr;
        }
        if (fMmuFlushLock) {
            IOLockFree(fMmuFlushLock);
            fMmuFlushLock = nullptr;
        }
        return false;
    }
    fVramSizeBytes    = 0;
    fVramAllocFloor   = 0x02000000ULL;
    fVramAllocCeiling = 0;
    fVbiosShadowAddr  = 0;
    fVbiosData        = nullptr;
    fVbiosDataSize    = 0;
    fChipset          = 0;
    fCrystalKHz       = 27000U;
    fMaxGpcs          = 0;
    fMaxTpcPerGpc     = 0;
    fNumFbpas         = 0;
    fMaxStage         = 5U;
    fBar1Bound        = false;
    fBar2Bound        = false;
    fAcrBooted        = false;
    fPmuBooted        = false;
    fGrInitialized    = false;
    fFifoInitialized  = false;
    fWorkLoop         = nullptr;
    fIntrSource       = nullptr;
    fWatchdogTimer    = nullptr;
    fGrState          = {};
    bzero(&fFifo, sizeof(fFifo));
    fFifo.ceChanId    = UINT32_MAX;
    fGrInfo           = {};
    fSec2Info         = {};
    fCeCount          = 0;
    for (uint32_t i = 0; i < 4U; ++i) {
        fCeInfo[i] = {};
    }
    return true;
}

void NVPascalCore::free() {
    if (fPraminLock) {
        IOSimpleLockFree(fPraminLock);
        fPraminLock = nullptr;
    }
    if (fMmuFlushLock) {
        IOLockFree(fMmuFlushLock);
        fMmuFlushLock = nullptr;
    }
    super::free();
}

IOService *NVPascalCore::probe(IOService *provider, SInt32 *score) {
    IOService *res = super::probe(provider, score);
    if (!res) {
        return nullptr;
    }

    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) {
        return nullptr;
    }

    uint32_t disabled = 0U;
    if (PE_parse_boot_argn("nvpascal_disable", &disabled, sizeof(disabled)) && disabled != 0U) {
        NV_LOG("probe aborted via nvpascal_disable boot-arg");
        return nullptr;
    }

    uint16_t vendor = pci->configRead16(kIOPCIConfigVendorID);
    uint16_t device = pci->configRead16(kIOPCIConfigDeviceID);
    uint8_t  rev    = pci->configRead8(kIOPCIConfigRevisionID);

    NV_LOG("probe matched PCI device %04x:%04x (rev 0x%02x)", vendor, device, rev);
    return res;
}

uint32_t NVPascalCore::regRead32(uint32_t offset) const {
    if (!fBar0Virt || (offset + sizeof(uint32_t)) > fBar0Len) {
        return 0xFFFFFFFFU;
    }
    const volatile uint32_t *reg =
        reinterpret_cast<const volatile uint32_t *>(fBar0Virt + offset);
    uint32_t val = *reg;
    __asm__ volatile("lfence" ::: "memory");
    return val;
}

void NVPascalCore::regWrite32(uint32_t offset, uint32_t value) const {
    if (!fBar0Virt || (offset + sizeof(uint32_t)) > fBar0Len) {
        return;
    }
    volatile uint32_t *reg =
        reinterpret_cast<volatile uint32_t *>(fBar0Virt + offset);
    *reg = value;
    __asm__ volatile("sfence" ::: "memory");
}

uint32_t NVPascalCore::regMask32(uint32_t offset, uint32_t clearMask, uint32_t setMask) const {
    uint32_t val = (regRead32(offset) & ~clearMask) | setMask;
    regWrite32(offset, val);
    return val;
}

bool NVPascalCore::regWaitMask32(uint32_t offset,
                                 uint32_t mask,
                                 uint32_t expected,
                                 uint32_t timeoutUs) const {
    // Spin briefly for microsecond polls, then yield with IOSleep(1) so long waits don't starve macOS.
    constexpr uint32_t kSpinLimitUs = 200U;
    constexpr uint32_t kSpinStepUs  = 10U;
    uint32_t elapsed = 0U;

    while (elapsed <= timeoutUs) {
        if ((regRead32(offset) & mask) == expected) {
            return true;
        }
        if (elapsed < kSpinLimitUs) {
            IODelay(kSpinStepUs);
            elapsed += kSpinStepUs;
        } else {
            IOSleep(1);
            elapsed += 1000U;
        }
    }
    return false;
}

bool NVPascalCore::setPraminWindowLocked(uint64_t vramAddr, uint64_t *windowBaseOut) {
    if (!fBar0Virt || (NV_PRAMIN_BASE + NV_PRAMIN_SIZE) > fBar0Len) {
        return false;
    }

    // Reuse current 1 MB PRAMIN window whenever the target dword sits inside it.
    if (fPraminWindowBase != kInvalidPraminWindow &&
        vramAddr >= fPraminWindowBase &&
        (vramAddr + sizeof(uint32_t)) <= (fPraminWindowBase + NV_PRAMIN_SIZE)) {
        if (windowBaseOut) {
            *windowBaseOut = fPraminWindowBase;
        }
        return true;
    }

    uint64_t aligned = vramAddr & ~static_cast<uint64_t>(NV_PRAMIN_ALIGN - 1U);
    uint32_t winVal  = static_cast<uint32_t>((aligned >> 16) & NV_PBUS_BAR0_WINDOW_BASE_MASK) |
                       (NV_PBUS_BAR0_WINDOW_TARGET_VID << NV_PBUS_BAR0_WINDOW_TARGET_SHIFT);

    regWrite32(NV_PBUS_BAR0_WINDOW, winVal);
    // Posting read ensures PCIe write to BAR0_WINDOW completes before touching 0x700000.
    (void)regRead32(NV_PBUS_BAR0_WINDOW);

    fPraminWindowBase = aligned;
    if (windowBaseOut) {
        *windowBaseOut = aligned;
    }
    return true;
}

bool NVPascalCore::setPraminWindow(uint64_t vramAddr, uint64_t *windowBaseOut) {
    if (fPraminLock) IOSimpleLockLock(fPraminLock);
    bool ok = setPraminWindowLocked(vramAddr, windowBaseOut);
    if (fPraminLock) IOSimpleLockUnlock(fPraminLock);
    return ok;
}

uint32_t NVPascalCore::praminRead32(uint64_t vramAddr) {
    if (fPraminLock) IOSimpleLockLock(fPraminLock);
    uint64_t winBase = 0;
    uint32_t val = 0xFFFFFFFFU;
    if (setPraminWindowLocked(vramAddr & ~3ULL, &winBase)) {
        uint32_t off = static_cast<uint32_t>((vramAddr & ~3ULL) - winBase);
        val = regRead32(NV_PRAMIN_BASE + off);
    }
    if (fPraminLock) IOSimpleLockUnlock(fPraminLock);
    return val;
}

void NVPascalCore::praminWrite32(uint64_t vramAddr, uint32_t value) {
    if (fPraminLock) IOSimpleLockLock(fPraminLock);
    uint64_t winBase = 0;
    if (setPraminWindowLocked(vramAddr & ~3ULL, &winBase)) {
        uint32_t off = static_cast<uint32_t>((vramAddr & ~3ULL) - winBase);
        regWrite32(NV_PRAMIN_BASE + off, value);
    }
    if (fPraminLock) IOSimpleLockUnlock(fPraminLock);
}

bool NVPascalCore::praminReadBytes(uint64_t vramAddr, void *dst, size_t len) {
    return readBytesFromAlignedWords(vramAddr, dst, len, [this](uint64_t alignedAddr) {
        return praminRead32(alignedAddr);
    });
}

bool NVPascalCore::praminWriteBytes(uint64_t vramAddr, const void *src, size_t len) {
    if (!src || len == 0) {
        return len == 0;
    }

    const uint8_t *in  = static_cast<const uint8_t *>(src);
    size_t         pos = 0;

    while (pos < len) {
        uint64_t cur        = vramAddr + pos;
        uint64_t aligned    = cur & ~3ULL;
        size_t   byteInWord = static_cast<size_t>(cur & 3ULL);
        size_t   avail      = 4U - byteInWord;
        size_t   chunk      = (len - pos < avail) ? (len - pos) : avail;

        uint32_t word = (chunk == 4U) ? 0U : praminRead32(aligned);
        for (size_t i = 0; i < chunk; ++i) {
            uint32_t shift = static_cast<uint32_t>((byteInWord + i) * 8U);
            word = (word & ~(0xFFU << shift)) | (static_cast<uint32_t>(in[pos + i]) << shift);
        }
        praminWrite32(aligned, word);
        pos += chunk;
    }
    return true;
}

uint64_t NVPascalCore::vramAlloc(uint64_t size, uint64_t align, bool zeroFill) {
    if (size == 0ULL) {
        return 0ULL;
    }

    uint64_t effAlign    = (align < 4096ULL) ? 4096ULL : align;
    uint64_t alignedSize = (size + 4095ULL) & ~4095ULL;
    uint64_t addr        = 0ULL;

    if (fVramHeap.initialized) {
        if (!fVramHeap.alloc(alignedSize, effAlign, addr)) {
            NV_LOG("ERROR: vramHeap out of VRAM (req=0x%llx avail=0x%llx)",
                   alignedSize, fVramHeap.availableBytes());
            return 0ULL;
        }
    } else {
        if (fVramAllocCeiling <= fVramAllocFloor ||
            alignedSize > (fVramAllocCeiling - fVramAllocFloor)) {
            NV_LOG("ERROR: vramAlloc out of VRAM (req=0x%llx avail=0x%llx)",
                   alignedSize,
                   (fVramAllocCeiling > fVramAllocFloor) ? (fVramAllocCeiling - fVramAllocFloor) : 0ULL);
            return 0ULL;
        }
        uint64_t cand = (fVramAllocCeiling - alignedSize) & ~(effAlign - 1ULL);
        if (cand < fVramAllocFloor) {
            NV_LOG("ERROR: vramAlloc below floor (cand=0x%llx floor=0x%llx)",
                   cand, fVramAllocFloor);
            return 0ULL;
        }
        fVramAllocCeiling = cand;
        addr              = cand;
    }

    if (zeroFill) {
        for (uint64_t off = 0; off < alignedSize; off += 4ULL) {
            praminWrite32(addr + off, 0U);
        }
    }
    return addr;
}

void NVPascalCore::vramFree(uint64_t addr, uint64_t size) {
    if (addr != 0ULL && size > 0ULL && fVramHeap.initialized) {
        fVramHeap.freeRange(addr, size);
    }
}

bool NVPascalCore::vramInitDynamicAllocator() {
    if (fVramHeap.initialized) {
        return true;
    }
    if (fVramAllocCeiling <= fVramAllocFloor) {
        NV_LOG("ERROR: invalid dynamic VRAM bounds [0x%llx..0x%llx)",
               fVramAllocFloor, fVramAllocCeiling);
        return false;
    }
    if (!fVramHeap.init(fVramAllocFloor, fVramAllocCeiling, 512U)) {
        NV_LOG("ERROR: failed to init VRAM free-list allocator");
        return false;
    }
    NV_LOG("VRAM dynamic allocator ready: [0x%llx..0x%llx) (%llu MB free)",
           fVramAllocFloor, fVramAllocCeiling,
           fVramHeap.availableBytes() / (1024ULL * 1024ULL));
    return true;
}

uint64_t NVPascalCore::vramAvailableBytes() const {
    if (fVramHeap.initialized) {
        return fVramHeap.availableBytes();
    }
    return (fVramAllocCeiling > fVramAllocFloor) ? (fVramAllocCeiling - fVramAllocFloor) : 0ULL;
}

bool NVPascalCore::probeCoreAndConfig() {
    uint32_t pmcBoot0  = regRead32(NV_PMC_BOOT_0);
    uint32_t pmcBoot1  = regRead32(NV_PMC_BOOT_1);
    uint32_t pmcEnable = regRead32(NV_PMC_ENABLE);
    uint32_t pmcIntr0  = regRead32(NV_PMC_INTR_0);
    uint32_t pcfgId    = regRead32(NV_PCFG_PCI_NV_0);
    uint32_t pcfgCmd   = regRead32(NV_PCFG_PCI_NV_1);
    uint32_t pextBoot0 = regRead32(NV_PEXTDEV_BOOT_0);

    if (pmcBoot0 == 0xFFFFFFFFU || pmcBoot0 == 0x00000000U) {
        NV_LOG("ERROR: invalid NV_PMC_BOOT_0=0x%08x (MMIO read failed)", pmcBoot0);
        return false;
    }

    uint32_t chipset  = (pmcBoot0 >> 20) & 0x1FFU; // Expect 0x138 (GP108)
    uint32_t stepping = pmcBoot0 & 0xFFU;          // Expect 0xa1 (Rev A1)
    fChipset          = chipset;

    // GP108 strap encoding 0x00400080 uses a 27 MHz reference crystal.
    fCrystalKHz = 27000U;

    NV_LOG("NV_PMC_BOOT_0     = 0x%08x (chipset=0x%03x, stepping=0x%02x)",
           pmcBoot0, chipset, stepping);
    NV_LOG("NV_PMC_BOOT_1     = 0x%08x", pmcBoot1);
    NV_LOG("NV_PMC_ENABLE     = 0x%08x", pmcEnable);
    NV_LOG("NV_PMC_INTR_0     = 0x%08x", pmcIntr0);
    NV_LOG("NV_PCFG_PCI_NV_0  = 0x%08x (cmd/sts=0x%08x)", pcfgId, pcfgCmd);
    NV_LOG("NV_PEXTDEV_BOOT_0 = 0x%08x (crystal=%u kHz)", pextBoot0, fCrystalKHz);

    setProperty("nv-chipset",        chipset,   32);
    setProperty("nv-stepping",       stepping,  32);
    setProperty("nv-pmc-boot-0",     pmcBoot0,  32);
    setProperty("nv-pmc-enable",     pmcEnable, 32);
    setProperty("nv-pcfg-pci-0",     pcfgId,    32);
    setProperty("nv-pextdev-boot-0", pextBoot0, 32);
    return true;
}

void NVPascalCore::probeVramSize() {
    uint32_t lmr = regRead32(NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE);
    if (isPriError(lmr) || lmr == 0xFFFFFFFFU) {
        NV_LOG("WARN: NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE read failed: 0x%08x", lmr);
        return;
    }

    uint32_t lsca = lmr & 0xFU;
    uint32_t lmag = (lmr >> 4) & 0x3FU;
    bool     ecc  = ((lmr >> 30) & 0x1U) != 0U;

    uint64_t rawBytes    = static_cast<uint64_t>(lmag) << (lsca + 20U);
    uint64_t usableBytes = ecc ? ((rawBytes * 15ULL) / 16ULL) : rawBytes;
    fVramSizeBytes       = usableBytes;

    NV_LOG("VRAM: LMR=0x%08x (mag=%u, scale=%u, ecc=%u) -> %llu MB usable",
           lmr, lmag, lsca, ecc ? 1U : 0U, usableBytes >> 20);

    setProperty("nv-vram-lmr", lmr, 32);
    setProperty("nv-vram-mb",  static_cast<uint32_t>(usableBytes >> 20), 32);

    // Initialize early top-down VRAM allocator: reserve bottom 32 MB (UEFI GOP) and top 16 MB.
    if (fVramSizeBytes > 0x03000000ULL) {
        fVramAllocFloor   = 0x02000000ULL;
        fVramAllocCeiling = fVramSizeBytes - 0x01000000ULL;
    }
}

bool NVPascalCore::vbiosReadBytes(IOMemoryMap *romMap,
                                  bool fromPramin,
                                  uint64_t baseOffset,
                                  uint32_t relOffset,
                                  void *dst,
                                  size_t len) {
    if (fromPramin) {
        return praminReadBytes(baseOffset + relOffset, dst, len);
    }
    if (!romMap || (relOffset + len) > romMap->getLength()) {
        return false;
    }

    const volatile uint8_t *romVirt =
        reinterpret_cast<const volatile uint8_t *>(romMap->getVirtualAddress());
    if (!romVirt) {
        return false;
    }

    return readBytesFromAlignedWords(relOffset, dst, len, [romVirt](uint64_t alignedOff) {
        const volatile uint32_t *p =
            reinterpret_cast<const volatile uint32_t *>(romVirt + alignedOff);
        uint32_t val = *p;
        __asm__ volatile("lfence" ::: "memory");
        return val;
    });
}

void NVPascalCore::inspectVbiosImage(const char *sourceName,
                                     IOMemoryMap *romMap,
                                     bool fromPramin,
                                     uint64_t baseOffset) {
    uint8_t header[64] = {};
    if (!vbiosReadBytes(romMap, fromPramin, baseOffset, 0, header, sizeof(header))) {
        NV_LOG("VBIOS (%s): failed reading header", sourceName);
        return;
    }

    uint16_t sig = readLe16(header);
    if (sig != 0xAA55U) {
        NV_LOG("VBIOS (%s): no 0xAA55 signature at 0x%llx (got 0x%04x)",
               sourceName, baseOffset, sig);
        return;
    }

    uint32_t legacySize = static_cast<uint32_t>(header[2]) * 512U;
    uint16_t pcirOff    = readLe16(&header[0x18]);
    uint32_t pcirSize   = 0;
    uint16_t pcirVendor = 0;
    uint16_t pcirDevice = 0;
    uint8_t  codeType   = 0;
    bool     lastImage  = true;

    if (pcirOff >= 0x1CU && pcirOff < 0x1000U) {
        uint8_t pcir[24] = {};
        if (vbiosReadBytes(romMap, fromPramin, baseOffset, pcirOff, pcir, sizeof(pcir)) &&
            pcir[0] == 'P' && pcir[1] == 'C' && pcir[2] == 'I' && pcir[3] == 'R') {
            pcirVendor = readLe16(&pcir[4]);
            pcirDevice = readLe16(&pcir[6]);
            pcirSize   = static_cast<uint32_t>(readLe16(&pcir[16])) * 512U;
            codeType   = pcir[20];
            lastImage  = (pcir[21] & 0x80U) != 0U;
        }
    }

    uint32_t scanLimit = (pcirSize > 0U && pcirSize <= 262144U) ? pcirSize : 65536U;
    bool     foundBit  = false;
    uint16_t bitVer    = 0;
    uint8_t  bitTokens = 0;

    // Scan in 256-byte windows with 6-byte overlap so BIT signatures crossing chunks are caught.
    constexpr uint32_t kChunk = 256U;
    uint8_t buf[kChunk + 8U] = {};
    for (uint32_t off = 0; off + 12U <= scanLimit; off += kChunk) {
        uint32_t toRead = kChunk + 8U;
        if (off + toRead > scanLimit) {
            toRead = scanLimit - off;
        }
        if (!vbiosReadBytes(romMap, fromPramin, baseOffset, off, buf, toRead)) {
            break;
        }
        for (uint32_t i = 0; i + 12U <= toRead; ++i) {
            if (buf[i] == 0xFFU && buf[i + 1] == 0xB8U &&
                buf[i + 2] == 'B' && buf[i + 3] == 'I' &&
                buf[i + 4] == 'T' && buf[i + 5] == 0x00U) {
                foundBit  = true;
                bitVer    = readLe16(&buf[i + 6]);
                bitTokens = buf[i + 10];
                break;
            }
        }
        if (foundBit) {
            break;
        }
    }

    NV_LOG("VBIOS (%s @ 0x%llx): sig=0x%04x legacyLen=%u pcir=%04x:%04x pcirLen=%u type=0x%02x last=%u",
           sourceName, baseOffset, sig, legacySize,
           pcirVendor, pcirDevice, pcirSize, codeType, lastImage ? 1U : 0U);
    if (foundBit) {
        NV_LOG("VBIOS BIT header found: version=0x%04x tokens=%u", bitVer, bitTokens);
    } else {
        NV_LOG("VBIOS BIT header not found within first %u bytes", scanLimit);
    }

    setProperty("nv-vbios-source", sourceName);
    setProperty("nv-vbios-size",   pcirSize ? pcirSize : legacySize, 32);

    constexpr uint32_t kMaxCachedVbios = 524288U;
    uint32_t cacheLen = pcirSize ? pcirSize : legacySize;
    if (cacheLen < scanLimit) {
        cacheLen = scanLimit;
    }
    if (cacheLen > kMaxCachedVbios) {
        cacheLen = kMaxCachedVbios;
    }
    if (!fromPramin && romMap && romMap->getLength() > cacheLen) {
        uint32_t romLen = static_cast<uint32_t>(romMap->getLength());
        cacheLen = (romLen < kMaxCachedVbios) ? romLen : kMaxCachedVbios;
    }
    if (cacheLen > 0U && !fVbiosData) {
        uint8_t *cacheBuf = static_cast<uint8_t *>(IOMallocData(cacheLen));
        if (cacheBuf) {
            if (vbiosReadBytes(romMap, fromPramin, baseOffset, 0U, cacheBuf, cacheLen)) {
                fVbiosData     = cacheBuf;
                fVbiosDataSize = cacheLen;
            } else {
                IOFreeData(cacheBuf, cacheLen);
            }
        }
    }
}

void NVPascalCore::probeVbios() {
    uint32_t vgaWs  = regRead32(NV_PDISP_VGA_WORKSPACE_BASE);
    bool     wsOk   = (!isPriError(vgaWs)) && ((vgaWs & 0x00000008U) != 0U) && ((vgaWs & 0x00000003U) == 0x1U);
    uint64_t wsAddr = wsOk ? (static_cast<uint64_t>(vgaWs & 0xFFFFFF00U) << 8) : 0ULL;

    NV_LOG("NV_PDISP_VGA_WORKSPACE_BASE = 0x%08x (valid_vram=%u, addr=0x%llx)",
           vgaWs, wsOk ? 1U : 0U, wsAddr);

    if (wsOk && (fVramSizeBytes == 0ULL || wsAddr < fVramSizeBytes)) {
        fVbiosShadowAddr = wsAddr;
        uint64_t safeTop = (wsAddr & ~0xFFFFFULL);
        if (safeTop > (fVramAllocFloor + 0x01000000ULL) &&
            (safeTop - 0x01000000ULL) < fVramAllocCeiling) {
            fVramAllocCeiling = safeTop - 0x01000000ULL;
        }
        uint32_t head = praminRead32(wsAddr);
        if ((head & 0xFFFFU) == 0xAA55U) {
            inspectVbiosImage("PRAMIN-shadow", nullptr, true, wsAddr);
            return;
        }
        NV_LOG("VBIOS PRAMIN shadow at 0x%llx lacks 0xAA55 (word0=0x%08x), falling back to PCI ROM BAR4",
               wsAddr, head);
    }

    // Fallback: PCI Expansion ROM BAR (Index 4) avoids Pascal NV_PROM clock-gating 0xbadf reads.
    if (fPciDevice && fPciDevice->getDeviceMemoryCount() > 4U) {
        uint32_t romBarCfg = fPciDevice->configRead32(kIOPCIConfigExpansionROMBase);
        bool     romWasEn  = (romBarCfg & 0x1U) != 0U;
        if (!romWasEn && (romBarCfg & 0xFFFFF800U) != 0U) {
            fPciDevice->configWrite32(kIOPCIConfigExpansionROMBase, romBarCfg | 0x1U);
        }

        IOMemoryMap *romMap = fPciDevice->mapDeviceMemoryWithIndex(4);
        if (romMap) {
            uint8_t sigBytes[2] {};
            if (vbiosReadBytes(romMap, false, 0ULL, 0U, sigBytes, sizeof(sigBytes)) &&
                readLe16(sigBytes) == 0xAA55U) {
                inspectVbiosImage("PCI-ROM-BAR4", romMap, false, 0ULL);
                romMap->release();
                if (!romWasEn) {
                    fPciDevice->configWrite32(kIOPCIConfigExpansionROMBase, romBarCfg);
                }
                return;
            }
            romMap->release();
        }
        if (!romWasEn) {
            fPciDevice->configWrite32(kIOPCIConfigExpansionROMBase, romBarCfg);
        }
    }

    NV_LOG("WARN: VBIOS not found in PRAMIN shadow or PCI Expansion ROM BAR4");
}

void NVPascalCore::probeTopology() {
    uint32_t numGpcs   = regRead32(NV_PTOP_SCAL_NUM_GPCS) & 0x1FU;
    uint32_t numTpcGpc = regRead32(NV_PTOP_SCAL_NUM_TPC_PER_GPC) & 0x1FU;
    uint32_t numFbpas  = regRead32(NV_PTOP_SCAL_NUM_FBPAS) & 0x1FU;
    uint32_t numCes    = regRead32(NV_PTOP_SCAL_NUM_CES);
    uint32_t hwMiscDis = regRead32(NV_PTOP_HW_MISC_DISABLE);
    uint32_t fuseGpc   = regRead32(NV_FUSE_STATUS_OPT_GPC);

    fMaxGpcs      = numGpcs;
    fMaxTpcPerGpc = numTpcGpc;
    fNumFbpas     = numFbpas;

    NV_LOG("PTOP: maxGPCs=%u maxTPC/GPC=%u maxFBPAs=%u rawCES=0x%08x hwMiscDis=0x%08x fuseGPC=0x%08x",
           numGpcs, numTpcGpc, numFbpas, numCes, hwMiscDis, fuseGpc);

    uint32_t activeTpcsTotal = 0;
    uint32_t activeGpcs      = 0;
    uint32_t gpcLoopLimit    = (numGpcs <= 8U) ? numGpcs : 8U;
    for (uint32_t g = 0; g < gpcLoopLimit; ++g) {
        bool gpcDisabled = !isPriError(fuseGpc) && ((fuseGpc & (1U << g)) != 0U);
        uint32_t fuseTpc = regRead32(NV_FUSE_STATUS_OPT_TPC_GPC_BASE + (g * 4U));
        uint32_t tpcMask = (numTpcGpc < 32U) ? ((1U << numTpcGpc) - 1U) : 0xFFFFFFFFU;
        uint32_t activeTpcInGpc = 0;
        if (!gpcDisabled && !isPriError(fuseTpc)) {
            uint32_t enabledBits = (~fuseTpc) & tpcMask;
            for (uint32_t t = 0; t < numTpcGpc; ++t) {
                if ((enabledBits & (1U << t)) != 0U) {
                    ++activeTpcInGpc;
                }
            }
            ++activeGpcs;
            activeTpcsTotal += activeTpcInGpc;
        }
        NV_LOG("PTOP GPC[%u]: disabled=%u fuseTPC=0x%08x activeTPCs=%u",
               g, gpcDisabled ? 1U : 0U, fuseTpc, activeTpcInGpc);
    }

    // Parse NV_PTOP_DEVICE_INFO table (gk104_top_parse format)
    uint32_t     devIndex = 0;
    NVEngineInfo cur {};
    uint32_t     curType = 0xFFFFFFFFU;

    for (uint32_t i = 0; i < NV_PTOP_DEVICE_INFO_COUNT; ++i) {
        uint32_t entry     = regRead32(NV_PTOP_DEVICE_INFO_BASE + (i * 4U));
        uint32_t entryType = entry & 0x3U;
        bool     chained   = (entry & 0x80000000U) != 0U;

        if (entryType == kTopEntryInvalid) {
            continue;
        }

        if (entryType == kTopEntryData) {
            cur.inst     = (entry & 0x3C000000U) >> 26;
            cur.priBase  = (entry & 0x00FFF000U);
            if ((entry & 0x00000004U) != 0U) {
                cur.hasFault = true;
                cur.faultId  = (entry & 0x000003F8U) >> 3;
            }
        } else if (entryType == kTopEntryEnum) {
            if ((entry & 0x00000020U) != 0U) { /* engine enum present */ }
            if ((entry & 0x00000010U) != 0U) {
                cur.hasRunlist = true;
                cur.runlist    = (entry & 0x01E00000U) >> 21;
            }
            if ((entry & 0x00000008U) != 0U) {
                cur.hasIntr = true;
                cur.intrBit = (entry & 0x000F8000U) >> 15;
            }
            if ((entry & 0x00000004U) != 0U) {
                cur.hasReset = true;
                cur.resetBit = (entry & 0x00003E00U) >> 9;
            }
        } else if (entryType == kTopEntryEngineType) {
            curType = (entry & 0x7FFFFFFCU) >> 2;
        }

        if (chained) {
            continue;
        }

        cur.present = true;
        cur.type    = curType;

        if (curType == 0x00U) {
            fGrInfo = cur;
        } else if (curType == 0x0DU) {
            fSec2Info = cur;
        } else if (curType == 0x01U || curType == 0x02U || curType == 0x03U || curType == 0x13U) {
            uint32_t ceInst = (curType == 0x13U) ? cur.inst : (curType - 1U);
            if (ceInst < 4U) {
                fCeInfo[ceInst] = cur;
                fCeInfo[ceInst].inst = ceInst;
            }
            if (fCeCount <= ceInst) {
                fCeCount = ceInst + 1U;
            }
        }

        NV_LOG("PTOP_DEV[%02u]: %-7s (type=0x%02x inst=%u) pri=0x%06x reset=%d intr=%d runlist=%d fault=%d",
               devIndex++, ptopEngineName(curType), curType, cur.inst, cur.priBase,
               cur.hasReset   ? static_cast<int>(cur.resetBit) : -1,
               cur.hasIntr    ? static_cast<int>(cur.intrBit)  : -1,
               cur.hasRunlist ? static_cast<int>(cur.runlist)  : -1,
               cur.hasFault   ? static_cast<int>(cur.faultId)  : -1);

        cur     = {};
        curType = 0xFFFFFFFFU;
    }

    setProperty("nv-ptop-gpcs",        activeGpcs ? activeGpcs : numGpcs, 32);
    setProperty("nv-ptop-tpc-per-gpc", numTpcGpc, 32);
    setProperty("nv-ptop-active-tpcs", activeTpcsTotal, 32);
    setProperty("nv-ptop-fbpas",       numFbpas, 32);
}

void NVPascalCore::logPllDomain(const char *name,
                                uint32_t cfgOffset,
                                uint32_t coeffOffset,
                                uint32_t refKHz) const {
    uint32_t cfg   = regRead32(cfgOffset);
    uint32_t coeff = regRead32(coeffOffset);

    if (isPriError(cfg) || isPriError(coeff)) {
        NV_LOG("CLK %-8s: cfg=0x%08x coeff=0x%08x (PRI error)", name, cfg, coeff);
        return;
    }

    bool     enabled = (cfg & 0x1U) != 0U;
    uint32_t m       = coeff & 0xFFU;
    uint32_t n       = (coeff >> 8) & 0xFFU;
    uint32_t p       = (coeff >> 16) & 0x3FU;

    uint32_t freqKHz = 0;
    if (enabled && m > 0U && p > 0U) {
        uint64_t num = static_cast<uint64_t>(refKHz) * static_cast<uint64_t>(n);
        uint64_t den = static_cast<uint64_t>(m) * static_cast<uint64_t>(p);
        freqKHz      = static_cast<uint32_t>(num / den);
    }

    NV_LOG("CLK %-8s: cfg=0x%08x (en=%u) coeff=0x%08x (M=%u N=%u P=%u) -> %u kHz (%u MHz)",
           name, cfg, enabled ? 1U : 0U, coeff, m, n, p, freqKHz, freqKHz / 1000U);
}

void NVPascalCore::probeClocksAndPrivMasks() {
    for (size_t i = 0; i < (sizeof(kPascalPlls) / sizeof(kPascalPlls[0])); ++i) {
        logPllDomain(kPascalPlls[i].name,
                     kPascalPlls[i].cfgOffset,
                     kPascalPlls[i].coeffOffset,
                     fCrystalKHz);
    }

    uint32_t selVco     = regRead32(NV_PTRIM_SYS_SEL_VCO);
    uint32_t gpc2ClkOut = regRead32(NV_PTRIM_SYS_GPC2CLK_OUT);
    uint32_t outLdiv0   = regRead32(NV_PTRIM_SYS_OUT_LDIV_BASE + 0U);
    uint32_t outLdiv1   = regRead32(NV_PTRIM_SYS_OUT_LDIV_BASE + 4U);
    uint32_t altLdiv0   = regRead32(NV_PTRIM_SYS_ALT_LDIV_BASE + 0U);
    uint32_t altLdiv1   = regRead32(NV_PTRIM_SYS_ALT_LDIV_BASE + 4U);

    NV_LOG("CLK SEL_VCO=0x%08x GPC2CLK_OUT=0x%08x OUT_LDIV=[0x%08x, 0x%08x] ALT_LDIV=[0x%08x, 0x%08x]",
           selVco, gpc2ClkOut, outLdiv0, outLdiv1, altLdiv0, altLdiv1);

    for (size_t i = 0; i < (sizeof(kPrivMaskProbes) / sizeof(kPrivMaskProbes[0])); ++i) {
        uint32_t val = regRead32(kPrivMaskProbes[i].offset);
        if (isPriError(val)) {
            NV_LOG("PRIV %-22s (0x%06x): PRI error 0x%08x",
                   kPrivMaskProbes[i].name, kPrivMaskProbes[i].offset, val);
        } else {
            uint32_t rdMask = val & 0xFU;
            uint32_t wrMask = (val >> 4) & 0xFU;
            NV_LOG("PRIV %-22s (0x%06x): raw=0x%08x (rdL0-3=0x%x wrL0-3=0x%x cpuWr=%u)",
                   kPrivMaskProbes[i].name, kPrivMaskProbes[i].offset,
                   val, rdMask, wrMask, (wrMask & 0x1U) ? 1U : 0U);
        }
    }
}

bool NVPascalCore::verifyEmbeddedFirmware() {
    size_t count = 0;
    const NVFirmwareBlob *list = nvGetGp108FirmwareList(&count);
    if (!list || count == 0) {
        NV_LOG("ERROR: embedded GP108 firmware list is empty");
        return false;
    }

    uint32_t totalBytes = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!list[i].data || list[i].size == 0) {
            NV_LOG("ERROR: firmware blob %s is empty", list[i].name ? list[i].name : "<null>");
            return false;
        }
        uint32_t actual = fnv1a32(list[i].data, list[i].size);
        if (actual != list[i].fnv1a32) {
            NV_LOG("ERROR: firmware checksum mismatch for %s (got 0x%08x, expect 0x%08x)",
                   list[i].name, actual, list[i].fnv1a32);
            return false;
        }
        totalBytes += list[i].size;
    }

    const NVPascalGp108Firmware &fw = nvGetGp108Firmware();
    auto readWord = [](const NVFirmwareBlob &blob, uint32_t off) -> uint32_t {
        if ((off + 4U) > blob.size) {
            return 0U;
        }
        const uint8_t *p = blob.data + off;
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    };

    uint32_t acrLoadMagic   = readWord(fw.acrUcodeLoad, 0U);
    uint32_t acrLoadDataSz  = readWord(fw.acrUcodeLoad, 20U);
    uint32_t sec2DescSize   = readWord(fw.sec2Desc, 0U);
    uint32_t sec2AppVer     = readWord(fw.sec2Desc, 4U);
    uint32_t pmuDescSize    = readWord(fw.pmuDesc, 0U);
    uint32_t fecsBlMagic    = readWord(fw.grFecsBl, 0U);
    uint32_t gpccsBlMagic   = readWord(fw.grGpccsBl, 0U);

    NV_LOG("FW GP108 bundle verified: %lu blobs, %u bytes total", count, totalBytes);
    NV_LOG("FW headers: acr_load=(magic=0x%08x dataSz=%u) sec2_desc=(sz=%u ver=0x%x) pmu_desc=(sz=%u) fecs_bl=0x%08x gpccs_bl=0x%08x",
           acrLoadMagic, acrLoadDataSz, sec2DescSize, sec2AppVer, pmuDescSize, fecsBlMagic, gpccsBlMagic);

    setProperty("nv-fw-blobs", static_cast<uint32_t>(count), 32);
    setProperty("nv-fw-bytes", totalBytes, 32);
    return (acrLoadMagic == 0x000010DEU) &&
           (sec2DescSize == fw.sec2Desc.size) &&
           (pmuDescSize == 656U && fw.pmuDesc.size >= pmuDescSize) &&
           (fecsBlMagic == 0x3B1D14F0U) &&
           (gpccsBlMagic == 0x3B1D14F0U);
}

void NVPascalCore::interruptOccurred(OSObject *owner, IOInterruptEventSource *, int) {
    NVPascalCore *self = OSDynamicCast(NVPascalCore, owner);
    if (self && self->fFifoInitialized) {
        self->fFifo.handleInterrupt(*self);
    }
}

void NVPascalCore::watchdogTimeout(OSObject *owner, IOTimerEventSource *timer) {
    NVPascalCore *self = OSDynamicCast(NVPascalCore, owner);
    if (self && self->fFifoInitialized) {
        self->fFifo.handleWatchdogTick(*self);
        if (timer) {
            timer->setTimeoutMS(250U);
        }
    }
}

void NVPascalCore::releaseEventSources() {
    if (fWatchdogTimer) {
        fWatchdogTimer->cancelTimeout();
        fWatchdogTimer->disable();
        if (fWorkLoop && fWatchdogTimer->getWorkLoop() == fWorkLoop) {
            fWorkLoop->removeEventSource(fWatchdogTimer);
        }
        OSSafeReleaseNULL(fWatchdogTimer);
    }
    if (fIntrSource) {
        fIntrSource->disable();
        if (fWorkLoop && fIntrSource->getWorkLoop() == fWorkLoop) {
            fWorkLoop->removeEventSource(fIntrSource);
        }
        OSSafeReleaseNULL(fIntrSource);
    }
}

void NVPascalCore::releaseResources() {
    fFifoInitialized = false;
    releaseEventSources();
    fFifo.destroy(*this);
    fPmu.destroy(*this);
    fPmuBooted        = false;
    fWorkLoop         = nullptr;
    fBar1.destroy(*this);
    fBar1Bound        = false;
    fVramHeap.destroy();
    fBar0Virt         = nullptr;
    fBar0Len          = 0;
    fBar2Virt         = nullptr;
    fBar2Len          = 0;
    fPraminWindowBase = kInvalidPraminWindow;
    if (fVbiosData) {
        IOFreeData(fVbiosData, fVbiosDataSize);
        fVbiosData     = nullptr;
        fVbiosDataSize = 0;
    }
    OSSafeReleaseNULL(fBar2Map);
    OSSafeReleaseNULL(fBar0Map);
    OSSafeReleaseNULL(fPciDevice);
}

void NVPascalCore::dumpFaultStatus(const char *tag) const {
    uint32_t pmcIntr0 = regRead32(NV_PMC_INTR_0);
    uint32_t pmcEn    = regRead32(NV_PMC_ENABLE);
    uint32_t grIntr   = regRead32(NV_PGRAPH_INTR);
    uint32_t grEx     = regRead32(NV_PGRAPH_EXCEPTION);
    uint32_t grStat   = regRead32(NV_PGRAPH_STATUS);
    uint32_t grTrap   = regRead32(NV_PGRAPH_TRAPPED_ADDR);
    uint32_t mmuCtrl  = regRead32(NV_PFB_PRI_MMU_CTRL);

    NV_LOG("FAULT[%s]: PMC_INTR_0=0x%08x PMC_EN=0x%08x MMU_CTRL=0x%08x",
           tag, pmcIntr0, pmcEn, mmuCtrl);
    NV_LOG("FAULT[%s]: GR_INTR=0x%08x GR_EX=0x%08x GR_STATUS=0x%08x TRAP_ADDR=0x%08x",
           tag, grIntr, grEx, grStat, grTrap);
}

bool NVPascalCore::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }

    fPciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!fPciDevice) {
        NV_LOG("ERROR: provider is not an IOPCIDevice");
        return false;
    }
    fPciDevice->retain();

    (void)PE_parse_boot_argn("nvpascal_stage", &fMaxStage, sizeof(fMaxStage));
    NV_LOG("starting M2 bring-up (maxStage=%u)", fMaxStage);

    // Ensure PCIe MMIO space and bus mastering are active
    fPciDevice->setMemoryEnable(true);
    fPciDevice->setBusLeadEnable(true);

    IOItemCount memCount = fPciDevice->getDeviceMemoryCount();
    for (IOItemCount idx = 0; idx < memCount; ++idx) {
        IODeviceMemory *mem = fPciDevice->getDeviceMemoryWithIndex(idx);
        if (mem) {
            NV_LOG("PCI DeviceMemory[%u]: phys=0x%llx len=0x%llx",
                   static_cast<uint32_t>(idx),
                   static_cast<uint64_t>(mem->getPhysicalAddress()),
                   static_cast<uint64_t>(mem->getLength()));
        }
    }

    // Map BAR0 (Index 0: 16 MB MMIO register space at 0xF6000000)
    fBar0Map = fPciDevice->mapDeviceMemoryWithIndex(0);
    if (!fBar0Map) {
        NV_LOG("ERROR: failed to map BAR0 (MMIO)");
        OSSafeReleaseNULL(fPciDevice);
        return false;
    }

    fBar0Virt = reinterpret_cast<volatile uint8_t *>(fBar0Map->getVirtualAddress());
    fBar0Len  = fBar0Map->getLength();
    IOPhysicalAddress bar0Phys = fBar0Map->getPhysicalAddress();

    NV_LOG("BAR0 mapped: phys=0x%llx virt=%p len=0x%llx (%llu MB)",
           static_cast<uint64_t>(bar0Phys),
           fBar0Virt,
           static_cast<uint64_t>(fBar0Len),
           static_cast<uint64_t>(fBar0Len >> 20));
    setProperty("nv-bar0-phys", static_cast<uint64_t>(bar0Phys), 64);

    // Log BAR1 descriptor info (NVBar1Manager::init owns the single 256 MB KVA mapping)
    if (IODeviceMemory *bar1Info = fPciDevice->getDeviceMemoryWithIndex(1)) {
        NV_LOG("BAR1 aperture: phys=0x%llx len=0x%llx (%llu MB)",
               static_cast<uint64_t>(bar1Info->getPhysicalAddress()),
               static_cast<uint64_t>(bar1Info->getLength()),
               static_cast<uint64_t>(bar1Info->getLength() >> 20));
    } else {
        NV_LOG("WARN: BAR1 IODeviceMemory missing");
    }

    // Map BAR2 (Index 2: 32 MB RAMIN/aperture on Pascal)
    fBar2Map = fPciDevice->mapDeviceMemoryWithIndex(2);
    if (fBar2Map) {
        fBar2Virt = reinterpret_cast<volatile uint8_t *>(fBar2Map->getVirtualAddress());
        fBar2Len  = fBar2Map->getLength();
        NV_LOG("BAR2 mapped: phys=0x%llx virt=%p len=0x%llx (%llu MB)",
               static_cast<uint64_t>(fBar2Map->getPhysicalAddress()),
               fBar2Virt,
               static_cast<uint64_t>(fBar2Len),
               static_cast<uint64_t>(fBar2Len >> 20));
    } else {
        NV_LOG("WARN: BAR2 mapping returned null (count=%u)",
               static_cast<uint32_t>(fPciDevice->getDeviceMemoryCount()));
    }

    if (!probeCoreAndConfig()) {
        releaseResources();
        return false;
    }

    // M2.1 read-only hardware discovery
    probeVramSize();
    probeVbios();
    probeTopology();
    probeClocksAndPrivMasks();

    // M2.2 embedded firmware integrity check & BAR2 MMU
    if (fMaxStage >= 2U) {
        if (!verifyEmbeddedFirmware()) {
            NV_LOG("ERROR: GP108 embedded firmware verification failed");
            releaseResources();
            return false;
        }

        NVPascalVmm bar2Vmm {};
        if (fBar2Virt) {
            if (!nvPascalInitBar2Mmu(*this, bar2Vmm)) {
                NV_LOG("ERROR: BAR2 MMU initialization failed");
                releaseResources();
                return false;
            }
            fBar2Bound = true;
        }
    }

    // M2.3 WPR + SEC2 HS ACR bootstrap (PMU as non-lazy bootstrapOwner=0) + PMU LS init
    fSec2Queues = {};
    if (fMaxStage >= 3U) {
        if (!fPmu.prepareHardware(*this)) {
            NV_LOG("WARN: PMU hardware prepare failed before ACR");
        }
        if (!nvPascalRunAcrBootstrap(*this, fSec2Queues)) {
            NV_LOG("ERROR: ACR / PMU LS Falcon bootstrap failed");
            dumpFaultStatus("ACR failure");
            releaseResources();
            return false;
        }
        fAcrBooted = true;
        if (!fPmu.init(*this)) {
            NV_LOG("WARN: PMU LS bootstrap did not complete cleanly");
        } else {
            fPmuBooted = true;
        }
    }

    // M2.4 CE + PGRAPH reset WAR, sw_nonctx upload, FECS/GPCCS LS start & handshake
    if (fMaxStage >= 4U) {
        if (!nvPascalInitGrAndCe(*this, fGrState)) {
            NV_LOG("ERROR: PGRAPH / CE M2.4 bring-up failed");
            releaseResources();
            return false;
        }
        fGrInitialized = true;
    }

    // M3 Step 2: Coalescing VRAM heap + BAR1 MMU + GART manager readiness
    if (fMaxStage >= 5U) {
        if (!vramInitDynamicAllocator()) {
            releaseResources();
            return false;
        }
        if (!fBar1.init(*this)) {
            NV_LOG("ERROR: BAR1 MMU initialization failed");
            releaseResources();
            return false;
        }
        fBar1Bound = true;
        setProperty("nv-vram-free-mb", static_cast<uint32_t>(vramAvailableBytes() / (1024ULL * 1024ULL)), 32);
        setProperty("nv-bar1-mb", static_cast<uint32_t>(fBar1.bar1Len / (1024ULL * 1024ULL)), 32);

        if (!fFifo.init(*this)) {
            NV_LOG("ERROR: PFIFO / Golden GR M3 initialization failed");
            releaseResources();
            return false;
        }
        fFifoInitialized = true;

        fWorkLoop = getWorkLoop();
        if (!fWorkLoop) {
            NV_LOG("ERROR: getWorkLoop returned null");
            releaseResources();
            return false;
        }

        int intrIndex = 0;
        for (int idx = 0; idx < 8; ++idx) {
            int intrType = 0;
            if (fPciDevice->getInterruptType(idx, &intrType) == kIOReturnSuccess &&
                (intrType & kIOInterruptTypePCIMessaged) != 0) {
                intrIndex = idx;
                NV_LOG("MSI interrupt source selected at index %d (type=0x%x)", idx, intrType);
                break;
            }
        }

        fIntrSource = IOInterruptEventSource::interruptEventSource(
            this, &NVPascalCore::interruptOccurred, fPciDevice, intrIndex);
        if (!fIntrSource || fWorkLoop->addEventSource(fIntrSource) != kIOReturnSuccess) {
            NV_LOG("ERROR: failed to attach IOInterruptEventSource (index=%d)", intrIndex);
            releaseResources();
            return false;
        }
        fIntrSource->enable();

        fWatchdogTimer = IOTimerEventSource::timerEventSource(this, &NVPascalCore::watchdogTimeout);
        if (!fWatchdogTimer || fWorkLoop->addEventSource(fWatchdogTimer) != kIOReturnSuccess) {
            NV_LOG("ERROR: failed to attach TDR IOTimerEventSource");
            releaseResources();
            return false;
        }
        fWatchdogTimer->enable();
        fWatchdogTimer->setTimeoutMS(250U);

        fFifo.enableHardwareInterrupts(*this);
        setProperty("nv-m3-ready", 1U, 32);
        setProperty("nv-gr-golden-bytes", fFifo.goldenCtxSize, 32);
        setProperty("nv-ce-chan-id", fFifo.ceChanId, 32);
    }

    setProperty("nv-m2-stage", fMaxStage, 32);
    registerService();
    static IOPMPowerState kNvPowerStates[2] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, kNvPowerStates, 2);
    NV_LOG("Core bring-up complete (stage=%u)", fMaxStage);
    return true;
}

IOReturn NVPascalCore::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    if (powerStateOrdinal == 0UL) {
        if (!fSuspended) {
            NV_LOG("PM suspend (state=0)");
            if (fBar0Virt && fFifoInitialized) {
                fFifo.disableHardwareInterrupts(*this);
            }
            fSuspended = true;
        }
        return kIOPMAckImplied;
    }

    if (fSuspended) {
        NV_LOG("PM resume (state=%lu)", powerStateOrdinal);
        if (fPciDevice) {
            fPciDevice->setMemoryEnable(true);
            fPciDevice->setBusMasterEnable(true);
        }
        const uint32_t boot0 = fBar0Virt ? regRead32(NV_PMC_BOOT_0) : 0xBADF5040U;
        const uint32_t grSt  = fBar0Virt ? regRead32(NV_PGRAPH_STATUS) : 0xBADF5040U;
        NV_LOG("PM resume probe: BOOT_0=0x%08x PGRAPH_STATUS=0x%08x", boot0, grSt);
        if (fBar0Virt && fFifoInitialized && !isPriError(boot0)) {
            fFifo.enableHardwareInterrupts(*this);
        }
        fSuspended = false;
    }
    return kIOPMAckImplied;
}

IOReturn NVPascalCore::callPlatformFunction(const OSSymbol *functionName,
                                            bool waitForFunction,
                                            void *param1,
                                            void *param2,
                                            void *param3,
                                            void *param4) {
    if (functionName) {
        if (functionName->isEqualTo("nvpascal_fb_alloc_vram")) {
            uint64_t sizeBytes  = reinterpret_cast<uintptr_t>(param1);
            uint64_t alignBytes = reinterpret_cast<uintptr_t>(param2);
            auto    *vramOut    = reinterpret_cast<uint64_t *>(param3);
            auto    *bar1Out    = reinterpret_cast<uint64_t *>(param4);
            if (!sizeBytes || !vramOut) {
                return kIOReturnBadArgument;
            }
            uint64_t vramPhys = vramAlloc(sizeBytes, alignBytes ? alignBytes : 4096ULL, true);
            if (vramPhys == 0ULL) {
                return kIOReturnNoMemory;
            }
            if (bar1Out) {
                uint64_t bar1Off = 0ULL;
                if (!fBar1Bound || !fBar1.mapVram(*this, vramPhys, sizeBytes, bar1Off)) {
                    vramFree(vramPhys, sizeBytes);
                    return kIOReturnNoMemory;
                }
                *bar1Out = bar1Off;
            }
            *vramOut = vramPhys;
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("nvpascal_fb_free_vram")) {
            uint64_t vramPhys   = reinterpret_cast<uintptr_t>(param1);
            uint64_t bar1Offset = reinterpret_cast<uintptr_t>(param2);
            uint64_t sizeBytes  = reinterpret_cast<uintptr_t>(param3);
            if (sizeBytes != 0ULL) {
                if (fBar1Bound && bar1Offset != UINT64_MAX) {
                    fBar1.unmapVram(*this, bar1Offset, sizeBytes);
                }
                if (vramPhys != 0ULL) {
                    vramFree(vramPhys, sizeBytes);
                }
            }
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("nvpascal_fb_map_bar1")) {
            uint64_t vramPhys  = reinterpret_cast<uintptr_t>(param1);
            uint64_t sizeBytes = reinterpret_cast<uintptr_t>(param2);
            auto    *bar1Out   = reinterpret_cast<uint64_t *>(param3);
            if (!sizeBytes || !bar1Out || !fBar1Bound) {
                return kIOReturnBadArgument;
            }
            uint64_t bar1Off = 0ULL;
            if (!fBar1.mapVram(*this, vramPhys, sizeBytes, bar1Off)) {
                return kIOReturnNoMemory;
            }
            *bar1Out = bar1Off;
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("nvpascal_fb_unmap_bar1")) {
            uint64_t bar1Offset = reinterpret_cast<uintptr_t>(param1);
            uint64_t sizeBytes  = reinterpret_cast<uintptr_t>(param2);
            if (fBar1Bound && sizeBytes != 0ULL) {
                fBar1.unmapVram(*this, bar1Offset, sizeBytes);
            }
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("nvpascal_fb_pramin_write")) {
            uint64_t    vramPhys = reinterpret_cast<uintptr_t>(param1);
            const void *src      = param2;
            size_t      len      = reinterpret_cast<size_t>(param3);
            return praminWriteBytes(vramPhys, src, len) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        if (functionName->isEqualTo("nvpascal_fb_pramin_read")) {
            uint64_t vramPhys = reinterpret_cast<uintptr_t>(param1);
            void    *dst      = param2;
            size_t   len      = reinterpret_cast<size_t>(param3);
            return praminReadBytes(vramPhys, dst, len) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        if (functionName->isEqualTo("nvpascal_accel_open_uc")) {
            // param1 points to void *args[6]: {owningTask, securityID, type, properties, accelProvider, handlerOut}
            void **args = reinterpret_cast<void **>(param1);
            if (!args || !fFifoInitialized) {
                return fFifoInitialized ? kIOReturnBadArgument : kIOReturnNotReady;
            }
            task_t        owningTask    = reinterpret_cast<task_t>(args[0]);
            void         *securityID    = args[1];
            UInt32        type          = static_cast<UInt32>(reinterpret_cast<uintptr_t>(args[2]));
            OSDictionary *properties    = reinterpret_cast<OSDictionary *>(args[3]);
            IOService    *accelProvider = reinterpret_cast<IOService *>(args[4]);
            auto        **handlerOut    = reinterpret_cast<IOUserClient **>(args[5]);
            if (!accelProvider || !handlerOut) {
                return kIOReturnBadArgument;
            }
            auto *client = OSTypeAlloc(IOAccelPascalUserClient);
            if (!client) {
                return kIOReturnNoMemory;
            }
            if (!client->initWithTask(owningTask, securityID, type, properties)) {
                client->release();
                return kIOReturnBadArgument;
            }
            client->setResolvedCore(this);
            if (!client->attach(accelProvider) || !client->start(accelProvider)) {
                client->detach(accelProvider);
                client->release();
                return kIOReturnInternalError;
            }
            *handlerOut = client;
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("nvpascal_lookup_iosurface")) {
            // param1 points to void *args[6]: {surfaceId, clientTask, mdOut, widthOut, heightOut, bprOut}
            void **args = reinterpret_cast<void **>(param1);
            if (!args || !args[2]) {
                return kIOReturnBadArgument;
            }
            const uint32_t surfaceId = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[0]));
            task_t clientTask = reinterpret_cast<task_t>(args[1]);
            IOSurface *surf = nvLookupIOSurface(surfaceId, clientTask);
            if (!surf) {
                return kIOReturnNotFound;
            }
            IOMemoryDescriptor *md = surf->getMemoryDescriptor();
            if (!md) {
                surf->release();
                return kIOReturnNoMemory;
            }
            md->retain();
            *reinterpret_cast<IOMemoryDescriptor **>(args[2]) = md;
            if (args[3]) *reinterpret_cast<uint32_t *>(args[3]) = surf->getWidth();
            if (args[4]) *reinterpret_cast<uint32_t *>(args[4]) = surf->getHeight();
            if (args[5]) *reinterpret_cast<uint32_t *>(args[5]) = surf->getPlaneBytesPerRow(0U);
            surf->release();
            return kIOReturnSuccess;
        }
    }
    return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void NVPascalCore::stop(IOService *provider) {
    NV_LOG("stopping and releasing hardware state/BAR mappings");
    if (fBar0Virt && fFifoInitialized) {
        fFifo.disableHardwareInterrupts(*this);
    }
    fFifoInitialized = false;
    // Remove workloop event sources BEFORE destroying fFifo locks/resources.
    releaseEventSources();

    if (fBar0Virt) {
        fFifo.destroy(*this);
        if (fBar1Bound) {
            fBar1.destroy(*this);
            fBar1Bound = false;
        }
        if (fBar2Bound) {
            regMask32(NV_PBUS_BAR2_BLOCK, 0x80000000U, 0x00000000U);
            fBar2Bound = false;
        }
        if (fGrInitialized && fGrInfo.hasReset) {
            regMask32(NV_PMC_ENABLE, 1U << fGrInfo.resetBit, 0U);
            fGrInitialized = false;
        }
        if (fPmuBooted) {
            fPmu.destroy(*this);
            fPmuBooted = false;
        }
        if (fAcrBooted && fSec2Info.hasReset) {
            regMask32(NV_PMC_ENABLE, 1U << fSec2Info.resetBit, 0U);
            fAcrBooted = false;
        }
    }
    releaseResources();
    PMstop();
    super::stop(provider);
}

extern "C" {

void *__dso_handle = nullptr;

int __cxa_atexit(void (*)(void *), void *, void *) {
    return 0;
}

void __cxa_pure_virtual(void) {
    panic("NVPascalCore: __cxa_pure_virtual called");
}

static kern_return_t _kmod_start(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

static kern_return_t _kmod_stop(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

KMOD_EXPLICIT_DECL(com.ashish.driver.NVPascalCore, "0.1.0", _kmod_start, _kmod_stop)

} // extern "C"
