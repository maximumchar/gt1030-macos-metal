#include "NVPascalVbios.hpp"

namespace {

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8));
}

inline uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint8_t firstSetBit(uint8_t mask) {
    for (uint8_t i = 0; i < 8U; ++i) {
        if ((mask & (1U << i)) != 0U) {
            return i;
        }
    }
    return 0;
}

void zeroVbios(NVPascalVbiosInfo &out) {
    out = NVPascalVbiosInfo{};
}

void parseDtdBlock(const uint8_t *dtd, NVPascalTimingDesc &t) {
    uint16_t pix10k = rd16(dtd + 0);
    if (pix10k == 0U) {
        t.valid = false;
        return;
    }

    t.valid         = true;
    t.pixelClockKHz = static_cast<uint32_t>(pix10k) * 10U;
    t.hActive       = static_cast<uint16_t>(dtd[2] | ((static_cast<uint32_t>(dtd[4]) >> 4) << 8));
    t.hBlank        = static_cast<uint16_t>(dtd[3] | ((static_cast<uint32_t>(dtd[4]) & 0x0FU) << 8));
    t.vActive       = static_cast<uint16_t>(dtd[5] | ((static_cast<uint32_t>(dtd[7]) >> 4) << 8));
    t.vBlank        = static_cast<uint16_t>(dtd[6] | ((static_cast<uint32_t>(dtd[7]) & 0x0FU) << 8));

    t.hSyncOffset   = static_cast<uint16_t>(dtd[8] | (((static_cast<uint32_t>(dtd[11]) >> 6) & 0x03U) << 8));
    t.hSyncWidth    = static_cast<uint16_t>(dtd[9] | (((static_cast<uint32_t>(dtd[11]) >> 4) & 0x03U) << 8));
    t.vSyncOffset   = static_cast<uint16_t>(((dtd[10] >> 4) & 0x0FU) | (((static_cast<uint32_t>(dtd[11]) >> 2) & 0x03U) << 4));
    t.vSyncWidth    = static_cast<uint16_t>((dtd[10] & 0x0FU) | ((static_cast<uint32_t>(dtd[11]) & 0x03U) << 4));

    t.widthMm       = static_cast<uint16_t>(dtd[12] | ((static_cast<uint32_t>(dtd[14]) >> 4) << 8));
    t.heightMm      = static_cast<uint16_t>(dtd[13] | ((static_cast<uint32_t>(dtd[14]) & 0x0FU) << 8));

    uint8_t feat    = dtd[17];
    t.interlaced    = (feat & 0x80U) != 0U;
    t.vSyncPositive = (feat & 0x04U) != 0U;
    t.hSyncPositive = (feat & 0x02U) != 0U;

    uint64_t hTotal = static_cast<uint64_t>(t.hActive) + t.hBlank;
    uint64_t vTotal = static_cast<uint64_t>(t.vActive) + t.vBlank;
    if (hTotal > 0ULL && vTotal > 0ULL) {
        uint64_t pixHz = static_cast<uint64_t>(t.pixelClockKHz) * 1000ULL;
        t.refreshMilliHz = static_cast<uint32_t>((pixHz * 1000ULL) / (hTotal * vTotal));
    }
}

void parseDcbI2cTable(const uint8_t *img, size_t imgLen, uint16_t off, uint8_t dcbVer, NVPascalVbiosInfo &out) {
    if (off == 0U || static_cast<size_t>(off) + 5U > imgLen) {
        return;
    }
    uint8_t hdrVer  = img[off + 0];
    uint8_t hdrLen  = img[off + 1];
    uint8_t entries = img[off + 2];
    uint8_t recLen  = img[off + 3];
    if (hdrLen < 4U || recLen < 4U) {
        return;
    }

    size_t base = static_cast<size_t>(off) + hdrLen;
    for (uint8_t i = 0; i < entries && i < NVPascalVbiosInfo::kMaxI2cPorts; ++i) {
        size_t pos = base + static_cast<size_t>(i) * recLen;
        if (pos + recLen > imgLen) {
            break;
        }
        uint32_t w = rd32(img + pos);
        NVDcbI2cEntry e {};
        e.rawWord = w;
        if (dcbVer >= 0x41U || hdrVer >= 0x41U) {
            uint8_t port  = static_cast<uint8_t>(w & 0x1FU);
            uint8_t auxch = static_cast<uint8_t>((w >> 5) & 0x1FU);
            if (port == 0x1FU && auxch == 0x1FU) {
                e.valid = false;
                e.type  = 0xFFU;
            } else {
                e.valid    = true;
                e.type     = 0x80U; // DCB_I2C_PMGR
                e.pmgrPort = port;
                e.auxCh    = auxch;
                e.speedKHz = ((w & 0x00100000U) != 0U) ? 400U : 100U;
            }
        } else {
            uint8_t type = static_cast<uint8_t>((w >> 24) & 0xFFU);
            if (type != 0xFFU) {
                e.valid    = true;
                e.type     = type;
                e.pmgrPort = static_cast<uint8_t>(w & 0x0FU);
                e.auxCh    = 0x1FU;
                e.speedKHz = ((w & 0x00100000U) != 0U) ? 400U : 100U;
            }
        }
        out.i2cPorts[i] = e;
        out.i2cCount    = static_cast<uint32_t>(i) + 1U;
    }
}

void parseDcbGpioTable(const uint8_t *img, size_t imgLen, uint16_t off, NVPascalVbiosInfo &out) {
    if (off == 0U || static_cast<size_t>(off) + 5U > imgLen) {
        return;
    }
    uint8_t hdrLen  = img[off + 1];
    uint8_t entries = img[off + 2];
    uint8_t recLen  = img[off + 3];
    if (hdrLen < 4U || recLen < 4U) {
        return;
    }
    size_t base = static_cast<size_t>(off) + hdrLen;
    for (uint8_t i = 0; i < entries && out.gpioCount < NVPascalVbiosInfo::kMaxGpios; ++i) {
        size_t pos = base + static_cast<size_t>(i) * recLen;
        if (pos + recLen > imgLen) {
            break;
        }
        uint32_t w = rd32(img + pos);
        uint8_t func = static_cast<uint8_t>((w >> 8) & 0xFFU);
        if (func == 0xFFU) {
            continue;
        }
        NVDcbGpioEntry g {};
        g.valid        = true;
        g.pin          = static_cast<uint8_t>(w & 0x3FU);
        g.func         = func;
        g.stateDefault = static_cast<uint8_t>((w >> 16) & 0x1FU);
        if (recLen >= 5U) {
            // GP108 DCB 4.1 5-byte GPIO records:
            //   GPIO[14] (DVI-D hpdTag=1):  0e 07 00 06 bf -> reg 0x5000 (b14=1) unplugged
            //   GPIO[15] (HDMI-A hpdTag=2): 0f 08 00 01 bf -> reg 0x5000 (b14=1) OFF, 0x1000 (b14=0) ON
            //   GPIO[16] (HPD2):            10 09 00 80 bf
            // Non-HPD entries clear byte 4 bit 7 (0x4f / 0x1f).
            g.activeLow = (img[pos + 4] & 0x80U) != 0U;
        } else {
            g.activeLow = ((w >> 6) & 0x01U) != 0U;
        }
        out.gpios[out.gpioCount++] = g;
    }
}

void parseDcbConnectorTable(const uint8_t *img, size_t imgLen, uint16_t off, NVPascalVbiosInfo &out) {
    if (off == 0U || static_cast<size_t>(off) + 5U > imgLen) {
        return;
    }
    uint8_t hdrLen  = img[off + 1];
    uint8_t entries = img[off + 2];
    uint8_t recLen  = img[off + 3];
    if (hdrLen < 4U || recLen < 4U) {
        return;
    }
    size_t base = static_cast<size_t>(off) + hdrLen;
    for (uint8_t i = 0; i < entries && i < NVPascalVbiosInfo::kMaxConnectors; ++i) {
        size_t pos = base + static_cast<size_t>(i) * recLen;
        if (pos + recLen > imgLen) {
            break;
        }
        uint32_t w = rd32(img + pos);
        uint8_t ctype = static_cast<uint8_t>(w & 0xFFU);
        if (ctype == 0xFFU) {
            out.connectorCount = static_cast<uint32_t>(i) + 1U;
            continue;
        }
        NVDcbConnectorEntry c {};
        c.valid      = true;
        c.type       = ctype;
        c.index      = i;
        c.dpExtIdx   = static_cast<uint8_t>((w >> 8) & 0x0FU);
        c.hpdGpioTag = static_cast<uint8_t>((w >> 12) & 0x0FU);
        out.connectors[i]  = c;
        out.connectorCount = static_cast<uint32_t>(i) + 1U;
    }
}

bool parseDcbTable(const uint8_t *img, size_t imgLen, uint16_t dcbOff, NVPascalVbiosInfo &out) {
    if (dcbOff == 0U || static_cast<size_t>(dcbOff) + 26U > imgLen) {
        return false;
    }
    uint8_t ver     = img[dcbOff + 0];
    uint8_t hdrLen  = img[dcbOff + 1];
    uint8_t entries = img[dcbOff + 2];
    uint8_t recLen  = img[dcbOff + 3];
    if (ver < 0x40U || hdrLen < 20U || recLen < 8U) {
        return false;
    }
    // Real Pascal VBIOS has LE dword 0x4EDCBDCB at dcbOff + 6; synthetic tests may use "DCBD"
    uint32_t sig = rd32(img + dcbOff + 6);
    bool hasAsciiDcbd = (img[dcbOff + 6] == 'D' && img[dcbOff + 7] == 'C' &&
                         img[dcbOff + 8] == 'B' && img[dcbOff + 9] == 'D');
    if (sig != 0x4EDCBDCBU && !hasAsciiDcbd) {
        return false;
    }

    out.hasDcb          = true;
    out.dcbVersion      = ver;
    out.i2cTableOffset  = rd16(img + dcbOff + 4);
    out.gpioTableOffset = rd16(img + dcbOff + 10);
    if (hdrLen >= 22U) {
        out.connTableOffset = rd16(img + dcbOff + 20);
    }

    parseDcbI2cTable(img, imgLen, out.i2cTableOffset, ver, out);
    parseDcbGpioTable(img, imgLen, out.gpioTableOffset, out);
    parseDcbConnectorTable(img, imgLen, out.connTableOffset, out);

    size_t base = static_cast<size_t>(dcbOff) + hdrLen;
    for (uint8_t i = 0; i < entries && out.outputCount < NVPascalVbiosInfo::kMaxOutputs; ++i) {
        size_t pos = base + static_cast<size_t>(i) * recLen;
        if (pos + 8U > imgLen) {
            break;
        }
        uint32_t w0 = rd32(img + pos + 0);
        uint32_t w1 = rd32(img + pos + 4);
        uint8_t typeVal = static_cast<uint8_t>(w0 & 0x0FU);
        if (typeVal == kNvDcbOutEol) {
            break;
        }
        if (typeVal == kNvDcbOutUnused) {
            continue;
        }

        NVDcbOutputEntry e {};
        e.valid        = true;
        e.type         = static_cast<NVDcbOutputType>(typeVal);
        e.i2cIdx       = static_cast<uint8_t>((w0 >> 4) & 0x0FU);
        e.headsMask    = static_cast<uint8_t>((w0 >> 8) & 0x0FU);
        e.connectorIdx = static_cast<uint8_t>((w0 >> 12) & 0x0FU);
        e.busIdx       = static_cast<uint8_t>((w0 >> 16) & 0x0FU);
        e.location     = static_cast<uint8_t>((w0 >> 20) & 0x03U);
        e.orMask       = static_cast<uint8_t>((w0 >> 24) & 0x0FU);
        e.sorIdx       = firstSetBit(e.orMask);
        e.rawWord0     = w0;
        e.rawWord1     = w1;

        if (e.type == kNvDcbOutTmds) {
            e.linkMask   = static_cast<uint8_t>((w1 >> 4) & 0x03U);
            e.dualLink   = (e.linkMask == 0x03U);
            e.maxFreqKHz = e.dualLink ? 330000U : 165000U;
            // DCB 4.1 TMDS max link frequency field in bits [23:16] (x 10 MHz) when non-zero
            uint32_t max10Mhz = (w1 >> 16) & 0xFFU;
            if (max10Mhz != 0U) {
                e.maxFreqKHz = max10Mhz * 10000U;
            }
        } else if (e.type == kNvDcbOutDp) {
            uint32_t linkBw = (w1 >> 16) & 0xFFU;
            e.maxFreqKHz = (linkBw != 0U) ? (linkBw * 27000U) : 540000U;
        } else if (e.type == kNvDcbOutAnalog) {
            uint32_t max10Mhz = w1 & 0xFFU;
            e.maxFreqKHz = (max10Mhz != 0U) ? (max10Mhz * 10000U) : 400000U;
        }

        out.outputs[out.outputCount++] = e;
    }
    return true;
}

} // namespace

bool nvParseVbiosRom(const uint8_t *rom, size_t len, NVPascalVbiosInfo &out) {
    zeroVbios(out);
    if (!rom || len < 64U) {
        return false;
    }

    // Locate x86 BIOS image (codeType == 0) via PCIR chain, or fall back to image 0 at offset 0.
    size_t imgOff = 0;
    size_t imgLen = len;
    if (rom[0] == 0x55U && rom[1] == 0xAAU) {
        size_t cur = 0;
        while (cur + 0x1CU <= len && rom[cur] == 0x55U && rom[cur + 1] == 0xAAU) {
            uint16_t pcirOff = rd16(rom + cur + 0x18U);
            if (cur + pcirOff + 0x18U > len) {
                break;
            }
            const uint8_t *pcir = rom + cur + pcirOff;
            if (pcir[0] != 'P' || pcir[1] != 'C' || pcir[2] != 'I' || pcir[3] != 'R') {
                break;
            }
            uint16_t ven     = rd16(pcir + 0x04U);
            uint16_t dev     = rd16(pcir + 0x06U);
            uint16_t blocks  = rd16(pcir + 0x10U);
            uint8_t  codeTyp = pcir[0x14U];
            uint8_t  lastInd = pcir[0x15U];
            size_t   subLen  = static_cast<size_t>(blocks) * 512U;
            if (subLen == 0U || cur + subLen > len) {
                subLen = len - cur;
            }
            if (codeTyp == 0x00U || imgOff == 0U) {
                imgOff       = cur;
                imgLen       = subLen;
                out.vendorId = ven;
                out.deviceId = dev;
                if (codeTyp == 0x00U) {
                    break;
                }
            }
            if ((lastInd & 0x80U) != 0U) {
                break;
            }
            cur += subLen;
        }
    }

    const uint8_t *img = rom + imgOff;
    out.romImageOffset = static_cast<uint32_t>(imgOff);
    out.romImageLength = static_cast<uint32_t>(imgLen);

    // Search for BIT header: 0xFF 0xB8 'B' 'I' 'T' 0x00
    size_t bitOff = 0;
    for (size_t i = 0; i + 12U <= imgLen; ++i) {
        if (img[i] == 0xFFU && img[i + 1] == 0xB8U &&
            img[i + 2] == 'B' && img[i + 3] == 'I' &&
            img[i + 4] == 'T' && img[i + 5] == 0x00U) {
            bitOff = i;
            out.hasBit = true;
            break;
        }
    }
    if (!out.hasBit) {
        return false;
    }

    out.bitOffset  = static_cast<uint16_t>(bitOff);
    out.bitVersion = rd16(img + bitOff + 6U);
    uint8_t bitHdrSize = img[bitOff + 8U];
    uint8_t tokenSize  = img[bitOff + 9U];
    uint8_t tokenCount = img[bitOff + 10U];
    if (tokenSize < 6U || bitOff + bitHdrSize + static_cast<size_t>(tokenCount) * tokenSize > imgLen) {
        return false;
    }

    size_t tbase = bitOff + bitHdrSize;
    for (uint8_t i = 0; i < tokenCount; ++i) {
        const uint8_t *tok = img + tbase + static_cast<size_t>(i) * tokenSize;
        uint8_t  id      = tok[0];
        uint8_t  tokVer  = tok[1];
        uint16_t dataLen = rd16(tok + 2U);
        uint16_t dataOff = rd16(tok + 4U);
        if (static_cast<size_t>(dataOff) + dataLen > imgLen) {
            continue;
        }

        if (id == 'i' && dataLen >= 4U) {
            out.biosVersion = rd32(img + dataOff);
        } else if (id == 'B' && dataLen >= 4U && out.biosVersion == 0U) {
            out.biosVersion = rd32(img + dataOff);
        } else if (id == 'C') {
            if (tokVer == 1U && dataLen >= 10U) {
                out.clkTableOffset = rd16(img + dataOff + 8U);
            } else if (tokVer == 2U && dataLen >= 4U) {
                uint32_t ptr = rd32(img + dataOff);
                if (ptr < imgLen) {
                    out.clkTableOffset = static_cast<uint16_t>(ptr);
                }
            }
        } else if (id == 'D' && dataLen >= 2U) {
            out.dcbOffset = rd16(img + dataOff);
        } else if (id == 'T' && dataLen >= 2U) {
            out.tmdsTableOffset = rd16(img + dataOff);
        } else if (id == 'U' && dataLen >= 2U) {
            out.dispTableOffset = rd16(img + dataOff);
        }
    }

    if (out.clkTableOffset != 0U && static_cast<size_t>(out.clkTableOffset) + 4U <= imgLen) {
        size_t   off     = out.clkTableOffset;
        uint8_t  ver     = img[off + 0];
        uint8_t  hdrLen  = img[off + 1];
        uint8_t  recLen  = img[off + 2];
        uint8_t  cnt     = img[off + 3];
        if (ver >= 0x30U && recLen >= 12U && off + hdrLen <= imgLen) {
            for (uint8_t i = 0; i < cnt; ++i) {
                size_t p = off + hdrLen + static_cast<size_t>(i) * recLen;
                if (p + recLen > imgLen) {
                    break;
                }
                if (img[p] != 0x80U) { // PLL_VPLL0
                    continue;
                }
                NVPascalVpllLimits &vl = out.vpllLimits;
                vl.ver = ver;
                if (ver == 0x40U && p + 11U <= imgLen) {
                    uint16_t sub = rd16(img + p + 1U);
                    vl.reg       = rd32(img + p + 3U);
                    uint16_t r   = rd16(img + p + 9U);
                    vl.refClkKHz = r ? static_cast<uint32_t>(r) * 1000U : 27000U;
                    if (sub + 14U <= imgLen) {
                        vl.minVcoKHz = static_cast<uint32_t>(rd16(img + sub + 0U)) * 1000U;
                        vl.maxVcoKHz = static_cast<uint32_t>(rd16(img + sub + 2U)) * 1000U;
                        vl.minInKHz  = static_cast<uint32_t>(rd16(img + sub + 4U)) * 1000U;
                        vl.maxInKHz  = static_cast<uint32_t>(rd16(img + sub + 6U)) * 1000U;
                        vl.minM      = img[sub + 8U];
                        vl.maxM      = img[sub + 9U];
                        vl.minN      = img[sub + 10U];
                        vl.maxN      = img[sub + 11U];
                        vl.minP      = img[sub + 12U];
                        vl.maxP      = img[sub + 13U];
                        vl.valid     = true;
                    }
                } else if (ver == 0x50U && p + 19U <= imgLen) {
                    uint16_t r   = rd16(img + p + 1U);
                    vl.refClkKHz = r ? static_cast<uint32_t>(r) * 1000U : 27000U;
                    vl.minVcoKHz = static_cast<uint32_t>(rd16(img + p + 5U)) * 1000U;
                    vl.maxVcoKHz = static_cast<uint32_t>(rd16(img + p + 7U)) * 1000U;
                    vl.minInKHz  = static_cast<uint32_t>(rd16(img + p + 9U)) * 1000U;
                    vl.maxInKHz  = static_cast<uint32_t>(rd16(img + p + 11U)) * 1000U;
                    vl.minM      = img[p + 13U];
                    vl.maxM      = img[p + 14U];
                    vl.minN      = img[p + 15U];
                    vl.maxN      = img[p + 16U];
                    vl.minP      = img[p + 17U];
                    vl.maxP      = img[p + 18U];
                    vl.valid     = true;
                }
                break;
            }
        }
    }

    // Real NVIDIA VBIOS stores the DCB pointer at ROM header offset 0x36 (BIT 'D' is DFP/Panel data)
    uint16_t romDcbOff = (imgLen >= 0x38U) ? rd16(img + 0x36U) : 0U;
    uint16_t bitDcbOff = out.dcbOffset;
    if (romDcbOff != 0U && parseDcbTable(img, imgLen, romDcbOff, out)) {
        out.dcbOffset = romDcbOff;
    } else if (bitDcbOff != 0U) {
        (void)parseDcbTable(img, imgLen, bitDcbOff, out);
    }

    out.valid = out.hasBit && out.hasDcb;
    return out.valid;
}

bool nvParseEdid(const uint8_t *edid, size_t len, NVPascalEdidInfo &out) {
    out = NVPascalEdidInfo{};
    if (!edid || len < 128U) {
        return false;
    }

    static const uint8_t kHeader[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    for (size_t i = 0; i < 8U; ++i) {
        if (edid[i] != kHeader[i]) {
            return false;
        }
    }

    uint8_t sum = 0;
    for (size_t i = 0; i < 128U; ++i) {
        sum = static_cast<uint8_t>(sum + edid[i]);
    }
    if (sum != 0U) {
        return false;
    }

    out.mfgIdBe        = static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8) | edid[9]);
    out.mfgName[0]     = static_cast<char>('A' - 1 + ((out.mfgIdBe >> 10) & 0x1FU));
    out.mfgName[1]     = static_cast<char>('A' - 1 + ((out.mfgIdBe >> 5) & 0x1FU));
    out.mfgName[2]     = static_cast<char>('A' - 1 + (out.mfgIdBe & 0x1FU));
    out.mfgName[3]     = '\0';
    out.productCode    = rd16(edid + 10U);
    out.serialNumber   = rd32(edid + 12U);
    out.version        = edid[18];
    out.revision       = edid[19];
    out.digitalInput   = (edid[20] & 0x80U) != 0U;
    out.extensionCount = edid[126];

    if (out.digitalInput && out.revision >= 4U) {
        uint8_t depthBits = (edid[20] >> 4) & 0x07U;
        if (depthBits == 1U) out.bpc = 6U;
        else if (depthBits == 2U) out.bpc = 8U;
        else if (depthBits == 3U) out.bpc = 10U;
        else if (depthBits == 4U) out.bpc = 12U;
    }

    for (size_t i = 0; i < 4U && out.timingCount < NVPascalEdidInfo::kMaxTimings; ++i) {
        NVPascalTimingDesc t {};
        parseDtdBlock(edid + 54U + i * 18U, t);
        if (t.valid) {
            out.timings[out.timingCount++] = t;
        }
    }

    // Parse CEA-861 extension blocks if provided.
    size_t maxExt = (len - 128U) / 128U;
    if (out.extensionCount < maxExt) {
        maxExt = out.extensionCount;
    }
    for (size_t e = 0; e < maxExt; ++e) {
        const uint8_t *blk = edid + 128U + e * 128U;
        uint8_t extSum = 0;
        for (size_t i = 0; i < 128U; ++i) {
            extSum = static_cast<uint8_t>(extSum + blk[i]);
        }
        if (extSum != 0U || blk[0] != 0x02U) {
            continue;
        }

        uint8_t dtdOff = blk[2];
        if (dtdOff > 4U && dtdOff <= 127U) {
            size_t pos = 4U;
            while (pos < dtdOff) {
                uint8_t tag = (blk[pos] >> 5) & 0x07U;
                uint8_t dlen = blk[pos] & 0x1FU;
                if (pos + 1U + dlen > dtdOff) {
                    break;
                }
                const uint8_t *payload = blk + pos + 1U;
                if (tag == 3U && dlen >= 3U) {
                    // HDMI VSDB IEEE OUI 0x000C03 (little-endian: 03 0C 00)
                    if (payload[0] == 0x03U && payload[1] == 0x0CU && payload[2] == 0x00U) {
                        out.hasHdmiVsdb = true;
                        if (dlen >= 7U && payload[6] != 0U) {
                            uint32_t tmds = static_cast<uint32_t>(payload[6]) * 5000U;
                            if (tmds > out.maxTmdsClockKHz) {
                                out.maxTmdsClockKHz = tmds;
                            }
                        }
                    } else if (payload[0] == 0xD8U && payload[1] == 0x5DU && payload[2] == 0xC4U) {
                        // HDMI 2.0 HF-VSDB IEEE OUI 0xC45DD8 (D8 5D C4)
                        out.hasHdmi2HfVsdb = true;
                        if (dlen >= 5U && payload[4] != 0U) {
                            uint32_t tmds = static_cast<uint32_t>(payload[4]) * 5000U;
                            if (tmds > out.maxTmdsClockKHz) {
                                out.maxTmdsClockKHz = tmds;
                            }
                        }
                    }
                }
                pos += 1U + dlen;
            }
        }

        if (dtdOff >= 4U) {
            size_t p = dtdOff;
            while (p + 18U <= 127U && out.timingCount < NVPascalEdidInfo::kMaxTimings) {
                NVPascalTimingDesc t {};
                parseDtdBlock(blk + p, t);
                if (!t.valid) {
                    break;
                }
                out.timings[out.timingCount++] = t;
                p += 18U;
            }
        }
    }

    out.valid = true;
    return true;
}

bool nvSolveVpllMnp(uint32_t targetKHz,
                    uint32_t crystalKHz,
                    NVPascalVpllConfig &out,
                    const NVPascalVpllLimits *limits) {
    out = NVPascalVpllConfig{};
    const uint32_t refKHz = (crystalKHz != 0U)
                                ? crystalKHz
                                : ((limits && limits->valid && limits->refClkKHz != 0U) ? limits->refClkKHz : 27000U);
    if (targetKHz < 25000U || targetKHz > 650000U || refKHz == 0U) {
        return false;
    }

    // Use parsed BIT 'C' VPLL0 limits when present; otherwise GP108 VBIOS defaults
    const uint64_t minVcoKHz = (limits && limits->valid && limits->minVcoKHz) ? limits->minVcoKHz : 800000ULL;
    const uint64_t maxVcoKHz = (limits && limits->valid && limits->maxVcoKHz) ? limits->maxVcoKHz : 1620000ULL;
    const uint32_t minInKHz  = (limits && limits->valid && limits->minInKHz)  ? limits->minInKHz  : 12000U;
    const uint32_t maxInKHz  = (limits && limits->valid && limits->maxInKHz)  ? limits->maxInKHz  : 27000U;
    const uint32_t minM      = (limits && limits->valid && limits->minM)      ? limits->minM      : 1U;
    const uint32_t maxM      = (limits && limits->valid && limits->maxM)      ? limits->maxM      : 255U;
    const uint32_t minN      = (limits && limits->valid && limits->minN)      ? limits->minN      : 28U;
    const uint32_t maxN      = (limits && limits->valid && limits->maxN)      ? limits->maxN      : 255U;
    const uint32_t minP      = (limits && limits->valid && limits->minP)      ? limits->minP      : 1U;
    const uint32_t maxP      = (limits && limits->valid && limits->maxP)      ? limits->maxP      : 31U;

    uint64_t bestErr = ~0ULL;
    NVPascalVpllConfig best {};

    for (uint32_t m = minM; m <= maxM; ++m) {
        uint32_t pfdKHz = refKHz / m;
        if (pfdKHz < minInKHz || pfdKHz > maxInKHz) {
            continue;
        }
        for (uint32_t pl = minP; pl <= maxP; ++pl) {
            uint64_t wantVcoKHz = static_cast<uint64_t>(targetKHz) * pl;
            if (wantVcoKHz < minVcoKHz || wantVcoKHz > maxVcoKHz) {
                continue;
            }
            uint64_t n = (static_cast<uint64_t>(targetKHz) * pl * m + (refKHz / 2U)) / refKHz;
            if (n < minN || n > maxN) {
                continue;
            }
            uint64_t vcoKHz = (static_cast<uint64_t>(refKHz) * n) / m;
            if (vcoKHz < minVcoKHz || vcoKHz > maxVcoKHz) {
                continue;
            }
            uint64_t actKHz = vcoKHz / pl;
            uint64_t err = (actKHz > targetKHz) ? (actKHz - targetKHz) : (targetKHz - actKHz);
            if (err < bestErr) {
                bestErr        = err;
                best.valid     = true;
                best.targetKHz = targetKHz;
                best.actualKHz = static_cast<uint32_t>(actKHz);
                best.m         = m;
                best.n         = static_cast<uint32_t>(n);
                best.pl        = pl;
                if (err == 0ULL) {
                    out = best;
                    return true;
                }
            }
        }
    }

    // Require <= 0.5% frequency error
    if (best.valid && bestErr * 200ULL <= targetKHz) {
        out = best;
        return true;
    }
    return false;
}

const char *nvDcbOutputTypeName(NVDcbOutputType type) {
    switch (type) {
    case kNvDcbOutAnalog: return "Analog/DAC";
    case kNvDcbOutTv:     return "TV";
    case kNvDcbOutTmds:   return "TMDS";
    case kNvDcbOutLvds:   return "LVDS";
    case kNvDcbOutDp:     return "DisplayPort";
    default:              return "Unknown";
    }
}

const char *nvConnectorTypeName(uint8_t connType) {
    switch (connType) {
    case kNvConnVga:    return "VGA";
    case kNvConnDviI:   return "DVI-I";
    case kNvConnDviD:   return "DVI-D";
    case kNvConnDp:     return "DisplayPort";
    case kNvConnMiniDp: return "Mini-DP";
    case kNvConnHdmiA:  return "HDMI-A";
    case kNvConnHdmiC:  return "HDMI-C";
    default:            return "Unknown";
    }
}
