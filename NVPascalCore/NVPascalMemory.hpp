#ifndef NVPASCAL_MEMORY_HPP
#define NVPASCAL_MEMORY_HPP

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <libkern/OSTypes.h>
#include <stdint.h>
#include <stddef.h>

class NVPascalCore;

/**
 * Coalescing interval allocator used for VRAM, BAR1 aperture space, and
 * optional GPU virtual address ranges.
 */
struct NVRangeAllocator {
    struct Span {
        uint64_t base;
        uint64_t size;
    };

    IOLock   *lock {nullptr};
    Span     *spans {nullptr};
    uint32_t  count {0};
    uint32_t  capacity {0};
    uint64_t  totalSize {0};
    bool      initialized {false};

    bool     init(uint64_t start, uint64_t limit, uint32_t initialCapacity = 512U);
    void     destroy();
    bool     alloc(uint64_t size, uint64_t align, uint64_t &outAddr);
    void     freeRange(uint64_t addr, uint64_t size);
    uint64_t availableBytes() const;
    uint64_t largestSpanBytes() const;

private:
    bool ensureCapacityLocked(uint32_t minCap);
};

/**
 * Pinned, 4 KB-page scatter-gather host DMA buffer backed by IOBufferMemoryDescriptor
 * and mapped into GPU SYS_COH memory via 40-bit IODMACommand physical segments.
 */
struct NVGartBuffer {
    IOMemoryDescriptor       *mem {nullptr};
    IOMemoryMap              *kernMap {nullptr};
    IODMACommand             *dmaCmd {nullptr};
    uint64_t                 *dmaPages {nullptr};
    uint32_t                  pageCount {0};
    size_t                    sizeBytes {0};
    uint8_t                  *kernVirt {nullptr};

    bool init(size_t requestedBytes, bool clearMemory = true);
    bool initFromExternalDescriptor(IOMemoryDescriptor *extMem, bool mapKernel = false);
    void destroy();

private:
    bool populateDmaPages(size_t dmaLenBytes);
};

/**
 * Full GP108 5-level (PD3 -> PD2 -> PD1 -> PD0 -> 4KB SPT) GMMU page-table manager.
 * Supports VRAM (aperture 0) and SYS_COH GART (aperture 2 | VOL) mappings, unmap,
 * and binding to any channel instance block (0x0200..0x020f).
 */
struct NVPascalGpuVmm {
    uint64_t instAddr {0};
    uint64_t pd3Addr {0};
    uint64_t limit {0};
    bool     hubOnly {false};
    IOLock  *lock {nullptr};

    bool init(NVPascalCore &core, uint64_t limitBytes, bool hubOnlyFlush = false);
    void destroy(NVPascalCore &core);

    bool bindInstance(const NVPascalCore &core, uint64_t targetInstAddr) const;

    bool mapPages4K(NVPascalCore &core,
                    uint64_t va,
                    const uint64_t *physPages,
                    uint32_t pageCount,
                    uint32_t aperture,
                    bool writeable = true,
                    bool priv = false,
                    bool flush = true,
                    uint8_t pteKind = 0U);

    bool mapContiguous4K(NVPascalCore &core,
                         uint64_t va,
                         uint64_t physStart,
                         uint64_t sizeBytes,
                         uint32_t aperture = 0U,
                         bool writeable = true,
                         bool priv = true,
                         bool flush = true,
                         uint8_t pteKind = 0U);

    bool mapGart4K(NVPascalCore &core,
                   uint64_t va,
                   const NVGartBuffer &gart,
                   uint64_t offsetBytes,
                   uint64_t sizeBytes,
                   bool writeable = true,
                   bool priv = false,
                   bool flush = true,
                   uint8_t pteKind = 0U);

    bool unmap4K(NVPascalCore &core, uint64_t va, uint64_t sizeBytes, bool flush = true);
    bool flushTlb(const NVPascalCore &core) const;
};

/**
 * BAR1 aperture manager (NV_PBUS_BAR1_BLOCK 0x001704 + g84_bar_flush 0x070000).
 * Exposes arbitrary VRAM allocations over the 256 MB prefetchable BAR1 window
 * to both kernel CPU code and userland clients via zero-copy sub-memory descriptors.
 */
struct NVBar1Manager {
    IODeviceMemory  *bar1Mem {nullptr};
    IOMemoryMap     *bar1Map {nullptr};
    volatile uint8_t *bar1Virt {nullptr};
    uint64_t         bar1Len {0};
    NVPascalGpuVmm   vmm {};
    NVRangeAllocator vaHeap {};
    IOLock          *lock {nullptr};

    bool init(NVPascalCore &core);
    void destroy(NVPascalCore &core);

    bool mapVram(NVPascalCore &core, uint64_t vramPhys, uint64_t sizeBytes, uint64_t &outBar1Offset);
    void unmapVram(NVPascalCore &core, uint64_t bar1Offset, uint64_t sizeBytes);
    bool flush(const NVPascalCore &core) const;

    IOMemoryDescriptor *createUserMappingDescriptor(uint64_t bar1Offset, uint64_t sizeBytes) const;
};

#endif // NVPASCAL_MEMORY_HPP
