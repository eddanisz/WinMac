// ScreenCaptureKit hands over NV12 frames, pointer included, only when something changed. They go to the shared Encoder,
// which picks VideoToolbox when available. Everything here runs on one serial queue. Compiled with ARC.
// PONTELLA_VIDEO_STATS=1 logs size, frame rate, bitrate and timings every 5 seconds
#include "video_mac.h"
#include "encoder.h"
#include <QElapsedTimer>
#include <QObject>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <algorithm>
#include <mach/mach_time.h>
#include <utility>

@interface PontellaVideoSink : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithOwner:(std::weak_ptr<MacVideo::Impl>)owner;
@end

struct MacVideo::Impl {
    uint32_t display = 0;
    QSize size; // empty: real pixels
    Packet packet;
    Failed failed;
    dispatch_queue_t queue = dispatch_queue_create("pontella.video", DISPATCH_QUEUE_SERIAL);
    PontellaVideoSink *sink = nil;
    SCStream *stream = nil;
    CVPixelBufferRef last = nullptr; // latest frame: what is sent again when a keyframe is needed and nothing changes
    std::unique_ptr<Encoder> enc;
    int encW = 0, encH = 0, empty = 0;
    quint64 generation = 0; // frames received, to know whether the screen has been still
    const bool stats = qEnvironmentVariableIntValue("PONTELLA_VIDEO_STATS");
    QElapsedTimer statsTimer;
    qint64 statsBytes = 0, statsFrames = 0, statsKeys = 0, statsCaptured = 0;
    double captureSum = 0, captureMax = 0, encodeSum = 0, encodeMax = 0; // ms
    int srcW = 0, srcH = 0;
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
        // A display drawn at 2x for sharpness is scaled down to the monitor it stands for
        const size_t w = !size.isEmpty() ? size_t(size.width()) : mode ? CGDisplayModeGetPixelWidth(mode) : size_t(target.width);
        const size_t h = !size.isEmpty() ? size_t(size.height()) : mode ? CGDisplayModeGetPixelHeight(mode) : size_t(target.height);
        srcW = mode ? int(CGDisplayModeGetPixelWidth(mode)) : 0;
        srcH = mode ? int(CGDisplayModeGetPixelHeight(mode)) : 0;
        // As often as the display refreshes, up to 120 Hz: frames sooner, and the pointer drawn in them moves sooner
        const double hz = mode ? CGDisplayModeGetRefreshRate(mode) : 0;
        if (mode) CGDisplayModeRelease(mode);
        SCStreamConfiguration *c = [[SCStreamConfiguration alloc] init];
        c.width = std::min<size_t>(w, 8192) & ~size_t(1);
        c.height = std::min<size_t>(h, 8192) & ~size_t(1);
        // Every frame the display draws: asking for no more than one per refresh period lost one now and then
        c.minimumFrameInterval = CMTimeMake(1, 2 * int32_t(std::clamp(hz > 0 ? hz : 60.0, 30.0, 120.0)));
        c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; // limited-range NV12
        c.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_601_4;            // BT.601, as agreed in docs/protocol.md
        c.colorSpaceName = kCGColorSpaceSRGB;
        c.showsCursor = YES;
        c.queueDepth = 3; // the fewest it allows: frames don't wait
        if (@available(macOS 14.0, *)) {
            c.captureResolution = SCCaptureResolutionBest; // from every pixel drawn, before scaling down
            c.scalesToFit = YES;
        }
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
    // "shown": when macOS drew it, in mach_absolute_time; 0 if unknown
    void onFrame(CVPixelBufferRef p, uint64_t shown)
    {
        if (closing || !active) return;
        if (stats && shown) {
            static const double msPerTick = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return double(t.numer) / t.denom / 1e6; }();
            const uint64_t now = mach_absolute_time();
            const double ms = now > shown ? double(now - shown) * msPerTick : 0;
            captureSum += ms;
            captureMax = std::max(captureMax, ms);
            ++statsCaptured;
        }
        CVPixelBufferRetain(p);
        if (last) CVPixelBufferRelease(last);
        last = p;
        encode();
        // Once the screen is still, the same frame again: what the bitrate cap took away while it moved comes back
        const std::weak_ptr<Impl> w = weak;
        const quint64 g = ++generation;
        for (const int ms : {250, 1000}) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(ms) * NSEC_PER_MSEC), queue, ^{
            if (const auto me = w.lock(); me && me->generation == g) me->encode();
        });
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
        QElapsedTimer took;
        if (stats) took.start();
        CVPixelBufferLockBaseAddress(last, kCVPixelBufferLock_ReadOnly);
        const auto *y = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(last, 0)), *uv = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(last, 1));
        const auto pkts = enc->encodeNv12(y, int(CVPixelBufferGetBytesPerRowOfPlane(last, 0)), uv, int(CVPixelBufferGetBytesPerRowOfPlane(last, 1)), std::exchange(keyframe, false));
        CVPixelBufferUnlockBaseAddress(last, kCVPixelBufferLock_ReadOnly);
        // The GPU may have reset: start over with whatever is available
        if (pkts.isEmpty()) { keyframe = true; if (++empty > 5) { enc.reset(); empty = 0; } }
        else empty = 0;
        for (const auto &t : pkts) packet(t.keyframe, t.data);
        if (stats) countStats(pkts, took.nsecsElapsed() / 1e6);
    }
    void countStats(const QList<Encoder::Packet> &pkts, double encodeMs)
    {
        if (!statsTimer.isValid()) statsTimer.start();
        ++statsFrames;
        encodeSum += encodeMs;
        encodeMax = std::max(encodeMax, encodeMs);
        for (const auto &t : pkts) { statsBytes += t.data.size(); statsKeys += t.keyframe; }
        if (const qint64 ms = statsTimer.elapsed(); ms >= 5000) {
            // capture: from macOS drawing the frame to it reaching us; encode: the encoder alone
            qInfo("display %u: %dx%d from %dx%d, %s, %.1f fps, %.1f Mbps, %lld keyframes, capture %.1f ms (max %.1f), encode %.1f ms (max %.1f)",
                  display, encW, encH, srcW, srcH, qPrintable(enc ? enc->name() : QString()), statsFrames * 1000.0 / ms, statsBytes * 8.0 / 1000 / ms, statsKeys,
                  statsCaptured ? captureSum / statsCaptured : 0.0, captureMax, encodeSum / std::max<qint64>(1, statsFrames), encodeMax);
            statsTimer.restart();
            statsBytes = statsFrames = statsKeys = statsCaptured = 0;
            captureSum = captureMax = encodeSum = encodeMax = 0;
        }
    }
    std::weak_ptr<Impl> weak; // to itself, for what runs later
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
    NSNumber *shown = [a.firstObject objectForKey:SCStreamFrameInfoDisplayTime];
    CVPixelBufferRef p = CMSampleBufferGetImageBuffer(sample);
    if (const auto o = _owner.lock(); o && p && o->stream == stream) o->onFrame(p, shown ? shown.unsignedLongLongValue : 0);
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
{
    const auto o = _owner.lock();
    if (!o) return;
    NSString *why = error.localizedDescription;
    dispatch_async(o->queue, ^{ if (o->stream == stream) o->fail(QString::fromNSString(why)); });
}
@end

MacVideo::MacVideo(uint32_t display, QSize size, Packet packet, Failed failed) : d(std::make_shared<Impl>())
{
    d->weak = d;
    d->display = display;
    d->size = QSize(size.width() & ~1, size.height() & ~1);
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
