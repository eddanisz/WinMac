# macOS

[← Back to building](building.md)

> [!WARNING]
> Work in progress. The macOS code compiles in CI but has not yet been run on a real Mac.

## What works so far

| | macOS |
|---|:---:|
| Use another computer's monitors, mirroring this Mac's displays | first version |
| Use them as new displays (Extend, Mirror and extend) | ❌ planned |
| Lend this Mac's monitors, keyboard and mouse | first version |
| Clipboard | ✅ through Qt |
| Speakers, microphone, camera | ❌ planned |

macOS 13 Ventura or later, on Apple silicon or Intel. A Mac talks to Windows, Linux or another Mac with the same protocol: nothing changes on the other side.

## Build

```bash
brew install qt ffmpeg openssl@3 cmake ninja pkgconf
cd app
cmake -B build -G Ninja -DCMAKE_PREFIX_PATH="$(brew --prefix qt)" -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
ninja -C build
```

This gives `build/Pontella.app`. To run it outside the build folder, bundle Qt into it with `macdeployqt build/Pontella.app`.

## Permissions

macOS asks the first time each one is needed. Grant them in **System Settings → Privacy & Security**, then open Pontella again: macOS applies some of them only to a freshly opened app.

| Permission | Needed to |
|---|---|
| Accessibility | lend the keyboard and mouse, and move them for the other computer |
| Screen Recording | send what this Mac's displays show |
| Input Monitoring | notice that you use your own keyboard or mouse while the other computer controls this one |
| Local Network | find and reach the other computers |

macOS remembers these for a given signed app. An unsigned build that changes loses them, and they have to be granted again. To avoid that while developing, sign each build with the same identity, for example a self-signed code-signing certificate made in Keychain Access:

```bash
codesign --force --deep --sign "Pontella Dev" build/Pontella.app
```

## How it is done

| Part | macOS API | File |
|---|---|---|
| Take over the keyboard and mouse while lending | `CGEventTap` at the HID level | `capture_mac.cpp` |
| Notice local use while borrowed | listen-only `CGEventTap`; the events we inject carry our mark | `local_input_mac.cpp` |
| Capture a display | ScreenCaptureKit, NV12, pointer included, BT.601 limited range as the protocol expects | `video_mac.mm` |
| Encode | the shared `Encoder`, which picks `h264_videotoolbox` | `encoder.cpp` |
| Decode the other computer's picture | FFmpeg with VideoToolbox, as elsewhere | `display.cpp` |
| Inject keyboard and mouse | `CGEventPost`, with modifiers, key repeat and click count tracked by hand | `target_mac.cpp`, `shortcuts_mac.h` |
| Clipboard | Qt, and the pasteboard's change count read 3 times a second, since Qt only checks it when Pontella comes to the front | `clipboard.cpp`, `mac_pasteboard.mm` |
| Key codes | macOS virtual keys ↔ evdev | `keys_mac.h` |
| Keep awake | `IOPMAssertion` | `mac_util.cpp` |

### Keyboard

A PC keyboard drives a Mac with Windows habits (`shortcuts_mac.h`):

| On the PC keyboard | On the Mac |
|---|---|
| Ctrl | Command: Ctrl+C copies, Ctrl+click adds to a selection |
| Windows key | Control |
| Alt | Option, which also types the characters AltGr types on a PC |
| Alt+Tab | Command+Tab, the app switcher |
| Win+Tab | Mission Control |
| Ctrl+Win+← / → | the previous or next Space |
| Win+D | show the desktop |

A Mac lending its keyboard does the reverse: Command is sent as Ctrl and Control as the Windows key. Both **Command** keys switch computers, since a laptop has a single Control.

Keys a Mac lacks use the ones Apple puts in their place: Help is Insert, F13 Print Screen, F14 Scroll Lock, F15 Pause.

## To check on a real Mac

- Lending: the borrowed picture is drawn with OpenGL from its own thread, and each display window goes full screen in its own Space. Both are untested on macOS.
- Fields that ask for a password turn on secure input, which hides keys from event taps: while one is focused, typing stays on the Mac.
- Caps Lock is sent as one press per change. Media keys arrive as plain keys, so they don't change the system volume yet.

## Next

1. **New displays.** macOS has no public API. `CGVirtualDisplay`, a private one used by DeskPad and BetterDisplay, creates them without a driver, but may change with any macOS update.
2. **Sound.** Speakers and microphone with Core Audio. The virtual ones need [BlackHole](https://github.com/ExistentialAudio/BlackHole), installed separately as VB-CABLE is on Windows.
3. **Camera.** The real one with AVFoundation. The virtual one needs a Camera Extension, which must be signed with an Apple Developer ID and notarized.
4. **Package.** A signed and notarized `.dmg`, and updates.
