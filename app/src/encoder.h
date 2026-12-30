#pragma once
// Separate from devices.h so code can encode without its other names: AudioBuffer clashes with Core Audio on macOS
#include <QByteArray>
#include <QList>
#include <QString>
#include <cstdint>
#include <memory>

// NV12 frames to H.264, without buffering ahead
class Encoder
{
public:
    Encoder(int w, int h, int fps, int bitrate, const QString &only = {}); // "only": that encoder and no other, for tests
    struct Screen {}; // for a display: no bitrate cap, and hardware-accelerated if available
    Encoder(int w, int h, Screen, const QString &only = {});
    ~Encoder();
    bool valid() const;
    QString name() const;
    struct Packet { bool keyframe; QByteArray data; };
    QList<Packet> encodeNv12(const uint8_t *y, int strideY, const uint8_t *uv, int strideUv, bool keyframe);
    QList<Packet> encodeBgrx(const uint8_t *p, int stride, bool keyframe);
private:
    QList<Packet> encode(bool keyframe);
    struct Impl;
    std::unique_ptr<Impl> d;
};
