// ScreenCaptureKit hands over NV12 frames, pointer included, only when something changed. They go to the shared Encoder,
// which picks VideoToolbox when available. Everything here runs on one serial queue. Compiled with ARC
#include "video_mac.h"
#include "encoder.h"
#include <QObject>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <algorithm>
#include <utility>

@interface PontellaVideoSink : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithOwner:(std::weak_ptr<MacVideo::Impl>)owner;
@end

struct MacVideo::Impl {
    uint32_t display = 0;
    Packet packet;
    Failed failed;
    dispatch_queue_t queue = dispatch_queue_create("pontella.video", DISPATCH_QUEUE_SERIAL);
    PontellaVideoSink *sink = nil;
    SCStream *stream = nil;
    CVPixelBufferRef last = nullptr; // latest frame: what is sent again when a keyframe is needed and nothing changes
    std::unique_ptr<Encoder> enc;
    int encW = 0, encH = 0, empty = 0;
    bool active = false, paused = false, keyframe = false, starting = false, closing = false;

    ~Impl() { if (last) CVPixelBufferRelease(last); }

    void fail(const QString &why)
    {
        if (closing) return;
        stop();
        failed(why);
    }
    void stop()
    {
        if (SCStream *s = std::exchange(stream, nil)) [s stopCaptureWithCompletionHandler:^(NSError *) {}];
        if (last) CVPixelBufferRelease(std::exchange(last, nullptr));
    }
    static void start(std::shared_ptr<Impl> me) // by value: blocks must hold their own copy
    {
        if (me->stream || me->starting) return;
        me->starting = true;
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES completionHandler:^(SCShareableContent *content, NSError *error) {
            dispatch_async(me->queue, ^{ me->onContent(me, content, error); });
        }];
    }
    void onContent(std::shared_ptr<Impl> me, SCShareableContent *content, NSError *error)
    {
        starting = false;
        if (closing || !active || stream) return;
        SCDisplay *target = nil;
        for (SCDisplay *s in content.displays) if (s.displayID == display) target = s;
        if (!target) {
            // Without the permission there is no list at all
            fail(error ? QObject::tr("macOS doesn't let Pontella record the screen. Allow it in System Settings, Privacy & Security, Screen Recording, then open Pontella again.") : QObject::tr("The screen to mirror was disconnected."));
            return;
        }
        // In real pixels, for sharp text; even, as H.264 requires
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display);
        const size_t w = mode ? CGDisplayModeGetPixelWidth(mode) : size_t(target.width), h = mode ? CGDisplayModeGetPixelHeight(mode) : size_t(target.height);
        // As often as the display refreshes, up to 120 Hz: frames sooner, and the pointer drawn in them moves sooner
        const double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
        if (mode) CGDisplayModeRelease(mode);
        SCStreamConfiguration *c = [[SCStreamConfiguration alloc] init];
        c.width = std::min<size_t>(w, 8192) & ~size_t(1);
        c.height = std::min<size_t>(h, 8192) & ~size_t(1);
        c.minimumFrameInterval = CMTimeMake(1, int32_t(std::clamp(hz > 0 ? hz : 60.0, 30.0, 120.0)));
        c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; // limited-range NV12
        c.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_601_4;            // BT.601, as agreed in docs/protocol.md
        c.colorSpaceName = kCGColorSpaceSRGB;
        c.showsCursor = YES;
        c.queueDepth = 3; // the fewest it allows: frames don't wait
        SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:target excludingWindows:@[]];
        sink = [[PontellaVideoSink alloc] initWithOwner:me];
        stream = [[SCStream alloc] initWithFilter:filter configuration:c delegate:sink];
        NSError *e = nil;
        if (![stream addStreamOutput:sink type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&e]) { fail(QString::fromNSString(e.localizedDescription)); return; }
        keyframe = true;
        [stream startCaptureWithCompletionHandler:^(NSError *err) {
            if (err) dispatch_async(me->queue, ^{ me->fail(QString::fromNSString(err.localizedDescription)); });
        }];
    }
    void onFrame(CVPixelBufferRef p)
    {
        if (closing || !active) return;
        CVPixelBufferRetain(p);
        if (last) CVPixelBufferRelease(last);
        last = p;
        encode();
    }
    void encode()
    {
        if (!last || paused || closing || !active) return;
        const int w = int(CVPixelBufferGetWidth(last)) & ~1, h = int(CVPixelBufferGetHeight(last)) & ~1;
        if (!enc || w != encW || h != encH) {
            enc = std::make_unique<Encoder>(w, h, Encoder::Screen{});
            encW = w;
            encH = h;
            if (!enc->valid()) { enc.reset(); fail(QObject::tr("No video encoder available.")); return; }
            qInfo("%dx%d display: %s", w, h, qPrintable(enc->name()));
            keyframe = true;
        }
        CVPixelBufferLockBaseAddress(last, kCVPixelBufferLock_ReadOnly);
        const auto *y = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(last, 0)), *uv = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(last, 1));
        const auto pkts = enc->encodeNv12(y, int(CVPixelBufferGetBytesPerRowOfPlane(last, 0)), uv, int(CVPixelBufferGetBytesPerRowOfPlane(last, 1)), std::exchange(keyframe, false));
        CVPixelBufferUnlockBaseAddress(last, kCVPixelBufferLock_ReadOnly);
        // The GPU may have reset: start over with whatever is available
        if (pkts.isEmpty()) { keyframe = true; if (++empty > 5) { enc.reset(); empty = 0; } }
        else empty = 0;
        for (const auto &t : pkts) packet(t.keyframe, t.data);
    }
};

@implementation PontellaVideoSink {
    std::weak_ptr<MacVideo::Impl> _owner;
}
- (instancetype)initWithOwner:(std::weak_ptr<MacVideo::Impl>)owner
{
    if ((self = [super init])) _owner = std::move(owner);
    return self;
}
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type
{
    if (type != SCStreamOutputTypeScreen) return;
    // Frames that only say nothing changed carry no image
    NSArray *a = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, NO);
    NSNumber *status = [a.firstObject objectForKey:SCStreamFrameInfoStatus];
    if (status && status.integerValue != SCFrameStatusComplete) return;
    CVPixelBufferRef p = CMSampleBufferGetImageBuffer(sample);
    if (const auto o = _owner.lock(); o && p && o->stream == stream) o->onFrame(p);
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
{
    const auto o = _owner.lock();
    if (!o) return;
    NSString *why = error.localizedDescription;
    dispatch_async(o->queue, ^{ if (o->stream == stream) o->fail(QString::fromNSString(why)); });
}
@end

MacVideo::MacVideo(uint32_t display, Packet packet, Failed failed) : d(std::make_shared<Impl>())
{
    d->display = display;
    d->packet = std::move(packet);
    d->failed = std::move(failed);
}

MacVideo::~MacVideo()
{
    // Stop and wait, so nothing arrives afterwards. Blocks still pending keep Impl alive and find it closing
    const auto me = d;
    __block SCStream *s = nil;
    dispatch_sync(me->queue, ^{ me->closing = true; s = std::exchange(me->stream, nil); });
    if (s) {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [s stopCaptureWithCompletionHandler:^(NSError *) { dispatch_semaphore_signal(done); }];
        dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }
    dispatch_sync(me->queue, ^{ me->stop(); me->enc.reset(); });
}

void MacVideo::setActive(bool on)
{
    const auto me = d;
    dispatch_async(me->queue, ^{
        if (me->closing) return;
        me->active = on;
        if (!on) { me->stop(); return; }
        me->keyframe = true;
        if (me->stream) me->encode(); // the screen may be still: send the latest one again
        else Impl::start(me);
    });
}

void MacVideo::setPaused(bool on)
{
    const auto me = d;
    dispatch_async(me->queue, ^{
        me->paused = on;
        if (!on) me->encode(); // what changed meanwhile
    });
}
