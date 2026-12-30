#include "mac_util.h"
#include <ApplicationServices/ApplicationServices.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

bool mac::canControl(bool ask)
{
    if (!ask) return AXIsProcessTrusted();
    const void *k[] = {kAXTrustedCheckOptionPrompt}, *v[] = {kCFBooleanTrue};
    CFDictionaryRef o = CFDictionaryCreate(nullptr, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const bool r = AXIsProcessTrustedWithOptions(o);
    CFRelease(o);
    return r;
}

bool mac::canListen(bool ask) { return CGPreflightListenEventAccess() || (ask && CGRequestListenEventAccess()); }

bool mac::canRecordScreen(bool ask) { return CGPreflightScreenCaptureAccess() || (ask && CGRequestScreenCaptureAccess()); }

std::shared_ptr<void> mac::keepAwake(const char *why)
{
    CFStringRef reason = CFStringCreateWithCString(nullptr, why, kCFStringEncodingUTF8);
    IOPMAssertionID id = kIOPMNullAssertionID;
    const IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep, kIOPMAssertionLevelOn, reason, &id);
    CFRelease(reason);
    if (r != kIOReturnSuccess) return nullptr;
    return std::shared_ptr<void>(nullptr, [id](void *) { IOPMAssertionRelease(id); });
}
