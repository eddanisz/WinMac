// Sound and camera are not done on macOS yet. Sessions work without them: Session skips whatever comes back null.
// Plan (docs/macos.md): speakers and microphone with Core Audio, plus BlackHole for the virtual ones, as VB-CABLE on Windows;
// camera with AVFoundation, and the virtual one as a Camera Extension, which needs an Apple Developer ID.
#include "devices.h"

std::unique_ptr<AudioOutput> AudioOutput::create() { return nullptr; }
std::unique_ptr<AudioInput> AudioInput::create() { return nullptr; }
QList<Camera::Info> Camera::list() { return {}; }
std::unique_ptr<Camera> Camera::create(const QString &) { return nullptr; }
std::unique_ptr<VirtualAudio> VirtualAudio::create(const QString &) { return nullptr; }
std::unique_ptr<VirtualCamera> VirtualCamera::create(const QString &) { return nullptr; }
