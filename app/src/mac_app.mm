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
}
