// ScreenCaptureKit hands over NV12 frames, pointer included, only when something changed. VideoToolbox encodes them as
// they are, with no copy, and each one is sent the moment it is ready. Through FFmpeg a frame only came out when the
// next one went in: a frame late, and the last one before the screen stopped, a quarter of a second late. The shared
// Encoder stays as the fallback (PONTELLA_ENCODER=ffmpeg). Everything here runs on one serial queue. Compiled with ARC.
// PONTELLA_VIDEO_STATS=1 logs size, frame rate, bitrate and encoding time every 5 seconds
#include "video_mac.h"
#include "encoder.h"
#include <QElapsedTimer>
#include <QObject>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <cmath>
#include <mach/mach_time.h>
#include <utility>

namespace {
double msSince(uint64_t t)
{
    static const double msPerTick = [] { mach_timebase_info_data_t i; mach_timebase_info(&i); return double(i.numer) / i.denom / 1e6; }();
    const uint64_t now = mach_absolute_time();
    return now > t ? double(now - t) * msPerTick : 0;
}

// VideoToolbox's output, length-prefixed, as the start-code stream the protocol carries, with SPS and PPS before each
// keyframe as FFmpeg sends them
QByteArray annexB(CMSampleBufferRef sb, bool *key)
{
    static const char start[] = {0, 0, 0, 1};
    bool notSync = false;
    if (CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false); att && CFArrayGetCount(att)) {
        CFBooleanRef v = nullptr;
        if (CFDictionaryGetValueIfPresent(CFDictionaryRef(CFArrayGetValueAtIndex(att, 0)), kCMSampleAttachmentKey_NotSync, reinterpret_cast<const void **>(&v)) && v) notSync = CFBooleanGetValue(v);
    }
    *key = !notSync;
    QByteArray out;
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    size_t sets = 0;
    int lengthSize = 4;
    if (fmt) CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, nullptr, nullptr, &sets, &lengthSize);
    if (*key) for (size_t i = 0; i < sets; ++i) {
        const uint8_t *p = nullptr;
        size_t n = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &p, &n, nullptr, nullptr) == noErr) { out.append(start, 4); out.append(reinterpret_cast<const char *>(p), qsizetype(n)); }
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    const size_t total = bb ? CMBlockBufferGetDataLength(bb) : 0;
    QByteArray raw(qsizetype(total), Qt::Uninitialized);
    if (!total || CMBlockBufferCopyDataBytes(bb, 0, total, raw.data()) != kCMBlockBufferNoErr) return {};
    for (size_t at = 0; at + size_t(lengthSize) <= total;) {
        size_t n = 0;
        for (int i = 0; i < lengthSize; ++i) n = (n << 8) | uint8_t(raw[qsizetype(at) + i]);
        at += size_t(lengthSize);
        if (n > total - at) break;
        out.append(start, 4);
        out.append(raw.constData() + at, qsizetype(n));
        at += n;
    }
    return out;
}
}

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
    std::unique_ptr<Encoder> enc; // FFmpeg, the fallback
    VTCompressionSessionRef vt = nullptr;
    bool vtFailed = qEnvironmentVariable("PONTELLA_ENCODER") == QLatin1String("ffmpeg");
    int encW = 0, encH = 0, empty = 0;
    quint64 generation = 0; // frames received, to know whether the screen has been still
    const bool stats = qEnvironmentVariableIntValue("PONTELLA_VIDEO_STATS");
    QElapsedTimer statsTimer;
    qint64 statsBytes = 0, statsFrames = 0, statsKeys = 0;
    double encodeSum = 0, encodeMax = 0; // ms, from handing a frame over to having it encoded
    int srcW = 0, srcH = 0;
    int rate = 60; // how often the display refreshes, up to 120
    bool active = false, paused = false, keyframe = false, starting = false, closing = false;

    ~Impl()
    {
        dropVt();
        if (last) CVPixelBufferRelease(last);
    }
    void dropVt()
    {
        if (!vt) return;
        VTCompressionSessionInvalidate(vt);
        CFRelease(std::exchange(vt, nullptr));
    }
    // Low-latency mode: one frame in, one out, as soon as it can. Quality is held with a cap on the quantizer rather
    // than on the bitrate, which the local network has plenty of (PONTELLA_MAXQP, 25 by default; lower is sharper)
    bool makeVt(int w, int h)
    {
        dropVt();
        NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES,
                               (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
        if (const OSStatus e = VTCompressionSessionCreate(nullptr, w, h, kCMVideoCodecType_H264, (__bridge CFDictionaryRef)spec, nullptr, nullptr, nullptr, nullptr, &vt); e != noErr) {
            qWarning("VideoToolbox won't encode %dx%d with low latency (%d): using FFmpeg", w, h, int(e));
            vt = nullptr;
            return false;
        }
        const auto set = [this](CFStringRef k, CFTypeRef v) { return VTSessionSetProperty(vt, k, v); };
        set(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        set(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        if (set(kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_ConstrainedHigh_AutoLevel) != noErr) set(kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
        set(kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@1200); // keyframes are requested as needed
        set(kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(rate)); // to share the bits among them
        bool given = false;
        const int mbps = qEnvironmentVariableIntValue("PONTELLA_MBPS", &given), maxQp = qEnvironmentVariableIntValue("PONTELLA_MAXQP");
        set(kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(int64_t(given ? std::clamp(mbps, 5, 200) : 40) * 1000000));
        if (set(kVTCompressionPropertyKey_MaxAllowedFrameQP, (__bridge CFNumberRef)@(maxQp > 0 ? std::clamp(maxQp, 10, 51) : 25)) != noErr) qWarning("VideoToolbox: no quantizer cap");
        // As the protocol expects: BT.601, limited range (the frames say so already)
        set(kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4);
        set(kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
        set(kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
        VTCompressionSessionPrepareToEncodeFrames(vt);
        return true;
    }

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
        rate = int(std::lround(std::clamp(hz > 0 ? hz : 60.0, 30.0, 120.0)));
        if (mode) CGDisplayModeRelease(mode);
        SCStreamConfiguration *c = [[SCStreamConfiguration alloc] init];
        c.width = std::min<size_t>(w, 8192) & ~size_t(1);
        c.height = std::min<size_t>(h, 8192) & ~size_t(1);
        // Every frame the display draws: asking for no more than one per refresh period lost one now and then
        c.minimumFrameInterval = CMTimeMake(1, 2 * int32_t(rate));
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
    void onFrame(CVPixelBufferRef p)
    {
        if (closing || !active) return;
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
        if (!vtFailed && (!vt || w != encW || h != encH)) {
            if (makeVt(w, h)) {
                encW = w;
                encH = h;
                keyframe = true;
                qInfo("%dx%d display: VideoToolbox, low latency", w, h);
            } else vtFailed = true;
        }
        if (vt) { encodeVt(); return; }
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
        if (stats) {
            qint64 bytes = 0;
            int keys = 0;
            for (const auto &t : pkts) { bytes += t.data.size(); keys += t.keyframe; }
            countStats(bytes, keys, took.nsecsElapsed() / 1e6);
        }
    }
    // The frame goes to VideoToolbox as captured, stamped with the real time so its rate control knows the frame rate.
    // It comes back on VideoToolbox's thread, and from there to our queue, which drops it if we've stopped meanwhile
    void encodeVt()
    {
        NSDictionary *opts = std::exchange(keyframe, false) ? @{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
        const std::weak_ptr<Impl> w = weak;
        dispatch_queue_t q = queue;
        const uint64_t handed = mach_absolute_time();
        const OSStatus e = VTCompressionSessionEncodeFrameWithOutputHandler(vt, last, CMClockGetTime(CMClockGetHostTimeClock()), kCMTimeInvalid, (__bridge CFDictionaryRef)opts, nullptr,
            ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sb) {
                bool key = false;
                const QByteArray data = status == noErr && sb && !(flags & kVTEncodeInfo_FrameDropped) ? annexB(sb, &key) : QByteArray();
                const double ms = msSince(handed);
                dispatch_async(q, ^{
                    const auto me = w.lock();
                    if (!me || me->closing || !me->active) return;
                    if (data.isEmpty()) { me->keyframe = true; return; } // the next one starts afresh
                    me->packet(key, data);
                    if (me->stats) me->countStats(data.size(), key, ms);
                });
            });
        if (e == noErr) { empty = 0; return; }
        // The GPU may have reset: a new session after a few failures; if none can be made, FFmpeg
        keyframe = true;
        if (++empty > 5) { dropVt(); empty = 0; }
    }
    void countStats(qint64 bytes, int keys, double encodeMs)
    {
        if (!statsTimer.isValid()) statsTimer.start();
        ++statsFrames;
        statsBytes += bytes;
        statsKeys += keys;
        encodeSum += encodeMs;
        encodeMax = std::max(encodeMax, encodeMs);
        if (const qint64 ms = statsTimer.elapsed(); ms >= 5000) {
            qInfo("display %u: %dx%d from %dx%d at %d Hz, %s, %.1f fps, %.1f Mbps, %lld keyframes, encode %.1f ms (max %.1f)",
                  display, encW, encH, srcW, srcH, rate, vt ? "VideoToolbox" : qPrintable(enc ? enc->name() : QString()), statsFrames * 1000.0 / ms,
                  statsBytes * 8.0 / 1000 / ms, statsKeys, encodeSum / std::max<qint64>(1, statsFrames), encodeMax);
            statsTimer.restart();
            statsBytes = statsFrames = statsKeys = 0;
            encodeSum = encodeMax = 0;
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
    dispatch_sync(me->queue, ^{ me->stop(); me->dropVt(); me->enc.reset(); });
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
