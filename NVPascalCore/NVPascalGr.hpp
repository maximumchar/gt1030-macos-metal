#ifndef NV_PASCAL_GR_HPP
#define NV_PASCAL_GR_HPP

#include <stdint.h>

class NVPascalCore;

struct NVPascalGrState {
    uint32_t gpcNr       {0};
    uint32_t tpcTotal    {0};
    uint32_t ropNr       {0};
    uint32_t ctxSize     {0};
    uint32_t zcullSize   {0};
    uint32_t pmSize      {0};
    bool     initialized {false};
};

// M2.4 bring-up: CE + PGRAPH reset WAR, sw_nonctx upload, FECS/GPCCS LS start,
// FECS handshake & context image size discovery, and PGRAPH idle verification.
bool nvPascalInitGrAndCe(NVPascalCore &core, NVPascalGrState &grOut);

// Runtime TDR engine reset: resets PGRAPH only (preserving PFIFO), re-uploads
// sw_nonctx & HWW state, and re-bootstraps FECS/GPCCS via PMU ACR.
bool nvPascalResetGrEngine(NVPascalCore &core, NVPascalGrState &grOut);

#endif // NV_PASCAL_GR_HPP
