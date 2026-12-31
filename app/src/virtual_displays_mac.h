#pragma once
// New displays for macOS, for Extend and for Mirror and extend. Through CGVirtualDisplay: private, but what DeskPad and
// BetterDisplay use, with no driver to install. A macOS update could change it: if it goes missing, create() says so.
// Plain C++ on purpose: the Objective-C stays in virtual_displays_mac.mm
#include <QList>
#include <QSize>
#include <QString>
#include <algorithm>
#include <cstdint>
#include <memory>

class MacVirtualDisplays
{
public:
    // One per size, refreshing as often as the monitor it stands for (hz, 0 if unknown). Null, with the reason, if
    // macOS doesn't allow it. They take a moment to come online: until then they aren't in the active display list
    static std::unique_ptr<MacVirtualDisplays> create(const QList<QSize> &sizes, const QList<int> &hz, QString *error);
    ~MacVirtualDisplays(); // and they disappear
    // Where it fits, macOS draws each at twice the size asked (HiDPI) and the capture scales it down to that size: text
    // as sharp as on a Retina screen, laid out as on the monitor. macOS chooses 2x by itself, from the pixel density.
    // A 4K one is drawn as 2560x1440 at 2x, as macOS's own default for 4K. The rest at 1x
    struct Plan { QSize points, pixels; };
    static Plan plan(QSize asked)
    {
        // macOS's limits for a virtual display
        const auto fits = [](QSize s) { return s.width() <= 8192 && s.height() <= 8192 && qint64(s.width()) * s.height() <= 16777216; };
        if (fits(asked * 2)) return {asked, asked * 2};
        if (asked.width() >= 3000) {
            const QSize points(asked.width() * 2 / 3 & ~1, asked.height() * 2 / 3 & ~1);
            if (fits(points * 2)) return {points, points * 2};
        }
        return {asked, asked};
    }
    // As often as the monitor refreshes, up to 120 Hz: what the capture can take. 60 if unknown.
    // PONTELLA_HZ caps it, to compare
    static int rate(int hz, int cap = 0)
    {
        const int r = hz > 0 ? std::clamp(hz, 30, 120) : 60;
        return cap > 0 ? std::min(r, std::max(cap, 30)) : r;
    }
    QList<uint32_t> ids() const { return m_ids; } // CGDirectDisplayID, in the order asked
    QList<Plan> plans() const { return m_plans; }
    // If macOS chose 1x after all, its points would be twice too many: that one again, at 1x. Its id changes
    bool redoAt1x(int i);
    struct Impl;
private:
    MacVirtualDisplays();
    QList<uint32_t> m_ids;
    QList<Plan> m_plans;
    QList<QSize> m_sizes; // as asked
    QList<int> m_rates;
    std::unique_ptr<Impl> d;
};
