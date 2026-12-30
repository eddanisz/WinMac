#include "display.h"
#include <QCursor>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QMatrix3x3>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QScreen>
#include <QSurfaceFormat>
#include <QThread>
#include <QVector2D>
#include <QVector3D>
#include <cmath>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
}
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifdef Q_OS_LINUX
#include "target_linux.h"
wl_callback *requestWaylandFrame(QWindow *, void (*)(void *), void *); // in capture_linux.cpp
void releaseWaylandFrame(wl_callback *);
#endif

struct Decoder::Impl {
    AVCodecContext *c = nullptr;
    AVPacket *p = av_packet_alloc();
    AVFrame *f = av_frame_alloc(), *sw = av_frame_alloc();
    AVBufferRef *hw = nullptr;
    AVPixelFormat wanted = AV_PIX_FMT_NONE;
    ~Impl() { avcodec_free_context(&c); av_packet_free(&p); av_frame_free(&f); av_frame_free(&sw); av_buffer_unref(&hw); }
};

Decoder::Decoder(bool tryHardware) : d(new Impl)
{
    const AVCodec *k = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!k) return;
#ifdef Q_OS_WIN
    constexpr auto hwType = AV_HWDEVICE_TYPE_D3D11VA;
#elif defined(Q_OS_MACOS)
    constexpr auto hwType = AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#else
    constexpr auto hwType = AV_HWDEVICE_TYPE_VAAPI;
#endif
    if (tryHardware && av_hwdevice_ctx_create(&d->hw, hwType, nullptr, nullptr, 0) == 0)
        for (int i = 0; const AVCodecHWConfig *q = avcodec_get_hw_config(k, i); ++i)
            if (q->device_type == hwType && (q->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) d->wanted = q->pix_fmt;
    d->c = avcodec_alloc_context3(k);
    d->c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    d->c->thread_count = 1; // with more, each thread buffers a frame
    d->c->opaque = d.get();
    if (d->wanted != AV_PIX_FMT_NONE) d->c->hw_device_ctx = av_buffer_ref(d->hw);
    d->c->get_format = [](AVCodecContext *c, const AVPixelFormat *l) {
        const auto wanted = static_cast<Impl *>(c->opaque)->wanted;
        for (auto *i = l; *i != AV_PIX_FMT_NONE; ++i) if (*i == wanted) return *i;
        return avcodec_default_get_format(c, l);
    };
    if (avcodec_open2(d->c, k, nullptr) < 0) avcodec_free_context(&d->c);
}
Decoder::~Decoder() = default;

const AVFrame *Decoder::decode(const QByteArray &h264, bool *error)
{
    *error = true;
    if (!d->c || h264.isEmpty() || av_new_packet(d->p, int(h264.size())) < 0) return nullptr;
    memcpy(d->p->data, h264.constData(), size_t(h264.size()));
    const int r = avcodec_send_packet(d->c, d->p);
    av_packet_unref(d->p);
    if (r < 0) return nullptr;
    const AVFrame *out = nullptr;
    for (;;) {
        const int q = avcodec_receive_frame(d->c, d->f);
        if (q == AVERROR(EAGAIN)) break;
        if (q < 0) return nullptr;
        m_hw = d->f->hw_frames_ctx;
        if (!m_hw) { av_frame_unref(d->sw); av_frame_move_ref(d->sw, d->f); }
        else {
            av_frame_unref(d->sw);
            if (av_hwframe_transfer_data(d->sw, d->f, 0) < 0) return nullptr;
            av_frame_copy_props(d->sw, d->f);
            d->sw->width = d->f->width; // without the padding the GPU adds
            d->sw->height = d->f->height;
        }
        if (d->sw->format != AV_PIX_FMT_NV12 && d->sw->format != AV_PIX_FMT_YUV420P && d->sw->format != AV_PIX_FMT_YUVJ420P) return nullptr;
        out = d->sw;
    }
    *error = false;
    return out;
}

DisplayWindow::DisplayWindow(int n, const Monitor &m, bool hidden) : m_n(n), m_mon(m), m_hidden(hidden)
{
    setSurfaceType(QSurface::OpenGLSurface);
    QSurfaceFormat f;
    f.setSwapInterval(0);
    f.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    setFormat(f);
    setTitle(QStringLiteral("Pontella %1").arg(n + 1));
#ifndef Q_OS_WIN
    // On Wayland the compositor decides placement: request fullscreen on that monitor
    if (!hidden) { setFlags(Qt::Window | Qt::FramelessWindowHint); moveToMonitor(); }
    else
#endif
    setFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | (hidden ? Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput : Qt::WindowFlags()));
    setCursor(Qt::BlankCursor);
    create();
#ifdef Q_OS_WIN
    // In Windows coordinates, independent of per-monitor scaling
    SetWindowPos(HWND(winId()), HWND_TOPMOST, m.x - (hidden ? 30000 : 0), m.y, m.w, m.h, SWP_NOACTIVATE);
#else
    if (hidden || m.name.isEmpty()) setGeometry(m.x, m.y, m.w, m.h);
#endif
    m_gl = std::make_unique<QOpenGLContext>();
    m_gl->setFormat(requestedFormat());
    if (!m_gl->create()) qWarning("display %d: OpenGL unavailable", n);
    m_gl->moveToThread(nullptr); // picked up by the render thread
    m_thread = std::thread([this] { run(); });
}

// Qt requests fullscreen where it thinks the window is: without geometry, all would land on the first monitor
void DisplayWindow::moveToMonitor()
{
    for (auto *s : QGuiApplication::screens()) if (s->name() == m_mon.name) { setScreen(s); setGeometry(s->geometry()); }
}

void DisplayWindow::exposeEvent(QExposeEvent *)
{
    const QMutexLocker lock(&m_mu);
    m_repaint = true;
    m_cond.wakeAll();
}

bool DisplayWindow::nativeEvent(const QByteArray &type, void *message, qintptr *result)
{
#ifdef Q_OS_WIN
    if (static_cast<MSG *>(message)->message == WM_SETCURSOR) { SetCursor(nullptr); *result = TRUE; return true; }
#endif
    return QWindow::nativeEvent(type, message, result);
}

DisplayWindow::~DisplayWindow()
{
    { const QMutexLocker lock(&m_mu); m_stop = true; }
    m_cond.wakeAll();
    m_thread.join();
#ifdef Q_OS_LINUX
    releaseWaylandFrame(m_frameCb);
#endif
}

// On the window thread
void DisplayWindow::requestFrame()
{
#ifdef Q_OS_LINUX
    const QMutexLocker lock(&m_mu); // and not m_painting: the render thread may be waiting for this window to service the compositor
    releaseWaylandFrame(std::exchange(m_frameCb, nullptr));
    m_free = true;
    m_cond.wakeAll();
#endif
}

void DisplayWindow::pushFrame(bool keyframe, const QByteArray &h264)
{
    const QMutexLocker lock(&m_mu);
    if (m_waiting && !keyframe) return;
    m_waiting = false;
    if (keyframe) m_queue.clear();
    m_queue.push_back({keyframe, h264});
    if (m_queue.size() > 240) { m_queue.clear(); m_waiting = true; QMetaObject::invokeMethod(this, [this] { Q_EMIT keyframeNeeded(); }, Qt::QueuedConnection); }
    m_cond.wakeAll();
}

void DisplayWindow::setShown(bool on)
{
    if (on) {
#ifdef Q_OS_WIN
        show();
        SetWindowPos(HWND(winId()), HWND_TOPMOST, m_mon.x - (m_hidden ? 30000 : 0), m_mon.y, m_mon.w, m_mon.h, m_hidden ? SWP_NOACTIVATE : 0);
#else
        if (m_hidden) show(); else { moveToMonitor(); showFullScreen(); }
#endif
#ifdef Q_OS_LINUX
        if (hasGnome()) {} // gives focus to the last opened window, which is this one; requesting it without touching it doesn't grant it
        else
#endif
        if (!m_n && !m_hidden) requestActivate();
    } else {
        m_shown = false;
        const QMutexLocker p(&m_painting);
#ifdef Q_OS_LINUX
        { const QMutexLocker lock(&m_mu); releaseWaylandFrame(std::exchange(m_frameCb, nullptr)); }
#endif
        hide();
    }
    const QMutexLocker lock(&m_mu);
    m_shown = on;
    m_repaint = on;
    m_cond.wakeAll();
}

DisplayWindow::Stats DisplayWindow::stats()
{
    const QMutexLocker lock(&m_mu);
    auto m = m_stats;
    if (m.frames) m.ms /= m.frames;
    m_stats.frames = 0;
    m_stats.ms = 0;
    return m;
}

static const char *const VertexShader = "attribute vec2 p; varying vec2 t; uniform vec2 k; void main() { t = vec2(p.x, 1.0 - p.y) * k; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }";
static const char *const FragmentShader = "varying vec2 t; uniform sampler2D ty, tu, tv; uniform bool nv12; uniform mat3 m; uniform vec3 o;"
                                          "void main() { vec3 c = vec3(texture2D(ty, t).r, nv12 ? texture2D(tu, t).rg : vec2(texture2D(tu, t).r, texture2D(tv, t).r)); gl_FragColor = vec4(m * (c - o), 1.0); }";

void DisplayWindow::run()
{
    m_gl->moveToThread(QThread::currentThread());
    auto dec = std::make_unique<Decoder>();
    std::unique_ptr<QOpenGLShaderProgram> prog;
    GLuint tex[3] = {};
    QSize texSize[3];
    AVFrame *pending = nullptr; // the latest frame that arrived while hidden
    bool hasImage = false, signaled = false, nv12 = true;
    int failures = 0;
    QMatrix3x3 matrix;
    QVector3D offset;
    bool gl = false, tried = false;
    QOpenGLExtraFunctions *f = nullptr;
    // On Wayland this isn't possible until the window is visible
    const auto initGl = [&] {
        tried = true;
        gl = m_gl->isValid() && m_gl->makeCurrent(this);
        if (!gl) { qWarning("display %d: cannot paint", m_n); return; }
        f = m_gl->extraFunctions();
        prog = std::make_unique<QOpenGLShaderProgram>();
        prog->addShaderFromSourceCode(QOpenGLShader::Vertex, VertexShader);
        prog->addShaderFromSourceCode(QOpenGLShader::Fragment, FragmentShader);
        prog->bindAttributeLocation("p", 0);
        if (!prog->link()) qWarning("display %d: %s", m_n, qPrintable(prog->log()));
        f->glGenTextures(3, tex);
    };
#ifdef Q_OS_WIN
    initGl();
#endif

    const auto upload = [&](int i, const uint8_t *d, int stride, int w, int h, bool twoCh) {
        f->glActiveTexture(GL_TEXTURE0 + i);
        f->glBindTexture(GL_TEXTURE_2D, tex[i]);
        f->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        f->glPixelStorei(GL_UNPACK_ROW_LENGTH, twoCh ? stride / 2 : stride);
        const GLenum fmt = twoCh ? GL_RG : GL_RED;
        if (texSize[i] != QSize(w, twoCh ? -h : h)) {
            texSize[i] = QSize(w, twoCh ? -h : h);
            f->glTexImage2D(GL_TEXTURE_2D, 0, twoCh ? GL_RG8 : GL_R8, w, h, 0, fmt, GL_UNSIGNED_BYTE, d);
            for (const auto p : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) f->glTexParameteri(GL_TEXTURE_2D, p, GL_LINEAR);
            for (const auto p : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) f->glTexParameteri(GL_TEXTURE_2D, p, GL_CLAMP_TO_EDGE);
        } else f->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, fmt, GL_UNSIGNED_BYTE, d);
    };
    const auto loadFrame = [&](const AVFrame *a) {
        nv12 = a->format == AV_PIX_FMT_NV12;
        const int w = a->width, h = a->height, w2 = (w + 1) / 2, h2 = (h + 1) / 2;
        upload(0, a->data[0], a->linesize[0], w, h, false);
        upload(1, a->data[1], a->linesize[1], w2, h2, nv12);
        if (!nv12) upload(2, a->data[2], a->linesize[2], w2, h2, false);
        // Whatever the video signals; if unspecified, limited-range BT.601, which is what KDE (KPipeWire) produces
        const bool fullRange = a->color_range == AVCOL_RANGE_JPEG, bt601 = a->colorspace != AVCOL_SPC_BT709;
        const float kr = bt601 ? .299f : .2126f, kb = bt601 ? .114f : .0722f, kg = 1 - kr - kb;
        const float sy = fullRange ? 1 : 255.f / 219, sc = fullRange ? 1 : 255.f / 224;
        const float v[9] = {sy, 0, 2 * (1 - kr) * sc, sy, -2 * (1 - kb) * kb / kg * sc, -2 * (1 - kr) * kr / kg * sc, sy, 2 * (1 - kb) * sc, 0};
        matrix = QMatrix3x3(v);
        offset = {fullRange ? 0 : 16.f / 255, 128.f / 255, 128.f / 255};
        hasImage = true;
    };
    const auto paint = [&] {
#ifdef Q_OS_WIN
        const QSize area(m_mon.w, m_mon.h);
#else
        const QSizeF s = QSizeF(size()) * devicePixelRatio(); // with scaling, it may not match the monitor exactly
        const QSize area(int(std::lround(s.width())), int(std::lround(s.height())));
#endif
        const QRect r = Monitor::fit(texSize[0], area);
        f->glViewport(0, 0, area.width(), area.height());
        f->glClearColor(0, 0, 0, 1);
        f->glClear(GL_COLOR_BUFFER_BIT); // when mirroring there may be leftover space
        f->glViewport(r.x(), area.height() - r.y() - r.height(), r.width(), r.height());
        prog->bind();
        prog->setUniformValue("ty", 0);
        prog->setUniformValue("tu", 1);
        prog->setUniformValue("tv", 2);
        prog->setUniformValue("nv12", nv12);
        prog->setUniformValue("m", matrix);
        prog->setUniformValue("o", offset);
        prog->setUniformValue("k", QVector2D(1, 1));
        static const float corners[] = {0, 0, 1, 0, 0, 1, 1, 1};
        prog->enableAttributeArray(0);
        prog->setAttributeArray(0, corners, 2);
        f->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };

    while (!m_stop) {
        std::deque<Packet> l;
        bool repaint, busy; // busy: compositor hasn't presented the previous frame yet
        {
            QMutexLocker lock(&m_mu);
            while (!m_stop && m_queue.empty() && !m_repaint && !m_free) m_cond.wait(&m_mu);
            l.swap(m_queue);
            repaint = std::exchange(m_repaint, false);
            m_free = false;
            busy = m_frameCb;
        }
        if (m_stop) break;
        const AVFrame *fresh = nullptr;
        QElapsedTimer t;
        t.start();
        int count = 0;
        bool bad = false;
        for (const auto &q : l) {
            bool error;
            if (const auto *a = dec->decode(q.data, &error)) { fresh = a; ++count; }
            if (error) { bad = true; break; }
        }
        if (bad) {
            // The GPU can fail (driver reset, unsupported size): on the second failure fall back to software
            dec = std::make_unique<Decoder>(++failures < 2);
            { const QMutexLocker lock(&m_mu); m_queue.clear(); m_waiting = true; }
            QMetaObject::invokeMethod(this, [this] { Q_EMIT keyframeNeeded(); }, Qt::QueuedConnection);
            continue;
        }
        QRgb center = 0;
#ifndef Q_OS_WIN
        const QMutexLocker paintLock(&m_painting);
        const bool canPaint = m_shown && isExposed() && !busy;
        repaint = repaint || pending;
        if (!canPaint && repaint) m_pendingFrame = true;
        else if (canPaint) repaint = std::exchange(m_pendingFrame, false) || repaint;
        if (fresh && !canPaint) { av_frame_free(&pending); pending = av_frame_clone(fresh); }
        if (canPaint) {
            if (!tried) initGl(); else if (gl) m_gl->makeCurrent(this); // the surface is recreated each time it is shown
            if (gl && !fresh && pending) loadFrame(pending);
            av_frame_free(&pending);
        }
        if (gl && canPaint) {
#else
        if (gl) {
#endif
            if (fresh) loadFrame(fresh);
            if (hasImage && (fresh || repaint) && m_shown) {
                paint();
                if (m_hidden) { uchar b[4]; f->glReadPixels(m_mon.w / 2, m_mon.h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, b); center = qRgb(b[0], b[1], b[2]); }
#ifdef Q_OS_LINUX
                { const QMutexLocker lock(&m_mu); m_frameCb = requestWaylandFrame(this, [](void *y) { static_cast<DisplayWindow *>(y)->requestFrame(); }, this); }
#endif
                m_gl->swapBuffers(this);
            }
        }
        if (!fresh) continue;
        m_vw = fresh->width;
        m_vh = fresh->height;
        {
            const QMutexLocker lock(&m_mu);
            m_stats.frames += count;
            m_stats.ms += double(t.nsecsElapsed()) / 1e6;
            m_stats.hw = dec->usesHardware();
            m_stats.size = {fresh->width, fresh->height};
            if (center) m_stats.center = center;
        }
        if (!std::exchange(signaled, true)) QMetaObject::invokeMethod(this, [this] { Q_EMIT firstFrame(); }, Qt::QueuedConnection);
    }
    av_frame_free(&pending);
#ifdef Q_OS_WIN
    if (gl) { prog.reset(); f->glDeleteTextures(3, tex); m_gl->doneCurrent(); }
#else
    if (gl) m_gl->doneCurrent(); // without a window we can't delete them individually: they go with the context
#endif
    m_gl.reset(); // on the same thread that used it
}
