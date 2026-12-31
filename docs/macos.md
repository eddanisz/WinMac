# macOS

[← Back to building](building.md)

> [!WARNING]
> Work in progress. Mirroring has been used on a real Mac; new displays only compile in CI so far.

## What works so far

| | macOS |
|---|:---:|
| Use another computer's monitors, mirroring this Mac's displays | first version |
| Use them as new displays (Extend, Mirror and extend) | first version, private API |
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
| Create displays | `CGVirtualDisplay` (private), arranged with `CGConfigureDisplayOrigin` | `virtual_displays_mac.mm`, `target_mac.cpp` |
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

## New displays

For **Extend** and **Mirror and extend**, Pontella creates displays the size of the other computer's monitors with `CGVirtualDisplay`. macOS has no public API for this; DeskPad and BetterDisplay use the same private one, without a driver. A macOS update could change or remove it: Pontella then says so, and Mirror keeps working.

Where it fits, macOS draws each one at twice the size (HiDPI: Pontella declares them as dense as a Retina screen, and macOS chooses 2x by itself) and Pontella scales the picture down to the monitor: text is as sharp as on a Retina screen and things keep the size they have on that monitor. That covers 1080p and 1440p monitors. A 4K one is drawn as macOS's own default for 4K, laid out as 2560×1440. Larger ones are drawn as they are. To check, run `system_profiler SPDisplaysDataType` while they are in use: for a 1080p monitor, *Resolution* says 3840 x 2160 and *UI Looks like* 1920 x 1080.

They are placed to the right of this Mac's own displays, aligned with the bottom edge, and laid out among themselves as on the other computer. Move them in System Settings → Displays while they are in use: Pontella remembers where they were for that set of monitors. They disappear when Pontella stops using them.

### Picture quality

On Apple silicon, VideoToolbox encodes at a constant quality (0.95), capped at 80 Mbps per display while the screen changes a lot. When the screen stops, the last frame is sent again so it gets back the detail the cap took away. Intel Macs use 25 Mbps.

To tune it, open Pontella from Terminal with `open`, so it keeps its own permissions (started directly, macOS asks them again for Terminal), and its messages go to a file on the Desktop:

```bash
open -a Pontella --env PONTELLA_VIDEO_STATS=1 --env PONTELLA_QUALITY=0.95 --env QT_FORCE_STDERR_LOGGING=1 --stderr ~/Desktop/pontella.log
```

`PONTELLA_VIDEO_STATS=1` writes every 5 seconds, for each display, the size sent and the size drawn, frames per second, Mbps, and how long frames take to reach Pontella after macOS draws them and to be encoded. `PONTELLA_QUALITY` goes from 0.3 to 1.0 (0.95 by default): higher is sharper and uses more network.

### With the lid closed

A Mac laptop sleeps when its lid closes unless an external display, keyboard and power are connected. The displays Pontella creates don't count, so to use it closed with only the other computer's monitors, turn lid sleep off while you need it:

```bash
sudo pmset -a disablesleep 1
```

and back on afterwards with `sudo pmset -a disablesleep 0`. Keep it on power and somewhere it can cool down.

## To check on a real Mac

- New displays: that they come online with the lid closed, and that the pointer and the picture line up on them.
- Lending: the borrowed picture is drawn with OpenGL from its own thread, and each display window goes full screen in its own Space. Both are untested on macOS.
- Fields that ask for a password turn on secure input, which hides keys from event taps: while one is focused, typing stays on the Mac.
- Caps Lock is sent as one press per change. Media keys arrive as plain keys, so they don't change the system volume yet.

## Next

1. **Sound.** Speakers and microphone with Core Audio. The virtual ones need [BlackHole](https://github.com/ExistentialAudio/BlackHole), installed separately as VB-CABLE is on Windows.
2. **Camera.** The real one with AVFoundation. The virtual one needs a Camera Extension, which must be signed with an Apple Developer ID and notarized.
3. **Package.** A signed and notarized `.dmg`, and updates.
