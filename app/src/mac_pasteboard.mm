// The one thing about the clipboard that needs Objective-C
#include "mac_util.h"
#import <AppKit/AppKit.h>

long mac::pasteboardChangeCount() { return long(NSPasteboard.generalPasteboard.changeCount); }
