#pragma once
// New displays for macOS, for Extend and for Mirror and extend. Through CGVirtualDisplay: private, but what DeskPad and
// BetterDisplay use, with no driver to install. A macOS update could change it: if it goes missing, create() says so.
// Plain C++ on purpose: the Objective-C stays in virtual_displays_mac.mm
#include <QList>
#include <QSize>
#include <QString>
#include <cstdint>
#include <memory>

class MacVirtualDisplays
{
public:
    // One per size, its pixels shown one to one. Null, with the reason, if macOS doesn't allow it.
    // They take a moment to come online: until then they aren't in the active display list
    static std::unique_ptr<MacVirtualDisplays> create(const QList<QSize> &sizes, QString *error);
    ~MacVirtualDisplays(); // and they disappear
    QList<uint32_t> ids() const { return m_ids; } // CGDirectDisplayID, in the order asked
    struct Impl;
private:
    MacVirtualDisplays();
    QList<uint32_t> m_ids;
    std::unique_ptr<Impl> d;
};
