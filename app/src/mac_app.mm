#include "mac_util.h"
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>

namespace mac {
void showInDock(bool on)
{
    const auto policy = on ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory;
    if (NSApp.activationPolicy != policy) [NSApp setActivationPolicy:policy];
}

void activateApp()
{
    if (@available(macOS 14, *)) [NSApp activate];
    else [NSApp activateIgnoringOtherApps:YES];
}

void postMediaKey(int type, bool down, bool repeat)
{
    @autoreleasepool {
        const NSInteger data1 = (NSInteger(type) << 16) | ((down ? 0xA : 0xB) << 8) | (repeat ? 1 : 0);
        NSEvent *e = [NSEvent otherEventWithType:NSEventTypeSystemDefined location:NSZeroPoint modifierFlags:NSEventModifierFlags(down ? 0xA00 : 0xB00)
                                       timestamp:0 windowNumber:0 context:nil subtype:8 data1:data1 data2:-1];
        CGEventRef c = e.CGEvent;
        if (!c) return;
        CGEventSetIntegerValueField(c, kCGEventSourceUserData, InjectedTag);
        CGEventPost(kCGHIDEventTap, c);
    }
}

bool keyForCharacter(char16_t ch, uint16_t *vk, uint64_t *flags)
{
    TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
    if (!source) return false;
    const auto data = static_cast<CFDataRef>(TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData));
    bool found = false;
    if (data) {
        const auto *layout = reinterpret_cast<const UCKeyboardLayout *>(CFDataGetBytePtr(data));
        // Plain first, then with Shift, Option or both: menus take ⌘ plus whatever types the character
        static const struct { UInt32 carbon; uint64_t cg; } mods[] = {{0, 0}, {shiftKey >> 8, kCGEventFlagMaskShift}, {optionKey >> 8, kCGEventFlagMaskAlternate},
                                                                    {(shiftKey | optionKey) >> 8, kCGEventFlagMaskShift | kCGEventFlagMaskAlternate}};
        for (const auto &m : mods) {
            for (UInt16 k = 0; k < 128 && !found; ++k) {
                UInt32 dead = 0;
                UniChar out[4];
                UniCharCount n = 0;
                if (UCKeyTranslate(layout, k, kUCKeyActionDown, m.carbon, LMGetKbdType(), kUCKeyTranslateNoDeadKeysBit, &dead, 4, &n, out) == noErr && n == 1 && out[0] == ch) {
                    *vk = k;
                    *flags = m.cg;
                    found = true;
                }
            }
            if (found) break;
        }
    }
    CFRelease(source);
    return found;
}

std::string frontmostApp()
{
    @autoreleasepool {
        NSString *b = NSWorkspace.sharedWorkspace.frontmostApplication.bundleIdentifier;
        return b ? std::string(b.UTF8String) : std::string();
    }
}
}
