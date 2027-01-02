#include "mac_util.h"
#import <AppKit/AppKit.h>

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

std::string frontmostApp()
{
    @autoreleasepool {
        NSString *b = NSWorkspace.sharedWorkspace.frontmostApplication.bundleIdentifier;
        return b ? std::string(b.UTF8String) : std::string();
    }
}
}
