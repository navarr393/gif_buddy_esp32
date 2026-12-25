# GIF Buddy ESP32 firmware

[![Buy me a coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/algotechdesign)

Two hardware targets are kept in this repository:

| Firmware | Hardware | Getting started |
| --- | --- | --- |
| **Desk buddy** (PlatformIO) | Waveshare ESP32-S3 Touch AMOLED 1.75" (466×466 round CO5300 QSPI display, CST9217 touch) | [Desk buddy](#desk-buddy-platformio) below, `platformio.ini`, `src/` |
| **Arduino e-badge** | ESP32-S3-WROOM-1-N8R8, 240×240 GC9A01 SPI TFT, optional 8×8 WS2812B matrix | [Badge setup, wiring, and flashing guide](e_badge/README.md) |

## Desk buddy (PlatformIO)

A little desk companion on the round AMOLED. Send it GIFs and stickers from the
companion app, and between GIFs it keeps you company with animated robot eyes,
a pomodoro timer and a speedcube timer.

- **GIFs and stickers** pushed over local Wi-Fi from the app, filling the round
  screen at their own speed, with a loading animation while they arrive.
- **Robot eyes** that look around, blink and react, shown at start-up.
- **Pomodoro timer**: focus and break sessions, presets, touch buttons.
- **Speedcube timer**: random WCA scrambles, 15 s inspection with +2/DNF,
  best and average of 5.
- **Wi-Fi setup over Bluetooth**: no passwords in the code. The app finds the
  board, you confirm a 6-digit code shown on its screen, pick your network,
  and the app saves the board's address for you.
- **Smooth drawing**: anti-aliased text and shapes on the AMOLED.

Swipe between screens: `[GIF] ← eyes → pomodoro → cube timer`. Hold the eyes
to open the Wi-Fi setup screen.

### Build and flash

Uses [PlatformIO](https://platformio.org/) (the `pioarduino` platform pinned in
`platformio.ini`; the stock espressif32 platform is too old):

```sh
pio run -t upload          # build and flash
pio device monitor         # serial log at 115200
```

On first boot the screen shows **SET UP WI-FI**: open the app and tap
**Add device**. The board is then at `http://gif-buddy.local/` (or the IP shown
in the app / serial log).

The root `platformio.ini` builds only the desk buddy. It does **not** build the
Arduino e-badge sketch; their display pins, flash settings and drivers differ,
so don't flash one onto the other's hardware.

### HTTP API (port 80)

| Endpoint | What it does |
| --- | --- |
| `GET /` | liveness, IP, signal |
| `POST /gif` | upload a GIF (raw bytes, `application/octet-stream`, up to 4 MB) |
| `GET /gif` | upload buffer status |
| `GET /loading` | show the loading screen (the app calls it while downloading) |
| `GET /scale?mode=full\|native` | fill the screen (default) or 1:1 |
| `GET /rotate?deg=0\|90\|180\|270` | match how the screen is mounted |

Fonts are Barlow (SIL Open Font License, `fonts/barlow/OFL.txt`), converted by
`tools/make_fonts.py` into `include/fonts_aa.h`. `lib/AnimatedGIF` is bitbank2's
AnimatedGIF (Apache-2.0), vendored to allow GIFs up to 1024 px wide. More detail
on the architecture is in `CLAUDE.md`.

## Arduino e-badge

The Arduino sketch receives GIFs over Wi-Fi and displays them on the round TFT.
Messages sent from the companion app scroll on the LED matrix. It also supports
an optional LittleFS startup JPEG. Received GIFs/text reset on reboot.

1. Download or clone this repository.
2. Copy `e_badge/BadgeSecrets.example.h` to `e_badge/BadgeSecrets.h` and enter your Wi-Fi credentials.
3. Open `e_badge/e_badge.ino` in Arduino IDE.
4. Follow the [Arduino flashing guide](e_badge/README.md#3-flash-the-custom-e-badge-pcb).

For hardware without the custom PCB, see the [DevKit wiring and setup guide](e_badge/README.md#4-use-a-development-board-instead-of-the-badge-pcb).
Full GIF reception requires a PSRAM-equipped board; ordinary ESP32-WROOM DevKits
without PSRAM cannot run this GIF receiver's playback path.

Your Wi-Fi credentials and personal startup JPEG are intentionally not included.
Add your own photo using the instructions in `e_badge/data/README.txt`.

## Companion Flutter app

**[GIF Buddy Flutter app →](https://github.com/navarr393/gif_buddy)**

The app README explains how to install Flutter, obtain a GIPHY API key, run the
app, and send GIFs and stickers. For the desk buddy, set it up with **Add
device** (Bluetooth); for the e-badge, use `gif-buddy.local` or the badge's IP
address in the app settings. The current app no longer sends text messages, so
the e-badge's scrolling-text feature isn't used by it.
