#pragma once
// How a PC keyboard drives a Mac: with Windows habits. Ctrl acts as Command, the Windows key as Control and Alt as Option,
// so Ctrl+C copies and Ctrl+click adds to a selection. The usual Windows shortcuts for apps and desktops do the Mac's equivalent:
// Alt+Tab switches apps, Win+Tab opens Mission Control, Ctrl+Win+arrows change Space, Win+D shows the desktop.
// Plain C++ so it can be tested on any system: values are those of CGEventFlags and Carbon's virtual key codes.
#include "keys_mac.h"
#include <cstdint>
#include <map>
#include <set>
#include <string_view>
#include <vector>

namespace mac_keys {
enum : uint64_t {
    Shift = 0x20000, Control = 0x40000, Option = 0x80000, Command = 0x100000, NumericPad = 0x200000, Fn = 0x800000,
    // With the left and right bits (NX_DEVICE*KEYMASK), to take a modifier out entirely
    AnyControl = Control | 0x1 | 0x2000, AnyOption = Option | 0x20 | 0x40, AnyCommand = Command | 0x8 | 0x10,
};
inline uint64_t modifierFlags(int vk)
{
    switch (vk) {
    case 0x38: return Shift | 0x2;
    case 0x3C: return Shift | 0x4;
    case 0x3B: return Control | 0x1;
    case 0x3E: return Control | 0x2000;
    case 0x3A: return Option | 0x20;
    case 0x3D: return Option | 0x40;
    case 0x37: return Command | 0x8;
    case 0x36: return Command | 0x10;
    }
    return 0;
}
// What a real keyboard adds to some keys; system shortcuts and a few apps look at it
inline uint64_t keyFlags(int vk)
{
    if (vk >= 0x7B && vk <= 0x7E) return NumericPad | Fn; // arrows
    if (vk == 0x41 || vk == 0x43 || vk == 0x45 || vk == 0x47 || vk == 0x4B || vk == 0x4C || vk == 0x4E || (vk >= 0x51 && vk <= 0x5C && vk != 0x5A)) return NumericPad;
    switch (vk) {
    case 0x72: case 0x73: case 0x74: case 0x75: case 0x77: case 0x79: // Help, Home, Page Up, Delete, End, Page Down
    case 0x7A: case 0x78: case 0x63: case 0x76: case 0x60: case 0x61: case 0x62: case 0x64: case 0x65: case 0x6D: case 0x67: case 0x6F: // F1 to F12
    case 0x69: case 0x6B: case 0x71: case 0x6A: case 0x40: case 0x4F: case 0x50: case 0x5A: return Fn;
    }
    return 0;
}
// PC key to Mac key: modifiers by habit, everything else by position. -1 if a Mac has no such key
inline int macKey(uint16_t evdev)
{
    switch (evdev) {
    case 29: return 0x37;  // left Ctrl: left Command
    case 97: return 0x36;  // right Ctrl: right Command
    case 125: return 0x3B; // left Windows: left Control
    case 126: return 0x3E; // right Windows: right Control
    }
    return macFromEvdev(evdev);
}
// The other way, for a Mac lending its keyboard: Command acts as Ctrl and Control as the Windows key. 0 if no such key
inline uint16_t pcKey(uint16_t vk)
{
    switch (vk) {
    case 0x37: return 29;
    case 0x36: return 97;
    case 0x3B: return 125;
    case 0x3E: return 126;
    }
    return macToEvdev(vk);
}
}

// Media keys don't exist as keys on a Mac: they go as system events, with these NX_KEYTYPE values. -1 for any other key
inline int macMediaKey(uint16_t evdev)
{
    switch (evdev) {
    case 113: return 7;  // mute
    case 114: return 1;  // volume down
    case 115: return 0;  // volume up
    case 163: return 17; // next track
    case 164: return 16; // play/pause
    case 165: return 18; // previous track
    case 224: return 3;  // brightness down
    case 225: return 2;  // brightness up
    }
    return -1;
}
inline bool macMediaKeyRepeats(int type) { return type <= 3; } // volume and brightness, while held

// Apps that ignore a mouse's back and forward buttons, but go back and forward with ⌘[ and ⌘]. The rest (Chrome,
// Firefox, VS Code...) take the buttons as they are, and there ⌘[ may mean something else
inline bool macNavigatesWithKeys(std::string_view bundleId)
{
    for (const std::string_view a : {"com.apple.Safari", "com.apple.SafariTechnologyPreview", "com.apple.finder", "com.apple.systempreferences", "com.apple.AppStore", "com.apple.Music"})
        if (bundleId == a) return true;
    return false;
}

struct MacKeyEvent {
    int vk;
    bool down;
    uint64_t flags; // the whole set, as the event must carry it: macOS takes modifiers from each event, not from earlier keys
    bool repeat = false;
    bool operator==(const MacKeyEvent &) const = default;
};

// Turns the peer's keys (evdev) into what to post on the Mac
class MacKeyboard
{
public:
    std::vector<MacKeyEvent> key(uint16_t c, bool down, bool repeat = false)
    {
        using namespace mac_keys;
        std::vector<MacKeyEvent> out;
        if (!down) {
            m_down.erase(c);
            const auto i = m_sent.find(c);
            if (i == m_sent.end()) return out;
            const Sent s = i->second;
            m_sent.erase(i);
            if (c == 56) m_switcher = false; // releasing Alt picks the app: it was sent as Command meanwhile
            if (s.vk >= 0) send(out, s.vk, false, s.remove);
            return out;
        }
        if (repeat) {
            const auto i = m_sent.find(c);
            if (i != m_sent.end() && i->second.vk >= 0 && !modifierFlags(i->second.vk)) send(out, i->second.vk, true, i->second.remove, true);
            return out;
        }
        if (m_sent.count(c)) return out; // already down
        m_down.insert(c);
        const bool ctrl = held(29) || held(97), win = held(125) || held(126), alt = held(56);
        Sent s{macKey(c), 0};
        if (c == 15 && alt && !ctrl && !win) {
            // Alt+Tab: the app switcher stays open while Command is held. Option, sent for Alt, would change what it does
            if (!m_switcher) {
                m_switcher = true;
                if (m_mods.count(0x3A)) send(out, 0x3A, false);
                send(out, 0x37, true);
                m_sent[56] = {0x37, 0};
            }
        } else if (c == 15 && win && !ctrl && !alt) s = {0x7E, 0};                  // Win+Tab: Mission Control, Control+Up
        else if ((c == 105 || c == 106) && win && ctrl) s.remove = AnyCommand;       // Ctrl+Win+arrows: Control+arrows changes Space
        else if (c == 32 && win && !ctrl && !alt) s = {0x67, AnyControl};            // Win+D: F11 shows the desktop
        m_sent[c] = s; // even without a Mac key, so its release is swallowed too
        if (s.vk >= 0) send(out, s.vk, true, s.remove);
        return out;
    }
    // Lets go of everything, keys first and modifiers last
    std::vector<MacKeyEvent> releaseAll()
    {
        std::vector<MacKeyEvent> out;
        for (const bool modifiers : {false, true}) {
            std::vector<uint16_t> l;
            for (const auto &[c, s] : m_sent) if (bool(mac_keys::modifierFlags(s.vk)) == modifiers) l.push_back(c);
            for (const auto c : l) for (const auto &e : key(c, false)) out.push_back(e);
        }
        m_down.clear();
        return out;
    }
    // For mouse events: Ctrl+click is Command+click
    uint64_t flags() const
    {
        uint64_t f = 0;
        for (const int vk : m_mods) f |= mac_keys::modifierFlags(vk);
        return f;
    }

private:
    struct Sent { int vk; uint64_t remove; };
    bool held(uint16_t c) const { return m_down.count(c); }
    void send(std::vector<MacKeyEvent> &out, int vk, bool down, uint64_t remove = 0, bool repeat = false)
    {
        if (mac_keys::modifierFlags(vk)) { if (down) m_mods.insert(vk); else m_mods.erase(vk); }
        out.push_back({vk, down, (flags() & ~remove) | mac_keys::keyFlags(vk), repeat});
    }
    std::set<uint16_t> m_down;       // what the peer holds
    std::map<uint16_t, Sent> m_sent; // and what each of those was sent as
    std::set<int> m_mods;            // Mac modifiers down
    bool m_switcher = false;         // Alt+Tab under way
};
