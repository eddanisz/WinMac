// macOS lending its keyboard and mouse. An event tap sees them before any app does and swallows them while
// working on the other computer. Needs the Accessibility permission.
// Command is sent as Ctrl and Control as the Windows key (shortcuts_mac.h), so both Command keys switch computers:
// every Mac keyboard has two, but a laptop has a single Control.
#include "capture.h"
#include "shortcuts_mac.h"
#include "mac_util.h"
#include <QGuiApplication>
#include <QMutex>
#include <QScreen>
#include <QSet>
#include <QTimer>
#include <atomic>
#include <cmath>
#include <future>
#include <thread>
#include <ApplicationServices/ApplicationServices.h>

namespace {
// Device-dependent modifier bits (NX_DEVICE*KEYMASK in IOKit), the only way to tell left from right
constexpr CGEventFlags LeftCtrl = 0x1, LeftShift = 0x2, RightShift = 0x4, LeftCmd = 0x8, RightCmd = 0x10, LeftAlt = 0x20, RightAlt = 0x40, RightCtrl = 0x2000;
bool modifierDown(uint16_t vk, CGEventFlags f)
{
    switch (vk) {
    case 0x3B: return f & LeftCtrl;
    case 0x3E: return f & RightCtrl;
    case 0x38: return f & LeftShift;
    case 0x3C: return f & RightShift;
    case 0x37: return f & LeftCmd;
    case 0x36: return f & RightCmd;
    case 0x3A: return f & LeftAlt;
    case 0x3D: return f & RightAlt;
    }
    return false;
}

// Locked, or another user switched in: keys no longer reach us, so give control back
bool sessionUnavailable()
{
    CFDictionaryRef d = CGSessionCopyCurrentDictionary();
    if (!d) return true;
    const bool locked = CFDictionaryGetValue(d, CFSTR("CGSSessionScreenIsLocked")) == kCFBooleanTrue || CFDictionaryGetValue(d, kCGSessionOnConsoleKey) == kCFBooleanFalse;
    CFRelease(d);
    return locked;
}

class MacCapture : public Capture
{
public:
    MacCapture()
    {
        m_watchdog.setInterval(300);
        connect(&m_watchdog, &QTimer::timeout, this, [this] { if (sessionUnavailable()) switchControl(false); });
    }
    ~MacCapture() override { stop(); }

    bool start(const Monitor &) override
    {
        if (m_thread.joinable() || !mac::canControl(true)) return false;
        const CGRect b = CGDisplayBounds(CGMainDisplayID());
        m_center = CGPointMake(b.origin.x + b.size.width / 2, b.origin.y + b.size.height / 2);
        m_quit = false;
        std::promise<bool> ready;
        auto ok = ready.get_future();
        // On its own thread: a busy window must not delay the mouse
        m_thread = std::thread([this, &ready] {
            constexpr CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged)
                | CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) | CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp)
                | CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp) | CGEventMaskBit(kCGEventMouseMoved)
                | CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged) | CGEventMaskBit(kCGEventScrollWheel);
            // At the HID level: swallowed there, the pointer doesn't move either
            m_tap = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault, mask, &MacCapture::callback, this);
            if (!m_tap) { ready.set_value(false); return; }
            CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(nullptr, m_tap, 0);
            CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
            CGEventTapEnable(m_tap, true);
            ready.set_value(true); // nothing from start() is touched past this point
            while (!m_quit) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.2, false);
            CGEventTapEnable(m_tap, false);
            CFRunLoopRemoveSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
            CFRelease(src);
            CFMachPortInvalidate(m_tap);
            CFRelease(m_tap);
            m_tap = nullptr;
        });
        if (!ok.get()) { m_thread.join(); return false; }
        m_watchdog.start();
        return true;
    }
    void stop() override
    {
        if (!m_thread.joinable()) return;
        m_watchdog.stop();
        m_quit = true;
        m_thread.join();
        const QMutexLocker lock(&m_mu);
        if (m_remote) CGAssociateMouseAndMouseCursorPosition(true);
        m_remote = m_leftCtrl = m_rightCtrl = false;
        m_keys.clear();
        m_buttons.clear();
        m_queue.clear();
    }
    void switchControl(bool remote) override
    {
        const QMutexLocker lock(&m_mu);
        if (m_thread.joinable()) switchNow(remote);
    }

private:
    struct Event { enum { Move, Button, Wheel, Key, Switch } kind; int a = 0, b = 0; };

    static CGEventRef callback(CGEventTapProxy, CGEventType type, CGEventRef e, void *p)
    {
        auto *c = static_cast<MacCapture *>(p);
        // macOS turns off a tap it finds slow; turn it back on
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) { if (c->m_tap) CGEventTapEnable(c->m_tap, true); return e; }
        return c->onEvent(type, e) ? nullptr : e;
    }

    // Consecutive moves are summed instead of queued; order relative to clicks is preserved
    void enqueue(Event ev)
    {
        if (ev.kind == Event::Move && !m_queue.isEmpty() && m_queue.last().kind == Event::Move) { m_queue.last().a += ev.a; m_queue.last().b += ev.b; }
        else m_queue << ev;
        if (!std::exchange(m_posted, true)) QMetaObject::invokeMethod(this, [this] { flush(); }, Qt::QueuedConnection);
    }
    void flush()
    {
        QList<Event> l;
        { const QMutexLocker lock(&m_mu); m_posted = false; l.swap(m_queue); }
        for (const auto &ev : l) switch (ev.kind) {
            case Event::Move: Q_EMIT mouseMoved(ev.a, ev.b); break;
            case Event::Button: Q_EMIT mouseButton(quint16(ev.a), ev.b); break;
            case Event::Wheel: Q_EMIT mouseWheel(ev.a, ev.b); break;
            case Event::Key: Q_EMIT keyEvent(quint16(ev.a), ev.b); break;
            case Event::Switch: Q_EMIT controlChanged(ev.a); break;
        }
    }
    void switchNow(bool remote)
    {
        if (m_remote == remote) return;
        m_remote = remote;
        if (!remote) { // don't leave anything held down on the other peer
            for (const auto c : std::exchange(m_keys, {})) enqueue({Event::Key, c, 0});
            for (const auto c : std::exchange(m_buttons, {})) enqueue({Event::Button, c, 0});
        } else CGWarpMouseCursorPosition(m_center);
        CGAssociateMouseAndMouseCursorPosition(!remote); // the pointer stays still while away, and still reports movement
        m_wheelV = m_wheelH = 0;
        enqueue({Event::Switch, remote});
    }

    // All of this runs on the tap thread. True to swallow the event
    bool onEvent(CGEventType type, CGEventRef e)
    {
        const QMutexLocker lock(&m_mu);
        const auto vk = uint16_t(CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode));
        switch (type) {
        case kCGEventKeyDown: case kCGEventKeyUp: return onKey(mac_keys::pcKey(vk), type == kCGEventKeyDown);
        case kCGEventFlagsChanged:
            if (vk == 0x39) { // Caps Lock reports whether it is locked, not the key: every change is one press
                if (!m_remote) return false;
                enqueue({Event::Key, 58, 1});
                enqueue({Event::Key, 58, 0});
                return true;
            }
            return onKey(mac_keys::pcKey(vk), modifierDown(vk, CGEventGetFlags(e)));
        case kCGEventLeftMouseDown: case kCGEventLeftMouseUp: return onButton(272, type == kCGEventLeftMouseDown);
        case kCGEventRightMouseDown: case kCGEventRightMouseUp: return onButton(273, type == kCGEventRightMouseDown);
        case kCGEventOtherMouseDown: case kCGEventOtherMouseUp: {
            const auto n = CGEventGetIntegerValueField(e, kCGMouseEventButtonNumber); // 2 middle, 3 back, 4 forward
            if (n < 2 || n > 4) return m_remote;
            return onButton(quint16(272 + n), type == kCGEventOtherMouseDown);
        }
        case kCGEventMouseMoved: case kCGEventLeftMouseDragged: case kCGEventRightMouseDragged: case kCGEventOtherMouseDragged: {
            if (!m_remote) return false;
            // With the user's pointer speed already applied
            const int dx = int(CGEventGetIntegerValueField(e, kCGMouseEventDeltaX)), dy = int(CGEventGetIntegerValueField(e, kCGMouseEventDeltaY));
            if (dx || dy) enqueue({Event::Move, dx, dy});
            return true;
        }
        case kCGEventScrollWheel: {
            if (!m_remote) return false;
            // In lines, possibly fractional with a trackpad; 120 per line. On a Mac, positive horizontal is left
            m_wheelV += CGEventGetDoubleValueField(e, kCGScrollWheelEventFixedPtDeltaAxis1) * 120;
            m_wheelH -= CGEventGetDoubleValueField(e, kCGScrollWheelEventFixedPtDeltaAxis2) * 120;
            const int v = int(m_wheelV), h = int(m_wheelH);
            m_wheelV -= v;
            m_wheelH -= h;
            if (v || h) enqueue({Event::Wheel, v, h});
            return true;
        }
        default: return m_remote;
        }
    }
    bool onKey(quint16 c, bool pressed)
    {
        if (c == 29) m_leftCtrl = pressed;
        if (c == 97) m_rightCtrl = pressed;
        if (pressed && (c == 29 || c == 97) && m_leftCtrl && m_rightCtrl) { switchNow(!m_remote); return true; }
        if (!pressed) {
            if (!m_keys.remove(c)) return false; // was pressed while here: let macOS see it released
            enqueue({Event::Key, c, 0});
            return true;
        }
        if (!m_remote) return false;
        if (c && !m_keys.contains(c)) { m_keys << c; enqueue({Event::Key, c, 1}); } // key repeat is handled by the other peer
        return true;
    }
    bool onButton(quint16 b, bool pressed)
    {
        if (!pressed) {
            if (!m_buttons.remove(b)) return false;
            enqueue({Event::Button, b, 0});
            return true;
        }
        if (!m_remote) return false;
        m_buttons << b;
        enqueue({Event::Button, b, 1});
        return true;
    }

    QMutex m_mu;
    std::thread m_thread;
    std::atomic<bool> m_quit = false;
    CFMachPortRef m_tap = nullptr;
    QTimer m_watchdog;
    CGPoint m_center{};
    double m_wheelV = 0, m_wheelH = 0;
    bool m_remote = false, m_leftCtrl = false, m_rightCtrl = false, m_posted = false;
    QSet<quint16> m_keys, m_buttons;
    QList<Event> m_queue;
};
}

bool Capture::available() { return true; }
bool Capture::supportsBothCtrl() { return true; }
std::unique_ptr<Capture> Capture::create() { return std::make_unique<MacCapture>(); }

// Named as Qt names them, which is what DisplayWindow and the mirroring side look for.
// Sizes in real pixels; positions scaled as the primary is, since macOS lays them out in points
QList<Monitor> Capture::monitors()
{
    QList<Monitor> l;
    const auto *primary = QGuiApplication::primaryScreen();
    if (!primary) return l;
    const qreal k = primary->devicePixelRatio();
    for (const auto *s : QGuiApplication::screens()) {
        const QRect g = s->geometry();
        const qreal r = s->devicePixelRatio();
        const Monitor m{int(std::lround(g.x() * k)), int(std::lround(g.y() * k)), int(std::lround(g.width() * r)), int(std::lround(g.height() * r)), s->name()};
        if (s == primary) l.prepend(m); else l << m;
    }
    return l.mid(0, Monitor::Max);
}
