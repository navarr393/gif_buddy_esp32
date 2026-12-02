# GIF Buddy (ESP32 firmware)

A little desk companion on a **Waveshare ESP32-S3 Touch AMOLED 1.75"** round
display. Send it GIFs and stickers from the
[GIF Buddy app](https://github.com/navarr393/gif_buddy), and between GIFs it
keeps you company with animated robot eyes, a pomodoro timer and a speedcube
timer.

## Features

- **GIFs and stickers** pushed over local Wi-Fi from the phone app, filling the
  round screen, at their own speed, with a loading animation while they arrive.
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

## Build and flash

Uses [PlatformIO](https://platformio.org/) (the `pioarduino` platform pinned in
`platformio.ini`; the stock espressif32 platform is too old):

```sh
pio run -t upload          # build and flash
pio device monitor         # serial log at 115200
```

On first boot the screen shows **SET UP WI-FI**: open the app and tap
**Add device**. The board is then at `http://gif-buddy.local/` (or the IP shown
in the app / serial log).

## HTTP API (port 80)

| Endpoint | What it does |
| --- | --- |
| `GET /` | liveness, IP, signal |
| `POST /gif` | upload a GIF (raw bytes, `application/octet-stream`, up to 4 MB) |
| `GET /gif` | upload buffer status |
| `GET /loading` | show the loading screen (the app calls it while downloading) |
| `GET /scale?mode=full\|native` | fill the screen (default) or 1:1 |
| `GET /rotate?deg=0\|90\|180\|270` | match how the screen is mounted |

## Notes

- Fonts are Barlow (SIL Open Font License, `fonts/barlow/OFL.txt`), converted
  by `tools/make_fonts.py` into `include/fonts_aa.h`.
- `lib/AnimatedGIF` is bitbank2's AnimatedGIF (Apache-2.0), vendored to allow
  GIFs up to 1024 px wide.
- More detail on the architecture is in `CLAUDE.md`.
