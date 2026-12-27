#ifndef NV_PASCAL_PMU_HPP
#define NV_PASCAL_PMU_HPP

#include "NVPascalAcr.hpp"
#include <stdint.h>
#include <stddef.h>

class NVPascalCore;

// GP108 PMU (NV_PPWR, 0x10a000) bring-up, RPC transport, and VBIOS BIT clock tables.
struct NVPascalPmuState {
    NVPascalVmm vmm {};
    uint64_t    superSurfAddr  {0};
    uint32_t    superSurfSize  {0x285C8U};
    uint32_t    dmemSize       {0};
    uint32_t    cmdqIdx        {0};
    uint32_t    cmdqOff        {0};
    uint32_t    cmdqSize       {0};
    uint32_t    msgqIdx        {0};
    uint32_t    msgqOff        {0};
    uint32_t    osHeapOff      {0};
    uint32_t    osHeapSize     {0};
    uint8_t     seqCounter     {1};
    bool        hwPrepared     {false};
    bool        booted         {false};
    bool        acrWprInited   {false};

    bool prepareHardware(NVPascalCore &core);
    bool init(NVPascalCore &core);
    void destroy(NVPascalCore &core);

    bool bootstrapFalcon(NVPascalCore &core,
                         uint32_t falconId,
                         const char *falconName,
                         uint32_t flags = 0U);

    bool sendRpc(NVPascalCore &core,
                 uint8_t unitId,
                 uint8_t functionId,
                 void *rpcPayload,
                 uint16_t payloadSize,
                 uint16_t scratchSize,
                 uint8_t rpcFlags,
                 uint8_t *flcnStatusOut = nullptr);

    bool sendRawCmd(NVPascalCore &core,
                    uint8_t *cmdBuf,
                    uint8_t cmdSize,
                    uint8_t dmemPatchOff,
                    const void *dmemIn,
                    uint16_t dmemInLen,
                    void *dmemOut,
                    uint16_t dmemOutLen,
                    uint16_t dmemAllocLen,
                    uint8_t *msgOut,
                    uint8_t *msgSizeOut,
                    uint32_t *dmemAddrOut = nullptr);

    void logVbiosBitTables(NVPascalCore &core) const;
    void logClockAndPcieState(NVPascalCore &core, const char *tag) const;
};

#endif // NV_PASCAL_PMU_HPP
