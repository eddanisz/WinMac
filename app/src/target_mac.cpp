// macOS using another computer's monitors. New ones come from virtual_displays_mac.*; here we arrange them, send their
// video and the video of mirrored ones, and drive keyboard and mouse as if they came from a device.
// Needs the Screen Recording and Accessibility permissions.
#include "layout.h"
#include "mac_util.h"
#include "shortcuts_mac.h"
#include "target.h"
#include "video_mac.h"
#include "virtual_displays_mac.h"
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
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
QList<CGDirectDisplayID> activeDisplays()
{
    CGDirectDisplayID ids[32];
    uint32_t n = 0;
    if (CGGetActiveDisplayList(32, ids, &n) != kCGErrorSuccess) return {};
    return QList<CGDirectDisplayID>(ids, ids + n);
}
QRect rectOf(CGDirectDisplayID id) { return boundsOf(id).toRect(); }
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
    explicit MacTarget(const QString &dir) : m_layouts(dir)
    {
        m_arrangeTimer.setInterval(250);
        connect(&m_arrangeTimer, &QTimer::timeout, this, [this] { arrange(); });
        m_source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        if (m_source) CGEventSourceSetLocalEventsSuppressionInterval(m_source, 0); // the owner's own mouse keeps working meanwhile
        m_repeatTimer.setTimerType(Qt::PreciseTimer);
        connect(&m_repeatTimer, &QTimer::timeout, this, [this] {
            m_repeatTimer.setInterval(repeatMs(CFSTR("KeyRepeat"), 2));
            if (const int media = macMediaKey(m_lastKey); media >= 0) { mac::postMediaKey(media, true, true); return; }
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
        const bool record = mac::canRecordScreen(true), control = mac::canControl(true); // both, so macOS asks for both at once
        if (!record || !control) {
            *error = tr("Pontella needs the Screen Recording and Accessibility permissions. Allow them in System Settings, Privacy & Security, then open Pontella again.");
            return false;
        }
        // Mirrors go first (Session sends them so); the rest are created
        QList<QSize> sizes;
        QList<int> rates;
        for (const auto &m : l) {
            auto s = std::make_unique<Slot>();
            s->mon = m;
            if (m.name.isEmpty()) { sizes << QSize(m.w, m.h); rates << m.hz; }
            else if ((s->id = displayNamed(m.name)) == kCGNullDirectDisplay) { *error = tr("The screen being mirrored was disconnected."); m_slots.clear(); return false; }
            m_slots.push_back(std::move(s));
        }
        m_mirrorCount = l.size() - sizes.size();
        if (!sizes.isEmpty()) {
            m_virtuals = MacVirtualDisplays::create(sizes, rates, error);
            if (!m_virtuals) { m_slots.clear(); return false; }
            for (qsizetype i = 0; i < sizes.size(); ++i) m_slots[size_t(m_mirrorCount + i)]->id = m_virtuals->ids()[i];
        }
        m_awake = mac::keepAwake("Pontella: another computer is using this Mac");
        m_here = false;
        m_pos = pointerNow();
        m_scales.clear();
        m_arranged = false;
        m_attempts = 0;
        m_arrangeTimer.start();
        return true;
    }
    void close() override
    {
        if (m_slots.empty()) return;
        if (std::exchange(m_here, false)) centerPointer(); // to a display that stays
        saveLayout();
        m_arrangeTimer.stop();
        m_repeatTimer.stop();
        m_keys.clear();
        for (const auto &e : m_kb.releaseAll()) postKey(e);
        for (const auto c : std::exchange(m_buttons, {})) sendButton(c, false);
        m_slots.clear(); // waits for each capture to stop
        m_virtuals.reset();
        m_awake.reset();
        m_here = false;
    }
    void startVideo(int n) override { if (auto *p = slot(n)) { p->active = true; if (p->video) p->video->setActive(true); } }
    void stopVideo(int n) override { if (auto *p = slot(n)) { p->active = false; if (p->video) p->video->setActive(false); } }
    void setPaused(int n, bool on) override { if (auto *p = slot(n); p && p->video) p->video->setPaused(on); }

    void movePointer(int dx, int dy) override
    {
        if (!m_arranged) return;
        // Ours keeps fractions of a point. macOS updates its own position a little late: asking it after each move would
        // undo the moves still on their way, and the pointer would crawl. Only after a pause, in case the owner moved it
        if (!m_moved.isValid() || m_moved.elapsed() > 250) m_pos = pointerNow();
        CGDirectDisplayID on = kCGNullDirectDisplay;
        uint32_t count = 0;
        CGGetDisplaysWithPoint(m_pos, 1, &on, &count);
        double k = 1;
        if (count && isVirtual(on)) k = pictureScale(on); // cheap, and its mode may still change
        else if (count) {
            auto i = m_scales.find(on);
            if (i == m_scales.end()) i = m_scales.insert(on, pictureScale(on));
            k = *i;
        }
        moveTo({m_pos.x + dx / k, m_pos.y + dy / k}, dx, dy);
        m_moved.restart();
    }
    void mouseButton(quint16 c, bool pressed) override
    {
        if (m_slots.empty()) return;
        // Back and forward: where the app in front ignores those buttons, as ⌘[ and ⌘]. Decided on pressing, for both
        if (c == 275 || c == 276) {
            bool &byKeys = m_navByKeys[c - 275];
            if (pressed) {
                const std::string app = mac::frontmostApp();
                byKeys = macNavigatesWithKeys(app);
                qInfo("%s in %s: as %s", c == 276 ? "forward" : "back", app.empty() ? "no app" : app.c_str(),
                      byKeys ? (c == 276 ? "Command+]" : "Command+[") : "a mouse button");
            }
            if (byKeys) {
                if (pressed) postNavigation(c == 276);
                return;
            }
        }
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
        // Volume, playback and brightness, as the Mac's own media keys; held volume keeps changing
        if (const int media = macMediaKey(c); media >= 0) {
            mac::postMediaKey(media, pressed, false);
            if (pressed && macMediaKeyRepeats(media)) {
                m_lastKey = c;
                m_repeatTimer.start(repeatMs(CFSTR("InitialKeyRepeat"), 15));
            } else if (pressed || c == m_lastKey) m_repeatTimer.stop();
            return;
        }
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
        centerPointer();
    }

private:
    struct Slot { Monitor mon; CGDirectDisplayID id = kCGNullDirectDisplay; std::unique_ptr<MacVideo> video; bool active = false; };
    Slot *slot(int n) { return n >= 0 && n < int(m_slots.size()) ? m_slots[size_t(n)].get() : nullptr; }
    QString layoutSig() const { QList<Monitor> l; for (const auto &p : m_slots) l << p->mon; return Layouts::signature(l); }
    bool isVirtual(CGDirectDisplayID id) const { return m_virtuals && m_virtuals->ids().contains(id); }

    // On arrival, to the middle of the peer's first monitor; on leaving, to a local one where it's visible
    void centerPointer()
    {
        if (!m_arranged) return;
        const QPointF c = boundsOf(m_here || m_mirrorCount ? m_slots[0]->id : CGMainDisplayID()).center();
        m_pos = {c.x(), c.y()};
        moveTo(m_pos, 0, 0);
    }

    // Pixels of the picture per point: the peer moves the pointer in pixels of the picture
    double pictureScale(CGDirectDisplayID id) const
    {
        for (const auto &p : m_slots) if (p->id == id && p->mon.name.isEmpty()) return boundsOf(id).width() > 0 ? p->mon.w / boundsOf(id).width() : 1;
        return scaleOf(id); // captured in its real pixels
    }

    // As arranged on the desk, to the right of local ones aligned with the bottom edge; or where the user left them.
    // macOS positions displays in points, as many as the peer's pixels unless a 4K one is drawn as 2560x1440
    void arrange()
    {
        if (!m_virtuals) { onArranged(); return; }
        const auto now = activeDisplays();
        for (const auto id : m_virtuals->ids()) if (!now.contains(id)) {
            if (++m_attempts > 120) { m_arrangeTimer.stop(); Q_EMIT lost(tr("macOS did not create the displays.")); }
            return;
        }
        // macOS chooses 2x from the pixel density; should it choose 1x, the display would have twice the points
        // planned and things would look half their size: then that one again, at 1x
        auto plans = m_virtuals->plans();
        for (qsizetype j = 0; j < plans.size(); ++j) {
            const auto id = m_virtuals->ids()[j];
            const int w = int(boundsOf(id).width());
            if (w == plans[j].points.width()) continue;
            if (plans[j].points != plans[j].pixels && w == plans[j].pixels.width()) {
                qWarning("displays: macOS drew %u at 1x; creating it again at 1x", id);
                if (!m_virtuals->redoAt1x(int(j))) { m_arrangeTimer.stop(); Q_EMIT lost(tr("macOS did not create the displays.")); return; }
                m_slots[size_t(m_mirrorCount + j)]->id = m_virtuals->ids()[j];
            }
            if (++m_attempts > 120) { m_arrangeTimer.stop(); Q_EMIT lost(tr("macOS did not create the displays.")); }
            return; // its mode isn't settled yet
        }
        for (qsizetype j = 0; j < plans.size(); ++j) {
            const auto id = m_virtuals->ids()[j];
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
            const double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
            if (mode) CGDisplayModeRelease(mode);
            qInfo("displays: %u is %dx%d points drawn at %dx%d, %.0f Hz (the monitor: %d Hz)", id, plans[j].points.width(), plans[j].points.height(),
                  plans[j].pixels.width(), plans[j].pixels.height(), hz, m_slots[size_t(m_mirrorCount + j)]->mon.hz);
        }
        QRect localBounds, peerBounds;
        QList<QRect> allLocal;
        for (const auto id : now) if (!isVirtual(id)) { allLocal << rectOf(id); localBounds |= rectOf(id); }
        QList<Monitor> requested; // in points
        for (size_t i = 0; i < m_slots.size(); ++i) {
            auto m = m_slots[i]->mon;
            if (i >= size_t(m_mirrorCount)) {
                const QSize pt = plans[qsizetype(i) - m_mirrorCount].points;
                m.x = m.x * pt.width() / std::max(1, m.w);
                m.y = m.y * pt.height() / std::max(1, m.h);
                m.w = pt.width();
                m.h = pt.height();
            }
            peerBounds |= QRect(m.x, m.y, m.w, m.h);
            requested << m;
        }
        const auto beside = m_mirrorCount ? Layouts::placeBeside(requested, rectOf(m_slots[0]->id), allLocal) : QList<QPoint>();
        const auto saved = m_layouts.get(layoutSig());
        CGDisplayConfigRef c = nullptr;
        if (CGBeginDisplayConfiguration(&c) != kCGErrorSuccess) { retryArrange(); return; }
        for (size_t i = size_t(m_mirrorCount); i < m_slots.size(); ++i) {
            const auto &m = requested[qsizetype(i)];
            const auto q = saved[QString::number(i)].toObject();
            // With the lid closed there may be none of this Mac's own: then as the peer has them
            const QPoint p = !q.isEmpty() ? QPoint(q["x"].toInt(), q["y"].toInt())
                : m_mirrorCount ? beside[qsizetype(i) - m_mirrorCount]
                : localBounds.isEmpty() ? QPoint(m.x - peerBounds.left(), m.y - peerBounds.top())
                : QPoint(localBounds.right() + 1 + m.x - peerBounds.left(), localBounds.bottom() + 1 - requested[0].h + m.y);
            CGConfigureDisplayOrigin(c, m_slots[i]->id, p.x(), p.y());
        }
        if (CGCompleteDisplayConfiguration(c, kCGConfigureForSession) != kCGErrorSuccess) { retryArrange(); return; }
        onArranged();
    }
    void retryArrange() { if (++m_attempts > 120) { m_arrangeTimer.stop(); Q_EMIT lost(tr("macOS won't let the displays be arranged.")); } }
    void onArranged()
    {
        m_arrangeTimer.stop();
        m_arranged = true;
        m_scales.clear();
        for (size_t i = 0; i < m_slots.size(); ++i) {
            auto &p = *m_slots[i];
            p.video = std::make_unique<MacVideo>(p.id, p.mon.name.isEmpty() ? QSize(p.mon.w, p.mon.h) : QSize(),
                [this, n = int(i)](bool k, const QByteArray &d) { QMetaObject::invokeMethod(this, [this, n, k, d] { Q_EMIT packet(n, k, d); }, Qt::QueuedConnection); },
                [this](const QString &why) { QMetaObject::invokeMethod(this, [this, why] { Q_EMIT lost(why); }, Qt::QueuedConnection); });
            if (p.active) p.video->setActive(true);
        }
        centerPointer();
    }
    void saveLayout()
    {
        if (!std::exchange(m_arranged, false) || !m_virtuals) return;
        QJsonObject o;
        const auto now = activeDisplays();
        for (size_t i = size_t(m_mirrorCount); i < m_slots.size(); ++i) if (now.contains(m_slots[i]->id)) {
            const auto r = rectOf(m_slots[i]->id);
            o[QString::number(i)] = QJsonObject{{"x", r.x()}, {"y", r.y()}};
        }
        if (o.size() == qsizetype(m_slots.size()) - m_mirrorCount) m_layouts.save(layoutSig(), o);
    }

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
    // When mirroring, only over the displays being shown: on any other one the pointer would be lost to the peer.
    // Otherwise over all of them, as the owner's own mouse
    void moveTo(CGPoint q, int dx, int dy)
    {
        QList<QRectF> shown;
        if (m_mirrorCount) for (const auto &s : m_slots) shown << boundsOf(s->id);
        else for (const auto id : activeDisplays()) shown << boundsOf(id);
        if (shown.isEmpty()) return;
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
    // ⌘[ or ⌘]: Command alone on the key where the bracket is on a US layout, as Apple's apps place those shortcuts
    // on layouts that type the bracket with Option (Spanish, German…). The event also carries the bracket itself,
    // for apps that match the character instead
    void postNavigation(bool forward)
    {
        const UniChar ch = forward ? u']' : u'[';
        for (const bool down : {true, false}) {
            CGEventRef e = CGEventCreateKeyboardEvent(m_source, CGKeyCode(forward ? 0x1E : 0x21), down);
            if (e) CGEventKeyboardSetUnicodeString(e, 1, &ch);
            post(e, kCGEventFlagMaskCommand);
        }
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
    const Layouts m_layouts;
    CGEventSourceRef m_source = nullptr;
    std::unique_ptr<MacVirtualDisplays> m_virtuals;
    std::vector<std::unique_ptr<Slot>> m_slots;
    std::shared_ptr<void> m_awake;
    QList<quint16> m_keys, m_buttons;
    bool m_navByKeys[2] = {}; // whether back and forward, when pressed, went as keys
    MacKeyboard m_kb;
    QHash<CGDirectDisplayID, double> m_scales; // real pixels per point
    QElapsedTimer m_moved;                     // since our last move
    QTimer m_arrangeTimer, m_repeatTimer;
    qsizetype m_mirrorCount = 0; // how many are mirrors; they go first
    int m_attempts = 0;
    quint16 m_lastKey = 0, m_clickButton = 0;
    CGPoint m_pos{};
    double m_wheelV = 0, m_wheelH = 0;
    QElapsedTimer m_clickTimer;
    QPointF m_clickPos;
    int64_t m_clicks = 1;
    bool m_here = false, m_arranged = false;
};
}

bool Target::available() { return true; }
std::unique_ptr<Target> Target::create(const QString &dir) { return std::make_unique<MacTarget>(dir); }
