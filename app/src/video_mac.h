#pragma once
// Captures what a Mac display shows (ScreenCaptureKit) and encodes it, on its own queue.
// Plain C++ on purpose: the Objective-C stays in video_mac.mm
#include <QByteArray>
#include <QSize>
#include <QString>
#include <cstdint>
#include <functional>
#include <memory>

class MacVideo
{
public:
    using Packet = std::function<void(bool keyframe, const QByteArray &h264)>; // both called from the capture queue
    using Failed = std::function<void(const QString &why)>;
    // A CGDirectDisplayID, captured in its real pixels or scaled down to "size"
    MacVideo(uint32_t display, QSize size, Packet packet, Failed failed);
    ~MacVideo(); // once it returns, neither function is called again
    void setActive(bool on); // on: start fresh with a keyframe
    void setPaused(bool on); // the network can't keep up
    struct Impl;
private:
    std::shared_ptr<Impl> d;
};
