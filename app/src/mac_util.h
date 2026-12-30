#pragma once
// What the macOS parts share: system permissions and keeping the Mac awake
#include <memory>

namespace mac {
// Accessibility: needed to take over the keyboard and mouse, and to move them for the peer.
// With "ask", macOS shows its own prompt the first time; the user grants it in System Settings
bool canControl(bool ask);
// Input Monitoring: needed to notice the owner using their own keyboard and mouse
bool canListen(bool ask);
// Screen Recording: needed to send what a display shows. macOS usually applies it only after reopening the app
bool canRecordScreen(bool ask);
// While the returned object is held, the Mac won't sleep, nor will its displays
std::shared_ptr<void> keepAwake(const char *why);
}
