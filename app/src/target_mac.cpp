// macOS using another computer's monitors. For now it only mirrors the displays it already has: macOS offers no public way
// to create new ones (docs/macos.md). Keyboard and mouse are injected as if they came from a device.
// Needs the Screen Recording and Accessibility permissions.
#include "mac_util.h"
#include "shortcuts_mac.h"
#include "target.h"
#include "video_mac.h"
#include <QElapsedTimer>
#include <QHash>
#include <QGuiApplication>
#include <QRectF>
#include <QScreen>
#include <QStyleHints>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <ApplicationServices/ApplicationServices.h>

namespace {
// The display Qt calls by that name. Qt and macOS lay screens out alike, in points from the top-left of the primary
CGDirectDisplayID displayNamed(const QString &name)
{
    CGDirectDisplayID ids[16];
    uint32_t n = 0;
    if (CGGetActiveDisplayList(16, ids, &n) != kCGErrorSuccess) return kCGNullDirectDisplay;
    for (const auto *s : QGuiApplication::screens()) {
        if (s->name() != name) continue;
        for (uint32_t i = 0; i < n; ++i) {
            const CGRect b = CGDisplayBounds(ids[i]);
            if (QRect(int(b.origin.x), int(b.origin.y), int(b.size.width), int(b.size.height)) == s->geometry()) return ids[i];
        }
    }
    return kCGNullDirectDisplay;
}
QRectF boundsOf(CGDirectDisplayID id)
{
    const CGRect b = CGDisplayBounds(id);
    return {b.origin.x, b.origin.y, b.size.width, b.size.height};
}
// Real pixels per point: the picture is in pixels, the pointer moves in points
double scaleOf(CGDirectDisplayID id)
{
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(id);
    if (!m) return 1;
    const double w = double(CGDisplayModeGetPixelWidth(m)), p = double(CGDisplayModeGetWidth(m));
    CGDisplayModeRelease(m);
    return w > 0 && p > 0 ? w / p : 1;
}
CGPoint pointerNow()
{
    CGEventRef e = CGEventCreate(nullptr);
    const CGPoint p = CGEventGetLocation(e);
    CFRelease(e);
    return p;
}
// Key repeat as the user set it, in 15 ms steps
int repeatMs(CFStringRef key, int fallback)
{
    int v = fallback;
    if (CFPropertyListRef p = CFPreferencesCopyAppValue(key, kCFPreferencesAnyApplication)) {
        if (CFGetTypeID(p) == CFNumberGetTypeID()) CFNumberGetValue(CFNumberRef(p), kCFNumberIntType, &v);
        CFRelease(p);
    }
    return std::max(1, v) * 15;
}

class MacTarget : public Target
{
public:
    MacTarget()
    {
        m_source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        if (m_source) CGEventSourceSetLocalEventsSuppressionInterval(m_source, 0); // the owner's own mouse keeps working meanwhile
        m_repeatTimer.setTimerType(Qt::PreciseTimer);
        connect(&m_repeatTimer, &QTimer::timeout, this, [this] {
            m_repeatTimer.setInterval(repeatMs(CFSTR("KeyRepeat"), 2));
            for (const auto &e : m_kb.key(m_lastKey, true, true)) postKey(e);
        });
    }
    ~MacTarget() override
    {
        close();
        if (m_source) CFRelease(m_source);
    }
    bool hasPermission() override { return mac::canRecordScreen(false) && mac::canControl(false); }

    bool open(const QList<Monitor> &l, QString *error) override
    {
        close();
        for (const auto &m : l) if (m.name.isEmpty()) { *error = tr("This Mac can't create new displays yet. Choose Mirror."); return false; }
        const bool record = mac::canRecordScreen(true), control = mac::canControl(true); // both, so macOS asks for both at once
        if (!record || !control) {
            *error = tr("Pontella needs the Screen Recording and Accessibility permissions. Allow them in System Settings, Privacy & Security, then open Pontella again.");
            return false;
        }
        for (const auto &m : l) {
            const auto id = displayNamed(m.name);
            if (id == kCGNullDirectDisplay) { *error = tr("The screen being mirrored was disconnected."); close(); return false; }
            const int n = int(m_slots.size());
            auto s = std::make_unique<Slot>();
            s->id = id;
            s->video = std::make_unique<MacVideo>(id,
                [this, n](bool k, const QByteArray &d) { QMetaObject::invokeMethod(this, [this, n, k, d] { Q_EMIT packet(n, k, d); }, Qt::QueuedConnection); },
                [this](const QString &why) { QMetaObject::invokeMethod(this, [this, why] { Q_EMIT lost(why); }, Qt::QueuedConnection); });
            m_slots.push_back(std::move(s));
        }
        m_awake = mac::keepAwake("Pontella: another computer is using this Mac");
        m_here = false;
        m_pos = pointerNow();
        m_scales.clear();
        return true;
    }
    void close() override
    {
        if (m_slots.empty()) return;
        m_repeatTimer.stop();
        m_keys.clear();
        for (const auto &e : m_kb.releaseAll()) postKey(e);
        for (const auto c : std::exchange(m_buttons, {})) sendButton(c, false);
        m_slots.clear(); // waits for each capture to stop
        m_awake.reset();
        m_here = false;
    }
    void startVideo(int n) override { if (auto *p = slot(n)) p->video->setActive(true); }
    void stopVideo(int n) override { if (auto *p = slot(n)) p->video->setActive(false); }
    void setPaused(int n, bool on) override { if (auto *p = slot(n)) p->video->setPaused(on); }

    void movePointer(int dx, int dy) override
    {
        if (m_slots.empty()) return;
        // Ours keeps fractions of a point. macOS updates its own position a little late: asking it after each move would
        // undo the moves still on their way, and the pointer would crawl. Only after a pause, in case the owner moved it
        if (!m_moved.isValid() || m_moved.elapsed() > 250) m_pos = pointerNow();
        CGDirectDisplayID on = kCGNullDirectDisplay;
        uint32_t count = 0;
        CGGetDisplaysWithPoint(m_pos, 1, &on, &count);
        double k = 1;
        if (count) {
            auto i = m_scales.find(on);
            if (i == m_scales.end()) i = m_scales.insert(on, scaleOf(on));
            k = *i;
        }
        moveTo({m_pos.x + dx / k, m_pos.y + dy / k}, dx, dy);
        m_moved.restart();
    }
    void mouseButton(quint16 c, bool pressed) override
    {
        if (m_slots.empty()) return;
        m_buttons.removeAll(c);
        if (pressed) m_buttons << c;
        sendButton(c, pressed);
    }
    void mouseWheel(int v, int h) override
    {
        if (m_slots.empty()) return;
        // In pixels, so high-resolution wheels and touchpads scroll smoothly: about 40 per step, as three lines on Windows.
        // On a Mac, positive horizontal is left
        m_wheelV += v * 40.0 / 120;
        m_wheelH -= h * 40.0 / 120;
        const auto pv = int32_t(m_wheelV), ph = int32_t(m_wheelH);
        m_wheelV -= pv;
        m_wheelH -= ph;
        if (!pv && !ph) return;
        post(CGEventCreateScrollWheelEvent2(m_source, kCGScrollEventUnitPixel, 2, pv, ph, 0), m_kb.flags());
    }
    void keyEvent(quint16 c, bool pressed) override
    {
        if (m_slots.empty()) return;
        m_keys.removeAll(c);
        if (pressed) m_keys << c;
        for (const auto &e : m_kb.key(c, pressed)) postKey(e);
        // macOS does not auto-repeat keys injected by a program
        static const QList<quint16> noRepeat{29, 97, 42, 54, 56, 100, 125, 126, 58, 69, 70, 99, 119, 113, 163, 164, 165, 166};
        if (pressed && !noRepeat.contains(c)) {
            m_lastKey = c;
            m_repeatTimer.start(repeatMs(CFSTR("InitialKeyRepeat"), 15));
        } else if (pressed || c == m_lastKey) m_repeatTimer.stop();
    }
    void setControl(bool here) override
    {
        if (m_slots.empty() || m_here == here) return;
        m_here = here;
        if (!here) m_repeatTimer.stop();
        // On arrival, and on leaving, to the middle of the first one shown
        const QPointF c = boundsOf(m_slots[0]->id).center();
        moveTo({c.x(), c.y()}, 0, 0);
    }

private:
    struct Slot { CGDirectDisplayID id = kCGNullDirectDisplay; std::unique_ptr<MacVideo> video; };
    Slot *slot(int n) { return n >= 0 && n < int(m_slots.size()) ? m_slots[size_t(n)].get() : nullptr; }

    // Marked as ours, so LocalInput doesn't take it for the owner's own hand
    static void post(CGEventRef e, uint64_t flags)
    {
        if (!e) return;
        CGEventSetFlags(e, CGEventFlags(flags));
        CGEventSetIntegerValueField(e, kCGEventSourceUserData, mac::InjectedTag);
        CGEventPost(kCGHIDEventTap, e);
        CFRelease(e);
    }
    void postKey(const MacKeyEvent &k)
    {
        CGEventRef e = CGEventCreateKeyboardEvent(m_source, CGKeyCode(k.vk), k.down);
        if (e && k.repeat) CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
        post(e, k.flags);
    }
    // Only over the displays being shown: on any other one the pointer would be lost to the peer
    void moveTo(CGPoint q, int dx, int dy)
    {
        QList<QRectF> shown;
        for (const auto &s : m_slots) shown << boundsOf(s->id);
        const QPointF to(q.x, q.y), from(m_pos.x, m_pos.y);
        const auto inside = [&](const QRectF &r, QPointF p) { return QPointF(std::clamp(p.x(), r.left(), r.right() - 1), std::clamp(p.y(), r.top(), r.bottom() - 1)); };
        QPointF p = to;
        if (std::none_of(shown.begin(), shown.end(), [&](const QRectF &r) { return r.contains(to); })) {
            const auto r = std::find_if(shown.begin(), shown.end(), [&](const QRectF &x) { return x.contains(from); });
            p = inside(r != shown.end() ? *r : shown[0], to);
        }
        m_pos = {p.x(), p.y()};
        const CGEventType t = m_buttons.contains(272) ? kCGEventLeftMouseDragged : m_buttons.contains(273) ? kCGEventRightMouseDragged : m_buttons.isEmpty() ? kCGEventMouseMoved : kCGEventOtherMouseDragged;
        const CGMouseButton b = t == kCGEventRightMouseDragged ? kCGMouseButtonRight : t == kCGEventOtherMouseDragged ? CGMouseButton(m_buttons.first() - 272) : kCGMouseButtonLeft;
        CGEventRef e = CGEventCreateMouseEvent(m_source, t, m_pos, b);
        if (!e) return;
        // Games and 3D apps read the movement rather than the position
        CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, dx);
        CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, dy);
        post(e, m_kb.flags());
    }
    void sendButton(quint16 c, bool pressed)
    {
        CGMouseButton b;
        CGEventType t;
        switch (c) {
        case 272: b = kCGMouseButtonLeft; t = pressed ? kCGEventLeftMouseDown : kCGEventLeftMouseUp; break;
        case 273: b = kCGMouseButtonRight; t = pressed ? kCGEventRightMouseDown : kCGEventRightMouseUp; break;
        case 274: case 275: case 276: b = CGMouseButton(c - 272); t = pressed ? kCGEventOtherMouseDown : kCGEventOtherMouseUp; break;
        default: return;
        }
        // Double and triple clicks are counted by whoever sends the clicks
        if (pressed) {
            const QPointF here(m_pos.x, m_pos.y);
            const bool again = c == m_clickButton && m_clickTimer.isValid() && m_clickTimer.elapsed() <= QGuiApplication::styleHints()->mouseDoubleClickInterval() && (here - m_clickPos).manhattanLength() <= 6;
            m_clicks = again ? m_clicks + 1 : 1;
            m_clickButton = c;
            m_clickPos = here;
            m_clickTimer.restart();
        }
        // Where our pointer is: macOS's own position may lag behind the last moves
        if (!m_moved.isValid() || m_moved.elapsed() > 250) m_pos = pointerNow();
        CGEventRef e = CGEventCreateMouseEvent(m_source, t, m_pos, b);
        if (!e) return;
        CGEventSetIntegerValueField(e, kCGMouseEventClickState, m_clicks);
        post(e, m_kb.flags()); // Ctrl+click arrives as Command+click
    }
    CGEventSourceRef m_source = nullptr;
    std::vector<std::unique_ptr<Slot>> m_slots;
    std::shared_ptr<void> m_awake;
    QList<quint16> m_keys, m_buttons;
    MacKeyboard m_kb;
    QHash<CGDirectDisplayID, double> m_scales; // real pixels per point
    QElapsedTimer m_moved;                     // since our last move
    QTimer m_repeatTimer;
    quint16 m_lastKey = 0, m_clickButton = 0;
    CGPoint m_pos{};
    double m_wheelV = 0, m_wheelH = 0;
    QElapsedTimer m_clickTimer;
    QPointF m_clickPos;
    int64_t m_clicks = 1;
    bool m_here = false;
};
}

bool Target::available() { return true; }
std::unique_ptr<Target> Target::create(const QString &) { return std::make_unique<MacTarget>(); }
