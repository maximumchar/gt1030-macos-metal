#ifndef HEADLESS_CONSOLE_FIX_HPP
#define HEADLESS_CONSOLE_FIX_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <stdint.h>

class HeadlessConsoleFix final : public IOService {
    OSDeclareDefaultStructors(HeadlessConsoleFix)

public:
    bool init(OSDictionary *dictionary = nullptr) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    static void onTimer(OSObject *owner, IOTimerEventSource *sender);
    void handleTimer(IOTimerEventSource *sender);
    static bool hasIOWatchdog();
    void teardownTimer();

    IOWorkLoop         *fWorkLoop {nullptr};
    IOTimerEventSource *fTimer {nullptr};
    uint64_t            fInitialVBase {0ULL};
    uint32_t            fAttempts {0U};
    bool                fFired {false};
    bool                fDone {false};
};

#endif // HEADLESS_CONSOLE_FIX_HPP
