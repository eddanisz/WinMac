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

// One display, drawn as planned. Null if macOS refuses it
static id makeDisplay(int i, QSize asked, MacVirtualDisplays::Plan p, int hz)
{
    Class descriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor"), modeClass = NSClassFromString(@"CGVirtualDisplayMode");
    Class settingsClass = NSClassFromString(@"CGVirtualDisplaySettings"), displayClass = NSClassFromString(@"CGVirtualDisplay");
    const bool hiDPI = p.pixels != p.points;
    id<PontellaDisplayDescriptor> desc = [[descriptorClass alloc] init];
    desc.queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    desc.name = [NSString stringWithFormat:@"Pontella-%d", i + 1]; // Session leaves out displays named so when mirroring
    desc.maxPixelsWide = unsigned(p.pixels.width());
    desc.maxPixelsHigh = unsigned(p.pixels.height());
    // macOS draws at 2x only what it takes for a dense panel: about 170 to 365 pixels per inch. So 220, as a Retina
    // screen; at 1x, 110, as a typical monitor
    const double ppi = hiDPI ? 220 : 110;
    desc.sizeInMillimeters = CGSizeMake(p.pixels.width() * 25.4 / ppi, p.pixels.height() * 25.4 / ppi);
    desc.vendorID = 0x506F;
    // macOS remembers the mode chosen for each model and serial number: apart for 2x, for each rate, and one per size.
    // At 60 Hz, the same as before rates were chosen
    desc.productID = hz == 60 ? (hiDPI ? 0x6E75 : 0x6E74) : unsigned(0x7000 + hz * 2 + (hiDPI ? 1 : 0));
    desc.serialNum = (unsigned(i + 1) << 28) | (unsigned(asked.width()) << 14) | unsigned(asked.height());
    desc.terminationHandler = ^(id, id) {};
    id<PontellaDisplay> display = [[displayClass alloc] initWithDescriptor:desc];
    id<PontellaDisplaySettings> settings = [[settingsClass alloc] init];
    // With hiDPI the mode is in points, drawn with twice as many pixels
    settings.hiDPI = hiDPI ? 1 : 0;
    settings.modes = @[[[modeClass alloc] initWithWidth:unsigned(p.points.width()) height:unsigned(p.points.height()) refreshRate:hz]];
    if (!display || !display.displayID || ![display applySettings:settings]) return nil;
    return display;
}

std::unique_ptr<MacVirtualDisplays> MacVirtualDisplays::create(const QList<QSize> &sizes, const QList<int> &hz, QString *error)
{
    for (NSString *c in @[@"CGVirtualDisplayDescriptor", @"CGVirtualDisplayMode", @"CGVirtualDisplaySettings", @"CGVirtualDisplay"]) if (!NSClassFromString(c)) {
        *error = QObject::tr("This version of macOS doesn't let Pontella create displays. Choose Mirror.");
        return nullptr;
    }
    std::unique_ptr<MacVirtualDisplays> r(new MacVirtualDisplays);
    for (int i = 0; i < sizes.size(); ++i) {
        // PONTELLA_HIDPI=0: at 1x, to compare what drawing at 2x costs
        const Plan p = qEnvironmentVariable("PONTELLA_HIDPI") == QLatin1String("0") ? Plan{sizes[i], sizes[i]} : plan(sizes[i]);
        const int each = rate(hz.value(i), qEnvironmentVariableIntValue("PONTELLA_HZ"));
        id<PontellaDisplay> display = makeDisplay(i, sizes[i], p, each);
        if (!display) {
            *error = QObject::tr("macOS did not create the displays.");
            return nullptr; // the ones already made go with r
        }
        [r->d->displays addObject:display];
        r->m_ids << display.displayID;
        r->m_plans << p;
        r->m_sizes << sizes[i];
        r->m_rates << each;
    }
    return r;
}

bool MacVirtualDisplays::redoAt1x(int i)
{
    if (i < 0 || i >= m_ids.size()) return false;
    const Plan p{m_sizes[i], m_sizes[i]};
    id<PontellaDisplay> display = makeDisplay(i, m_sizes[i], p, m_rates[i]);
    if (!display) return false;
    [d->displays replaceObjectAtIndex:NSUInteger(i) withObject:display]; // and the old one goes
    m_ids[i] = display.displayID;
    m_plans[i] = p;
    return true;
}
