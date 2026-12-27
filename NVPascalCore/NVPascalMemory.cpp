#include "NVPascalMemory.hpp"
#include "NVPascalCore.hpp"

#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <string.h>

#define NV_MEM_LOG(fmt, ...) IOLog("NVPascalCore[MEM]: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr uint64_t kPageSize4K = 0x1000ULL;
constexpr uint64_t kPageMask4K = kPageSize4K - 1ULL;

constexpr uint32_t kNvPfbPriMmuCtrl           = 0x00100C80U;
constexpr uint32_t kNvPfbPriMmuInvalidatePdb  = 0x00100CB8U;
constexpr uint32_t kNvPfbPriMmuInvalidate     = 0x00100CBCU;
constexpr uint32_t kNvPfbPriMmuInvalidatePdbH = 0x00100CECU;

constexpr uint32_t kNvPbusBar1Block           = 0x00001704U;
constexpr uint32_t kNvFlushBarConfig          = 0x00070000U;

uint64_t alignUp64(uint64_t val, uint64_t align) {
    if (align <= 1ULL) {
        return val;
    }
    uint64_t rem = val % align;
    return rem ? (val + (align - rem)) : val;
}

uint64_t alignDown64(uint64_t val, uint64_t align) {
    if (align <= 1ULL) {
        return val;
    }
    return val - (val % align);
}

uint64_t praminRead64(NVPascalCore &core, uint64_t physAddr) {
    uint32_t lo = core.praminRead32(physAddr);
    uint32_t hi = core.praminRead32(physAddr + 4ULL);
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
}

void praminWrite64(NVPascalCore &core, uint64_t physAddr, uint64_t val) {
    core.praminWrite32(physAddr, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    core.praminWrite32(physAddr + 4ULL, static_cast<uint32_t>(val >> 32));
}

uint64_t extractPdeTargetAddr(uint64_t entry) {
    if ((entry & (3ULL << 1)) == 0ULL) {
        return 0ULL;
    }
    return (entry & ~0xFFULL) << 4;
}

uint64_t makeVramPde(uint64_t childPtAddr) {
    return (childPtAddr >> 4) | (1ULL << 1);
}

bool waitMmuFlushIdle(const NVPascalCore &core, bool waitQueued) {
    for (uint32_t i = 0; i < 200000U; ++i) {
        uint32_t ctrl = core.regRead32(kNvPfbPriMmuCtrl);
        if (NVPascalCore::isPriError(ctrl)) {
            return false;
        }
        if (waitQueued) {
            if ((ctrl & 0x00008000U) != 0U) {
                return true;
            }
        } else {
            if ((ctrl & 0x00FF0000U) != 0U) {
                return true;
            }
        }
        IODelay(1);
    }
    return false;
}

} // namespace

// -----------------------------------------------------------------------------
// NVRangeAllocator
// -----------------------------------------------------------------------------

bool NVRangeAllocator::init(uint64_t start, uint64_t limit, uint32_t initialCapacity) {
    destroy();

    uint64_t s = alignUp64(start, kPageSize4K);
    uint64_t e = alignDown64(limit, kPageSize4K);
    if (e <= s || initialCapacity == 0U) {
        return false;
    }

    lock = IOLockAlloc();
    if (!lock) {
        return false;
    }

    spans = static_cast<Span *>(IOMalloc(static_cast<size_t>(initialCapacity) * sizeof(Span)));
    if (!spans) {
        IOLockFree(lock);
        lock = nullptr;
        return false;
    }

    bzero(spans, static_cast<size_t>(initialCapacity) * sizeof(Span));
    spans[0].base = s;
    spans[0].size = e - s;
    count         = 1U;
    capacity      = initialCapacity;
    totalSize     = e - s;
    initialized   = true;
    return true;
}

void NVRangeAllocator::destroy() {
    IOLock *oldLock = lock;
    if (oldLock) {
        IOLockLock(oldLock);
    }
    if (spans) {
        IOFree(spans, static_cast<size_t>(capacity) * sizeof(Span));
        spans = nullptr;
    }
    count       = 0U;
    capacity    = 0U;
    totalSize   = 0ULL;
    initialized = false;
    lock        = nullptr;
    if (oldLock) {
        IOLockUnlock(oldLock);
        IOLockFree(oldLock);
    }
}

bool NVRangeAllocator::ensureCapacityLocked(uint32_t minCap) {
    if (minCap <= capacity) {
        return true;
    }
    uint32_t newCap = capacity ? (capacity * 2U) : 256U;
    while (newCap < minCap) {
        newCap *= 2U;
    }
    Span *next = static_cast<Span *>(IOMalloc(static_cast<size_t>(newCap) * sizeof(Span)));
    if (!next) {
        return false;
    }
    bzero(next, static_cast<size_t>(newCap) * sizeof(Span));
    if (spans && count > 0U) {
        memcpy(next, spans, static_cast<size_t>(count) * sizeof(Span));
        IOFree(spans, static_cast<size_t>(capacity) * sizeof(Span));
    }
    spans    = next;
    capacity = newCap;
    return true;
}

bool NVRangeAllocator::alloc(uint64_t size, uint64_t align, uint64_t &outAddr) {
    if (!initialized || !lock || size == 0ULL) {
        return false;
    }
    uint64_t reqSize  = alignUp64(size, kPageSize4K);
    uint64_t reqAlign = (align < kPageSize4K) ? kPageSize4K : align;

    IOLockLock(lock);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t spanStart = spans[i].base;
        uint64_t spanEnd   = spanStart + spans[i].size;
        uint64_t aligned   = alignUp64(spanStart, reqAlign);
        if (aligned < spanStart || aligned > spanEnd || (spanEnd - aligned) < reqSize) {
            continue;
        }

        uint64_t allocEnd  = aligned + reqSize;
        uint64_t leftSize  = aligned - spanStart;
        uint64_t rightSize = spanEnd - allocEnd;

        if (leftSize > 0ULL && rightSize > 0ULL) {
            if (!ensureCapacityLocked(count + 1U)) {
                IOLockUnlock(lock);
                return false;
            }
            for (uint32_t j = count; j > (i + 1U); --j) {
                spans[j] = spans[j - 1U];
            }
            spans[i].size     = leftSize;
            spans[i + 1].base = allocEnd;
            spans[i + 1].size = rightSize;
            ++count;
        } else if (leftSize > 0ULL) {
            spans[i].size = leftSize;
        } else if (rightSize > 0ULL) {
            spans[i].base = allocEnd;
            spans[i].size = rightSize;
        } else {
            for (uint32_t j = i; (j + 1U) < count; ++j) {
                spans[j] = spans[j + 1U];
            }
            --count;
        }

        outAddr = aligned;
        IOLockUnlock(lock);
        return true;
    }

    IOLockUnlock(lock);
    return false;
}

void NVRangeAllocator::freeRange(uint64_t addr, uint64_t size) {
    if (!initialized || !lock || size == 0ULL) {
        return;
    }
    uint64_t s = alignDown64(addr, kPageSize4K);
    uint64_t e = alignUp64(addr + size, kPageSize4K);
    if (e <= s) {
        return;
    }
    uint64_t sz = e - s;

    IOLockLock(lock);
    uint32_t pos = 0U;
    while (pos < count && spans[pos].base < s) {
        ++pos;
    }

    bool mergeLeft  = (pos > 0U) && ((spans[pos - 1U].base + spans[pos - 1U].size) == s);
    bool mergeRight = (pos < count) && ((s + sz) == spans[pos].base);

    if (mergeLeft && mergeRight) {
        spans[pos - 1U].size += sz + spans[pos].size;
        for (uint32_t j = pos; (j + 1U) < count; ++j) {
            spans[j] = spans[j + 1U];
        }
        --count;
    } else if (mergeLeft) {
        spans[pos - 1U].size += sz;
    } else if (mergeRight) {
        spans[pos].base = s;
        spans[pos].size += sz;
    } else if (ensureCapacityLocked(count + 1U)) {
        for (uint32_t j = count; j > pos; --j) {
            spans[j] = spans[j - 1U];
        }
        spans[pos].base = s;
        spans[pos].size = sz;
        ++count;
    }

    IOLockUnlock(lock);
}

uint64_t NVRangeAllocator::availableBytes() const {
    if (!initialized || !lock) {
        return 0ULL;
    }
    IOLockLock(lock);
    uint64_t sum = 0ULL;
    for (uint32_t i = 0; i < count; ++i) {
        sum += spans[i].size;
    }
    IOLockUnlock(lock);
    return sum;
}

uint64_t NVRangeAllocator::largestSpanBytes() const {
    if (!initialized || !lock) {
        return 0ULL;
    }
    IOLockLock(lock);
    uint64_t maxSz = 0ULL;
    for (uint32_t i = 0; i < count; ++i) {
        if (spans[i].size > maxSz) {
            maxSz = spans[i].size;
        }
    }
    IOLockUnlock(lock);
    return maxSz;
}

// -----------------------------------------------------------------------------
// NVGartBuffer
// -----------------------------------------------------------------------------

bool NVGartBuffer::populateDmaPages(size_t dmaLenBytes) {
    if (!mem || dmaLenBytes == 0U) {
        return false;
    }
    size_t rounded = static_cast<size_t>(alignUp64(dmaLenBytes, kPageSize4K));
    uint32_t pages = static_cast<uint32_t>(rounded / kPageSize4K);

    dmaCmd = IODMACommand::withSpecification(
        kIODMACommandOutputHost64,
        40,
        kPageSize4K,
        IODMACommand::kMapped,
        0,
        kPageSize4K,
        nullptr,
        nullptr);
    if (!dmaCmd) {
        NV_MEM_LOG("ERROR: IODMACommand::withSpecification failed");
        return false;
    }

    if (dmaCmd->setMemoryDescriptor(mem, true) != kIOReturnSuccess) {
        NV_MEM_LOG("ERROR: IODMACommand::setMemoryDescriptor failed");
        return false;
    }

    dmaPages = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(pages) * sizeof(uint64_t)));
    if (!dmaPages) {
        return false;
    }
    pageCount = pages;
    bzero(dmaPages, static_cast<size_t>(pages) * sizeof(uint64_t));

    UInt64 offset   = 0ULL;
    uint32_t filled = 0U;
    while (offset < dmaLenBytes && filled < pages) {
        IODMACommand::Segment64 segs[32];
        UInt32 numSegs = 32U;
        IOReturn ret = dmaCmd->gen64IOVMSegments(&offset, segs, &numSegs);
        if (ret != kIOReturnSuccess || numSegs == 0U) {
            NV_MEM_LOG("ERROR: gen64IOVMSegments failed (0x%x numSegs=%u)", ret, numSegs);
            return false;
        }
        for (UInt32 i = 0; i < numSegs && filled < pages; ++i) {
            uint64_t segAddr = segs[i].fIOVMAddr;
            uint64_t segLen  = segs[i].fLength;
            if ((segAddr & kPageMask4K) != 0ULL) {
                NV_MEM_LOG("ERROR: unaligned DMA segment 0x%llx len 0x%llx", segAddr, segLen);
                return false;
            }
            uint64_t sub = 0ULL;
            while (sub < segLen && filled < pages) {
                dmaPages[filled++] = segAddr + sub;
                sub += kPageSize4K;
            }
        }
    }

    if (filled != pages) {
        NV_MEM_LOG("ERROR: GART filled %u/%u pages", filled, pages);
        return false;
    }

    pageCount = pages;
    sizeBytes = rounded;
    return true;
}

bool NVGartBuffer::init(size_t requestedBytes, bool clearMemory) {
    destroy();
    if (requestedBytes == 0U) {
        return false;
    }

    size_t rounded = static_cast<size_t>(alignUp64(requestedBytes, kPageSize4K));

    // Restrict DMA physical pages to 40-bit PCIe addressable host memory.
    mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryKernelUserShared,
        rounded,
        0x000000FFFFFFF000ULL);
    if (!mem) {
        NV_MEM_LOG("ERROR: GART alloc failed for %lu bytes", static_cast<unsigned long>(rounded));
        return false;
    }

    if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        NV_MEM_LOG("ERROR: GART prepare failed");
        OSSafeReleaseNULL(mem);
        return false;
    }

    kernMap = mem->map();
    if (!kernMap) {
        NV_MEM_LOG("ERROR: GART kernel map failed");
        mem->complete(kIODirectionInOut);
        OSSafeReleaseNULL(mem);
        return false;
    }

    kernVirt = reinterpret_cast<uint8_t *>(kernMap->getVirtualAddress());
    if (clearMemory && kernVirt) {
        bzero(kernVirt, rounded);
    }

    if (!populateDmaPages(rounded)) {
        destroy();
        return false;
    }
    return true;
}

bool NVGartBuffer::initFromExternalDescriptor(IOMemoryDescriptor *extMem, bool mapKernel) {
    destroy();
    if (!extMem) {
        return false;
    }
    IOByteCount rawLen = extMem->getLength();
    if (rawLen == 0U) {
        return false;
    }
    extMem->retain();
    mem = extMem;

    if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        NV_MEM_LOG("ERROR: external GART prepare failed");
        OSSafeReleaseNULL(mem);
        return false;
    }

    if (mapKernel) {
        kernMap = mem->map();
        if (!kernMap) {
            mem->complete(kIODirectionInOut);
            OSSafeReleaseNULL(mem);
            return false;
        }
        kernVirt = reinterpret_cast<uint8_t *>(kernMap->getVirtualAddress());
    }

    if (!populateDmaPages(static_cast<size_t>(rawLen))) {
        destroy();
        return false;
    }
    return true;
}

void NVGartBuffer::destroy() {
    if (dmaCmd) {
        dmaCmd->clearMemoryDescriptor();
        OSSafeReleaseNULL(dmaCmd);
    }
    if (kernMap) {
        OSSafeReleaseNULL(kernMap);
        kernVirt = nullptr;
    }
    if (mem) {
        mem->complete(kIODirectionInOut);
        OSSafeReleaseNULL(mem);
    }
    if (dmaPages && pageCount > 0U) {
        IOFree(dmaPages, static_cast<size_t>(pageCount) * sizeof(uint64_t));
    }
    dmaPages  = nullptr;
    pageCount = 0U;
    sizeBytes = 0U;
}

// -----------------------------------------------------------------------------
// NVPascalGpuVmm
// -----------------------------------------------------------------------------

bool NVPascalGpuVmm::init(NVPascalCore &core, uint64_t limitBytes, bool hubOnlyFlush) {
    destroy(core);

    if (limitBytes == 0ULL) {
        return false;
    }

    lock = IOLockAlloc();
    if (!lock) {
        return false;
    }

    instAddr = core.vramAlloc(kPageSize4K, kPageSize4K, true);
    pd3Addr  = core.vramAlloc(kPageSize4K, kPageSize4K, true);
    if (instAddr == 0ULL || pd3Addr == 0ULL) {
        destroy(core);
        return false;
    }

    limit   = limitBytes;
    hubOnly = hubOnlyFlush;

    if (!bindInstance(core, instAddr)) {
        destroy(core);
        return false;
    }
    return true;
}

void NVPascalGpuVmm::destroy(NVPascalCore &core) {
    IOLock *oldLock = lock;
    if (oldLock) {
        IOLockLock(oldLock);
    }

    if (pd3Addr != 0ULL) {
        // Walk non-zero entries in PD3 -> PD2 -> PD1 -> PD0 -> SPT/LPT
        for (uint32_t i3 = 0; i3 < 4U; ++i3) {
            uint64_t pd2 = extractPdeTargetAddr(praminRead64(core, pd3Addr + i3 * 8ULL));
            if (pd2 == 0ULL) {
                continue;
            }
            for (uint32_t i2 = 0; i2 < 512U; ++i2) {
                uint64_t pd1 = extractPdeTargetAddr(praminRead64(core, pd2 + i2 * 8ULL));
                if (pd1 == 0ULL) {
                    continue;
                }
                for (uint32_t i1 = 0; i1 < 512U; ++i1) {
                    uint64_t pd0 = extractPdeTargetAddr(praminRead64(core, pd1 + i1 * 8ULL));
                    if (pd0 == 0ULL) {
                        continue;
                    }
                    for (uint32_t i0 = 0; i0 < 256U; ++i0) {
                        uint64_t lpt = extractPdeTargetAddr(praminRead64(core, pd0 + i0 * 16ULL + 0ULL));
                        uint64_t spt = extractPdeTargetAddr(praminRead64(core, pd0 + i0 * 16ULL + 8ULL));
                        if (lpt != 0ULL) {
                            core.vramFree(lpt, kPageSize4K);
                        }
                        if (spt != 0ULL) {
                            core.vramFree(spt, kPageSize4K);
                        }
                    }
                    core.vramFree(pd0, kPageSize4K);
                }
                core.vramFree(pd1, kPageSize4K);
            }
            core.vramFree(pd2, kPageSize4K);
        }
        core.vramFree(pd3Addr, kPageSize4K);
        pd3Addr = 0ULL;
    }

    if (instAddr != 0ULL) {
        core.vramFree(instAddr, kPageSize4K);
        instAddr = 0ULL;
    }

    limit   = 0ULL;
    hubOnly = false;
    lock    = nullptr;

    if (oldLock) {
        IOLockUnlock(oldLock);
        IOLockFree(oldLock);
    }
}

bool NVPascalGpuVmm::bindInstance(const NVPascalCore &core, uint64_t targetInstAddr) const {
    if (pd3Addr == 0ULL || limit == 0ULL || targetInstAddr == 0ULL) {
        return false;
    }
    NVPascalCore &mutCore = const_cast<NVPascalCore &>(core);
    // gp100_vmm_join: PDB at inst + 0x0200 (BIT(10) VER2 | BIT(11) 64KiB | pd3Addr), limit-1 at +0x0208
    uint64_t pdb = pd3Addr | (1ULL << 10) | (1ULL << 11);
    praminWrite64(mutCore, targetInstAddr + 0x0200ULL, pdb);
    praminWrite64(mutCore, targetInstAddr + 0x0208ULL, limit - 1ULL);
    return true;
}

bool NVPascalGpuVmm::mapPages4K(NVPascalCore &core,
                                uint64_t va,
                                const uint64_t *physPages,
                                uint32_t pageCount,
                                uint32_t aperture,
                                bool writeable,
                                bool priv,
                                bool flush,
                                uint8_t pteKind) {
    if (!lock || pd3Addr == 0ULL || !physPages || pageCount == 0U) {
        return false;
    }
    if ((va & kPageMask4K) != 0ULL) {
        return false;
    }
    uint64_t totalBytes = static_cast<uint64_t>(pageCount) * kPageSize4K;
    if (va >= limit || (limit - va) < totalBytes) {
        return false;
    }

    const uint64_t volBit  = (aperture == 2U) ? (1ULL << 3) : 0ULL;
    const uint64_t privBit = priv ? (1ULL << 5) : 0ULL;
    const uint64_t roBit   = writeable ? 0ULL : (1ULL << 6);
    const uint64_t kindBits = static_cast<uint64_t>(pteKind) << 56;
    const uint64_t typeBits = 1ULL | (static_cast<uint64_t>(aperture & 0x3U) << 1) | volBit | privBit | roBit | kindBits;

    IOLockLock(lock);

    uint64_t cachedBlock = ~0ULL;
    uint64_t sptAddr     = 0ULL;

    for (uint32_t i = 0; i < pageCount; ++i) {
        uint64_t curVa = va + static_cast<uint64_t>(i) * kPageSize4K;
        uint64_t block = curVa >> 21;

        if (block != cachedBlock) {
            uint32_t idx3 = static_cast<uint32_t>((curVa >> 47) & 0x3ULL);
            uint32_t idx2 = static_cast<uint32_t>((curVa >> 38) & 0x1FFULL);
            uint32_t idx1 = static_cast<uint32_t>((curVa >> 29) & 0x1FFULL);
            uint32_t idx0 = static_cast<uint32_t>((curVa >> 21) & 0xFFULL);

            uint64_t pd2 = extractPdeTargetAddr(praminRead64(core, pd3Addr + idx3 * 8ULL));
            if (pd2 == 0ULL) {
                pd2 = core.vramAlloc(kPageSize4K, kPageSize4K, true);
                if (pd2 == 0ULL) {
                    IOLockUnlock(lock);
                    return false;
                }
                praminWrite64(core, pd3Addr + idx3 * 8ULL, makeVramPde(pd2));
            }

            uint64_t pd1 = extractPdeTargetAddr(praminRead64(core, pd2 + idx2 * 8ULL));
            if (pd1 == 0ULL) {
                pd1 = core.vramAlloc(kPageSize4K, kPageSize4K, true);
                if (pd1 == 0ULL) {
                    IOLockUnlock(lock);
                    return false;
                }
                praminWrite64(core, pd2 + idx2 * 8ULL, makeVramPde(pd1));
            }

            uint64_t pd0 = extractPdeTargetAddr(praminRead64(core, pd1 + idx1 * 8ULL));
            if (pd0 == 0ULL) {
                pd0 = core.vramAlloc(kPageSize4K, kPageSize4K, true);
                if (pd0 == 0ULL) {
                    IOLockUnlock(lock);
                    return false;
                }
                praminWrite64(core, pd1 + idx1 * 8ULL, makeVramPde(pd0));
            }

            // PD0 entries are 16 bytes: +0 = 64K LPT, +8 = 4K SPT
            sptAddr = extractPdeTargetAddr(praminRead64(core, pd0 + idx0 * 16ULL + 8ULL));
            if (sptAddr == 0ULL) {
                sptAddr = core.vramAlloc(kPageSize4K, kPageSize4K, true);
                if (sptAddr == 0ULL) {
                    IOLockUnlock(lock);
                    return false;
                }
                praminWrite64(core, pd0 + idx0 * 16ULL + 8ULL, makeVramPde(sptAddr));
            }

            cachedBlock = block;
        }

        uint32_t ptIdx = static_cast<uint32_t>((curVa >> 12) & 0x1FFULL);
        uint64_t phys  = physPages[i] & ~kPageMask4K;
        uint64_t pte   = (phys >> 4) | typeBits;
        praminWrite64(core, sptAddr + static_cast<uint64_t>(ptIdx) * 8ULL, pte);
    }

    IOLockUnlock(lock);

    if (flush) {
        return flushTlb(core);
    }
    return true;
}

bool NVPascalGpuVmm::mapContiguous4K(NVPascalCore &core,
                                     uint64_t va,
                                     uint64_t physStart,
                                     uint64_t sizeBytes,
                                     uint32_t aperture,
                                     bool writeable,
                                     bool priv,
                                     bool flush,
                                     uint8_t pteKind) {
    if ((va & kPageMask4K) != 0ULL || (physStart & kPageMask4K) != 0ULL || sizeBytes == 0ULL) {
        return false;
    }
    uint64_t rounded = alignUp64(sizeBytes, kPageSize4K);
    uint32_t totalPages = static_cast<uint32_t>(rounded / kPageSize4K);
    uint64_t batch[128];

    uint32_t done = 0U;
    while (done < totalPages) {
        uint32_t chunk = (totalPages - done < 128U) ? (totalPages - done) : 128U;
        for (uint32_t i = 0; i < chunk; ++i) {
            batch[i] = physStart + static_cast<uint64_t>(done + i) * kPageSize4K;
        }
        bool doFlush = flush && ((done + chunk) == totalPages);
        if (!mapPages4K(core,
                        va + static_cast<uint64_t>(done) * kPageSize4K,
                        batch,
                        chunk,
                        aperture,
                        writeable,
                        priv,
                        doFlush,
                        pteKind)) {
            return false;
        }
        done += chunk;
    }
    return true;
}

bool NVPascalGpuVmm::mapGart4K(NVPascalCore &core,
                               uint64_t va,
                               const NVGartBuffer &gart,
                               uint64_t offsetBytes,
                               uint64_t sizeBytes,
                               bool writeable,
                               bool priv,
                               bool flush,
                               uint8_t pteKind) {
    if (!gart.dmaPages || gart.pageCount == 0U || (offsetBytes & kPageMask4K) != 0ULL) {
        return false;
    }
    uint64_t startPage = offsetBytes >> 12;
    uint64_t mapPages  = alignUp64(sizeBytes, kPageSize4K) >> 12;
    if (mapPages == 0ULL || startPage >= gart.pageCount || (gart.pageCount - startPage) < mapPages) {
        return false;
    }
    return mapPages4K(core,
                      va,
                      gart.dmaPages + startPage,
                      static_cast<uint32_t>(mapPages),
                      2U, // SYS_COH
                      writeable,
                      priv,
                      flush,
                      pteKind);
}

bool NVPascalGpuVmm::unmap4K(NVPascalCore &core, uint64_t va, uint64_t sizeBytes, bool flush) {
    if (!lock || pd3Addr == 0ULL || (va & kPageMask4K) != 0ULL || sizeBytes == 0ULL) {
        return false;
    }
    uint64_t rounded = alignUp64(sizeBytes, kPageSize4K);
    if (va >= limit || (limit - va) < rounded) {
        return false;
    }

    IOLockLock(lock);
    uint64_t totalPages  = rounded >> 12;
    uint64_t cachedBlock = ~0ULL;
    uint64_t sptAddr     = 0ULL;

    for (uint64_t i = 0ULL; i < totalPages; ++i) {
        uint64_t curVa = va + (i << 12);
        uint64_t block = curVa >> 21;
        if (block != cachedBlock) {
            uint32_t idx3 = static_cast<uint32_t>((curVa >> 47) & 0x3ULL);
            uint32_t idx2 = static_cast<uint32_t>((curVa >> 38) & 0x1FFULL);
            uint32_t idx1 = static_cast<uint32_t>((curVa >> 29) & 0x1FFULL);
            uint32_t idx0 = static_cast<uint32_t>((curVa >> 21) & 0xFFULL);

            uint64_t pd2 = extractPdeTargetAddr(praminRead64(core, pd3Addr + idx3 * 8ULL));
            uint64_t pd1 = pd2 ? extractPdeTargetAddr(praminRead64(core, pd2 + idx2 * 8ULL)) : 0ULL;
            uint64_t pd0 = pd1 ? extractPdeTargetAddr(praminRead64(core, pd1 + idx1 * 8ULL)) : 0ULL;
            sptAddr      = pd0 ? extractPdeTargetAddr(praminRead64(core, pd0 + idx0 * 16ULL + 8ULL)) : 0ULL;
            cachedBlock  = block;
        }
        if (sptAddr != 0ULL) {
            uint32_t ptIdx = static_cast<uint32_t>((curVa >> 12) & 0x1FFULL);
            praminWrite64(core, sptAddr + static_cast<uint64_t>(ptIdx) * 8ULL, 0ULL);
        }
    }

    IOLockUnlock(lock);

    if (flush) {
        return flushTlb(core);
    }
    return true;
}

bool NVPascalGpuVmm::flushTlb(const NVPascalCore &core) const {
    if (pd3Addr == 0ULL) {
        return false;
    }
    IOLock *hwLock = core.getMmuFlushLock();
    if (hwLock) IOLockLock(hwLock);
    if (!waitMmuFlushIdle(core, false)) {
        NV_MEM_LOG("WARN: MMU TLB flush slot wait timed out");
    }

    uint64_t pdbArg = (pd3Addr >> 12) << 4; // target = 0 (VRAM)
    core.regWrite32(kNvPfbPriMmuInvalidatePdb, static_cast<uint32_t>(pdbArg & 0xFFFFFFFFULL));
    core.regWrite32(kNvPfbPriMmuInvalidatePdbH, static_cast<uint32_t>(pdbArg >> 32));

    uint32_t trig = 0x80000001U | (hubOnly ? 0x00000004U : 0x00000000U);
    core.regWrite32(kNvPfbPriMmuInvalidate, trig);
    bool ok = waitMmuFlushIdle(core, true);
    if (hwLock) IOLockUnlock(hwLock);
    return ok;
}

// -----------------------------------------------------------------------------
// NVBar1Manager
// -----------------------------------------------------------------------------

static inline bool isBarOrPriError(uint32_t val) {
    return NVPascalCore::isPriError(val) || ((val & 0xFFFF0000U) == 0xBAD00000U);
}

static void logMmuFaultSnapshot(const NVPascalCore &core, const char *tag) {
    uint32_t pfifoIntr = core.regRead32(0x00002100U);
    uint32_t mmuFault  = core.regRead32(0x0000259CU);
    NV_MEM_LOG("MMU snapshot[%s]: 0x2100=0x%08x 0x259c=0x%08x 0x1100=0x%08x c80=0x%08x c9c=0x%08x cf8=0x%08x cd0=0x%08x",
               tag, pfifoIntr, mmuFault,
               core.regRead32(0x00001100U),
               core.regRead32(kNvPfbPriMmuCtrl),
               core.regRead32(0x00100C9CU),
               core.regRead32(0x00100CF8U),
               core.regRead32(0x00100CD0U));
    for (uint32_t u = 0U; mmuFault != 0U && u < 32U; ++u) {
        if ((mmuFault & (1U << u)) == 0U) {
            continue;
        }
        uint32_t fBase = 0x00002800U + u * 0x10U;
        NV_MEM_LOG("  FAULT unit=%u inst=0x%08x va=0x%08x:%08x type=0x%08x",
                   u,
                   core.regRead32(fBase + 0x0U),
                   core.regRead32(fBase + 0x8U),
                   core.regRead32(fBase + 0x4U),
                   core.regRead32(fBase + 0xCU));
    }
}

bool NVBar1Manager::init(NVPascalCore &core) {
    destroy(core);

    lock = IOLockAlloc();
    if (!lock) {
        NV_MEM_LOG("ERROR: BAR1 IOLockAlloc failed");
        return false;
    }

    IOPCIDevice *pci = core.getPciDevice();
    if (!pci) {
        return false;
    }

    bar1Mem = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1);
    if (!bar1Mem) {
        NV_MEM_LOG("ERROR: BAR1 IODeviceMemory missing");
        return false;
    }
    bar1Len = static_cast<uint64_t>(bar1Mem->getLength());
    if (bar1Len < kPageSize4K) {
        NV_MEM_LOG("ERROR: BAR1 too small (0x%llx)", bar1Len);
        return false;
    }

    bar1Map = bar1Mem->map();
    if (bar1Map) {
        bar1Virt = reinterpret_cast<volatile uint8_t *>(bar1Map->getVirtualAddress());
    } else {
        NV_MEM_LOG("WARN: upfront BAR1 kernel map failed; sub-range maps will still work");
        bar1Virt = nullptr;
    }

    if (!vaHeap.init(0ULL, bar1Len, 512U)) {
        destroy(core);
        return false;
    }

    if (!vmm.init(core, bar1Len, true)) {
        destroy(core);
        return false;
    }

    uint32_t preBar1Block = core.regRead32(kNvPbusBar1Block);
    uint32_t pre1708      = core.regRead32(0x00001708U);
    uint32_t preBar2Block = core.regRead32(NV_PBUS_BAR2_BLOCK);
    uint32_t pre1718      = core.regRead32(0x00001718U);
    uint32_t preBindStat  = core.regRead32(NV_PBUS_BAR_BIND_STATUS);
    uint32_t preIntr      = core.regRead32(0x00001100U);
    uint32_t pre171c      = core.regRead32(0x0000171CU);
    uint32_t bar2PostAcr  = core.getBar2Virt() ? *reinterpret_cast<volatile uint32_t *>(core.getBar2Virt()) : 0U;
    NV_MEM_LOG("Pre-bind BAR1=0x%08x r1708=0x%08x BAR2=0x%08x r1718=0x%08x BIND=0x%08x INTR=0x%08x r171c=0x%08x bar2[0]=0x%08x",
               preBar1Block, pre1708, preBar2Block, pre1718, preBindStat, preIntr, pre171c, bar2PostAcr);
    logMmuFaultSnapshot(core, "pre-bind");

    uint64_t testPage = core.vramAlloc(kPageSize4K, kPageSize4K, true);
    uint32_t physBefore1708 = 0U, physAfter1708 = 0U, praminAfterPhysWr = 0U;
    uint32_t post1708 = pre1708, postIntr = preIntr;

    // Probe BAR1 in physical mode before and after clearing 0x1708 / 0x1100 W1C.
    if (testPage != 0ULL && bar1Virt && (testPage + sizeof(uint32_t)) <= bar1Len) {
        core.praminWrite32(testPage, 0xA55A1337U);
        core.regWrite32(kNvPbusBar1Block, 0x00000000U);
        (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
        flush(core);
        volatile uint32_t *physReg = reinterpret_cast<volatile uint32_t *>(bar1Virt + testPage);
        physBefore1708 = *physReg;
        __asm__ volatile("lfence" ::: "memory");

        if (preIntr != 0U) {
            core.regWrite32(0x00001100U, preIntr);
        }
        core.regWrite32(0x00001708U, 0x00000000U);
        core.regWrite32(kNvPbusBar1Block, 0x00000000U);
        (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
        flush(core);
        post1708 = core.regRead32(0x00001708U);
        postIntr = core.regRead32(0x00001100U);

        physAfter1708 = *physReg;
        *physReg = 0x5A5A2448U;
        __asm__ volatile("mfence" ::: "memory");
        flush(core);
        praminAfterPhysWr = core.praminRead32(testPage);
        NV_MEM_LOG("BAR1 phys probe (testPage=0x%llx): r1708=0x%08x intr=0x%08x preRd=0x%08x postRd=0x%08x praminWrRb=0x%08x",
                   testPage, post1708, postIntr, physBefore1708, physAfter1708, praminAfterPhysWr);
    } else {
        if (preIntr != 0U) {
            core.regWrite32(0x00001100U, preIntr);
        }
        core.regWrite32(0x00001708U, 0x00000000U);
        core.regWrite32(kNvPbusBar1Block, 0x00000000U);
        (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
        flush(core);
    }

    uint32_t preC14 = core.regRead32(0x00100C14U);
    uint32_t preC18 = core.regRead32(0x00100C18U);
    uint32_t preC80 = core.regRead32(kNvPfbPriMmuCtrl);
    uint32_t preFac = core.regRead32(0x001FAC80U);
    NV_MEM_LOG("PFB pre-bind: 0x100c14=0x%08x 0x100c18=0x%08x 0x100c80=0x%08x 0x1fac80=0x%08x",
               preC14, preC18, preC80, preFac);

    if (testPage != 0ULL) {
        (void)vmm.mapContiguous4K(core, 0ULL, testPage, kPageSize4K, 0U, true, false, false);
    }
    flush(core);
    (void)vmm.flushTlb(core);
    IODelay(1000);

    core.regWrite32(kNvPbusBar1Block, 0x80000000U | static_cast<uint32_t>(vmm.instAddr >> 12));
    if (!core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U)) {
        NV_MEM_LOG("WARN: BAR1 bind wait timed out (0x1710=0x%08x)", core.regRead32(NV_PBUS_BAR_BIND_STATUS));
    }
    (void)vmm.flushTlb(core);
    flush(core);

    uint32_t postBar1Block = core.regRead32(kNvPbusBar1Block);
    uint32_t postBindStat  = core.regRead32(NV_PBUS_BAR_BIND_STATUS);
    if (testPage != 0ULL && bar1Virt) {
        volatile uint32_t *bar1Reg = reinterpret_cast<volatile uint32_t *>(bar1Virt);
        *bar1Reg = 0xA55A1337U;
        __asm__ volatile("mfence" ::: "memory");
        flush(core);
        uint32_t praminRb = core.praminRead32(testPage);

        core.praminWrite32(testPage, 0xCAFEBABEU);
        uint32_t bar1Rb = *bar1Reg;
        __asm__ volatile("lfence" ::: "memory");

        NV_MEM_LOG("BAR1 MMU loopback: BAR1_BLK=0x%08x BIND=0x%08x pramin=0x%08x bar1=0x%08x",
                   postBar1Block, postBindStat, praminRb, bar1Rb);

        if (praminRb != 0xA55A1337U || bar1Rb != 0xCAFEBABEU) {
            logMmuFaultSnapshot(core, "post-fail");
            uint64_t pdb0 = praminRead64(core, vmm.instAddr + 0x0200ULL);
            uint64_t lim0 = praminRead64(core, vmm.instAddr + 0x0208ULL);
            uint64_t pd2e = praminRead64(core, vmm.pd3Addr);
            uint64_t pd2a = extractPdeTargetAddr(pd2e);
            uint64_t pd1e = pd2a ? praminRead64(core, pd2a) : 0ULL;
            uint64_t pd1a = extractPdeTargetAddr(pd1e);
            uint64_t pd0e = pd1a ? praminRead64(core, pd1a) : 0ULL;
            uint64_t pd0a = extractPdeTargetAddr(pd0e);
            uint64_t spt0 = pd0a ? praminRead64(core, pd0a + 8ULL) : 0ULL;
            uint64_t spta = extractPdeTargetAddr(spt0);
            uint64_t pte0 = spta ? praminRead64(core, spta) : 0ULL;

            // Probe 1: gp100_fb_init_remapper (disable address remapper bit 18 in 0x100c14)
            core.regMask32(0x00100C14U, 0x00040000U, 0x00000000U);
            uint32_t postC14 = core.regRead32(0x00100C14U);
            core.regWrite32(kNvPbusBar1Block, 0x80000000U | static_cast<uint32_t>(vmm.instAddr >> 12));
            (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
            (void)vmm.flushTlb(core);
            flush(core);
            uint32_t afterRemap = *bar1Reg;
            __asm__ volatile("lfence" ::: "memory");

            // Probe 2: 0x1708 W1C (2) + global ALL_PDB | ALL_VA | HUB_ONLY invalidate (0x80000007)
            core.regWrite32(0x00001708U, 0x00000002U);
            uint32_t r1708W1c = core.regRead32(0x00001708U);
            (void)waitMmuFlushIdle(core, false);
            core.regWrite32(kNvPfbPriMmuInvalidate, 0x80000007U);
            (void)waitMmuFlushIdle(core, true);
            flush(core);
            uint32_t afterAllInv = *bar1Reg;
            __asm__ volatile("lfence" ::: "memory");

            uint32_t wrRb = 0U;
            if (afterRemap == 0xCAFEBABEU || afterAllInv == 0xCAFEBABEU) {
                *bar1Reg = 0x11223344U;
                __asm__ volatile("mfence" ::: "memory");
                flush(core);
                wrRb = core.praminRead32(testPage);
            }

            uint32_t mmuFaultPre = core.regRead32(0x0000259CU);
            if (mmuFaultPre != 0U) {
                core.regWrite32(0x0000259CU, mmuFaultPre);
                core.regWrite32(0x00002100U, 0x10000000U);
            }
            (void)waitMmuFlushIdle(core, false);
            core.regWrite32(kNvPfbPriMmuInvalidate, 0x80000027U); // REPLAY_CANCEL_GLOBAL | HUBTLB_ONLY | ALL_PDB | ALL_VA
            (void)waitMmuFlushIdle(core, true);
            core.regWrite32(kNvPbusBar1Block, 0x00000000U);
            (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
            flush(core);
            core.regWrite32(kNvPbusBar1Block, preBar2Block);
            (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
            (void)waitMmuFlushIdle(core, false);
            core.regWrite32(kNvPfbPriMmuInvalidate, 0x80000007U);
            (void)waitMmuFlushIdle(core, true);
            flush(core);
            uint32_t bar1WithBar2Inst = *bar1Reg;
            __asm__ volatile("lfence" ::: "memory");

            core.regWrite32(kNvPbusBar1Block, 0x80000000U | static_cast<uint32_t>(vmm.instAddr >> 12));
            (void)core.regWaitMask32(NV_PBUS_BAR_BIND_STATUS, 0x00000003U, 0U, 50000U);
            (void)vmm.flushTlb(core);
            flush(core);
            uint32_t afterCancelRebind = *bar1Reg;

            NV_MEM_LOG("BAR1 fail diag: pdb=0x%llx lim=0x%llx pd2=0x%llx pd1=0x%llx pd0=0x%llx spt=0x%llx pte0=0x%llx bar1ViaBar2=0x%08x",
                       pdb0, lim0, pd2e, pd1e, pd0e, spt0, pte0, bar1WithBar2Inst);
            NV_MEM_LOG("BAR1 recovery probes: c14=0x%08x afterRemap=0x%08x r1708W1c=0x%08x afterAllInv=0x%08x afterCancel=0x%08x wrRb=0x%08x",
                       postC14, afterRemap, r1708W1c, afterAllInv, afterCancelRebind, wrRb);
        }

        (void)vmm.unmap4K(core, 0ULL, kPageSize4K, true);
        core.vramFree(testPage, kPageSize4K);
    } else {
        if (testPage != 0ULL) {
            core.vramFree(testPage, kPageSize4K);
        }
        NV_MEM_LOG("BAR1 MMU bound (no loopback kva): BAR1_BLK=0x%08x BIND=0x%08x",
                   postBar1Block, postBindStat);
    }

    NV_MEM_LOG("BAR1 MMU bound: len=%llu MB inst=0x%llx kva=%p",
               bar1Len / (1024ULL * 1024ULL), vmm.instAddr, bar1Virt);
    return true;
}

void NVBar1Manager::destroy(NVPascalCore &core) {
    if (vmm.instAddr != 0ULL) {
        core.regMask32(kNvPbusBar1Block, 0x80000000U, 0x00000000U);
        flush(core);
    }
    vmm.destroy(core);
    vaHeap.destroy();
    if (bar1Map) {
        OSSafeReleaseNULL(bar1Map);
    }
    bar1Virt = nullptr;
    bar1Mem  = nullptr;
    bar1Len  = 0ULL;
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
}

static void logBar1PdeWalk(NVPascalCore &core, const NVPascalGpuVmm &vmm, uint64_t va) {
    uint32_t idx3  = static_cast<uint32_t>((va >> 47) & 0x3ULL);
    uint32_t idx2  = static_cast<uint32_t>((va >> 38) & 0x1FFULL);
    uint32_t idx1  = static_cast<uint32_t>((va >> 29) & 0x1FFULL);
    uint32_t idx0  = static_cast<uint32_t>((va >> 21) & 0xFFULL);
    uint32_t ptIdx = static_cast<uint32_t>((va >> 12) & 0x1FFULL);

    uint64_t pd2Raw = praminRead64(core, vmm.pd3Addr + static_cast<uint64_t>(idx3) * 8ULL);
    uint64_t pd2    = extractPdeTargetAddr(pd2Raw);
    uint64_t pd1Raw = pd2 ? praminRead64(core, pd2 + static_cast<uint64_t>(idx2) * 8ULL) : 0ULL;
    uint64_t pd1    = extractPdeTargetAddr(pd1Raw);
    uint64_t pd0Raw = pd1 ? praminRead64(core, pd1 + static_cast<uint64_t>(idx1) * 8ULL) : 0ULL;
    uint64_t pd0    = extractPdeTargetAddr(pd0Raw);
    uint64_t sptRaw = pd0 ? praminRead64(core, pd0 + static_cast<uint64_t>(idx0) * 16ULL + 8ULL) : 0ULL;
    uint64_t spt    = extractPdeTargetAddr(sptRaw);
    uint64_t pteRaw = spt ? praminRead64(core, spt + static_cast<uint64_t>(ptIdx) * 8ULL) : 0ULL;

    NV_MEM_LOG("  mapVram walk va=0x%llx pd2=0x%llx pd1=0x%llx pd0=0x%llx spt=0x%llx pte=0x%llx",
               va, pd2Raw, pd1Raw, pd0Raw, sptRaw, pteRaw);
}

static void rebindBar1AndGlobalFlush(NVPascalCore &core, const NVPascalGpuVmm &vmm, bool clearRemapper) {
    if (clearRemapper) {
        core.regMask32(0x00100C14U, 0x00040000U, 0U);
    }
    core.regWrite32(kNvPbusBar1Block, 0x80000000U | static_cast<uint32_t>(vmm.instAddr >> 12));
    core.regWrite32(kNvPfbPriMmuInvalidate, 0x80000007U);
    IODelay(100);
}

bool NVBar1Manager::mapVram(NVPascalCore &core,
                            uint64_t vramPhys,
                            uint64_t sizeBytes,
                            uint64_t &outBar1Offset) {
    if (lock) IOLockLock(lock);
    static uint32_t sMapIdx = 0U;
    uint32_t callIdx        = sMapIdx++;
    uint64_t rounded        = alignUp64(sizeBytes, kPageSize4K);
    uint64_t offset         = 0ULL;
    if (!vaHeap.alloc(rounded, kPageSize4K, offset)) {
        if (lock) IOLockUnlock(lock);
        return false;
    }
    if (!vmm.mapContiguous4K(core, offset, vramPhys, rounded, 0U, true, false, true)) {
        vaHeap.freeRange(offset, rounded);
        if (lock) IOLockUnlock(lock);
        return false;
    }
    flush(core);
    if (bar1Virt != nullptr) {
        volatile uint32_t *probePtr = reinterpret_cast<volatile uint32_t *>(bar1Virt + offset);
        uint32_t probeVal           = *probePtr;
        bool isErr                  = isBarOrPriError(probeVal);
        if (callIdx < 12U || isErr) {
            NV_MEM_LOG("mapVram[#%u] off=0x%llx phys=0x%llx sz=0x%llx val=0x%08x r1704=0x%08x r1708=0x%08x r100c14=0x%08x r100c80=0x%08x",
                       callIdx, offset, vramPhys, rounded, probeVal,
                       core.regRead32(kNvPbusBar1Block),
                       core.regRead32(0x00001708U),
                       core.regRead32(0x00100C14U),
                       core.regRead32(kNvPfbPriMmuCtrl));
        }
        if (isErr) {
            uint32_t praminVal = core.praminRead32(vramPhys);
            logBar1PdeWalk(core, vmm, offset);
            rebindBar1AndGlobalFlush(core, vmm, false);
            uint32_t afterRebind = *probePtr;
            uint32_t afterRemap  = afterRebind;
            if (isBarOrPriError(afterRebind)) {
                rebindBar1AndGlobalFlush(core, vmm, true);
                afterRemap = *probePtr;
            }
            NV_MEM_LOG("  mapVram[#%u] pramin=0x%08x afterRebind=0x%08x afterRemap=0x%08x r1708=0x%08x",
                       callIdx, praminVal, afterRebind, afterRemap, core.regRead32(0x00001708U));
        }
    }
    outBar1Offset = offset;
    if (lock) IOLockUnlock(lock);
    return true;
}

void NVBar1Manager::unmapVram(NVPascalCore &core, uint64_t bar1Offset, uint64_t sizeBytes) {
    if (lock) IOLockLock(lock);
    uint64_t rounded = alignUp64(sizeBytes, kPageSize4K);
    vmm.unmap4K(core, bar1Offset, rounded, true);
    flush(core);
    vaHeap.freeRange(bar1Offset, rounded);
    if (lock) IOLockUnlock(lock);
}

bool NVBar1Manager::flush(const NVPascalCore &core) const {
    IOLock *hwLock = core.getMmuFlushLock();
    if (hwLock) IOLockLock(hwLock);
    for (uint32_t pass = 0; pass < 2U; ++pass) {
        core.regWrite32(kNvFlushBarConfig, 0x00000001U);
        bool idle = false;
        for (uint32_t i = 0; i < 200000U; ++i) {
            uint32_t v = core.regRead32(kNvFlushBarConfig);
            if (!NVPascalCore::isPriError(v) && (v & 0x00000002U) == 0U) {
                idle = true;
                break;
            }
            IODelay(1);
        }
        if (!idle) {
            if (hwLock) IOLockUnlock(hwLock);
            return false;
        }
    }
    if (hwLock) IOLockUnlock(hwLock);
    return true;
}

IOMemoryDescriptor *NVBar1Manager::createUserMappingDescriptor(uint64_t bar1Offset,
                                                               uint64_t sizeBytes) const {
    if (!bar1Mem || bar1Offset >= bar1Len || (bar1Len - bar1Offset) < sizeBytes) {
        return nullptr;
    }
    return IOSubMemoryDescriptor::withSubRange(bar1Mem, bar1Offset, sizeBytes, kIODirectionInOut);
}
