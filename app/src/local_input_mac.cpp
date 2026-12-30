// A listen-only event tap. Input we inject for the peer carries our mark (mac::InjectedTag), so it is told apart from local devices.
// Needs the Input Monitoring permission; without it, this feature is simply missing.
#include "local_input.h"
#include "mac_util.h"
#include <QElapsedTimer>
#include <atomic>
#include <cstdlib>
#include <future>
#include <thread>
#include <unistd.h>
#include <ApplicationServices/ApplicationServices.h>

namespace {
class MacLocalInput : public LocalInput
{
public:
    bool start()
    {
        std::promise<bool> ready;
        auto ok = ready.get_future();
        m_thread = std::thread([this, &ready] {
            constexpr CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(kCGEventLeftMouseDown)
                | CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventMouseMoved)
                | CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventScrollWheel);
            CFMachPortRef tap = CGEventTapCreate(kCGHIDEventTap, kCGTailAppendEventTap, kCGEventTapOptionListenOnly, mask, &MacLocalInput::callback, this);
            if (!tap) { ready.set_value(false); return; }
            m_tap = tap;
            CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(nullptr, tap, 0);
            CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
            CGEventTapEnable(tap, true);
            m_clock.start();
            ready.set_value(true);
            while (!m_quit) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.2, false);
            CFRunLoopRemoveSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
            CFRelease(src);
            CFMachPortInvalidate(tap);
            CFRelease(tap);
        });
        if (ok.get()) return true;
        m_thread.join();
        return false;
    }
    ~MacLocalInput() override
    {
        m_quit = true;
        if (m_thread.joinable()) m_thread.join();
    }
private:
    // All of this runs on the tap thread
    static CGEventRef callback(CGEventTapProxy, CGEventType type, CGEventRef e, void *p)
    {
        auto *self = static_cast<MacLocalInput *>(p);
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) CGEventTapEnable(self->m_tap, true);
        else if (CGEventGetIntegerValueField(e, kCGEventSourceUserData) != mac::InjectedTag && CGEventGetIntegerValueField(e, kCGEventSourceUnixProcessID) != getpid()) self->onEvent(type, e);
        return e;
    }
    void onEvent(CGEventType type, CGEventRef e)
    {
        if (type != kCGEventMouseMoved && type != kCGEventLeftMouseDragged && type != kCGEventRightMouseDragged) { notify(); return; }
        // Bumping the desk doesn't count as using it
        const qint64 t = m_clock.elapsed();
        if (t - m_since > 400) { m_since = t; m_accum = 0; }
        m_accum += std::abs(CGEventGetIntegerValueField(e, kCGMouseEventDeltaX)) + std::abs(CGEventGetIntegerValueField(e, kCGMouseEventDeltaY));
        if (m_accum >= 8) notify();
    }
    void notify()
    {
        const qint64 t = m_clock.elapsed();
        if (t - m_last < 200) return;
        m_last = t;
        QMetaObject::invokeMethod(this, [this] { Q_EMIT used(); }, Qt::QueuedConnection);
    }
    std::thread m_thread;
    std::atomic<bool> m_quit = false;
    CFMachPortRef m_tap = nullptr;
    QElapsedTimer m_clock;
    qint64 m_since = 0, m_last = -1000, m_accum = 0;
};
}

std::unique_ptr<LocalInput> LocalInput::create()
{
    if (!mac::canListen(true)) return nullptr;
    auto m = std::make_unique<MacLocalInput>();
    if (!m->start()) return nullptr;
    return m;
}
