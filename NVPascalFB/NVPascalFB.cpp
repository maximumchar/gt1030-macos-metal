#include "NVPascalFB.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <kern/debug.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <string.h>

extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);

#define super IOFramebuffer

OSDefineMetaClassAndStructors(NVPascalFB, IOFramebuffer)

namespace {

static constexpr uint32_t kMaxApertureSize   = 32U * 1024U * 1024U; // 32 MB BAR1 scanout window above bottom-32MB guard
static constexpr uint32_t kScanoutHalfBytes  = 16U * 1024U * 1024U; // 16 MB ping-pong buffer (covers 1920x1080x4)
constexpr uint32_t kDispMemBytes    = 0x20000U;               // 64 KB disp->inst + Core pushbuf + sync notifier

uint32_t alignPitch(uint32_t width) {
    uint32_t raw = width * 4U;
    return (raw + 255U) & ~255U;
}

bool i2cWaitQuarterCycle() {
    IODelay(5);
    return true;
}

} // namespace

bool NVPascalFB::init(OSDictionary *dictionary) {
    if (!super::init(dictionary)) {
        return false;
    }
    fModeCount     = 0;
    fCurrentModeId = 1;
    fCurrentDepth  = 0;
    return true;
}

void NVPascalFB::free() {
    if (fHpdTimer) {
        fHpdTimer->cancelTimeout();
        if (fHpdWorkLoop) {
            fHpdWorkLoop->removeEventSource(fHpdTimer);
        }
        fHpdTimer->release();
        fHpdTimer = nullptr;
    }
    if (fHpdWorkLoop) {
        fHpdWorkLoop->release();
        fHpdWorkLoop = nullptr;
    }
    if (fVblTimer) {
        fVblTimer->cancelTimeout();
        if (fTimerWorkLoop) {
            fTimerWorkLoop->removeEventSource(fVblTimer);
        }
        fVblTimer->release();
        fVblTimer = nullptr;
    }
    if (fTimerWorkLoop) {
        fTimerWorkLoop->release();
        fTimerWorkLoop = nullptr;
    }
    releaseVramResources();
    if (fVramMem) {
        fVramMem->release();
        fVramMem = nullptr;
    }
    if (fCoreService) {
        fCoreService->release();
        fCoreService = nullptr;
    }
    if (fBar0Map) {
        fBar0Map->release();
        fBar0Map = nullptr;
    }
    fBar0Virt = nullptr;
    fBar0Len  = 0;
    super::free();
}

IOService *NVPascalFB::probe(IOService *provider, SInt32 *score) {
    uint32_t fbDisable = 0;
    if (PE_parse_boot_argn("nvpascal_fb_disable", &fbDisable, sizeof(fbDisable)) && fbDisable != 0U) {
        return nullptr;
    }
    uint32_t fbEnable = 0;
    if (PE_parse_boot_argn("nvpascal_fb_attach", &fbEnable, sizeof(fbEnable))) {
        return (fbEnable != 0U) ? super::probe(provider, score) : nullptr;
    }
    if (OSBoolean *attachProp = OSDynamicCast(OSBoolean, getProperty("NVPascalFBAttach"))) {
        if (attachProp->isTrue()) {
            return super::probe(provider, score);
        }
    }
    // Deferred unless nVPascal framebuffer boot-arg or Info.plist personality flag is enabled.
    return nullptr;
}

bool NVPascalFB::start(IOService *provider) {
    fPciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!fPciDevice && provider) {
        fPciDevice = OSDynamicCast(IOPCIDevice, provider->getProvider());
    }
    if (!fPciDevice) {
        IOLog("NVPascalFB: missing IOPCIDevice provider\n");
        return false;
    }

    if (!super::start(provider)) {
        return false;
    }

    fBar0Map = fPciDevice->mapDeviceMemoryWithIndex(0);
    if (fBar0Map) {
        fBar0Virt = reinterpret_cast<volatile uint8_t *>(fBar0Map->getVirtualAddress());
        fBar0Len  = static_cast<uint32_t>(fBar0Map->getLength());
    }

    IODeviceMemory *bar1 = fPciDevice->getDeviceMemoryWithIndex(1);
    if (bar1) {
        fVramMem = bar1;
        fVramMem->retain();
    }

    const char *vbiosSrc = "none";
    if (nvDispReadVbiosFromBar0OrRom(fBar0Virt, fBar0Len, fPciDevice, fVbios, vbiosSrc)) {
        IOLog("NVPascalFB: VBIOS (%s) outputs=%u conns=%u gpios=%u i2c=%u\n",
              vbiosSrc, fVbios.outputCount, fVbios.connectorCount, fVbios.gpioCount, fVbios.i2cCount);
        setProperty("nvfb-vbios-source", vbiosSrc);
        setProperty("nvfb-dcb-outputs", static_cast<uint64_t>(fVbios.outputCount), 32);

        // Prefer HDMI-A / TMDS DCB output; fall back to first valid I2C port.
        uint8_t hpdTag = 0xFFU;
        for (uint32_t i = 0; i < fVbios.outputCount; ++i) {
            const NVDcbOutputEntry &outp = fVbios.outputs[i];
            if (!outp.valid || outp.type != kNvDcbOutTmds) {
                continue;
            }
            bool hasConn = (outp.connectorIdx < fVbios.connectorCount &&
                            fVbios.connectors[outp.connectorIdx].valid);
            bool isHdmi  = (hasConn &&
                            (fVbios.connectors[outp.connectorIdx].type == kNvConnHdmiA ||
                             fVbios.connectors[outp.connectorIdx].type == kNvConnHdmiC));
            if (isHdmi || fActiveI2cPort == 0x1FU) {
                fActiveSorIdx   = outp.sorIdx;
                fActiveLinkMask = (outp.linkMask != 0U) ? outp.linkMask : 2U;
                fActiveIsHdmi   = isHdmi || !hasConn;
                if (hasConn) {
                    hpdTag = fVbios.connectors[outp.connectorIdx].hpdGpioTag;
                }
                if (outp.i2cIdx < fVbios.i2cCount && fVbios.i2cPorts[outp.i2cIdx].valid) {
                    fActiveI2cPort = fVbios.i2cPorts[outp.i2cIdx].pmgrPort;
                    fActiveAuxCh   = fVbios.i2cPorts[outp.i2cIdx].auxCh;
                }
                if (isHdmi) {
                    break;
                }
            }
        }
        if (hpdTag >= 1U && hpdTag <= 4U) {
            uint8_t wantFunc = static_cast<uint8_t>(0x07U + (hpdTag - 1U));
            for (uint32_t g = 0; g < fVbios.gpioCount; ++g) {
                if (fVbios.gpios[g].valid && fVbios.gpios[g].func == wantFunc) {
                    fHpdPin       = fVbios.gpios[g].pin;
                    fHpdActiveLow = fVbios.gpios[g].activeLow;
                    break;
                }
            }
        }
        if (fActiveI2cPort == 0x1FU) {
            for (uint32_t i = 0; i < fVbios.i2cCount; ++i) {
                if (fVbios.i2cPorts[i].valid && fVbios.i2cPorts[i].pmgrPort != 0x1FU) {
                    fActiveI2cPort = fVbios.i2cPorts[i].pmgrPort;
                    fActiveAuxCh   = fVbios.i2cPorts[i].auxCh;
                    break;
                }
            }
        }
        setProperty("nvfb-active-sor", static_cast<uint64_t>(fActiveSorIdx), 32);
        setProperty("nvfb-active-link", static_cast<uint64_t>(fActiveLinkMask), 32);
        setProperty("nvfb-active-i2c-port", static_cast<uint64_t>(fActiveI2cPort), 32);
        setProperty("nvfb-active-aux-ch", static_cast<uint64_t>(fActiveAuxCh), 32);
        setProperty("nvfb-hpd-pin", static_cast<uint64_t>(fHpdPin), 32);
        setProperty("nvfb-hpd-active-low", fHpdActiveLow);
    } else {
        IOLog("NVPascalFB: VBIOS unavailable, using safe fallback mode list\n");
        setProperty("nvfb-vbios-source", "fallback");
    }

    if (!allocateVramResources(false)) {
        IOLog("NVPascalFB: NVPascalCore not ready in start(), deferring VRAM alloc to enableController()\n");
        if (bar1 && !fApertureMem) {
            IOByteCount len = bar1->getLength();
            IOByteCount span = (len > kMaxApertureSize) ? kMaxApertureSize : len;
            fApertureMem = IODeviceMemory::withSubRange(bar1, 0, span);
        }
    }

    probeMonitorEdid();
    populateDefaultModes();

    setProperty(kIOFBGammaCountKey, 256ULL, 32);
    setProperty(kIOFBGammaWidthKey, 16ULL, 32);
    setProperty(kIOFBNeedsRefreshKey, false);
    if (fPciDevice) {
        setProperty(kIOFBDependentIDKey, static_cast<uint64_t>(fPciDevice->getRegistryEntryID()), 64);
        setProperty(kIOFBDependentIndexKey, 0ULL, 32);
        setProperty("IOAccelIndex", 0ULL, 32);
    }

    uint32_t noAgdc = 0U;
    if (fPciDevice && (!PE_parse_boot_argn("nvpascal_no_agdc", &noAgdc, sizeof(noAgdc)) || noAgdc == 0U)) {
        NVPascalAGDC *agdc = OSTypeAlloc(NVPascalAGDC);
        if (agdc) {
            if (agdc->initWithEntries(fPciDevice, this) &&
                agdc->attach(fPciDevice)) {
                if (agdc->start(fPciDevice)) {
                    agdc->registerService();
                    fAgdc = agdc;
                } else {
                    agdc->detach(fPciDevice);
                    agdc->release();
                }
            } else {
                agdc->release();
            }
        }
    }

    // Dedicated workloops: IOFramebuffer/IOPCIDevice getWorkLoop() can be null or shared.
    // Keep HPD/DDC polling on its own workloop so slow I2C probes never stall VBlank ticks.
    fTimerWorkLoop = IOWorkLoop::workLoop();
    if (fTimerWorkLoop) {
        fVblTimer = IOTimerEventSource::timerEventSource(this, &NVPascalFB::vblTimerFired);
        if (fVblTimer) {
            if (fTimerWorkLoop->addEventSource(fVblTimer) != kIOReturnSuccess) {
                fVblTimer->release();
                fVblTimer = nullptr;
            }
        }
    }
    fHpdWorkLoop = IOWorkLoop::workLoop();
    if (fHpdWorkLoop) {
        fHpdTimer = IOTimerEventSource::timerEventSource(this, &NVPascalFB::hpdTimerFired);
        if (fHpdTimer) {
            if (fHpdWorkLoop->addEventSource(fHpdTimer) != kIOReturnSuccess) {
                fHpdTimer->release();
                fHpdTimer = nullptr;
            }
        }
    }
    setProperty("nvfb-vbl-timer-ok", fVblTimer != nullptr);
    setProperty("nvfb-hpd-timer-ok", fHpdTimer != nullptr);

    return true;
}

void NVPascalFB::stop(IOService *provider) {
    if (fPipeLock) {
        IOLockLock(fPipeLock);
        PipeCompleteFn fn = fPendingCompleteFn;
        OSObject *tgt     = fPendingCompleteTarget;
        uint32_t txId     = fPendingTxId;
        fHasPendingFlip        = false;
        fPendingCompleteFn     = nullptr;
        fPendingCompleteTarget = nullptr;
        IOLockUnlock(fPipeLock);
        if (fn && tgt) {
            fn(tgt, txId);
        }
        if (tgt) {
            tgt->release();
        }
        IOLockFree(fPipeLock);
        fPipeLock = nullptr;
    }
    if (fAgdc) {
        IOService *agdcProv = fPciDevice ? static_cast<IOService *>(fPciDevice) : static_cast<IOService *>(this);
        fAgdc->stop(agdcProv);
        fAgdc->detach(agdcProv);
        fAgdc->clearEntries();
        fAgdc->release();
        fAgdc = nullptr;
    }
    if (fHpdTimer) {
        fHpdTimer->cancelTimeout();
    }
    if (fVblTimer) {
        fVblTimer->cancelTimeout();
    }
    releaseVramResources();
    super::stop(provider);
}

bool NVPascalFB::findCoreService(bool allowWait) {
    if (fCoreService) {
        return true;
    }
    if (fPciDevice) {
        OSIterator *it = fPciDevice->getChildIterator(gIOServicePlane);
        if (it) {
            OSObject *obj = nullptr;
            while ((obj = it->getNextObject()) != nullptr) {
                IOService *svc = OSDynamicCast(IOService, obj);
                if (svc && svc->metaCast("NVPascalCore") != nullptr) {
                    fCoreService = svc;
                    fCoreService->retain();
                    break;
                }
            }
            it->release();
        }
    }
    if (!fCoreService) {
        OSDictionary *match = IOService::serviceMatching("NVPascalCore");
        if (match) {
            IOService *svc = nullptr;
            if (allowWait) {
                svc = IOService::waitForMatchingService(match, 5000000000ULL);
            } else {
                OSIterator *mit = IOService::getMatchingServices(match);
                if (mit) {
                    OSObject *mobj = mit->getNextObject();
                    svc = OSDynamicCast(IOService, mobj);
                    if (svc) svc->retain();
                    mit->release();
                }
            }
            match->release();
            if (svc) {
                fCoreService = svc;
            }
        }
    }
    return fCoreService != nullptr;
}

bool NVPascalFB::allocateVramResources(bool allowWait) {
    if (!fVramMem || !findCoreService(allowWait)) {
        return false;
    }
    if (fScanoutVramPhys == 0ULL) {
        uint64_t vramPhys = 0ULL;
        uint64_t bar1Off  = 0ULL;
        IOReturn rc = fCoreService->callPlatformFunction(
            "nvpascal_fb_alloc_vram", false,
            reinterpret_cast<void *>(static_cast<uintptr_t>(kMaxApertureSize)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(65536U)),
            &vramPhys, &bar1Off);
        if (rc != kIOReturnSuccess || vramPhys == 0ULL) {
            return false;
        }
        fScanoutVramPhys   = vramPhys;
        fScanoutBar1Offset = bar1Off;
        if (fApertureMem) {
            fApertureMem->release();
            fApertureMem = nullptr;
        }
        fApertureMem = IODeviceMemory::withSubRange(fVramMem, fScanoutBar1Offset, kMaxApertureSize);
        if (fApertureMem) {
            IOMemoryMap *clrMap = fApertureMem->map();
            if (clrMap) {
                void *va = reinterpret_cast<void *>(clrMap->getVirtualAddress());
                if (va) {
                    memset(va, 0, 1920U * 1080U * 4U);
                }
                clrMap->release();
            }
        }
        setProperty("nvfb-scanout-vram", fScanoutVramPhys, 64);
        setProperty("nvfb-scanout-bar1", fScanoutBar1Offset, 64);

        if (!fPipeLock) {
            fPipeLock = IOLockAlloc();
        }
        for (uint32_t b = 0U; b < 2U; ++b) {
            if (!fScanoutWcMem[b]) {
                fScanoutWcMem[b] = IODeviceMemory::withSubRange(
                    fVramMem, fScanoutBar1Offset + static_cast<uint64_t>(b) * kScanoutHalfBytes, kScanoutHalfBytes);
            }
            if (fScanoutWcMem[b] && !fScanoutWcMap[b]) {
                fScanoutWcMap[b] = fScanoutWcMem[b]->map(kIOMapWriteCombineCache);
                if (fScanoutWcMap[b]) {
                    fScanoutWcVirt[b] = reinterpret_cast<volatile uint8_t *>(fScanoutWcMap[b]->getVirtualAddress());
                    if (b == 1U && fScanoutWcVirt[b]) {
                        bzero(const_cast<uint8_t *>(fScanoutWcVirt[b]), 1920U * 1080U * 4U);
                    }
                }
            }
        }
    }

    if (fDispVramPhys == 0ULL) {
        uint64_t dVram = 0ULL;
        uint64_t dBar1 = 0ULL;
        IOReturn rc = fCoreService->callPlatformFunction(
            "nvpascal_fb_alloc_vram", false,
            reinterpret_cast<void *>(static_cast<uintptr_t>(kDispMemBytes)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(65536U)),
            &dVram, &dBar1);
        if (rc != kIOReturnSuccess || dVram == 0ULL) {
            return false;
        }
        fDispVramPhys   = dVram;
        fDispBar1Offset = dBar1;

        fPushMem = IODeviceMemory::withSubRange(fVramMem, fDispBar1Offset + 0x10000ULL, 0x1000U);
        fSyncMem = IODeviceMemory::withSubRange(fVramMem, fDispBar1Offset + 0x14000ULL, 0x1000U);
        fPushMap = fPushMem ? fPushMem->map() : nullptr;
        fSyncMap = fSyncMem ? fSyncMem->map() : nullptr;
        if (!fPushMap || !fSyncMap) {
            return false;
        }
        fHwState = NVPascalDispHwState{};
        fHwState.headIdx      = 0U;
        fHwState.sorIdx       = fActiveSorIdx;
        fHwState.linkMask     = fActiveLinkMask;
        fHwState.isHdmi       = fActiveIsHdmi;
        uint64_t minLim = fScanoutVramPhys + kMaxApertureSize;
        if (fDispVramPhys + kDispMemBytes > minLim) {
            minLim = fDispVramPhys + kDispMemBytes;
        }
        fHwState.vramApertureSize = (minLim > 0x80000000ULL) ? minLim : 0x80000000ULL;
        fHwState.instVramPhys = fDispVramPhys;
        fHwState.pushVramPhys = fDispVramPhys + 0x10000ULL;
        fHwState.syncVramPhys = fDispVramPhys + 0x14000ULL;
        fHwState.pushCpu      = reinterpret_cast<volatile uint32_t *>(fPushMap->getVirtualAddress());
        fHwState.syncCpu      = reinterpret_cast<volatile uint32_t *>(fSyncMap->getVirtualAddress());
        fHwState.vpllLimits   = fVbios.vpllLimits;
        setProperty("nvfb-disp-vram", fDispVramPhys, 64);
    }

    return fApertureMem != nullptr && fHwState.pushCpu != nullptr && fHwState.syncCpu != nullptr;
}

void NVPascalFB::releaseVramResources() {
    fHwState.initialized = false;
    fHwState.pushCpu     = nullptr;
    fHwState.syncCpu     = nullptr;
    fInstUploaded        = false;

    for (uint32_t b = 0U; b < 2U; ++b) {
        fScanoutWcVirt[b] = nullptr;
        if (fScanoutWcMap[b]) { fScanoutWcMap[b]->release(); fScanoutWcMap[b] = nullptr; }
        if (fScanoutWcMem[b]) { fScanoutWcMem[b]->release(); fScanoutWcMem[b] = nullptr; }
    }

    if (fPushMap) { fPushMap->release(); fPushMap = nullptr; }
    if (fPushMem) { fPushMem->release(); fPushMem = nullptr; }
    if (fSyncMap) { fSyncMap->release(); fSyncMap = nullptr; }
    if (fSyncMem) { fSyncMem->release(); fSyncMem = nullptr; }
    if (fApertureMem) { fApertureMem->release(); fApertureMem = nullptr; }

    if (fCoreService && fDispVramPhys != 0ULL) {
        (void)fCoreService->callPlatformFunction(
            "nvpascal_fb_free_vram", false,
            reinterpret_cast<void *>(static_cast<uintptr_t>(fDispVramPhys)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(fDispBar1Offset)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(kDispMemBytes)),
            nullptr);
        fDispVramPhys   = 0ULL;
        fDispBar1Offset = 0ULL;
    }
    if (fCoreService && fScanoutVramPhys != 0ULL) {
        (void)fCoreService->callPlatformFunction(
            "nvpascal_fb_free_vram", false,
            reinterpret_cast<void *>(static_cast<uintptr_t>(fScanoutVramPhys)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(fScanoutBar1Offset)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(kMaxApertureSize)),
            nullptr);
        fScanoutVramPhys   = 0ULL;
        fScanoutBar1Offset = 0ULL;
    }
}

void NVPascalFB::populateDefaultModes() {
    fModeCount = 0;
    bool have1080p60  = false;
    bool have1080p100 = false;

    if (fHasEdid && fEdid.timingCount > 0U) {
        for (uint32_t i = 0; i < fEdid.timingCount && fModeCount < kMaxModes; ++i) {
            const NVPascalTimingDesc &td = fEdid.timings[i];
            if (!td.valid || td.hActive == 0U || td.vActive == 0U) {
                continue;
            }
            NVPascalFBMode m {};
            m.modeId         = static_cast<IODisplayModeID>(fModeCount + 1U);
            m.width          = td.hActive;
            m.height         = td.vActive;
            m.refreshMilliHz = (td.refreshMilliHz != 0U) ? td.refreshMilliHz : 60000U;
            m.pixelClockHz   = static_cast<uint64_t>(td.pixelClockKHz) * 1000ULL;
            m.hBlank         = td.hBlank;
            m.hSyncOffset    = td.hSyncOffset;
            m.hSyncWidth     = td.hSyncWidth;
            m.vBlank         = td.vBlank;
            m.vSyncOffset    = td.vSyncOffset;
            m.vSyncWidth     = td.vSyncWidth;
            m.widthMm        = td.widthMm ? td.widthMm : 530U;
            m.heightMm       = td.heightMm ? td.heightMm : 300U;
            m.hSyncPositive  = td.hSyncPositive;
            m.vSyncPositive  = td.vSyncPositive;
            m.isDefault      = (fModeCount == 0U);
            if (m.width == 1920U && m.height == 1080U) {
                if (m.refreshMilliHz >= 59000U && m.refreshMilliHz <= 61000U) have1080p60 = true;
                if (m.refreshMilliHz >= 98000U && m.refreshMilliHz <= 102000U) have1080p100 = true;
            }
            fModes[fModeCount++] = m;
        }
    }

    static const struct {
        uint32_t w, h, hz;
        uint16_t hBlank, hOff, hSync, vBlank, vOff, vSync;
        uint64_t clk;
    } kStdModes[] = {
        { 1920U, 1080U,  60000U, 280U, 88U, 44U, 45U, 4U, 5U, 148500000ULL },
        { 1920U, 1080U, 100000U, 160U, 48U, 32U, 50U, 3U, 5U, 235040000ULL },
        { 1280U,  720U,  60000U, 370U, 110U, 40U, 30U, 5U, 5U, 74250000ULL },
        { 1024U,  768U,  60000U, 320U, 24U, 136U, 38U, 3U, 6U, 65000000ULL },
    };
    auto appendStd = [&](uint32_t idx, bool isDef) {
        if (fModeCount >= kMaxModes) return;
        const auto &s = kStdModes[idx];
        NVPascalFBMode m {};
        m.modeId         = static_cast<IODisplayModeID>(fModeCount + 1U);
        m.width          = s.w;
        m.height         = s.h;
        m.refreshMilliHz = s.hz;
        m.hBlank         = s.hBlank;
        m.hSyncOffset    = s.hOff;
        m.hSyncWidth     = s.hSync;
        m.vBlank         = s.vBlank;
        m.vSyncOffset    = s.vOff;
        m.vSyncWidth     = s.vSync;
        m.pixelClockHz   = s.clk;
        m.isDefault      = isDef;
        fModes[fModeCount++] = m;
    };

    if (fModeCount == 0U) {
        for (uint32_t i = 0U; i < 4U; ++i) appendStd(i, i == 0U);
    } else {
        if (!have1080p60) appendStd(0U, false);
        if (!have1080p100 && (!fHasEdid || fEdid.maxTmdsClockKHz == 0U || fEdid.maxTmdsClockKHz >= 235000U)) {
            appendStd(1U, false);
        }
    }

    fCurrentModeId = fModes[0].modeId;
    fCurrentDepth  = 0;
    updateActiveModeTelemetry();
}

void NVPascalFB::probeMonitorEdid(bool preserveCurrentMode) {
    const bool hadEdid = fHasEdid;
    uint32_t prevW = 0U, prevH = 0U, prevHz = 0U;
    if (preserveCurrentMode) {
        if (const NVPascalFBMode *cur = findMode(fCurrentModeId)) {
            prevW  = cur->width;
            prevH  = cur->height;
            prevHz = cur->refreshMilliHz;
        }
    }

    fHasEdid = false;
    fEdidRawLen = 0;
    if (!fBar0Virt || fActiveI2cPort >= 16U) {
        return;
    }

    bool hpdNow = true;
    if (fHpdPin < 32U) {
        hpdNow = nvDispGpioSense(fBar0Virt, fBar0Len, fHpdPin, fHpdActiveLow);
        setProperty("nvfb-hpd-connected", hpdNow);
    }

    size_t totalLen = 0U;
    bool gotRaw = nvDispI2cReadEdid(fBar0Virt, fBar0Len, fActiveI2cPort, fActiveAuxCh, fEdidRaw, totalLen);

    // Fallback to IOFramebuffer I2C transaction helper only when monitor HPD is high (or HPD GPIO unknown)
    // so booting headless or with monitor powered off does not stall on I2C timeouts.
    if (!gotRaw && (fHpdPin >= 32U || hpdNow)) {
        nvDispI2cInitPort(fBar0Virt, fBar0Len, fActiveI2cPort, fActiveAuxCh);

        IOI2CRequest req {};
        uint8_t offset = 0;
        req.sendAddress          = 0xA0U;
        req.sendTransactionType  = kIOI2CSimpleTransactionType;
        req.sendBuffer           = reinterpret_cast<vm_address_t>(&offset);
        req.sendBytes            = 1;
        req.replyAddress         = 0xA1U;
        req.replyTransactionType = kIOI2CSimpleTransactionType;
        req.replyBuffer          = reinterpret_cast<vm_address_t>(fEdidRaw);
        req.replyBytes           = 128;

        if (doI2CRequest(0, nullptr, &req) == kIOReturnSuccess && req.result == kIOReturnSuccess) {
            totalLen = 128U;
            if (fEdidRaw[126] > 0U) {
                IOI2CRequest extReq {};
                uint8_t extOff = 128U;
                extReq.sendAddress          = 0xA0U;
                extReq.sendTransactionType  = kIOI2CSimpleTransactionType;
                extReq.sendBuffer           = reinterpret_cast<vm_address_t>(&extOff);
                extReq.sendBytes            = 1;
                extReq.replyAddress         = 0xA1U;
                extReq.replyTransactionType = kIOI2CSimpleTransactionType;
                extReq.replyBuffer          = reinterpret_cast<vm_address_t>(fEdidRaw + 128U);
                extReq.replyBytes           = 128;
                if (doI2CRequest(0, nullptr, &extReq) == kIOReturnSuccess && extReq.result == kIOReturnSuccess) {
                    totalLen = 256U;
                }
            }
            gotRaw = true;
        }
    }

    if (gotRaw && totalLen >= 128U && nvParseEdid(fEdidRaw, totalLen, fEdid)) {
        fHasEdid    = true;
        fEdidRawLen = totalLen;
        setProperty("nvfb-edid-ok", true);
        setProperty("nvfb-edid-max-tmds-khz", static_cast<uint64_t>(fEdid.maxTmdsClockKHz), 32);
        populateDefaultModes();
        if (preserveCurrentMode && hadEdid && prevW > 0U && prevH > 0U) {
            for (uint32_t i = 0; i < fModeCount; ++i) {
                if (fModes[i].width == prevW && fModes[i].height == prevH &&
                    fModes[i].refreshMilliHz == prevHz) {
                    fCurrentModeId = fModes[i].modeId;
                    updateActiveModeTelemetry();
                    break;
                }
            }
        }
    } else {
        setProperty("nvfb-edid-ok", false);
    }
}

uint32_t NVPascalFB::currentVblIntervalMs() const {
    const NVPascalFBMode *m = findMode(fCurrentModeId);
    if (!m || m->refreshMilliHz == 0U) {
        return 16U;
    }
    uint32_t ms = (1000000U + (m->refreshMilliHz / 2U)) / m->refreshMilliHz;
    return (ms < 4U) ? 4U : ms;
}

bool NVPascalFB::readHeadDpca(uint32_t &frameOut,
                              uint32_t &lineOut,
                              uint32_t &vTotalOut,
                              uint32_t &vBlankStartOut) const {
    if (!fBar0Virt || fBar0Len < 0x641000U) {
        return false;
    }
    const uint32_t head     = static_cast<uint32_t>(fHwState.headIdx);
    const uint32_t dpcaReg  = 0x616340U + head * 0x800U;
    const uint32_t sizeReg  = 0x640414U + head * 0x300U;
    const uint32_t bStartReg= 0x640420U + head * 0x300U;
    uint32_t dpca   = *reinterpret_cast<const volatile uint32_t *>(fBar0Virt + dpcaReg);
    uint32_t rSize  = *reinterpret_cast<const volatile uint32_t *>(fBar0Virt + sizeReg);
    uint32_t bStart = *reinterpret_cast<const volatile uint32_t *>(fBar0Virt + bStartReg);
    if ((dpca & 0xFFF00000U) == 0xBAD00000U) {
        return false;
    }
    uint32_t vt = (rSize >> 16) & 0x7FFFU;
    uint32_t vs = (bStart >> 16) & 0x7FFFU;
    const NVPascalFBMode *m = findMode(fCurrentModeId);
    if (vt < 100U && m) {
        vt = m->height + m->vBlank;
    }
    if (vs == 0U || vs >= vt) {
        vs = (vt > 5U) ? (vt - 5U) : 0U;
    }
    frameOut      = (dpca >> 16) & 0xFFFFU;
    lineOut       = dpca & 0xFFFFU;
    vTotalOut     = vt ? vt : 1125U;
    vBlankStartOut= vs;
    return true;
}

uint32_t NVPascalFB::computeNextVblDelayUs() const {
    const NVPascalFBMode *m = findMode(fCurrentModeId);
    uint32_t fallbackUs = 16667U;
    if (m && m->refreshMilliHz > 0U) {
        fallbackUs = static_cast<uint32_t>(1000000000ULL / m->refreshMilliHz);
    }
    uint32_t frame = 0, line = 0, vt = 0, vs = 0;
    if (!m || !readHeadDpca(frame, line, vt, vs) || m->pixelClockHz == 0ULL) {
        return fallbackUs;
    }
    uint32_t hTotal = m->width + m->hBlank;
    if (hTotal == 0U || line >= vt) {
        return fallbackUs;
    }
    uint32_t target = (vs + 1U < vt) ? (vs + 1U) : 0U;
    uint32_t deltaLines = (line < target) ? (target - line) : (vt - line + target);
    // If already within or just past target VBlank start (< 60 lines past), aim for NEXT frame's VBlank.
    uint32_t sinceTarget = (line >= target) ? (line - target) : (vt - target + line);
    if (sinceTarget < 60U) {
        deltaLines = vt - sinceTarget;
    } else if (deltaLines < 2U) {
        deltaLines = vt;
    }
    uint64_t lineNs = (static_cast<uint64_t>(hTotal) * 1000000000ULL) / m->pixelClockHz;
    uint64_t delayUs = (static_cast<uint64_t>(deltaLines) * lineNs) / 1000ULL;
    if (delayUs < 200ULL) delayUs = 200ULL;
    if (delayUs > 35000ULL) delayUs = fallbackUs;
    return static_cast<uint32_t>(delayUs);
}

void NVPascalFB::updateActiveModeTelemetry() {
    const NVPascalFBMode *m = findMode(fCurrentModeId);
    if (!m) {
        return;
    }
    setProperty("nvfb-width", static_cast<uint64_t>(m->width), 32);
    setProperty("nvfb-height", static_cast<uint64_t>(m->height), 32);
    setProperty("nvfb-refresh-mhz", static_cast<uint64_t>(m->refreshMilliHz), 32);
    NVPascalVpllConfig vpll {};
    if (nvSolveVpllMnp(static_cast<uint32_t>(m->pixelClockHz / 1000ULL), 0U, vpll,
                       fVbios.vpllLimits.valid ? &fVbios.vpllLimits : nullptr)) {
        setProperty("nvfb-vpll-khz", static_cast<uint64_t>(vpll.actualKHz), 32);
        setProperty("nvfb-vpll-m", static_cast<uint64_t>(vpll.m), 32);
        setProperty("nvfb-vpll-n", static_cast<uint64_t>(vpll.n), 32);
        setProperty("nvfb-vpll-pl", static_cast<uint64_t>(vpll.pl), 32);
    }
}

bool NVPascalFB::applyCurrentDisplayMode(bool forceRetrain) {
    const NVPascalFBMode *m = findMode(fCurrentModeId);
    if (!m || !fBar0Virt || fScanoutVramPhys == 0ULL) {
        return false;
    }
    if (!fInstUploaded) {
        uint8_t *instBuf = static_cast<uint8_t *>(IOMallocData(NV_DISP_INST_BYTES));
        if (!instBuf) {
            return false;
        }
        bool built = nvDispBuildInstTable(instBuf, NV_DISP_INST_BYTES,
                                          fHwState.vramApertureSize, fHwState.syncVramPhys);
        bool wrOk = false;
        if (built && fCoreService) {
            wrOk = (fCoreService->callPlatformFunction(
                        "nvpascal_fb_pramin_write", false,
                        reinterpret_cast<void *>(static_cast<uintptr_t>(fHwState.instVramPhys)),
                        instBuf,
                        reinterpret_cast<void *>(static_cast<size_t>(NV_DISP_INST_BYTES)),
                        nullptr) == kIOReturnSuccess);
        }
        IOFreeData(instBuf, NV_DISP_INST_BYTES);
        if (!wrOk) {
            IOLog("NVPascalFB: failed to upload disp->inst via PRAMIN\n");
            return false;
        }
        fInstUploaded = true;
    }
    if (!fHwState.initialized && !nvDispInitEngine(fBar0Virt, fBar0Len, fHwState)) {
        IOLog("NVPascalFB: nvDispInitEngine failed\n");
        return false;
    }

    NVPascalDispModeSpec spec {};
    spec.width         = m->width;
    spec.height        = m->height;
    spec.hBlank        = m->hBlank;
    spec.hSyncOffset   = m->hSyncOffset;
    spec.hSyncWidth    = m->hSyncWidth;
    spec.vBlank        = m->vBlank;
    spec.vSyncOffset   = m->vSyncOffset;
    spec.vSyncWidth    = m->vSyncWidth;
    spec.hSyncPositive = m->hSyncPositive;
    spec.vSyncPositive = m->vSyncPositive;
    spec.pixelClockKHz = static_cast<uint32_t>(m->pixelClockHz / 1000ULL);
    spec.fbVramPhys    = fScanoutVramPhys + static_cast<uint64_t>(fFrontBufIdx) * kScanoutHalfBytes;
    spec.fbPitchBytes  = alignPitch(m->width);

    NVPascalVpllConfig vpll {};
    uint32_t svFlags = 0U;
    bool ok = nvDispModeset(fBar0Virt, fBar0Len, fHwState, spec, vpll, svFlags, forceRetrain);
    ++fModesetCount;
    setProperty("nvfb-modeset-ok", ok);
    setProperty("nvfb-modeset-count", static_cast<uint64_t>(fModesetCount), 32);
    setProperty("nvfb-modeset-sv", static_cast<uint64_t>(svFlags), 32);
    if (fHpdPin < 32U) {
        setProperty("nvfb-hpd-connected", nvDispGpioSense(fBar0Virt, fBar0Len, fHpdPin, fHpdActiveLow));
    }
    IOLog("NVPascalFB: modeset %ux%u@%umHz pclk=%ukHz (M=%u N=%u P=%u) sv=0x%x ok=%d\n",
          spec.width, spec.height, m->refreshMilliHz, vpll.actualKHz,
          vpll.m, vpll.n, vpll.pl, svFlags, ok ? 1 : 0);
    return ok;
}

const NVPascalFBMode *NVPascalFB::findMode(IODisplayModeID modeId) const {
    for (uint32_t i = 0; i < fModeCount; ++i) {
        if (fModes[i].modeId == modeId) {
            return &fModes[i];
        }
    }
    return (fModeCount > 0U) ? &fModes[0] : nullptr;
}

IOReturn NVPascalFB::enableController(void) {
    probeMonitorEdid();
    fControllerEnabled = true;
    fPowerState        = 1U;
    IOLog("NVPascalFB: enableController mode=%d edid=%d hpdPin=%u\n",
          static_cast<int>(fCurrentModeId), fHasEdid ? 1 : 0, static_cast<unsigned>(fHpdPin));
    (void)allocateVramResources(true);
    (void)applyCurrentDisplayMode();
    if (fVblTimer) {
        fVblTimer->setTimeoutUS(computeNextVblDelayUs());
    }
    if (fHpdTimer) {
        fHpdTimer->setTimeoutMS(1000U);
    }
    return kIOReturnSuccess;
}

const char *NVPascalFB::getPixelFormats(void) {
    static const char kFormats[] = IO32BitDirectPixels "\0";
    return kFormats;
}

IOItemCount NVPascalFB::getDisplayModeCount(void) {
    return static_cast<IOItemCount>(fModeCount);
}

IOReturn NVPascalFB::getDisplayModes(IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes) {
        return kIOReturnBadArgument;
    }
    for (uint32_t i = 0; i < fModeCount; ++i) {
        allDisplayModes[i] = fModes[i].modeId;
    }
    return kIOReturnSuccess;
}

IOReturn NVPascalFB::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                  IODisplayModeInformation *info) {
    if (!info) {
        return kIOReturnBadArgument;
    }
    const NVPascalFBMode *m = findMode(displayMode);
    if (!m) {
        return kIOReturnUnsupportedMode;
    }
    memset(info, 0, sizeof(*info));
    info->nominalWidth  = m->width;
    info->nominalHeight = m->height;
    info->refreshRate   = static_cast<IOFixed1616>((static_cast<uint64_t>(m->refreshMilliHz) << 16) / 1000ULL);
    info->maxDepthIndex = 0;
    info->flags         = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                          (m->isDefault ? kDisplayModeDefaultFlag : 0U);
    info->imageWidth    = m->widthMm;
    info->imageHeight   = m->heightMm;
    return kIOReturnSuccess;
}

UInt64 NVPascalFB::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) {
    return 0ULL;
}

IOReturn NVPascalFB::getPixelInformation(IODisplayModeID displayMode,
                                         IOIndex depth,
                                         IOPixelAperture aperture,
                                         IOPixelInformation *pixelInfo) {
    if (!pixelInfo || aperture != kIOFBSystemAperture || depth != 0) {
        return kIOReturnUnsupportedMode;
    }
    const NVPascalFBMode *m = findMode(displayMode);
    if (!m) {
        return kIOReturnUnsupportedMode;
    }
    memset(pixelInfo, 0, sizeof(*pixelInfo));
    pixelInfo->bytesPerRow        = alignPitch(m->width);
    pixelInfo->bytesPerPlane      = pixelInfo->bytesPerRow * m->height;
    pixelInfo->bitsPerPixel       = 32;
    pixelInfo->pixelType          = kIORGBDirectPixels;
    pixelInfo->componentCount     = 3;
    pixelInfo->bitsPerComponent   = 8;
    pixelInfo->componentMasks[0]  = 0x00FF0000U;
    pixelInfo->componentMasks[1]  = 0x0000FF00U;
    pixelInfo->componentMasks[2]  = 0x000000FFU;
    strlcpy(pixelInfo->pixelFormat, IO32BitDirectPixels, sizeof(pixelInfo->pixelFormat));
    pixelInfo->activeWidth        = m->width;
    pixelInfo->activeHeight       = m->height;
    return kIOReturnSuccess;
}

IOReturn NVPascalFB::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    if (displayMode) *displayMode = fCurrentModeId;
    if (depth) *depth = fCurrentDepth;
    return kIOReturnSuccess;
}

IOReturn NVPascalFB::setDisplayMode(IODisplayModeID displayMode, IOIndex depth) {
    if (depth != 0 || !findMode(displayMode)) {
        return kIOReturnUnsupportedMode;
    }
    fCurrentModeId = displayMode;
    fCurrentDepth  = depth;
    updateActiveModeTelemetry();
    if (fControllerEnabled) {
        (void)applyCurrentDisplayMode();
        sampleScanoutRgbTelemetry();
        if (fVblTimer) {
            fHaveLastVblFrame = false;
            fVblTimer->setTimeoutUS(computeNextVblDelayUs());
        }
    }
    return kIOReturnSuccess;
}

void NVPascalFB::sampleScanoutRgbTelemetry() {
    if (!fApertureMem) {
        return;
    }
    const NVPascalFBMode *m = findMode(fCurrentModeId);
    if (!m || m->width < 64U || m->height < 64U) {
        return;
    }
    const uint32_t pitch = alignPitch(m->width);
    const uint32_t yMid  = m->height / 2U;
    const uint64_t rowOff = static_cast<uint64_t>(yMid) * pitch;
    IOMemoryMap *map = fApertureMem->map();
    if (!map) {
        return;
    }
    const volatile uint8_t *base = reinterpret_cast<const volatile uint8_t *>(map->getVirtualAddress());
    if (base && rowOff + pitch <= map->getLength()) {
        const volatile uint32_t *row = reinterpret_cast<const volatile uint32_t *>(base + rowOff);
        uint32_t xs[4] = { m->width / 8U, m->width / 4U, m->width / 2U, (m->width * 3U) / 4U };
        char buf[96] {};
        snprintf(buf, sizeof(buf), "%08x,%08x,%08x,%08x",
                 row[xs[0]], row[xs[1]], row[xs[2]], row[xs[3]]);
        setProperty("nvfb-sample-rgb", buf);
    }
    map->release();
}

IOReturn NVPascalFB::setGammaTable(UInt32 channelCount,
                                   UInt32 dataCount,
                                   UInt32 dataWidth,
                                   void *data) {
    return setGammaTable(channelCount, dataCount, dataWidth, data, false);
}

IOReturn NVPascalFB::setGammaTable(UInt32 channelCount,
                                   UInt32 dataCount,
                                   UInt32 dataWidth,
                                   void *data,
                                   bool) {
    if (!data || (channelCount != 1U && channelCount != 3U) || dataCount == 0U ||
        (dataWidth != 8U && dataWidth != 16U)) {
        return kIOReturnBadArgument;
    }
    uint32_t mid = dataCount / 2U;
    uint32_t rMid = 0U, gMid = 0U, bMid = 0U;
    if (dataWidth == 16U) {
        const uint16_t *p = static_cast<const uint16_t *>(data);
        rMid = p[mid];
        gMid = (channelCount == 3U) ? p[dataCount + mid] : rMid;
        bMid = (channelCount == 3U) ? p[2U * dataCount + mid] : rMid;
    } else {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        rMid = p[mid];
        gMid = (channelCount == 3U) ? p[dataCount + mid] : rMid;
        bMid = (channelCount == 3U) ? p[2U * dataCount + mid] : rMid;
    }
    char gbuf[80] {};
    snprintf(gbuf, sizeof(gbuf), "ch=%u cnt=%u w=%u mid=%u/%u/%u",
             static_cast<unsigned>(channelCount),
             static_cast<unsigned>(dataCount),
             static_cast<unsigned>(dataWidth),
             static_cast<unsigned>(rMid),
             static_cast<unsigned>(gMid),
             static_cast<unsigned>(bMid));
    setProperty("nvfb-gamma-info", gbuf);
    sampleScanoutRgbTelemetry();
    return kIOReturnSuccess;
}

IOReturn NVPascalFB::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                 IOTimingInformation *info) {
    if (!info) {
        return kIOReturnBadArgument;
    }
    const NVPascalFBMode *m = findMode(displayMode);
    if (!m) {
        return kIOReturnUnsupportedMode;
    }
    memset(info, 0, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    info->flags         = kIODetailedTimingValid;

    IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
    d.pixelClock               = m->pixelClockHz;
    d.minPixelClock            = m->pixelClockHz;
    d.maxPixelClock            = m->pixelClockHz;
    d.horizontalActive         = m->width;
    d.horizontalBlanking       = m->hBlank;
    d.horizontalSyncOffset     = m->hSyncOffset;
    d.horizontalSyncPulseWidth = m->hSyncWidth;
    d.verticalActive           = m->height;
    d.verticalBlanking         = m->vBlank;
    d.verticalSyncOffset       = m->vSyncOffset;
    d.verticalSyncPulseWidth   = m->vSyncWidth;
    d.horizontalSyncConfig     = m->hSyncPositive ? kIOSyncPositivePolarity : 0U;
    d.verticalSyncConfig       = m->vSyncPositive ? kIOSyncPositivePolarity : 0U;
    d.numLinks                 = 1;
    d.pixelEncoding            = kIOPixelEncodingRGB444;
    d.bitsPerColorComponent    = kIOBitsPerColorComponent8;
    return kIOReturnSuccess;
}

IODeviceMemory *NVPascalFB::getApertureRange(IOPixelAperture aperture) {
    if (aperture != kIOFBSystemAperture || !fApertureMem) {
        return nullptr;
    }
    fApertureMem->retain();
    return fApertureMem;
}

IODeviceMemory *NVPascalFB::getVRAMRange(void) {
    if (!fVramMem) {
        return nullptr;
    }
    fVramMem->retain();
    return fVramMem;
}

IOItemCount NVPascalFB::getConnectionCount(void) {
    return 1;
}

IOReturn NVPascalFB::getAttributeForConnection(IOIndex connectIndex,
                                               IOSelect attribute,
                                               uintptr_t *value) {
    if (connectIndex != 0) {
        return kIOReturnBadArgument;
    }
    switch (attribute) {
    case kConnectionSupportsHLDDCSense:
    case kConnectionSupportsLLDDCSense:
        return kIOReturnSuccess;
    case kConnectionEnable:
    case kConnectionCheckEnable:
        if (value) *value = fControllerEnabled ? 1 : 0;
        return kIOReturnSuccess;
    case kConnectionFlags:
        if (value) *value = 0;
        return kIOReturnSuccess;
    case kConnectionColorModesSupported:
        if (value) *value = 1U; // RGB only (avoid YCbCr selection)
        return kIOReturnSuccess;
    case kConnectionColorMode:
        if (value) *value = 1U; // kIODisplayColorModeRGB
        return kIOReturnSuccess;
    case kConnectionColorDepthsSupported:
        if (value) *value = kIODisplayRGBColorComponentBits8;
        return kIOReturnSuccess;
    case kConnectionRedGammaScale:
    case kConnectionGreenGammaScale:
    case kConnectionBlueGammaScale:
    case kConnectionGammaScale:
        if (value) *value = 0x10000U; // 1.0 (16.16 fixed point)
        return kIOReturnSuccess;
    case kConnectionStartOfFrameTime:
        if (value) *value = static_cast<uintptr_t>(fLastVblAbsTime);
        return kIOReturnSuccess;
    default:
        return super::getAttributeForConnection(connectIndex, attribute, value);
    }
}

IOReturn NVPascalFB::setAttributeForConnection(IOIndex connectIndex,
                                               IOSelect attribute,
                                               uintptr_t value) {
    if (connectIndex != 0) {
        return kIOReturnBadArgument;
    }
    if (attribute == kConnectionProbe) {
        probeMonitorEdid();
        return kIOReturnSuccess;
    }
    return super::setAttributeForConnection(connectIndex, attribute, value);
}

IOReturn NVPascalFB::getAttribute(IOSelect attribute, uintptr_t *value) {
    if (attribute == kIOHardwareCursorAttribute) {
        if (value) *value = 0;
        return kIOReturnSuccess;
    }
    if (attribute == kIOFBRedGammaScaleAttribute ||
        attribute == kIOFBGreenGammaScaleAttribute ||
        attribute == kIOFBBlueGammaScaleAttribute) {
        if (value) *value = 0x10000U;
        return kIOReturnSuccess;
    }
    return super::getAttribute(attribute, value);
}

IOReturn NVPascalFB::setAttribute(IOSelect attribute, uintptr_t value) {
    if (attribute == kIOPowerAttribute) {
        const uint32_t prevPower = fPowerState;
        fPowerState = static_cast<uint32_t>(value);
        if (prevPower == 0U && value != 0U && fControllerEnabled) {
            probeMonitorEdid(true);
            (void)applyCurrentDisplayMode(true);
            if (fVblTimer) {
                fHaveLastVblFrame = false;
                fVblTimer->setTimeoutUS(computeNextVblDelayUs());
            }
        }
        handleEvent(value ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff, nullptr);
        return kIOReturnSuccess;
    }
    return super::setAttribute(attribute, value);
}

bool NVPascalFB::hasDDCConnect(IOIndex connectIndex) {
    if (connectIndex != 0) {
        return false;
    }
    return fHasEdid;
}

IOReturn NVPascalFB::getDDCBlock(IOIndex connectIndex,
                                 UInt32 blockNumber,
                                 IOSelect blockType,
                                 IOOptionBits,
                                 UInt8 *data,
                                 IOByteCount *length) {
    if (connectIndex != 0 || !data || !length || blockType != kIODDCBlockTypeEDID) {
        return kIOReturnBadArgument;
    }
    if (!fHasEdid || blockNumber < 1U || static_cast<size_t>(blockNumber) * 128U > fEdidRawLen) {
        return kIOReturnNoDevice;
    }
    size_t copyLen = (*length < 128U) ? static_cast<size_t>(*length) : 128U;
    memcpy(data, fEdidRaw + (blockNumber - 1U) * 128U, copyLen);
    *length = copyLen;
    return kIOReturnSuccess;
}

void NVPascalFB::setDDCClock(IOIndex, UInt32 value) {
    fSclState = (value != kIODDCLow);
    nvDispI2cDriveLines(fBar0Virt, fBar0Len, fActiveI2cPort, fSclState, fSdaState);
    i2cWaitQuarterCycle();
}

void NVPascalFB::setDDCData(IOIndex, UInt32 value) {
    fSdaState = (value != kIODDCLow);
    nvDispI2cDriveLines(fBar0Virt, fBar0Len, fActiveI2cPort, fSclState, fSdaState);
    i2cWaitQuarterCycle();
}

bool NVPascalFB::readDDCClock(IOIndex) {
    bool scl = true, sda = true;
    nvDispI2cReadLines(fBar0Virt, fBar0Len, fActiveI2cPort, scl, sda);
    return scl;
}

bool NVPascalFB::readDDCData(IOIndex) {
    bool scl = true, sda = true;
    nvDispI2cReadLines(fBar0Virt, fBar0Len, fActiveI2cPort, scl, sda);
    return sda;
}

IOReturn NVPascalFB::registerForInterruptType(IOSelect interruptType,
                                              IOFBInterruptProc proc,
                                              OSObject *target,
                                              void *ref,
                                              void **interruptRef) {
    InterruptRecord *rec = nullptr;
    if (interruptType == kIOFBVBLInterruptType) {
        rec = &fVblIntr;
    } else if (interruptType == kIOFBConnectInterruptType) {
        rec = &fConnectIntr;
    } else {
        return kIOReturnUnsupported;
    }

    rec->active  = true;
    rec->enabled = true;
    rec->type    = interruptType;
    rec->proc    = proc;
    rec->target  = target;
    rec->ref     = ref;
    if (interruptRef) {
        *interruptRef = rec;
    }
    return kIOReturnSuccess;
}

IOReturn NVPascalFB::unregisterInterrupt(void *interruptRef) {
    if (interruptRef == &fVblIntr || interruptRef == &fConnectIntr) {
        auto *rec = static_cast<InterruptRecord *>(interruptRef);
        rec->active  = false;
        rec->enabled = false;
        rec->proc    = nullptr;
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

IOReturn NVPascalFB::setInterruptState(void *interruptRef, UInt32 state) {
    if (interruptRef == &fVblIntr || interruptRef == &fConnectIntr) {
        auto *rec = static_cast<InterruptRecord *>(interruptRef);
        rec->enabled = (state != 0U);
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

void NVPascalFB::vblTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    auto *fb = OSDynamicCast(NVPascalFB, owner);
    if (!fb || !fb->fControllerEnabled) {
        return;
    }

    uint32_t frame = 0, line = 0, vt = 0, vs = 0;
    bool haveDpca = fb->readHeadDpca(frame, line, vt, vs);
    bool shouldFire = true;
    if (haveDpca) {
        uint32_t target = (vs + 1U < vt) ? (vs + 1U) : 0U;
        uint32_t untilVbl = (line < target) ? (target - line) : (vt - line + target);
        // If timer woke up slightly early in active scanout (< 60 lines before VBlank), wait for VBlank.
        if (untilVbl > 0U && untilVbl <= 60U && line > 60U && line < vs) {
            shouldFire = false;
        } else if (fb->fHaveLastVblFrame && frame == fb->fLastVblFrame) {
            uint32_t sinceTarget = (line >= target) ? (line - target) : (vt - target + line);
            if (sinceTarget < (vt / 2U)) {
                shouldFire = false;
            }
        }
        if (shouldFire) {
            fb->fLastVblFrame     = frame;
            fb->fHaveLastVblFrame = true;
        }
    }

    if (shouldFire) {
        uint64_t nowAbs = 0ULL;
        clock_get_uptime(&nowAbs);
        fb->fLastVblAbsTime = nowAbs;

        bool doFlip = false;
        uint32_t flipIdx = 0U;
        uint32_t txId = 0U;
        PipeCompleteFn fn = nullptr;
        OSObject *tgt = nullptr;
        if (fb->fPipeLock) {
            IOLockLock(fb->fPipeLock);
            if (fb->fHasPendingFlip) {
                doFlip  = true;
                flipIdx = fb->fPendingFlipIdx;
                txId    = fb->fPendingTxId;
                fn      = fb->fPendingCompleteFn;
                tgt     = fb->fPendingCompleteTarget;
                fb->fHasPendingFlip        = false;
                fb->fPendingCompleteFn     = nullptr;
                fb->fPendingCompleteTarget = nullptr;
            }
            IOLockUnlock(fb->fPipeLock);
        }
        if (doFlip) {
            const uint64_t targetPhys = fb->fScanoutVramPhys + static_cast<uint64_t>(flipIdx) * kScanoutHalfBytes;
            (void)nvDispFlipScanoutOffset(fb->fBar0Virt, fb->fBar0Len, fb->fHwState, targetPhys);
            fb->fFrontBufIdx = flipIdx;
            ++fb->fPipeFlipCount;
            if ((fb->fPipeFlipCount % 60ULL) == 1ULL) {
                fb->setProperty("nvfb-pipe-flips", fb->fPipeFlipCount, 64);
                fb->setProperty("nvfb-front-buf", static_cast<uint64_t>(fb->fFrontBufIdx), 32);
            }
            if (fn && tgt) {
                fn(tgt, txId);
            }
            if (tgt) {
                tgt->release();
            }
        }

        if (fb->fVblIntr.active && fb->fVblIntr.enabled && fb->fVblIntr.proc) {
            fb->fVblIntr.proc(fb->fVblIntr.target, fb->fVblIntr.ref);
        }
    }
    if (sender) {
        sender->setTimeoutUS(fb->computeNextVblDelayUs());
    }
}

void NVPascalFB::hpdTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    auto *fb = OSDynamicCast(NVPascalFB, owner);
    if (!fb || !fb->fControllerEnabled || !fb->fBar0Virt) {
        if (sender && fb && fb->fControllerEnabled) {
            sender->setTimeoutMS(1000U);
        }
        return;
    }

    const bool haveHpdGpio = (fb->fHpdPin < 32U);
    const bool hpdNow = haveHpdGpio ? nvDispGpioSense(fb->fBar0Virt, fb->fBar0Len,
                                                      fb->fHpdPin, fb->fHpdActiveLow)
                                    : false;
    ++fb->fHpdPollCount;
    if (fb->fHpdPollCount == 1U || (fb->fHpdPollCount % 30U) == 0U ||
        !fb->fLastHpdValid || (hpdNow != fb->fLastHpdConnected)) {
        fb->setProperty("nvfb-hpd-polls", static_cast<uint64_t>(fb->fHpdPollCount), 32);
    }

    if (fb->fHpdSettlePending) {
        fb->fHpdSettlePending = false;
        fb->fLastHpdValid     = true;
        fb->fLastHpdConnected = hpdNow;
        fb->fEdidRetryTick    = 0U;

        fb->probeMonitorEdid(true);
        const bool modesetOk = fb->applyCurrentDisplayMode(true);
        if (fb->fVblTimer) {
            fb->fHaveLastVblFrame = false;
            fb->fVblTimer->setTimeoutUS(fb->computeNextVblDelayUs());
        }
        if (fb->fConnectIntr.active && fb->fConnectIntr.enabled && fb->fConnectIntr.proc) {
            fb->fConnectIntr.proc(fb->fConnectIntr.target, fb->fConnectIntr.ref);
        }
        ++fb->fHpdEventCount;
        fb->setProperty("nvfb-hpd-connected", hpdNow);
        fb->setProperty("nvfb-hpd-events", static_cast<uint64_t>(fb->fHpdEventCount), 32);
        IOLog("NVPascalFB: HPD connect/power-on -> edid=%d modeset=%d\n",
              fb->fHasEdid ? 1 : 0, modesetOk ? 1 : 0);
        if (sender) {
            sender->setTimeoutMS(1000U);
        }
        return;
    }

    if (!fb->fLastHpdValid) {
        fb->fLastHpdConnected = hpdNow;
        fb->fLastHpdValid     = true;
        if (haveHpdGpio) {
            fb->setProperty("nvfb-hpd-connected", hpdNow);
        }
        if (sender) {
            sender->setTimeoutMS(1000U);
        }
        return;
    }

    if (haveHpdGpio && fb->fLastHpdConnected && !hpdNow) {
        // Monitor turned off or unplugged: keep headless FB + VBL timer alive.
        fb->fLastHpdConnected = false;
        fb->fHpdSettlePending = false;
        fb->fEdidRetryTick    = 0U;
        fb->setProperty("nvfb-hpd-connected", false);
        IOLog("NVPascalFB: HPD disconnect/power-off (keeping headless scanout active)\n");
        if (sender) {
            sender->setTimeoutMS(1000U);
        }
        return;
    }

    bool triggerRetrain = false;
    if (haveHpdGpio && !fb->fLastHpdConnected && hpdNow) {
        triggerRetrain = true;
    } else if (haveHpdGpio && hpdNow && !fb->fHasEdid) {
        if (++fb->fEdidRetryTick >= 3U) {
            fb->fEdidRetryTick = 0U;
            triggerRetrain = true;
        }
    } else if (!haveHpdGpio && !fb->fHasEdid) {
        if (++fb->fEdidRetryTick >= 3U) {
            fb->fEdidRetryTick = 0U;
            fb->probeMonitorEdid(true);
            if (fb->fHasEdid) {
                triggerRetrain = true;
            }
        }
    } else if (haveHpdGpio && !hpdNow && !fb->fHasEdid) {
        // DDC/EDID wake fallback if monitor exposes EDID before asserting HPD.
        if (++fb->fEdidRetryTick >= 3U) {
            fb->fEdidRetryTick = 0U;
            fb->probeMonitorEdid(true);
            if (fb->fHasEdid) {
                triggerRetrain = true;
            }
        }
    } else {
        fb->fEdidRetryTick = 0U;
    }

    if (triggerRetrain) {
        fb->fHpdSettlePending = true;
        if (sender) {
            sender->setTimeoutMS(300U);
        }
        return;
    }

    if (sender) {
        sender->setTimeoutMS(1000U);
    }
}

IOReturn NVPascalFB::callPlatformFunction(const OSSymbol *functionName,
                                          bool waitForFunction,
                                          void *param1,
                                          void *param2,
                                          void *param3,
                                          void *param4) {
    if (functionName && functionName->isEqualTo("nvpascal_fb_pipe_transaction")) {
        // param1 = void *args[5]: {surfaceId, clientTask, txId, completeFn, completeTarget}
        void **args = reinterpret_cast<void **>(param1);
        if (!args) {
            return kIOReturnBadArgument;
        }
        const uint32_t surfaceId = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[0]));
        task_t clientTask        = reinterpret_cast<task_t>(args[1]);
        const uint32_t txId      = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(args[2]));
        PipeCompleteFn fn        = reinterpret_cast<PipeCompleteFn>(args[3]);
        OSObject *tgt            = reinterpret_cast<OSObject *>(args[4]);

        const NVPascalFBMode *m = findMode(fCurrentModeId);
        if (surfaceId != 0U && m && findCoreService(false) && fScanoutWcVirt[0] != nullptr) {
            IOMemoryDescriptor *srcMd = nullptr;
            uint32_t srcW = 0U, srcH = 0U, srcBpr = 0U;
            void *lookupArgs[6] = {
                reinterpret_cast<void *>(static_cast<uintptr_t>(surfaceId)),
                reinterpret_cast<void *>(clientTask),
                &srcMd,
                &srcW,
                &srcH,
                &srcBpr
            };
            if (fCoreService->callPlatformFunction("nvpascal_lookup_iosurface", false,
                                                   lookupArgs, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
                srcMd != nullptr) {
                const uint32_t dstPitch   = alignPitch(m->width);
                const uint64_t frameBytes = static_cast<uint64_t>(dstPitch) * m->height;
                const uint32_t backIdx =
                    (frameBytes <= kScanoutHalfBytes && fScanoutWcVirt[1] != nullptr) ? (fFrontBufIdx ^ 1U) : 0U;
                volatile uint8_t *dstVirt = fScanoutWcVirt[backIdx];

                if (srcMd->prepare(kIODirectionOut) == kIOReturnSuccess) {
                    IOMemoryMap *srcMap = srcMd->map(kIOMapCopybackCache);
                    if (srcMap) {
                        const uint8_t *srcVirt = reinterpret_cast<const uint8_t *>(srcMap->getVirtualAddress());
                        const uint64_t srcLen  = srcMap->getLength();
                        if (srcVirt && srcBpr > 0U && srcH > 0U) {
                            const uint32_t copyRows = (srcH < m->height) ? srcH : m->height;
                            const uint32_t rowBytes = (srcBpr < dstPitch) ? srcBpr : dstPitch;
                            if (srcBpr == dstPitch &&
                                static_cast<uint64_t>(copyRows) * rowBytes <= srcLen) {
                                memcpy(const_cast<uint8_t *>(dstVirt), srcVirt,
                                       static_cast<size_t>(copyRows) * rowBytes);
                            } else {
                                for (uint32_t y = 0U; y < copyRows; ++y) {
                                    uint64_t sOff = static_cast<uint64_t>(y) * srcBpr;
                                    if (sOff + rowBytes > srcLen) {
                                        break;
                                    }
                                    memcpy(const_cast<uint8_t *>(dstVirt) + static_cast<uint64_t>(y) * dstPitch,
                                           srcVirt + sOff,
                                           rowBytes);
                                }
                            }
                            __builtin_ia32_sfence();
                        }
                        srcMap->release();
                    }
                    (void)srcMd->complete(kIODirectionOut);
                }
                srcMd->release();

                if (fControllerEnabled && fPipeLock && fHwState.initialized) {
                    PipeCompleteFn prevFn = nullptr;
                    OSObject *prevTgt = nullptr;
                    uint32_t prevTxId = 0U;
                    if (tgt) {
                        tgt->retain();
                    }
                    IOLockLock(fPipeLock);
                    if (fHasPendingFlip) {
                        prevFn   = fPendingCompleteFn;
                        prevTgt  = fPendingCompleteTarget;
                        prevTxId = fPendingTxId;
                    }
                    fPendingFlipIdx        = backIdx;
                    fPendingTxId           = txId;
                    fPendingCompleteFn     = fn;
                    fPendingCompleteTarget = tgt;
                    fHasPendingFlip        = true;
                    IOLockUnlock(fPipeLock);
                    if (prevFn && prevTgt) {
                        prevFn(prevTgt, prevTxId);
                    }
                    if (prevTgt) {
                        prevTgt->release();
                    }
                    return kIOReturnSuccess;
                }
            }
        }

        // Immediate completion if surface lookup skipped or controller not active
        if (fn && tgt) {
            fn(tgt, txId);
        }
        return kIOReturnSuccess;
    }
    return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

extern "C" {

void *__dso_handle = nullptr;

int __cxa_atexit(void (*)(void *), void *, void *) {
    return 0;
}

void __cxa_pure_virtual(void) {
    panic("NVPascalFB: __cxa_pure_virtual called");
}

static kern_return_t _kmod_start(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

static kern_return_t _kmod_stop(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

KMOD_EXPLICIT_DECL(com.ashish.driver.NVPascalFB, "0.1.0", _kmod_start, _kmod_stop)

} // extern "C"
