#ifndef NV_PASCAL_ACR_HPP
#define NV_PASCAL_ACR_HPP

#include <stdint.h>
#include <stddef.h>

class NVPascalCore;

// Minimal Pascal 5-level GMMU (gp100_vmm) backed by VRAM instance & page tables
struct NVPascalVmm {
    uint64_t instAddr {0};
    uint64_t pd3Addr  {0};
    uint64_t limit    {0};

    bool init(NVPascalCore &core, uint64_t vmmLimitBytes);
    bool mapVram4K(NVPascalCore &core, uint64_t va, uint64_t vramPhys, uint64_t sizeBytes) const;
    bool flushTlb(NVPascalCore &core, bool hubOnly) const;

private:
    static uint64_t praminRead64(NVPascalCore &core, uint64_t addr);
    static void     praminWrite64(NVPascalCore &core, uint64_t addr, uint64_t val);
    static uint64_t ensureChildTable(NVPascalCore &core, uint64_t entryAddr);
};

struct NVSec2Queues {
    uint32_t sec2Base {0};
    uint32_t cmdqIdx  {0};
    uint32_t cmdqOff  {0};
    uint32_t cmdqSize {0};
    uint32_t msgqIdx  {0};
    uint32_t msgqOff  {0};
    bool     ready    {false};
};

// M2.3 bring-up routines: BAR2 MMU, WPR, SEC2 HS ACR, and SEC2 LS RTOS init
bool nvPascalInitBar2Mmu(NVPascalCore &core, NVPascalVmm &bar2Vmm);
bool nvPascalRunAcrBootstrap(NVPascalCore &core, NVSec2Queues &queuesOut);
bool nvRunPmuAcrUnload(NVPascalCore &core);
bool nvPascalSec2BootstrapFalcon(NVPascalCore &core,
                                 const NVSec2Queues &queues,
                                 uint8_t seqId,
                                 uint32_t falconId,
                                 const char *falconName,
                                 uint32_t flags = 0U);

// Shared Falcon PIO/reset/context-bind helpers (reused by SEC2, GR, and PMU)
bool nvPascalFalconReset(NVPascalCore &core, uint32_t base, int resetBit);
bool nvPascalFalconBindInst(NVPascalCore &core, uint32_t base, uint64_t instAddr);
void nvPascalFalconWriteDmem(NVPascalCore &core,
                             uint32_t base,
                             const void *data,
                             uint32_t size,
                             uint32_t dmemBase);
void nvPascalFalconReadDmem(NVPascalCore &core,
                            uint32_t base,
                            void *dst,
                            uint32_t size,
                            uint32_t dmemBase);

#endif // NV_PASCAL_ACR_HPP
