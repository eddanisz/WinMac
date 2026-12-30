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
        const Plan p = plan(sizes[i]);
        const auto w = unsigned(p.pixels.width()), h = unsigned(p.pixels.height());
        const bool hiDPI = p.pixels != p.points;
        id<PontellaDisplayDescriptor> desc = [[descriptorClass alloc] init];
        desc.queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        desc.name = [NSString stringWithFormat:@"Pontella-%d", i + 1]; // Session leaves out displays named so when mirroring
        desc.maxPixelsWide = w;
        desc.maxPixelsHigh = h;
        // As the monitor it stands for: a typical 110 dpi one
        desc.sizeInMillimeters = CGSizeMake(sizes[i].width() * 25.4 / 110, sizes[i].height() * 25.4 / 110);
        desc.vendorID = 0x506F;
        desc.productID = 0x6E74;
        // macOS remembers the mode chosen for each display: one per size, so it doesn't bring back another size's
        desc.serialNum = (unsigned(i + 1) << 28) | (unsigned(sizes[i].width()) << 14) | unsigned(sizes[i].height());
        desc.terminationHandler = ^(id, id) {};
        id<PontellaDisplay> display = [[displayClass alloc] initWithDescriptor:desc];
        id<PontellaDisplaySettings> settings = [[settingsClass alloc] init];
        // With hiDPI, each mode is offered at 1x and also at 2x, half as many points: target_mac.cpp picks that one
        settings.hiDPI = hiDPI ? 1 : 0;
        settings.modes = @[[[modeClass alloc] initWithWidth:w height:h refreshRate:60]];
        if (!display || !display.displayID || ![display applySettings:settings]) {
            *error = QObject::tr("macOS did not create the displays.");
            return nullptr; // the ones already made go with r
        }
        [r->d->displays addObject:display];
        r->m_ids << display.displayID;
        r->m_plans << p;
    }
    return r;
}
