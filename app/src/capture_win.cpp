#include "capture.h"
#include "keys_win.h"
#include <QMutex>
#include <QSet>
#include <QTimer>
#include <thread>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
class WinCapture;
WinCapture *g_capture = nullptr; // Windows hooks don't take user data

class WinCapture : public Capture
{
public:
    WinCapture()
    {
        m_watchdog.setInterval(300);
        // When the session is locked or a UAC prompt is up, keys don't arrive: return control
        connect(&m_watchdog, &QTimer::timeout, this, [this] {
            if (HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS)) CloseDesktop(d);
            else switchControl(false);
        });
    }
    ~WinCapture() override { stop(); }

    bool start(const Monitor &p) override
    {
        if (g_capture) return false;
        g_capture = this;
        m_center = {p.x + p.w / 2, p.y + p.h / 2};
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool ok = false;
        // On its own thread: a busy window must not delay the mouse
        m_thread = std::thread([&, this] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            m_tid = GetCurrentThreadId();
            HHOOK kb = SetWindowsHookExW(WH_KEYBOARD_LL, [](int n, WPARAM w, LPARAM l) -> LRESULT { return n >= 0 && g_capture->onKey(*reinterpret_cast<KBDLLHOOKSTRUCT *>(l)) ? 1 : CallNextHookEx(nullptr, n, w, l); }, GetModuleHandleW(nullptr), 0);
            HHOOK mouse = SetWindowsHookExW(WH_MOUSE_LL, [](int n, WPARAM w, LPARAM l) -> LRESULT { return n >= 0 && g_capture->onMouse(w, *reinterpret_cast<MSLLHOOKSTRUCT *>(l)) ? 1 : CallNextHookEx(nullptr, n, w, l); }, GetModuleHandleW(nullptr), 0);
            MSG m;
            PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE); // creates the thread's message queue
            const bool installed = kb && mouse;
            ok = installed;
            SetEvent(ready); // nothing from this function is touched past this point
            while (installed && GetMessageW(&m, nullptr, 0, 0) > 0) {}
            if (kb) UnhookWindowsHookEx(kb);
            if (mouse) UnhookWindowsHookEx(mouse);
        });
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
        if (!ok) { m_thread.join(); g_capture = nullptr; return false; }
        m_watchdog.start();
        return true;
    }
    void stop() override
    {
        if (g_capture != this) return;
        m_watchdog.stop();
        PostThreadMessageW(m_tid, WM_QUIT, 0, 0);
        m_thread.join();
        g_capture = nullptr;
        const QMutexLocker lock(&m_mu);
        m_remote = m_leftCtrl = m_rightCtrl = false;
        m_keys.clear();
        m_buttons.clear();
        m_queue.clear();
    }
    void switchControl(bool remote) override
    {
        const QMutexLocker lock(&m_mu);
        if (g_capture == this) switchNow(remote);
    }
    // Windows only hides the cursor once the mouse moves over the window: nudge it by one pixel
    void hideCursor() override
    {
        const QMutexLocker lock(&m_mu);
        if (!m_remote) return;
        POINT p;
        GetCursorPos(&p);
        SetCursorPos(m_center.x + (p.x == m_center.x), m_center.y);
    }

private:
    struct Event { enum { Move, Button, Wheel, Key, Switch } kind; int a = 0, b = 0; };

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
        } else SetCursorPos(m_center.x, m_center.y);
        enqueue({Event::Switch, remote});
    }
    bool onKey(const KBDLLHOOKSTRUCT &l)
    {
        const QMutexLocker lock(&m_mu);
        if (l.scanCode == 0x21D) return m_remote; // the synthetic Ctrl that Windows adds for AltGr
        const bool pressed = !(l.flags & LLKHF_UP);
        const quint16 c = toEvdev(l.vkCode, l.scanCode & 0xff, l.flags & LLKHF_EXTENDED);
        if (c == 29) m_leftCtrl = pressed;
        if (c == 97) m_rightCtrl = pressed;
        if (pressed && (c == 29 || c == 97) && m_leftCtrl && m_rightCtrl) { switchNow(!m_remote); return true; }
        if (!pressed) {
            if (!m_keys.remove(c)) return false; // was pressed while here: let Windows see it released
            enqueue({Event::Key, c, 0});
            return true;
        }
        if (!m_remote) return false;
        if (c && !m_keys.contains(c)) { m_keys << c; enqueue({Event::Key, c, 1}); } // key repeat is handled by the other peer
        return true;
    }
    bool onMouse(WPARAM w, const MSLLHOOKSTRUCT &l)
    {
        const QMutexLocker lock(&m_mu);
        quint16 b = 0;
        bool pressed = false;
        switch (w) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: b = 272; pressed = w == WM_LBUTTONDOWN; break;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: b = 273; pressed = w == WM_RBUTTONDOWN; break;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: b = 274; pressed = w == WM_MBUTTONDOWN; break;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: b = quint16(274 + HIWORD(l.mouseData)); pressed = w == WM_XBUTTONDOWN; break;
        }
        if (b && !pressed) {
            if (!m_buttons.remove(b)) return false;
            enqueue({Event::Button, b, 0});
            return true;
        }
        if (!m_remote) return false;
        if (b) { m_buttons << b; enqueue({Event::Button, b, 1}); }
        else if (w == WM_MOUSEMOVE) {
            // The cursor stays still; the delta is how far it moved, with the user's pointer speed already applied
            POINT p;
            GetCursorPos(&p);
            if (l.pt.x != p.x || l.pt.y != p.y) enqueue({Event::Move, int(l.pt.x - p.x), int(l.pt.y - p.y)});
        } else if (w == WM_MOUSEWHEEL) enqueue({Event::Wheel, short(HIWORD(l.mouseData)), 0});
        else if (w == WM_MOUSEHWHEEL) enqueue({Event::Wheel, 0, short(HIWORD(l.mouseData))});
        return true;
    }

    QMutex m_mu;
    std::thread m_thread;
    DWORD m_tid = 0;
    QTimer m_watchdog;
    POINT m_center{};
    bool m_remote = false, m_leftCtrl = false, m_rightCtrl = false, m_posted = false;
    QSet<quint16> m_keys, m_buttons;
    QList<Event> m_queue;
};
}

bool Capture::available() { return true; }
bool Capture::supportsBothCtrl() { return true; }
std::unique_ptr<Capture> Capture::create() { return std::make_unique<WinCapture>(); }

QList<Monitor> Capture::monitors()
{
    QList<Monitor> l;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL {
        auto &l = *reinterpret_cast<QList<Monitor> *>(p);
        MONITORINFOEXW i{};
        i.cbSize = sizeof i;
        if (!GetMonitorInfoW(h, &i)) return TRUE;
        const RECT &r = i.rcMonitor;
        DEVMODEW dm{};
        dm.dmSize = sizeof dm;
        // 0 and 1 mean the hardware's default: unknown
        const int hz = EnumDisplaySettingsW(i.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? int(dm.dmDisplayFrequency) : 0;
        const Monitor m{int(r.left), int(r.top), int(r.right - r.left), int(r.bottom - r.top), QString::fromWCharArray(i.szDevice), hz};
        if (i.dwFlags & MONITORINFOF_PRIMARY) l.prepend(m); else l << m;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&l));
    return l.mid(0, Monitor::Max);
}
