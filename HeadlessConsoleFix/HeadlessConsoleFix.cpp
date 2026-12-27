#include "HeadlessConsoleFix.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

static_assert(kPEEnableScreen == 6, "kPEEnableScreen must be 6");

extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);

#define super IOService

OSDefineMetaClassAndStructors(HeadlessConsoleFix, IOService)

bool HeadlessConsoleFix::init(OSDictionary *dictionary) {
    if (!super::init(dictionary)) {
        return false;
    }
    fWorkLoop     = nullptr;
    fTimer        = nullptr;
    fInitialVBase = 0ULL;
    fAttempts     = 0U;
    fFired        = false;
    fDone         = false;
    return true;
}

bool HeadlessConsoleFix::hasIOWatchdog() {
    OSDictionary *match = IOService::serviceMatching("IOWatchdog");
    if (!match) {
        return false;
    }
    bool found = false;
    OSIterator *it = IOService::getMatchingServices(match);
    if (it) {
        found = (it->getNextObject() != nullptr);
        it->release();
    }
    match->release();
    return found;
}

void HeadlessConsoleFix::teardownTimer() {
    if (fTimer) {
        fTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fTimer);
        }
        fTimer->release();
        fTimer = nullptr;
    }
    if (fWorkLoop) {
        fWorkLoop->release();
        fWorkLoop = nullptr;
    }
}

void HeadlessConsoleFix::free() {
    teardownTimer();
    super::free();
}

bool HeadlessConsoleFix::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }

    uint32_t off = 0U;
    if (PE_parse_boot_argn("headless_fix_off", &off, sizeof(off)) && off != 0U) {
        IOLog("HeadlessConsoleFix: disabled by boot-arg headless_fix_off=%u\n", off);
        setProperty("headless-fired", false);
        setProperty("headless-attempts", 0ULL, 32);
        setProperty("headless-reason", "disabled-by-bootarg");
        registerService();
        return true;
    }

    PE_Video video {};
    if (IOPlatformExpert *pe = getPlatform()) {
        (void)pe->getConsoleInfo(&video);
    }
    fInitialVBase = static_cast<uint64_t>(video.v_baseAddr);

    setProperty("headless-v-base", fInitialVBase, 64);
    setProperty("headless-fired", false);
    setProperty("headless-attempts", 0ULL, 32);
    setProperty("headless-reason", "pending");

    IOLog("HeadlessConsoleFix: start v_base=0x%llx w=%lu h=%lu\n",
          static_cast<unsigned long long>(fInitialVBase),
          video.v_width,
          video.v_height);

    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) {
        IOLog("HeadlessConsoleFix: failed to allocate workloop\n");
        setProperty("headless-reason", "no-workloop");
        registerService();
        return true;
    }

    fTimer = IOTimerEventSource::timerEventSource(this, &HeadlessConsoleFix::onTimer);
    if (!fTimer) {
        IOLog("HeadlessConsoleFix: failed to allocate timer\n");
        setProperty("headless-reason", "no-timer");
        fWorkLoop->release();
        fWorkLoop = nullptr;
        registerService();
        return true;
    }

    if (fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
        IOLog("HeadlessConsoleFix: failed to add timer event source\n");
        setProperty("headless-reason", "add-timer-failed");
        fTimer->release();
        fTimer = nullptr;
        fWorkLoop->release();
        fWorkLoop = nullptr;
        registerService();
        return true;
    }

    const uint32_t delayMs = (fInitialVBase == 0ULL) ? 250U : 4000U;
    fTimer->setTimeoutMS(delayMs);

    registerService();
    return true;
}

void HeadlessConsoleFix::stop(IOService *provider) {
    fDone = true;
    teardownTimer();
    super::stop(provider);
}

void HeadlessConsoleFix::onTimer(OSObject *owner, IOTimerEventSource *sender) {
    HeadlessConsoleFix *self = OSDynamicCast(HeadlessConsoleFix, owner);
    if (!self) {
        return;
    }
    self->handleTimer(sender);
}

void HeadlessConsoleFix::handleTimer(IOTimerEventSource *sender) {
    if (fDone) {
        return;
    }

    const bool wd = hasIOWatchdog();
    setProperty("headless-watchdog-ok", wd);

    if (wd) {
        if (!fFired) {
            setProperty("headless-reason", "normal-gop");
        }
        IOLog("HeadlessConsoleFix: IOWatchdog present (fired=%d attempts=%u)\n",
              fFired ? 1 : 0, fAttempts);
        fDone = true;
        return;
    }

    PE_Video v {};
    IOPlatformExpert *pe = getPlatform();
    if (pe) {
        (void)pe->getConsoleInfo(&v);
    }
    ++fAttempts;
    setProperty("headless-attempts", static_cast<uint64_t>(fAttempts), 32);

    if (fAttempts <= 2U) {
        IOLog("HeadlessConsoleFix: no IOWatchdog (attempt=%u v_base=0x%lx), calling IOPlatformExpert::setConsoleInfo(NULL, kPEEnableScreen)\n",
              fAttempts, v.v_baseAddr);
        if (pe) {
            (void)pe->setConsoleInfo(nullptr, kPEEnableScreen);
        }
        fFired = true;
        setProperty("headless-fired", true);
        setProperty("headless-reason", (v.v_baseAddr == 0) ? "no-gop" : "no-watchdog-fallback");
        if (sender) {
            sender->setTimeoutMS(3000U);
        }
    } else {
        IOLog("HeadlessConsoleFix: giving up after %u attempts (IOWatchdog still absent)\n", fAttempts);
        fDone = true;
    }
}

extern "C" {

void *__dso_handle = nullptr;

int __cxa_atexit(void (*)(void *), void *, void *) {
    return 0;
}

void __cxa_pure_virtual(void) {
    panic("HeadlessConsoleFix: __cxa_pure_virtual called");
}

static kern_return_t _kmod_start(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

static kern_return_t _kmod_stop(kmod_info_t *, void *) {
    return KERN_SUCCESS;
}

KMOD_EXPLICIT_DECL(com.ashish.driver.HeadlessConsoleFix, "1.0.0", _kmod_start, _kmod_stop)

} // extern "C"
