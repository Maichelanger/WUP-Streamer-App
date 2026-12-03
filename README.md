# WARNING

This program was made with Claude. If you're not comfortable with that, **do not use this program**.

# WUP Streamer

Use a Wii U GamePad as a second screen and a controller for a Windows PC, over Wi-Fi, without a Wii U.

**wupscreen** streams a monitor to the GamePad (with sound and the mouse cursor), turns the GamePad's buttons and
sticks into a virtual Xbox 360 controller, serves its gyroscope and accelerometer to emulators (CemuhookUDP/DSU), and can
use its touch screen as a mouse.

This is a fork of wup-stream by ravensclawx (its original repository has since been removed), which made the hard part:
the GamePad-side app, and **libwupstream**, the library that encodes pictures for the GamePad's own H.264 decoder
and talks to it. The current GamePad app and library (for the new Homebrew Menu) come from
[wozt/wup-stream](https://github.com/wozt/wup-stream). `host/app/` (wupscreen) is what this fork adds. Everything is GPL-3.0-or-later, as upstream.

## What it does

| | |
|---|---|
| **Video** | One monitor, letterboxed to the GamePad's 854x480, 59.94 frames a second. The mouse cursor is drawn on it (Desktop Duplication frames don't have one). |
| **Sound** | Whatever the PC plays on its default output device (WASAPI loopback), on the GamePad's speaker. The PC keeps playing it too. |
| **Controller** | A virtual Xbox 360 controller (ViGEmBus): D-pad, sticks and clicks, A/B/X/Y, L/R as bumpers, ZL/ZR as triggers, +/- as Start/Back, HOME as Guide. A game's rumble drives the GamePad's motor. |
| **Motion** | A DSU server on `127.0.0.1:26760`: gyroscope, accelerometer, touch, battery and buttons. Add it as a server in an emulator's motion settings. |
| **Touch as a mouse** | The **TV button** switches it on and off. Touch = left button (drag works). Other hand: **ZL** while touching = right click, **L** while dragging = scroll. `hand = left` mirrors it (ZR, R). |
| **Quit** | HOME + MINUS on the GamePad, or hold HOME + B for 2 seconds (the GamePad app's own quit, which also works mid-stream). |

## Requirements

- A Wii U GamePad with firmware 7677 (Nintendo's last) running **WUP Stream 2.0.0 or later** from the current Homebrew
  Menu (version 2), on the same network as the PC (see "The GamePad side"). WUP Stream 1.x only runs on the older menu.
- Windows 10 or later.
- [ViGEmBus](https://github.com/nefarius/ViGEmBus), the virtual controller driver (the project is retired; its last
  release still installs). Without it wupscreen still streams, but without the controller.
- To build: [MSYS2](https://www.msys2.org) (UCRT64 shell).

## Build

In an **MSYS2 UCRT64** shell:

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-toolchain mingw-w64-ucrt-x86_64-nasm make git
git clone --recurse-submodules <this repository's URL>
cd <the folder>
sh build.sh                       # -> build/host/wupscreen.exe
```

The first build clones and patches x264 (needs internet) and takes a few minutes. The program is linked statically: the
`.exe` runs from Explorer too.

## Run

Open **WUP Stream** on the GamePad ("Waiting for a Stream"), then run `build/host/wupscreen.exe`. It finds the GamePad
by itself. On the first run it writes `wupscreen.ini` next to the `.exe`.

Options: `--pad IP` (a GamePad's address), `--mouse` (touch mouse on from the start), `--motion-debug` (print the raw
accelerometer and gyroscope), `--gyro-cal DEGREES` (hold ZR while turning the GamePad exactly that much around one axis,
release: prints the gyroscope's scale).

### Settings: `wupscreen.ini`

| Key | Default | |
|---|---|---|
| `pad_ip` | empty | A GamePad's address; empty = the first one found. |
| `hand` | `right` | The hand that touches. `right`: L scrolls, ZL right-clicks. `left`: R and ZR. |
| `touch_mouse` | `off` | Start with the touch mouse on. |
| `monitor` | `0` | Which output of the graphics card to stream (0, 1, ...). |
| `audio` | `on` | Send the PC's sound. |
| `positional_abxy` | `on` | Xbox layout by position (Wii U A, the right button, becomes Xbox B). `off`: by letter. |
| `stick_deadzone` | `0.08` | 0 to 0.5. |
| `cursor_size` | `1.6` | The mouse cursor's size on the GamePad. |
| `scroll_speed` | `6` | Scrolling with L held. |
| `encoder` | `intra-refresh=1:keyint=20` | x264 options (see "The picture"). |
| `crf`, `kbps` | library's: 18, 10000 | Quality, and the most data per second. |

Environment variables `WUPSTREAM_X264`, `WUPSTREAM_CRF`, `WUPSTREAM_KBPS` (and `WUPSTREAM_DEBUG`, `WUPSTREAM_DROP`,
`WUPSTREAM_DUMP`, see `host/wupstream.h`) override the file.

### Emulators

Add a DSU (CemuhookUDP) server at `127.0.0.1:26760` in the emulator's motion settings; the Xbox 360 controller shows up
by itself. The gyroscope's scale was measured on a real GamePad and the axes were tuned with Lichii; another emulator
that expects different axes may need `ACCEL_SRC/SIGN` and `GYRO_SRC/SIGN` changed at the top of the DSU section of
`host/app/main.cpp`. While the touch mouse is on, the DSU touch is paused.

### The picture

The GamePad's decoder drifts: a mistake in one frame carries into the next ones until a keyframe, which looks like
"datamoshing" when there is a lot of movement. Keyframes clear it, but cost a roll at the top of the picture and a very
large frame. The default (`intra-refresh=1:keyint=20`) refreshes a strip of the picture in every frame instead and clears
the mistakes within 20 frames, without either. This was tested on one GamePad with several settings; neither the
quantizer, adaptive quantization, the bitrate cap nor the length of motion vectors changed the drifting.
`encoder = intra-refresh=0:keyint=infinite` is the library's old behaviour.

### Limits

- Capturing uses Windows' Desktop Duplication: exclusive-fullscreen games, protected video and the UAC prompt can come out
  black. Borderless windowed works.
- A normal program can't send the mouse to elevated (administrator) windows; run wupscreen as administrator for that.
- One GamePad, one monitor. The microphone, camera, NFC and infrared are not used (libwupstream has the microphone and the camera).
- Only tested on the author's GamePad and PC, with Lichii.

### When the picture glitches

`python3 tools/padwatch.py` shows the GamePad's own log, every 5 seconds: what changed in `keyframes`, `lost` and `resent`
(Wi-Fi dropped packets), `stalls` (the decoder ran dry: a frame came late), `full`, and the pad's slowest loop in
`gap-ms`. Use 5 GHz Wi-Fi, or a wire for the PC. `tools/drcverify.py` checks that a stream from the patched x264 is valid
for the GamePad's decoder, in software; it is for changes to `host/x264-drh-mode.patch`.

## How wupscreen works

A few threads around libwupstream. The main loop hands it one picture per GamePad refresh (the library paces it to the
screen) and one refresh's worth of sound. A capture thread turns Desktop Duplication frames into the letterboxed picture
and draws the cursor. An input thread handles the GamePad's reports as they come, about 180 a second: the Xbox 360
controller, the DSU server, the touch mouse, and a learned zero point for the gyroscope. A sound thread records the PC's
output, resamples it to 48 kHz and keeps a small buffer, nudging its rate to follow the GamePad's clock. A small thread
answers the emulators' DSU requests.

Layout: `host/app/main.cpp` (wupscreen), `host/wupstream.c` and `.h` (libwupstream), `host/x264-drh-mode.patch`, `pad/` (the
GamePad's app), `third_party/ViGEmClient` (a git submodule, MIT), `tools/`, `build.sh`.

## Using libwupstream

```c
#include "wupstream.h"

wupstream *pad = wupstream_open(NULL, 30000);       /* the first GamePad waiting on the network */
wupstream_input_t in;
while (wupstream_input(pad, &in) == 0) {            /* buttons, sticks, touch, motion */
    /* draw 854 x 480 pixels */
    wupstream_frame(pad, pixels, 854 * 4, WUPSTREAM_RGBA);   /* returns when it went out: one per refresh, 59.94 a second */
    wupstream_audio(pad, samples, n);                         /* 48 kHz stereo: 800.8 frames per video frame */
}
wupstream_close(pad);
```

`build.sh` builds `build/host/libwupstream.a` on the way (x264 with the GamePad patch and `wupstream.c`). Link it with
`-lm -lpthread` (and on Windows `-lws2_32 -lwinmm`). The GamePad and the computer must be on the same network.

What a program gets: the picture and sound out; buttons, both sticks (and their clicks), the touch screen, the
accelerometer and gyroscope, the volume slider, the battery (percent, charging, plugged in) the microphone
(`wupstream_mic`: 16-bit mono, 48 kHz) and the camera (`wupstream_camera`: 640x480 H.264) in; the rumble motor (`wupstream_rumble`) and the screen's brightness
(`wupstream_backlight`, 1..6, or 0 = off) out. Several GamePads: one `wupstream_open` each. Not there: NFC, infrared.

Brightness: six levels, the pad's own table (its EEPROM; the Wii U's five levels are the first five, or with its
brighter mode the top two move one up). A program's level lasts while it streams; `keep` makes it wupstream's own level (kept in wupstream's
config, used at every start and between streams). Nintendo's level (the pad's EEPROM, which the Wii U and Nintendo's
mode use) is only read, as the default before anything was kept; it is never changed.

A program slower than the GamePad's screen needs nothing special: the library sends the last picture again in
between. libwupstream contains x264 (GPL): programs that link it must be GPL-compatible.

## The GamePad side

`pad/` is **WUP Stream**, the app that runs on the GamePad under the Homebrew Menu. This repository's copy is version
2.0.0, for Homebrew Menu 2. WUP Stream 1.x was built for the previous menu: Homebrew Menu 2 says "this app was made for a
previous version" and refuses to run it. (Version 2 hands frames to libwup's video driver, where 1.x wrote to the decoder's
hardware directly.)

- **Install or update:** from the Homebrew Menu's App Store (the upstream README's way), if it still lists WUP Stream.
- **Build it yourself:** with [libwup](https://github.com/ravensclawx/wup-homebrew/tree/main/libwup) (wup-homebrew 2)
  checked out next to this folder:

```
python3 ../wup-homebrew/libwup/tools/wupbuild.py pad                       # -> build/apps/wup_stream.wup
python3 ../wup-homebrew/libwup/tools/wuplink.py build/apps/wup_stream.wup   # press Y in the Homebrew Menu first: it is kept and started
```

Open it from the Homebrew Menu ("Waiting for a Stream"), then start a program here. Only GamePad firmware 7677
(Nintendo's last) is supported. The GamePad joins Wi-Fi in the Homebrew Menu's settings. While WUP Stream runs, hold
**HOME + B for 2 seconds** to quit to the Homebrew Menu, even during a stream; while it is only waiting, **B** alone quits.
The pad also broadcasts a log line every 5 seconds while a stream runs (UDP port 28803, read by `tools/padwatch.py`).

## How it works

**Install.** The stock firmware in Product1 gets one change: the call that picks the boot app (LVC 0x63a0e) goes to
a 104-byte hook in 160 bytes of unused strings. On every normal boot the hook loads the loader from flash 0x20000;
with A held the loader loads wupstream from 0x30000 (checked by CRC) and runs it, otherwise the stock firmware boots.
The slots are outside both firmware banks. A GamePad firmware update rewrites a bank and drops the hook.

**Storage.** The saved network is one 4 KB flash sector at 0x10000, outside both banks.

**The decoder's rules** (measured on the pad). Its screen refreshes 59.94 times a second, the decoder starts at most
one frame per refresh, and when a refresh comes with nothing queued it often stops until the next keyframe. So the
library sends exactly one frame per refresh, in step with the pad's screen (the pad reports its timing), and keeps two
frames queued on the pad as a cushion (33 ms). Wi-Fi loses packets; the cushion gives the time to ask for a lost one
again, so a loss does not cost a keyframe.

**Protocol.** Everything is UDP; the pad listens on port 50000.

| Direction | Message |
|---|---|
| pad → broadcast:50001 | `B`: announces itself while waiting |
| PC → pad | `H`: hello and keepalive (every 250 ms); it also asks for the microphone and says the brightness |
| PC → pad | `V`: video, a piece of a frame's raw slice data |
| PC → pad | `A`: 48 kHz PCM audio |
| PC → pad | `R`: the rumble motor on or off |
| PC → pad | `Q`: done |
| pad → PC | `I`: the 128-byte input report, time since the screen's refresh, frames waiting, "send a keyframe" |
| pad → PC | `M`: the microphone's samples, when the PC asked for them in its hello |
| pad → PC | `N`: these packets are missing, send them again |

The full details are in `pad/stream/stream.c`.

## Credits and licence

- The original GamePad-side app, libwupstream, the x264 patch and the protocol: ravensclawx, in wup-stream (the original
  repository has been removed) and [wup-homebrew](https://github.com/ravensclawx/wup-homebrew), the Homebrew Menu and the
  libwup SDK the GamePad app is built with.
- The updated GamePad app (2.0.0, for the new Homebrew Menu) and libwupstream with camera support in `pad/` and
  `host/wupstream.*`: taken from [wozt/wup-stream](https://github.com/wozt/wup-stream).
- wupscreen (`host/app/`), `build.sh` and `tools/padwatch.py`: this fork.
- [x264](https://www.videolan.org/developers/x264.html) (GPL-2.0-or-later), fetched and patched by `build.sh`;
  [ViGEmClient](https://github.com/nefarius/ViGEmClient) by Nefarius (MIT), a submodule.

GPL-3.0-or-later ([LICENSE](LICENSE)), as wup-homebrew. libwupstream links x264 (GPL-2.0-or-later).
