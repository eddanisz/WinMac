#pragma once
// What the macOS parts share: system permissions and keeping the Mac awake
#include <cstdint>
#include <memory>
#include <string>

namespace mac {
// Accessibility: needed to take over the keyboard and mouse, and to move them for the peer.
// With "ask", macOS shows its own prompt the first time; the user grants it in System Settings
bool canControl(bool ask);
// Input Monitoring: needed to notice the owner using their own keyboard and mouse
bool canListen(bool ask);
// Screen Recording: needed to send what a display shows. macOS usually applies it only after reopening the app
bool canRecordScreen(bool ask);
// Put in kCGEventSourceUserData of every event Pontella injects, to tell them from the owner's own ("Pont")
constexpr int64_t InjectedTag = 0x506f6e74;
// Grows each time anything is copied, by any app
long pasteboardChangeCount();
// In the Dock and Cmd+Tab only while the window is open; the menu bar icon stays
void showInDock(bool on);
// Bring Pontella to the front, as when its window is shown from the menu bar icon
void activateApp();
// A media key (volume, playback, brightness) as the Mac's own keys send it: an NX_KEYTYPE value
void postMediaKey(int type, bool down, bool repeat);
// The key and modifiers (Shift, Option, as CGEventFlags) that type this character in the current keyboard layout
bool keyForCharacter(char16_t ch, uint16_t *vk, uint64_t *flags);
// The bundle identifier of the app in front, empty if none
std::string frontmostApp();
// While the returned object is held, the Mac won't sleep, nor will its displays
std::shared_ptr<void> keepAwake(const char *why);
}
