# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

`gif_buddy` is firmware for a **Waveshare ESP32-S3 Touch AMOLED 1.75"** (466×466 round panel, CO5300 controller, QSPI interface, CST9217 touch, 8 MB OPI PSRAM, 16 MB flash), mounted in a 3D-printed desk buddy. It plays GIFs/stickers pushed from the phone app (`gif_buddy` Flutter app) over the LAN, and between GIFs it's a little desk companion with animated robot eyes, a pomodoro timer and a speedcube timer.

Screens, left to right (swipe; dragging right-to-left goes to the one on the right):

```
[GIF]  ←→  eyes (boot screen)  ←→  pomodoro  ←→  cube timer
```

The GIF screen only exists once a GIF has been sent; sending one jumps to it from any screen (the loading screen shows while it arrives). Holding a finger on the eyes opens the Wi-Fi setup screen.

## Build, flash, monitor

PlatformIO CLI lives at `~/.platformio/penv/bin/pio` (not always on `PATH`).

```bash
~/.platformio/penv/bin/pio run -e esp32-s3-devkitm-1            # build
~/.platformio/penv/bin/pio run -t upload                         # flash
~/.platformio/penv/bin/pio device monitor                        # serial @ 115200
~/.platformio/penv/bin/pio run -t upload -t monitor              # all three
```

After changing `lib_deps` or `platform` in `platformio.ini`:

```bash
~/.platformio/penv/bin/pio pkg install -e esp32-s3-devkitm-1
~/.platformio/penv/bin/pio project init --ide vscode -e esp32-s3-devkitm-1
```

…then **Developer: Reload Window** in VS Code to refresh clangd's include path. Squiggles about `Arduino.h not found` / `Unknown type name 'Arduino_Canvas'` are clangd-only and clear after reload; the PlatformIO build itself doesn't use them.

## Platform constraints (non-obvious)

- **Must use the `pioarduino` platform fork** (pinned in `platformio.ini`), not stock `espressif32`. The GFX library needs Arduino-ESP32 v3.x headers (`esp32-hal-periman.h`); the stock platform still ships v2.x and fails to compile.
- **Memory config is load-bearing:** `board_build.arduino.memory_type = qio_opi` + `board_build.flash_mode = qio`. Changing these breaks PSRAM or the AMOLED bus.
- `ARDUINO_USB_CDC_ON_BOOT=1` + `ARDUINO_USB_MODE=1` route `Serial` to native USB-CDC; without them the monitor stays blank.

## Display architecture (don't skip this)

Three-layer stack, set up at file scope in `src/main.cpp`:

```
Arduino_ESP32QSPI (bus)  →  Arduino_CO5300 (driver)  →  Arduino_Canvas (framebuffer)  ↘ flush() ↘ panel
```

**Always draw to the `Arduino_Canvas` (`gfx`) and call `gfx->flush()` once per frame.** Drawing primitives directly into `Arduino_CO5300` issues hundreds of small QSPI transactions and the panel desyncs — early debug showed text/circles rendering as the fragment "ello!" until we switched to canvas+flush. The canvas lives in PSRAM (466×466×2 = ~434 KB).

**The panel is mounted turned 90°** (desk-buddy print), and the CO5300 can only flip, not rotate. So `rotation` (quarter turns, saved in Preferences, set via `/rotate`) is applied in software: `gfx->setRotation(rotation)` for canvas drawing, and the same mapping in `fbPut()` (GIF pixels) and `plotCov()` (smooth drawing) for direct framebuffer writes. Those three must stay identical or shapes won't line up.

Two more gotchas:

- `setBrightness()` lives on `Arduino_CO5300`, not on the base `Arduino_GFX`. Keep `output` typed as `Arduino_CO5300 *`, not the base class — otherwise it won't compile.
- GFX 1.6.x dropped/renamed the color name macros, and `WHITE` collides with ESP-IDF's `FWRITE`. Use raw RGB565 hex: `0x0000` black, `0xFFFF` white, `0xF800` red, `0x07E0` green, `0x001F` blue, `0xFFE0` yellow, `0xF81F` magenta.

Pin map (CO5300, QSPI) is `#define`d at the top of `main.cpp`: CS=12, SCLK=38, SDIO0–3=4,5,6,7, RESET=2.

## Network architecture

The phone is the bridge between the internet (Giphy) and the ESP32; the ESP32 only listens on the LAN. Hostname and mDNS service name are both `gif-buddy`, so the device is reachable at `http://gif-buddy.local/` on networks that resolve mDNS.

**Wi-Fi credentials are not in the source** (`src/provision.cpp/.h`). They're kept in NVS (Preferences namespace `wifi`) and set from the app over **Bluetooth LE**: the board always advertises "GIF Buddy XXXX" with a custom GATT service (status / networks / command characteristics, JSON payloads; UUIDs and format documented at the top of `provision.cpp`, mirrored in the app's `lib/ble_setup.dart`). Every characteristic requires an authenticated, encrypted link: the first time, the board shows a 6-digit passkey on screen that the phone types in (NimBLE, display-only IO, bonded). A new network is saved only after the board actually joins it, so a wrong password never loses a working setup. The same JSON commands are accepted as lines over USB serial (handy for development): `{"cmd":"connect","ssid":"...","pass":"..."}`. Wi-Fi joins in the background (`provLoop()` from `loop()`); mDNS starts on the first IP.

Endpoints served by `AsyncWebServer` on port 80:

- `GET /` — plain-text liveness + IP + RSSI
- `GET /gif` — JSON: `{ready, size, capacity}` of the upload buffer
- `POST /gif` — raw bytes (send `Content-Type: application/octet-stream`). Body handler streams chunks into `gifBuf` in PSRAM, flips `gifReady=true` on the final chunk and sets `gifArrived` so `loop()` switches to the GIF screen. Optional `?scale=full|native`.
- `GET /scale?mode=full|native` — how GIFs are sized: `full` (default) scales to cover the round panel, cropping overflow; `native` is 1:1 centered. Saved in Preferences.
- `GET /loading` — shows the loading screen (the app calls it as soon as a GIF is picked, while it's still downloading from Giphy). Upload progress then drives the ring; it times out after 30 s if nothing arrives.
- `GET /rotate?deg=0|90|180|270` — how the panel is mounted. Saved in Preferences (default 90°).

`AsyncWebServer` runs on its own FreeRTOS task, so the main `loop()` (which renders frames) is not blocked by request handling. The single shared GIF buffer is `ps_malloc`'d in `setup()` (capacity `GIF_MAX_BYTES`, currently 4 MB) and never resized.

## GIF data path

Once `POST /gif` completes, `loop()` `gif.open()`s the in-PSRAM buffer with the **vendored** `lib/AnimatedGIF` (bitbank2; vendored so `MAX_WIDTH` could be raised from 480 to 1024 — wider GIFs failed to open). Decoding is in raw-palette mode: `GIFDraw()` writes each line straight into the canvas framebuffer with `fbPut()` (applies rotation and the `full` scale), skipping transparent pixels. Measured on this board, that beat "cooked"/turbo decoding (its frame buffer sits in slow PSRAM, and in raw mode turbo never calls the callback → black screen) and staging/rotating whole frames. Disposal method 2 ("restore to background") is honoured by clearing the previous frame's area (`clearGifRect`, row `memset`) — stickers leave trails without it. Frame timing subtracts the time already spent decoding/sending, and delays ≤ 10 ms are treated as 100 ms like browsers do.

Concurrency: the upload runs on the `AsyncWebServer` task while `loop()` renders, so they coordinate through `volatile` flags — `gifBusyUploading`, `gifNeedsReopen`, `gifArrived`, `loadingSinceMs`, plus `gifReady`/`gifSize`/`gifUploadError` for the endpoints.

## Screens, touch and drawing

- **Touch** (`touchTask`, core 0, SensorLib `TouchDrvCSTXXX` on SDA 15 / SCL 14): turns touches into tap / swipe / long-press / finger-down events in a FreeRTOS queue that `loop()` drains. The touch layer reports coordinates a half-turn from the panel; `panelToScreen()` undoes that and `rotation`. Finger-down events exist so the cube timer can start/stop the instant the finger lands.
- **Eyes** (`drawEyes`): two rounded-rectangle robot eyes with a glow that look around, blink (sometimes twice) and now and then go happy (arch cut) or suspicious (squint). A running pomodoro shows as a thin ring around them.
- **Pomodoro**: focus / short / long break (every 4th), presets 25/5, 50/10, 15/3 (chip at the top, saved), play/pause, restart (twice = full reset), skip. When a phase ends it jumps to this screen and pulses until tapped.
- **Cube timer**: WCA-style 20-move scrambles, optional 15 s WCA inspection (+2 after 15 s, DNF after 17 s; chip toggles it, saved), start/stop on touch-down, best and ao5 (DNF rules), new scramble, clear session.
- **Wi-Fi setup screen**: shown with no saved network, while pairing (passkey), while joining a network the phone sent, and on a long-press of the eyes.
- **Smooth drawing**: all text and shapes are anti-aliased (edge pixels blended by coverage): `aaRingAt`/`ringArc`/`arcAt`, `aaFillCircle`, `aaFillEllipse`, `aaFillRoundRect`, `aaFillTriangle`, `aaLine`, and 4-bit fonts from `include/fonts_aa.h` (`centerText`, `monoDigits`; digits get equal-width slots). Two performance rules learned the hard way: (1) **runs of fully covered pixels go out as canvas fills** (`RowPainter`), only edge pixels are blended one by one; (2) **the framebuffer pointer must be a plain global** (`canvasFb`) — a function-local `static` in `plotCov()` cost ~4 µs per pixel (its init guard) and dropped the eyes from 21 to 8 fps.

## Fonts

`tools/make_fonts.py` (needs Pillow + fontTools) renders Barlow (`fonts/barlow/`, SIL OFL) into `include/fonts_aa.h`: text sizes `F_T10/T12/T14/T18` and number sizes `F_N42/N50/N58/N62`, each matched to the cap height of the U8g2 font it replaced. Re-run it after changing sizes or characters.

## Source layout (only the non-obvious bits)

- `src/main.cpp` — display, GIF player, screens, touch, smooth drawing, HTTP server.
- `src/provision.cpp/.h` — saved Wi-Fi + Bluetooth LE setup service (NimBLE, ArduinoJson).
- `lib/AnimatedGIF/` — vendored GIF decoder (Apache-2.0), `MAX_WIDTH` raised to 1024.
- `include/fonts_aa.h` — generated smooth fonts (see Fonts).
- `src/secrets.h` — gitignored; **no longer used** (Wi-Fi comes from NVS / the app).
- `src/gengar/` + `src/gengar_frames.h` — the old baked-in Gengar boot frames; **no longer referenced** (the robot eyes replaced them), kept for reference.
- `sample.ino` (project root, NOT in `src/`) — the original Waveshare reference sketch. **Do not move it into `src/`** — PlatformIO converts `.ino` → `.cpp` and compiles everything in `src/`, so it would conflict with `main.cpp`. `build_src_filter` does not help because the filter runs after the `.ino` conversion.
- `e_badge/` — a **separate Arduino IDE sketch** for a different badge (240×240 GC9A01 TFT + LED matrix); see `e_badge/README.md`. Not built by PlatformIO and not related to this firmware's code.
- `test/` — PlatformIO scaffolding, unused.

## Operational notes

- **Don't run a VS Code build and a CLI build at the same time** — they race on `.pio/libdeps` and leave it half-populated (symptom: stray `.cpp` files, no headers). Fix: `rm -rf .pio` and rebuild from scratch.
- `default_16MB.csv` partition table is required for the 16 MB flash size declared in `platformio.ini`; changing the partition table changes the maximum sketch size.
