// CoreGraphics' private virtual displays. The classes are looked up by name rather than linked, so a macOS without them
// gives a clear error instead of a program that won't start. Their methods, as Chromium's tests and DeskPad use them,
// are declared here as protocols so they can't clash with a future public header. Compiled with ARC
#include "virtual_displays_mac.h"
#include <QObject>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

@protocol PontellaDisplayDescriptor <NSObject>
@property(retain, nonatomic) dispatch_queue_t queue;
@property(retain, nonatomic) NSString *name;
@property(nonatomic) unsigned int maxPixelsHigh;
@property(nonatomic) unsigned int maxPixelsWide;
@property(nonatomic) CGSize sizeInMillimeters;
@property(nonatomic) unsigned int serialNum;
@property(nonatomic) unsigned int productID;
@property(nonatomic) unsigned int vendorID;
@property(copy, nonatomic) void (^terminationHandler)(id, id);
@end

@protocol PontellaDisplayMode <NSObject>
- (instancetype)initWithWidth:(unsigned int)width height:(unsigned int)height refreshRate:(double)refreshRate;
@end

@protocol PontellaDisplaySettings <NSObject>
@property(retain, nonatomic) NSArray *modes;
@property(nonatomic) unsigned int hiDPI;
@end

@protocol PontellaDisplay <NSObject>
@property(readonly, nonatomic) unsigned int displayID;
- (instancetype)initWithDescriptor:(id)descriptor;
- (BOOL)applySettings:(id)settings;
@end

struct MacVirtualDisplays::Impl {
    NSMutableArray *displays = [NSMutableArray array]; // releasing one removes it
};

MacVirtualDisplays::MacVirtualDisplays() : d(std::make_unique<Impl>()) {}
MacVirtualDisplays::~MacVirtualDisplays() = default;

std::unique_ptr<MacVirtualDisplays> MacVirtualDisplays::create(const QList<QSize> &sizes, QString *error)
{
    Class descriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor"), modeClass = NSClassFromString(@"CGVirtualDisplayMode");
    Class settingsClass = NSClassFromString(@"CGVirtualDisplaySettings"), displayClass = NSClassFromString(@"CGVirtualDisplay");
    if (!descriptorClass || !modeClass || !settingsClass || !displayClass) {
        *error = QObject::tr("This version of macOS doesn't let Pontella create displays. Choose Mirror.");
        return nullptr;
    }
    std::unique_ptr<MacVirtualDisplays> r(new MacVirtualDisplays);
    for (int i = 0; i < sizes.size(); ++i) {
        const auto w = unsigned(sizes[i].width()), h = unsigned(sizes[i].height());
        id<PontellaDisplayDescriptor> desc = [[descriptorClass alloc] init];
        desc.queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        desc.name = [NSString stringWithFormat:@"Pontella-%d", i + 1]; // Session leaves out displays named so when mirroring
        desc.maxPixelsWide = w;
        desc.maxPixelsHigh = h;
        desc.sizeInMillimeters = CGSizeMake(w * 25.4 / 110, h * 25.4 / 110); // as a typical 110 dpi monitor, so macOS doesn't scale it
        desc.vendorID = 0x506F;
        desc.productID = 0x6E74;
        desc.serialNum = unsigned(i + 1);
        desc.terminationHandler = ^(id, id) {};
        id<PontellaDisplay> display = [[displayClass alloc] initWithDescriptor:desc];
        id<PontellaDisplaySettings> settings = [[settingsClass alloc] init];
        settings.hiDPI = 0;
        settings.modes = @[[[modeClass alloc] initWithWidth:w height:h refreshRate:60]];
        if (!display || !display.displayID || ![display applySettings:settings]) {
            *error = QObject::tr("macOS did not create the displays.");
            return nullptr; // the ones already made go with r
        }
        [r->d->displays addObject:display];
        r->m_ids << display.displayID;
    }
    return r;
}
