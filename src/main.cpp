#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ESPAsyncWebServer.h>
#include <Arduino_GFX_Library.h>
#include <AnimatedGIF.h>
#include <Preferences.h>
#include "fonts_aa.h"         // smooth fonts (tools/make_fonts.py)
#include <Wire.h>
#include <TouchDrv.hpp>      // CST9217 touch (SensorLib)

#include "provision.h"       // Wi-Fi from flash, set up over Bluetooth by the app

#define LCD_SDIO0 4
#define LCD_SDIO1 5
#define LCD_SDIO2 6
#define LCD_SDIO3 7
#define LCD_SCLK  38
#define LCD_RESET 2
#define LCD_CS    12

#define LCD_WIDTH  466
#define LCD_HEIGHT 466
#define TOUCH_SDA  15
#define TOUCH_SCL  14


#define MDNS_HOSTNAME "gif-buddy"
#define HTTP_PORT     80

#define GIF_MAX_BYTES (4 * 1024 * 1024)  // 4 MB cap per GIF 

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
    LCD_CS,
    LCD_SCLK,
    LCD_SDIO0,
    LCD_SDIO1,
    LCD_SDIO2,
    LCD_SDIO3);

Arduino_CO5300 *output = new Arduino_CO5300(
    bus,
    LCD_RESET,
    0,
    LCD_WIDTH,
    LCD_HEIGHT,
    6, 0, 0, 0);

Arduino_Canvas *gfx = new Arduino_Canvas(LCD_WIDTH, LCD_HEIGHT, output);

AsyncWebServer server(HTTP_PORT);
AnimatedGIF    gif;

static uint8_t       *gifBuf            = nullptr;
static size_t         gifSize           = 0;
static bool           gifReady          = false;
static const char    *gifUploadError    = nullptr;
static bool           gifOpened         = false;
static volatile bool  gifNeedsReopen    = false;
static volatile bool  gifBusyUploading  = false;
static volatile bool  gifArrived        = false;  // new upload done -> switch to the GIF screen
static int16_t        gifOriginX        = 0;
static int16_t        gifOriginY        = 0;
static volatile bool  gifScaleFull      = true;   // true = fill panel (default), false = native/centered
static float          gifScale          = 1.0f;   // dest = src * gifScale (computed at open)

// Loading screen state: set by /loading (app picked a GIF and is downloading
// it) or by an upload starting; cleared when the upload finishes.
static volatile uint32_t uploadTotal = 0, uploadReceived = 0;
static volatile uint32_t loadingSinceMs = 0;   // 0 = not loading
static const uint32_t    LOADING_TIMEOUT_MS = 30000;

// Screen rotation in quarter turns clockwise (0-3). The panel sits sideways in
// the desk-buddy print, so this is set over HTTP (/rotate?deg=90) and saved.
static volatile uint8_t rotation        = 1;
static Preferences    prefs;

// Write one pixel straight into the canvas framebuffer, applying the rotation.
// Much faster than gfx->drawPixel(), which goes through several layers per call.
static inline void fbPut(uint16_t *fb, int x, int y, uint16_t c) {
  if ((unsigned)x >= LCD_WIDTH || (unsigned)y >= LCD_HEIGHT) return;
  int fx, fy;
  switch (rotation) {
    case 1:  fx = LCD_WIDTH - 1 - y;  fy = x;                   break;  // 90 CW
    case 2:  fx = LCD_WIDTH - 1 - x;  fy = LCD_HEIGHT - 1 - y;  break;  // 180
    case 3:  fx = y;                  fy = LCD_HEIGHT - 1 - x;  break;  // 270 CW
    default: fx = x;                  fy = y;                   break;
  }
  fb[fy * LCD_WIDTH + fx] = c;
}


// ---- Drawing GIF lines ---------------------------------------------------------
// Called by AnimatedGIF once per decoded line (raw palette indexes). Pixels go
// straight into the canvas framebuffer with fbPut(), which applies rotation.
// Measured on this board, this is faster than the alternatives tried:
//  - "cooked" + turbo decoding: its frame buffer lives in slow PSRAM (and in
//    raw mode turbo never calls this function at all -> black screen)
//  - staging + rotating whole frames, or 16-row strips: extra copying cost
//    more than it saved; a rotated column only touches ~466 cache lines, which
//    the PSRAM cache already handles well.
// Transparent pixels are skipped so the previous frame shows through.

static uint32_t statLines = 0;   // lines actually drawn (0 = black screen)

// Frame disposal. Each GIF frame says what to do with its area once the next
// frame comes: 2 = "restore to background". Stickers (transparent GIFs) rely
// on it; without it, moving parts leave ghost trails. We clear that area to
// black just before the next frame draws.
static int prevX = 0, prevY = 0, prevW = 0, prevH = 0, prevDisposal = 0;

static void clearGifRect(int x, int y, int w, int h) {
  int dx0, dx1, dy0, dy1;
  if (gifScaleFull) {
    dx0 = gifOriginX + (int)(x * gifScale);  dx1 = gifOriginX + (int)((x + w) * gifScale);
    dy0 = gifOriginY + (int)(y * gifScale);  dy1 = gifOriginY + (int)((y + h) * gifScale);
  } else {
    dx0 = gifOriginX + x;  dx1 = dx0 + w;
    dy0 = gifOriginY + y;  dy1 = dy0 + h;
  }
  dx0 = max(dx0, 0); dy0 = max(dy0, 0);
  dx1 = min(dx1, LCD_WIDTH); dy1 = min(dy1, LCD_HEIGHT);
  if (dx1 <= dx0 || dy1 <= dy0) return;

  // A rotated rectangle is still a rectangle in the framebuffer, so find its
  // framebuffer corners once and clear whole rows with memset (fast), instead
  // of writing every pixel through the rotation (~40 ms for a full screen).
  int ax, ay, bx, by;
  switch (rotation) {
    case 1:  ax = LCD_WIDTH - dy1;  ay = dx0;                bx = LCD_WIDTH - dy0;  by = dx1;                break;
    case 2:  ax = LCD_WIDTH - dx1;  ay = LCD_HEIGHT - dy1;   bx = LCD_WIDTH - dx0;  by = LCD_HEIGHT - dy0;   break;
    case 3:  ax = dy0;              ay = LCD_HEIGHT - dx1;   bx = dy1;              by = LCD_HEIGHT - dx0;   break;
    default: ax = dx0;              ay = dy0;                bx = dx1;              by = dy1;                break;
  }
  uint16_t *fb = gfx->getFramebuffer();
  for (int y = ay; y < by; y++) memset(fb + y * LCD_WIDTH + ax, 0, (bx - ax) * sizeof(uint16_t));
}

static void GIFDraw(GIFDRAW *pDraw) {
  statLines++;
  if (pDraw->y == 0) {                         // first line of a new frame
    if (prevDisposal == 2) clearGifRect(prevX, prevY, prevW, prevH);
    prevX = pDraw->iX;  prevY = pDraw->iY;
    prevW = pDraw->iWidth;  prevH = pDraw->iHeight;
    prevDisposal = pDraw->ucDisposalMethod;
  }
  uint8_t  *s           = pDraw->pPixels;
  uint16_t *palette     = pDraw->pPalette;
  int       iWidth      = pDraw->iWidth;
  int       lineY       = pDraw->iY + pDraw->y;
  bool      hasTransp   = pDraw->ucHasTransparency;
  uint8_t   transparent = pDraw->ucTransparent;
  uint16_t *fb          = gfx->getFramebuffer();

  if (gifScaleFull) {
    // Nearest-neighbor scale. Each source line/pixel maps to a run of dest
    // rows/cols; floor() on both edges tiles with no gaps or overlap.
    float sc = gifScale;
    int dyStart = gifOriginY + (int)(lineY * sc);
    int dyEnd   = gifOriginY + (int)((lineY + 1) * sc);
    for (int dy = dyStart; dy < dyEnd; dy++) {
      if (dy < 0 || dy >= LCD_HEIGHT) continue;
      for (int lx = 0; lx < iWidth; lx++) {
        uint8_t idx = s[lx];
        if (hasTransp && idx == transparent) continue;
        uint16_t color   = palette[idx];
        int      canvasX = pDraw->iX + lx;
        int      dxEnd   = gifOriginX + (int)((canvasX + 1) * sc);
        for (int dx = gifOriginX + (int)(canvasX * sc); dx < dxEnd; dx++) fbPut(fb, dx, dy, color);
      }
    }
    return;
  }

  int dispX = gifOriginX + pDraw->iX;
  int dispY = gifOriginY + lineY;
  for (int x = 0; x < iWidth; x++) {
    uint8_t idx = s[x];
    if (hasTransp && idx == transparent) continue;
    fbPut(fb, dispX + x, dispY, palette[idx]);
  }
}

static void gifClose() {
  gif.close();
}

static void startServer() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    String body = "gif-buddy alive\n";
    body += "ip=" + WiFi.localIP().toString() + "\n";
    body += "rssi=" + String(WiFi.RSSI()) + " dBm\n";
    req->send(200, "text/plain", body);
  });

  server.on("/gif", HTTP_GET, [](AsyncWebServerRequest *req) {
    String resp = "{\"ready\":";
    resp += gifReady ? "true" : "false";
    resp += ",\"size\":" + String((uint32_t)gifSize);
    resp += ",\"capacity\":" + String((uint32_t)GIF_MAX_BYTES);
    resp += "}";
    req->send(200, "application/json", resp);
  });

  server.on("/scale", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (req->hasParam("mode")) {
      String m = req->getParam("mode")->value();
      gifScaleFull = (m == "full" || m == "fill");
      prefs.putBool("full", gifScaleFull);     // remembered across restarts
      if (gifOpened) gifNeedsReopen = true;  // recompute scale/origin, redraw
    }
    String resp = "{\"scale\":\"";
    resp += gifScaleFull ? "full" : "native";
    resp += "\"}";
    req->send(200, "application/json", resp);
  });

  // /loading - the app calls this as soon as you pick a GIF, so the loading
  // screen shows while the phone is still downloading it from Giphy.
  server.on("/loading", HTTP_GET, [](AsyncWebServerRequest *req) {
    uploadTotal = 0;
    uploadReceived = 0;
    loadingSinceMs = millis() | 1;            // never 0 (0 = not loading)
    req->send(200, "application/json", "{\"loading\":true}");
  });

  // /rotate?deg=0|90|180|270 - turn the picture to match how the screen is
  // mounted. Saved, so it survives restarts.
  server.on("/rotate", HTTP_GET, [](AsyncWebServerRequest *req) {
    if (req->hasParam("deg")) {
      int deg = req->getParam("deg")->value().toInt();
      rotation = ((deg % 360 + 360) % 360) / 90;
      prefs.putUChar("rot", rotation);
      if (gifOpened) gifNeedsReopen = true;   // redraw in the new orientation
    }
    req->send(200, "application/json", "{\"deg\":" + String(rotation * 90) + "}");
  });

  server.on(
      "/gif", HTTP_POST,
      [](AsyncWebServerRequest *req) {
        if (gifUploadError) {
          const char *err = gifUploadError;
          gifUploadError = nullptr;
          req->send(413, "text/plain", err);
          return;
        }
        String resp = "{\"ok\":true,\"size\":" + String((uint32_t)gifSize) + "}";
        req->send(200, "application/json", resp);
      },
      nullptr,
      [](AsyncWebServerRequest *req, uint8_t *data, size_t len,
         size_t index, size_t total) {
        if (!gifBuf) {
          gifUploadError = "psram buffer not allocated";
          loadingSinceMs = 0;
          return;
        }
        if (total == 0 || total > GIF_MAX_BYTES) {
          gifUploadError = "payload too large or empty";
          loadingSinceMs = 0;
          return;
        }
        uploadReceived = index + len;             // drives the progress ring
        if (index == 0) {
          uploadTotal = total;
          loadingSinceMs = millis() | 1;
          gifBusyUploading = true;
          gifReady = false;
          gifSize = 0;
          gifUploadError = nullptr;
          if (req->hasParam("scale")) {
            String m = req->getParam("scale")->value();
            gifScaleFull = (m == "full" || m == "fill");
            prefs.putBool("full", gifScaleFull);     // remembered across restarts
          }
          Serial.printf("/gif: upload start, total=%u bytes\n",
                        (unsigned)total);
        }
        memcpy(gifBuf + index, data, len);
        gifSize = index + len;
        if (gifSize == total) {
          gifReady = true;
          gifNeedsReopen = true;
          gifArrived = true;
          gifBusyUploading = false;
          loadingSinceMs = 0;
          Serial.printf("/gif: upload complete, %u bytes\n",
                        (unsigned)gifSize);
        }
      });

  server.onNotFound([](AsyncWebServerRequest *req) {
    req->send(404, "text/plain", "not found\n");
  });

  server.begin();
  Serial.printf("HTTP: listening on :%d\n", HTTP_PORT);
}

static void touchStart();

// The canvas framebuffer, set once gfx->begin() ran. A plain global on purpose:
// a function-local static here cost ~4 us per pixel (its init guard).
static uint16_t *canvasFb = nullptr;

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("gif-buddy starting");

  // 80 MHz QSPI: the library default is slower (sending a frame took ~41 ms
  // vs ~30 ms at 80 MHz on this board in the civic gauge project).
  if (!gfx->begin(80000000)) {
    Serial.println("gfx->begin() FAILED");
  }
  output->setBrightness(200);

  prefs.begin("gifbuddy", false);
  rotation = prefs.getUChar("rot", 1) % 4;
  gifScaleFull = prefs.getBool("full", true);   // default: fill the whole screen
  Serial.printf("rotation: %d deg, scale: %s\n", rotation * 90, gifScaleFull ? "full" : "native");

  gfx->fillScreen(0x0000);
  gfx->flush();

  gifBuf = (uint8_t *)ps_malloc(GIF_MAX_BYTES);
  if (!gifBuf) {
    Serial.printf("PSRAM: ps_malloc(%u) FAILED\n", (unsigned)GIF_MAX_BYTES);
  } else {
    Serial.printf("PSRAM: gif buffer allocated, %u bytes\n",
                  (unsigned)GIF_MAX_BYTES);
  }

  gif.begin(GIF_PALETTE_RGB565_LE);

  touchStart();
  canvasFb = gfx->getFramebuffer();
  provBegin(MDNS_HOSTNAME);                   // joins saved Wi-Fi (non-blocking) + BLE setup
  startServer();
}

// ---- Loading screen -----------------------------------------------------------
// Shown while a new GIF is on its way: a spinner, plus a progress ring that
// fills as upload bytes arrive. Drawn with normal canvas calls, which follow
// the canvas rotation (set to match `rotation`), so it's upright too.

static constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
static const int CX = LCD_WIDTH / 2, CY = LCD_HEIGHT / 2;

// Gauge-style angles: 0 = 12 o'clock, clockwise.
static void polar(float deg, float r, int16_t &x, int16_t &y) {
  float a = deg * DEG_TO_RAD;
  x = lroundf(CX + r * sinf(a));
  y = lroundf(CY - r * cosf(a));
}

// ---- Smooth drawing --------------------------------------------------------------
// Everything below is anti-aliased: edge pixels blend between the shape's color
// and what's under it by how much of the pixel the shape covers (1-bit fonts
// and triangle-built shapes looked stair-stepped on this sharp AMOLED). Same
// idea as the car gauge. Coordinates are upright screen coordinates; each
// pixel is turned by `rotation` on its way into the canvas, exactly like the
// canvas's own drawing, so smooth and plain shapes line up.

static inline uint16_t blend565(uint16_t bg, uint16_t fg, uint32_t a32) {
  uint32_t b = (bg | ((uint32_t)bg << 16)) & 0x07E0F81F;
  uint32_t f = (fg | ((uint32_t)fg << 16)) & 0x07E0F81F;
  uint32_t r = ((((f - b) * a32) >> 5) + b) & 0x07E0F81F;
  return (uint16_t)(r | (r >> 16));
}

static inline float clamp01f(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// Put a pixel with coverage 0..1.
static inline void plotCov(int x, int y, float cov, uint16_t color) {
  if (cov <= 0.02f || (unsigned)x >= LCD_WIDTH || (unsigned)y >= LCD_HEIGHT) return;
  int fx, fy;
  switch (rotation) {
    case 1:  fx = LCD_WIDTH - 1 - y;  fy = x;                   break;
    case 2:  fx = LCD_WIDTH - 1 - x;  fy = LCD_HEIGHT - 1 - y;  break;
    case 3:  fx = y;                  fy = LCD_HEIGHT - 1 - x;  break;
    default: fx = x;                  fy = y;                   break;
  }
  uint16_t &px = canvasFb[fy * LCD_WIDTH + fx];
  px = cov >= 0.98f ? color : blend565(px, color, (uint32_t)(cov * 32 + 0.5f));
}

// Paints one row of a smooth shape: runs of fully covered pixels go out as one
// fast solid fill; only partly covered (edge) pixels are blended one by one.
// Single pixels are slow here: the turned framebuffer lives in PSRAM, where
// neighbours along a screen row are a whole panel row apart (~5 us each).
struct RowPainter {
  int y;
  uint16_t color;
  int runStart = INT32_MIN, runEnd = 0;
  RowPainter(int y_, uint16_t c) : y(y_), color(c) {}
  void px(int x, float cov) {
    if (cov >= 0.98f) {
      if (runStart != INT32_MIN && x == runEnd + 1) { runEnd = x; return; }
      flush();
      runStart = runEnd = x;
    } else if (cov > 0.02f) {
      flush();
      plotCov(x, y, cov, color);
    }
  }
  void run(int x0, int x1) {                      // a known-solid stretch
    if (x1 < x0) return;
    flush();
    gfx->drawFastHLine(x0, y, x1 - x0 + 1, color);
  }
  void flush() {
    if (runStart == INT32_MIN) return;
    gfx->drawFastHLine(runStart, y, runEnd - runStart + 1, color);
    runStart = INT32_MIN;
  }
  ~RowPainter() { flush(); }
};

// Thick arc around (cx, cy) between two angles (0 = 12 o'clock, clockwise),
// smooth on all four edges.
static void aaRingAt(int cx, int cy, float a0, float a1, int rOut, int rIn, uint16_t color) {
  if (a1 < a0) std::swap(a0, a1);
  if (a1 - a0 < 0.01f) return;
  const bool full = a1 - a0 >= 359.9f;
  const float ro = rOut + 0.5f, ri = rIn - 0.5f;
  const int ro2 = (rOut + 1) * (rOut + 1), ri2 = rIn > 1 ? (rIn - 1) * (rIn - 1) : 0;
  const float solidIn2 = (rIn + 0.5f) * (rIn + 0.5f), solidOut2 = (rOut - 0.5f) * (rOut - 0.5f);
  // the two end edges as lines through the centre: signed distances, no angle math per pixel
  const float s0 = sinf(a0 * DEG_TO_RAD), c0 = cosf(a0 * DEG_TO_RAD);
  const float s1 = sinf(a1 * DEG_TO_RAD), c1 = cosf(a1 * DEG_TO_RAD);
  const bool wide = a1 - a0 > 180;
  for (int dy = -rOut - 1; dy <= rOut + 1; dy++) {
    int dy2 = dy * dy;
    if (dy2 > ro2) continue;
    int xo = (int)sqrtf(ro2 - dy2), xi = dy2 < ri2 ? (int)sqrtf(ri2 - dy2) : -1;
    for (int side = 0; side < (xi > 0 ? 2 : 1); side++) {
      int x0 = xi > 0 ? (side ? xi : -xo) : -xo, x1 = xi > 0 ? (side ? xo : -xi) : xo;
      RowPainter row(cy + dy, color);
      // The part of this piece that is solid radially (no edge blending), and
      // inside the angular range at both ends (so all of it, the edges being
      // straight lines through the centre): fill it in one go.
      int sa = 1, sb = 0;
      if (solidOut2 > dy2) {
        int xout = (int)floorf(sqrtf(solidOut2 - dy2)), xin = dy2 < solidIn2 ? (int)ceilf(sqrtf(solidIn2 - dy2)) : 0;
        if (xi > 0) { sa = side ? xin : -xout; sb = side ? xout : -xin; }
        else { sa = -xout; sb = xout; }
        sa = max(sa, x0); sb = min(sb, x1);
        if (sa <= sb && !full) {
          auto d0 = [&](int dx) { return s0 * dy + c0 * dx; };
          auto d1 = [&](int dx) { return -(s1 * dy + c1 * dx); };
          bool in0 = d0(sa) >= 0.5f && d0(sb) >= 0.5f, in1 = d1(sa) >= 0.5f && d1(sb) >= 0.5f;
          if (!(wide ? (in0 || in1) : (in0 && in1))) sb = sa - 1;   // not provably inside: per pixel
        }
      }
      for (int dx = x0; dx <= x1; dx++) {
        if (dx == sa && sa <= sb) { row.run(cx + sa, cx + sb); dx = sb; continue; }
        int r2 = dx * dx + dy2;
        if (r2 > ro2 || r2 < ri2) continue;
        float ang = 1;
        if (!full) {
          float d0 = s0 * dy + c0 * dx, d1 = -(s1 * dy + c1 * dx);
          ang = wide ? 1.0f - min(clamp01f(0.5f - d0), clamp01f(0.5f - d1))
                     : min(clamp01f(d0 + 0.5f), clamp01f(d1 + 0.5f));
          if (ang <= 0.02f) continue;
        }
        float rad = 1;
        if (r2 < solidIn2 || r2 > solidOut2) {
          float r = sqrtf((float)r2);
          rad = clamp01f(min(ro - r, r - ri));
        }
        row.px(cx + dx, min(rad, ang));
      }
    }
  }
}

// Ring around the screen centre (the loading spinner, timer rings, ...)
static void ringArc(float a0, float a1, int rOut, int rIn, uint16_t color) {
  aaRingAt(CX, CY, a0, a1, rOut, rIn, color);
}

// Filled ellipse: per row, the part inside a slightly smaller ellipse is one
// solid run; only the thin band between the smaller and a slightly bigger
// ellipse is evaluated and blended.
static void aaFillEllipse(int cx, int cy, float rx, float ry, uint16_t color) {
  if (rx <= 0 || ry <= 0) return;
  const float m = 0.75f;                                // band half-width, px
  const float rxi = rx - m, ryi = ry - m, rxo = rx + m, ryo = ry + m;
  int R = (int)ceilf(ryo);
  for (int y = -R; y <= R; y++) {
    RowPainter row(cy + y, color);
    float yy = (float)y * y;
    int solid = (rxi > 0 && ryi > 0 && yy < ryi * ryi) ? (int)floorf(rxi * sqrtf(1 - yy / (ryi * ryi))) : -1;
    int outer = yy < ryo * ryo ? (int)ceilf(rxo * sqrtf(1 - yy / (ryo * ryo))) : -1;
    auto cov = [&](int x) {
      float F = (float)x * x / (rx * rx) + yy / (ry * ry) - 1;
      float gx = 2.0f * x / (rx * rx), gy = 2.0f * y / (ry * ry), g = sqrtf(gx * gx + gy * gy);
      return clamp01f(0.5f - (g > 0 ? F / g : F));
    };
    for (int x = -outer; x < -solid; x++) row.px(cx + x, cov(x));
    if (solid >= 0) row.run(cx - solid, cx + solid);
    for (int x = solid + 1; x <= outer; x++) row.px(cx + x, cov(x));
  }
}

static void aaFillCircle(int cx, int cy, float r, uint16_t color) { aaFillEllipse(cx, cy, r, r, color); }

// Rounded rectangle (x, y = top-left). Integer edges line up with pixels, so
// the straight parts are plain solid fills; only the 4 corners are smoothed.
static void aaFillRoundRect(int x, int y, int w, int h, int r, uint16_t color) {
  if (w <= 0 || h <= 0) return;
  int rr = max(0, min(r, min(w, h) / 2));
  if (w - 2 * rr > 0) gfx->fillRect(x + rr, y, w - 2 * rr, h, color);
  if (h - 2 * rr > 0) {
    gfx->fillRect(x, y + rr, rr, h - 2 * rr, color);
    gfx->fillRect(x + w - rr, y + rr, rr, h - 2 * rr, color);
  }
  for (int cyc = 0; cyc < 2; cyc++)
    for (int cxc = 0; cxc < 2; cxc++) {
      float ccx = cxc ? x + w - rr : x + rr, ccy = cyc ? y + h - rr : y + rr;   // arc centre
      int px0 = cxc ? x + w - rr : x, py0 = cyc ? y + h - rr : y;
      for (int py = py0; py < py0 + rr; py++) {
        RowPainter row(py, color);
        float dy = py + 0.5f - ccy, dy2 = dy * dy;
        // |dx| below `in` is solid, above `out` is empty; blend only in between
        float in2 = (rr - 0.5f) * (rr - 0.5f) - dy2, out2 = (rr + 0.5f) * (rr + 0.5f) - dy2;
        float in = in2 > 0 ? sqrtf(in2) : -1, out = out2 > 0 ? sqrtf(out2) : -1;
        int lo = px0, hi = px0 + rr - 1;
        // walk from the outer edge inward; once solid, the rest is solid
        for (int k = 0; k < rr; k++) {
          int px = cxc ? hi - k : lo + k;
          float dx = fabsf(px + 0.5f - ccx);
          if (dx <= in) {
            if (cxc) row.run(lo, px); else row.run(px, hi);
            break;
          }
          if (dx < out) row.px(px, clamp01f(rr + 0.5f - sqrtf(dx * dx + dy2)));
        }
      }
    }
}

static void aaFillTriangle(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t color) {
  float area = (float)(x1 - x0) * (y2 - y0) - (float)(x2 - x0) * (y1 - y0);
  if (fabsf(area) < 0.5f) return;
  float sgn = area > 0 ? 1.0f : -1.0f;
  int vx[3] = {x0, x1, x2}, vy[3] = {y0, y1, y2};
  float nx[3], ny[3], nc[3];                      // inward edge normals (unit length)
  for (int i = 0; i < 3; i++) {
    int j = (i + 1) % 3;
    float ex = vx[j] - vx[i], ey = vy[j] - vy[i], len = sqrtf(ex * ex + ey * ey);
    nx[i] = -ey / len * sgn; ny[i] = ex / len * sgn;
    nc[i] = -(nx[i] * vx[i] + ny[i] * vy[i]);
  }
  int bx0 = min(x0, min(x1, x2)) - 1, bx1 = max(x0, max(x1, x2)) + 1;
  int by0 = min(y0, min(y1, y2)) - 1, by1 = max(y0, max(y1, y2)) + 1;
  for (int y = by0; y <= by1; y++) {
    RowPainter row(y, color);
    for (int x = bx0; x <= bx1; x++) {
      float d = 1e9f;
      for (int i = 0; i < 3; i++) d = min(d, nx[i] * x + ny[i] * y + nc[i]);
      row.px(x, clamp01f(d + 0.5f));
    }
  }
}

// Thick line with round ends.
static void aaLine(float x0, float y0, float x1, float y1, float width, uint16_t color) {
  float hw = width * 0.5f, dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
  int bx0 = (int)floorf(min(x0, x1) - hw - 1), bx1 = (int)ceilf(max(x0, x1) + hw + 1);
  int by0 = (int)floorf(min(y0, y1) - hw - 1), by1 = (int)ceilf(max(y0, y1) + hw + 1);
  for (int y = by0; y <= by1; y++) {
    RowPainter row(y, color);
    for (int x = bx0; x <= bx1; x++) {
      float t = len2 > 0 ? clamp01f(((x - x0) * dx + (y - y0) * dy) / len2) : 0;
      float ex = x - (x0 + t * dx), ey = y - (y0 + t * dy);
      row.px(x, clamp01f(hw + 0.5f - sqrtf(ex * ex + ey * ey)));
    }
  }
}

// ---- Smooth text ------------------------------------------------------------------
static const AAGlyph *glyphOf(const AAFont &f, char c) {
  int i = (uint8_t)c - f.first;
  if (i < 0 || i >= f.count) return nullptr;
  const AAGlyph *g = &f.glyphs[i];
  return g->adv ? g : nullptr;
}

// Digits get equal-width slots, so changing numbers don't wobble sideways.
static int slotOf(const AAFont &f, const AAGlyph *g, char c) {
  return isdigit((unsigned char)c) ? f.digitAdv : g->adv;
}

static void textAt(const char *s, const AAFont &f, int x, int baseline, uint16_t color) {
  for (; *s; s++) {
    const AAGlyph *g = glyphOf(f, *s);
    if (!g) continue;
    int slot = slotOf(f, g, *s);
    int gx = x + (slot - g->adv) / 2 + g->x, gy = baseline + g->y;
    uint32_t i = g->off;
    for (int yy = 0; yy < g->h; yy++) {
      RowPainter row(gy + yy, color);
      for (int xx = 0; xx < g->w; xx++, i++) {
        uint8_t v = (f.bits[i >> 1] >> ((i & 1) ? 0 : 4)) & 0x0F;
        if (v) row.px(gx + xx, v == 15 ? 1.0f : v / 15.0f);
      }
    }
    x += slot;
  }
}

static void inkExtent(const char *s, const AAFont &f, int &left, int &right) {
  int x = 0;
  left = INT16_MAX;
  right = INT16_MIN;
  for (; *s; s++) {
    const AAGlyph *g = glyphOf(f, *s);
    if (!g) continue;
    int slot = slotOf(f, g, *s);
    if (g->w) {
      int gx = x + (slot - g->adv) / 2 + g->x;
      left = min(left, gx);
      right = max(right, gx + (int)g->w);
    }
    x += slot;
  }
  if (left > right) left = right = 0;
}

static int textWidth(const char *s, const AAFont &f) {
  int l, r;
  inkExtent(s, f, l, r);
  return r - l;
}

// Text centred horizontally on the screen and vertically (cap height) on cy.
static void centerText(const char *s, const AAFont &f, int cy, uint16_t color) {
  int l, r;
  inkExtent(s, f, l, r);
  textAt(s, f, CX - (l + r) / 2, cy + f.cap / 2, color);
}

// Numbers that change (clocks): the smooth fonts already give every digit the
// same width, so this is the same as centerText.
static void monoDigits(const char *s, const AAFont &f, int cy, uint16_t color) {
  centerText(s, f, cy, color);
}

static void drawLoading() {
  static uint32_t lastMs = 0;
  if (millis() - lastMs < 33) { delay(3); return; }    // ~30 fps
  lastMs = millis();

  const uint16_t TRACK = rgb565(30, 32, 36), BLUE = rgb565(76, 194, 255);
  const uint16_t TEXT = rgb565(235, 238, 242), DIM = rgb565(110, 116, 126);
  uint32_t total = uploadTotal, got = uploadReceived;

  gfx->fillScreen(0x0000);

  // Progress ring around the edge (only once bytes are arriving)
  ringArc(0, 360, 226, 216, TRACK);
  if (total > 0) ringArc(0, 360.0f * min(1.0f, (float)got / total), 226, 216, BLUE);

  // Spinner: a rotating arc with a fading tail
  float head = fmodf(millis() * 0.3f, 360.0f);
  ringArc(head - 75, head - 50, 194, 186, rgb565(25, 65, 85));
  ringArc(head - 50, head - 25, 194, 186, rgb565(45, 120, 160));
  ringArc(head - 25, head, 194, 186, BLUE);

  if (total > 0) {
    char pct[8], size[24];
    snprintf(pct, sizeof(pct), "%d%%", (int)(100.0f * got / total));
    snprintf(size, sizeof(size), "SENDING  %.1f MB", total / 1048576.0f);
    centerText(pct, F_N42, CY - 10, TEXT);
    centerText(size, F_T14, CY + 45, DIM);
  } else {
    static const char *dots[] = {"LOADING", "LOADING.", "LOADING..", "LOADING..."};
    centerText(dots[(millis() / 400) % 4], F_T18, CY, TEXT);
  }
  gfx->flush();
}

// ---- Idle robot eyes ------------------------------------------------------------
// Shown at boot and whenever no GIF is loaded: two glowing rounded-rectangle
// eyes that look around (sliding, with the near eye growing), blink by
// squashing flat, and now and then go happy (curved arches) or suspicious
// (narrowed). Drawn with canvas shapes (which follow the canvas rotation), one
// frame per loop() call.

static void eyesOverlay();

static float frand(float a, float b) { return a + (b - a) * (esp_random() / 4294967295.0f); }

static void drawEyes() {
  static uint32_t lastMs = 0;
  uint32_t now = millis();
  if (now - lastMs < 33) { delay(3); return; }
  float dt = min((now - lastMs) / 1000.0f, 0.1f);
  lastMs = now;

  // --- where to look: pick a new spot every 0.7-2.6 s ---
  static float gx = 0, gy = 0, tx = 0, ty = 0;           // gaze, -1..1
  static uint32_t nextLookMs = 0, happyUntil = 0, squintUntil = 0;
  if ((int32_t)(now - nextLookMs) >= 0) {
    int r = random(10);
    if (r < 3)      { tx = 0; ty = 0; }                               // back to center
    else if (r < 5) { tx = random(2) ? 1.0f : -1.0f; ty = frand(-0.2f, 0.2f); }  // side glance
    else            { tx = frand(-1, 1); ty = frand(-0.8f, 0.8f); }   // anywhere
    if (r == 9) happyUntil = now + 1700;                              // happy arches
    if (r == 8) squintUntil = now + 1300;                             // suspicious squint
    nextLookMs = now + (uint32_t)frand(700, 2600);
  }
  float k = 1.0f - expf(-dt / 0.07f);                    // quick, eye-like darts
  gx += (tx - gx) * k;
  gy += (ty - gy) * k;
  float driftX = 0.03f * sinf(now * 0.0021f), driftY = 0.03f * sinf(now * 0.0017f);

  // --- blinking: every 2-5.5 s, sometimes twice ---
  static uint32_t nextBlinkMs = 1500, blinkStart = 0;
  static bool blinking = false;
  static int blinksLeft = 0;
  if (!blinking && (int32_t)(now - nextBlinkMs) >= 0) {
    blinking = true;
    blinkStart = now;
    blinksLeft = random(5) == 0 ? 2 : 1;
  }
  float lid = 0;                                          // 0 = open, 1 = closed
  if (blinking) {
    const float closeT = 0.07f, holdT = 0.04f, openT = 0.11f;
    float t = (now - blinkStart) / 1000.0f;
    if (t < closeT)                       lid = t / closeT;
    else if (t < closeT + holdT)          lid = 1;
    else if (t < closeT + holdT + openT)  lid = 1 - (t - closeT - holdT) / openT;
    else if (--blinksLeft > 0)            blinkStart = now;          // double blink
    else { blinking = false; nextBlinkMs = now + (uint32_t)frand(2000, 5500); }
  }
  // Moods ease in and out so the shape changes are smooth
  static float happy = 0, squint = 0;
  float ease = 1.0f - expf(-dt / 0.12f);
  happy += (((int32_t)(happyUntil - now) > 0 ? 1.0f : 0.0f) - happy) * ease;
  squint += (((int32_t)(squintUntil - now) > 0 ? 1.0f : 0.0f) - squint) * ease;

  // --- draw: glowing rounded rectangles ---
  const uint16_t GLOW = rgb565(0, 55, 75), EYE = rgb565(70, 215, 255);
  const int W = 118, H = 150, RADIUS = 30, GAP = 96;     // eye size, corners, spacing
  float lookX = gx + driftX, lookY = gy + driftY;
  int ox = (int)(lookX * 46), oy = (int)(lookY * 36);    // both eyes slide to look

  gfx->fillScreen(0x0000);
  for (int e = 0; e < 2; e++) {
    int side = e == 0 ? -1 : 1;
    // The eye on the side we're looking toward grows a little, the far one
    // shrinks, which reads as the head turning.
    float scale = 1.0f + 0.12f * lookX * side;
    int w = (int)(W * scale);
    int h = max(8, (int)(H * scale * (1.0f - lid) * (1.0f - 0.55f * squint)));
    int cx = CX + side * GAP + ox, cy = CY + oy;
    int x = cx - w / 2, y = cy - h / 2;
    int r = min(RADIUS, min(w, h) / 2);

    aaFillRoundRect(x - 6, y - 6, w + 12, h + 12, r + 6, GLOW);
    aaFillRoundRect(x, y, w, h, r, EYE);

    // Happy: a curved cut from below turns each eye into a smiling arch
    if (happy > 0.01f) {
      int ry = h * 3 / 5;
      int cut = (int)(happy * h * 0.55f);
      aaFillEllipse(cx, y + h - cut + ry, (int)(w * 0.72f), ry, 0x0000);
    }
  }
  eyesOverlay();                              // pomodoro ring + page dots
  gfx->flush();

  static uint32_t frames = 0, fpsStart = 0;
  frames++;
  if (now - fpsStart >= 5000) {
    Serial.printf("eyes: %.1f fps (frame %lu ms)\n", frames * 1000.0f / (now - fpsStart), millis() - now);
    frames = 0;
    fpsStart = now;
  }
}

// ---- Screens and touch ---------------------------------------------------------
// Boots to the eyes. Drag right-to-left -> pomodoro timer, left-to-right -> back.
// When a GIF is loaded, dragging left-to-right from the eyes shows it. Uploads work from any
// screen: the loading screen takes over, then the new GIF is shown.

enum Screen : uint8_t { SCR_EYES, SCR_POMO, SCR_CUBE, SCR_GIF, SCR_SETUP };
static Screen   screen = SCR_EYES;
static uint32_t pageHintUntil = 0;            // show the page dots briefly after a switch

enum GestureType : uint8_t { G_TAP, G_SWIPE_LEFT, G_SWIPE_RIGHT, G_DOWN, G_LONG };  // G_DOWN = finger just landed, G_LONG = held ~1 s
struct TouchEvent { GestureType type; int16_t x, y; };   // x, y in upright (rotated) coords
static QueueHandle_t gestureQ;
static TouchDrvCSTXXX touch;

// Touch reports panel coordinates; undo the rotation that fbPut() applies so
// gestures line up with what's drawn on screen.
static void panelToScreen(int px, int py, int &x, int &y) {
  // The touch layer is mounted a half-turn from the display panel
  px = LCD_WIDTH - 1 - px;
  py = LCD_HEIGHT - 1 - py;
  switch (rotation) {
    case 1:  x = py;                  y = LCD_WIDTH - 1 - px;  break;
    case 2:  x = LCD_WIDTH - 1 - px;  y = LCD_HEIGHT - 1 - py; break;
    case 3:  x = LCD_HEIGHT - 1 - py; y = px;                  break;
    default: x = px;                  y = py;                  break;
  }
}

// Runs on core 0 so touches are caught even while a GIF frame is waiting out
// its delay on core 1. Finished touches become taps or swipes in gestureQ.
static void touchTask(void *) {
  Wire.begin(TOUCH_SDA, TOUCH_SCL, 400000);
  uint8_t addr = 0;
  for (uint8_t a : {(uint8_t)CST92XX_SLAVE_ADDRESS, (uint8_t)CST816_SLAVE_ADDRESS, (uint8_t)CS3530_SLAVE_ADDRESS}) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { addr = a; break; }
  }
  if (addr == CST92XX_SLAVE_ADDRESS) touch.setTouchDrvModel(TouchDrv_CST92XX);
  if (!addr || !touch.begin(Wire, addr)) {
    Serial.println("touch: no controller found");
    vTaskDelete(nullptr);
  }
  touch.setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
  Serial.printf("touch: %s at 0x%02X\n", touch.getModelName(), addr);

  bool down = false, longSent = false;
  int sx = 0, sy = 0, lx = 0, ly = 0;
  uint32_t downMs = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(15));
    const TouchPoints &tp = touch.getTouchPoints();
    if (tp.hasPoints()) {
      const TouchPoint &p = tp.getPoint(0);
      panelToScreen(p.x, p.y, lx, ly);
      if (!down) {
        down = true; sx = lx; sy = ly; downMs = millis();
        TouchEvent d{G_DOWN, (int16_t)lx, (int16_t)ly};   // instant, for stopping the cube timer
        xQueueSend(gestureQ, &d, 0);
        longSent = false;
      }
      if (!longSent && millis() - downMs > 1000 && abs(lx - sx) < 30 && abs(ly - sy) < 30) {
        longSent = true;
        TouchEvent l{G_LONG, (int16_t)sx, (int16_t)sy};
        Serial.println("touch: long press");
        xQueueSend(gestureQ, &l, 0);
      }
      continue;
    }
    if (!down) continue;
    down = false;
    if (longSent) continue;                   // a long press isn't also a tap
    int dx = lx - sx, dy = ly - sy;
    TouchEvent g{G_TAP, (int16_t)sx, (int16_t)sy};
    if (abs(dx) > 70 && abs(dx) > abs(dy) * 1.5f)          g.type = dx > 0 ? G_SWIPE_RIGHT : G_SWIPE_LEFT;
    else if (abs(dx) > 30 || abs(dy) > 30 || millis() - downMs > 800) continue;  // not a tap
    Serial.printf("touch: %s at (%d,%d)\n", g.type == G_TAP ? "tap" : g.type == G_SWIPE_RIGHT ? "swipe right" : "swipe left", sx, sy);
    xQueueSend(gestureQ, &g, 0);
  }
}

static void touchStart() {
  gestureQ = xQueueCreate(8, sizeof(TouchEvent));
  xTaskCreatePinnedToCore(touchTask, "touch", 4096, nullptr, 2, nullptr, 0);
}

static void setScreen(Screen s) {
  if (s == screen) return;
  if (s == SCR_GIF) gifNeedsReopen = true;    // restart it cleanly when coming back
  screen = s;
  pageHintUntil = millis() + 1500;
  Serial.printf("screen -> %s\n", s == SCR_EYES ? "eyes" : s == SCR_POMO ? "pomodoro" : s == SCR_CUBE ? "cube" : s == SCR_SETUP ? "wifi setup" : "gif");
}

// Page dots at the bottom: [gif] eyes pomodoro, left to right.
static void drawPageDots() {
  if ((int32_t)(pageHintUntil - millis()) <= 0) return;
  int n = gifReady ? 4 : 3;
  int cur = (gifReady ? 1 : 0) + (screen == SCR_POMO ? 1 : screen == SCR_CUBE ? 2 : screen == SCR_GIF ? -1 : 0);
  for (int i = 0; i < n; i++) {
    int x = CX + (i * 2 - (n - 1)) * 11;
    aaFillCircle(x, LCD_HEIGHT - 34, i == cur ? 5 : 3, i == cur ? rgb565(235, 238, 242) : rgb565(90, 94, 102));
  }
}

// ---- Pomodoro timer ---------------------------------------------------------------
// Focus / short break / long break (after every 4th focus). When a phase ends,
// the next one is set up paused and the screen jumps here with a pulsing
// "tap to start". Presets are cycled with the chip at the top (when paused).

struct Preset { uint8_t focus, shortBrk, longBrk; };
static const Preset PRESETS[] = {{25, 5, 15}, {50, 10, 30}, {15, 3, 10}};
static const int PRESET_COUNT = sizeof(PRESETS) / sizeof(PRESETS[0]);
enum Phase : uint8_t { PH_FOCUS, PH_SHORT, PH_LONG };

static struct {
  uint8_t  preset = 0;
  Phase    phase = PH_FOCUS;
  bool     running = false;
  uint32_t remainingMs = 0;                   // when paused
  uint32_t endMs = 0;                         // when running
  int      focusDone = 0;                     // completed focus sessions
  uint32_t alertUntil = 0;                    // phase just ended: pulse
  uint32_t pressedAt = 0;                     // button press flash
  int      pressed = -1;
} pomo;

static uint32_t phaseMs(Phase ph) {
  const Preset &p = PRESETS[pomo.preset];
  return (ph == PH_FOCUS ? p.focus : ph == PH_SHORT ? p.shortBrk : p.longBrk) * 60000UL;
}
static uint32_t pomoRemaining() {
  if (!pomo.running) return pomo.remainingMs;
  int32_t left = (int32_t)(pomo.endMs - millis());
  return left > 0 ? left : 0;
}
static const uint16_t RING_BLUE = rgb565(76, 194, 255);
static uint16_t phaseColor(Phase ph) {
  return ph == PH_FOCUS ? rgb565(255, 94, 72) : ph == PH_SHORT ? rgb565(80, 220, 140) : rgb565(170, 120, 255);
}
static void pomoSetPhase(Phase ph) {
  pomo.phase = ph;
  pomo.running = false;
  pomo.remainingMs = phaseMs(ph);
}

static bool cubeRunning();

static void pomoTick() {
  if (!pomo.running || pomoRemaining() > 0) return;
  if (pomo.phase == PH_FOCUS) {
    pomo.focusDone++;
    pomoSetPhase(pomo.focusDone % 4 == 0 ? PH_LONG : PH_SHORT);
  } else {
    pomoSetPhase(PH_FOCUS);
  }
  pomo.alertUntil = millis() + 60000;         // pulse for a minute or until tapped
  Serial.printf("pomodoro: phase done -> %d\n", pomo.phase);
  if (!cubeRunning()) setScreen(SCR_POMO);     // never interrupt a solve
}

// Button layout (upright coords)
static const int BTN_Y = CY + 118, BTN_SIDE_DX = 98, BTN_R_SIDE = 31, BTN_R_MAIN = 44;
static const int CHIP_Y = CY - 140, CHIP_W = 116, CHIP_H = 36;
enum { BTN_RESET, BTN_PLAY, BTN_SKIP, BTN_CHIP };

static void pomoTap(int x, int y) {
  auto hit = [&](int cx, int cy, int r) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r; };
  int b = -1;
  if (hit(CX, BTN_Y, BTN_R_MAIN + 12))                    b = BTN_PLAY;
  else if (hit(CX - BTN_SIDE_DX, BTN_Y, BTN_R_SIDE + 14)) b = BTN_RESET;
  else if (hit(CX + BTN_SIDE_DX, BTN_Y, BTN_R_SIDE + 14)) b = BTN_SKIP;
  else if (abs(x - CX) < CHIP_W / 2 + 10 && abs(y - CHIP_Y) < CHIP_H / 2 + 10) b = BTN_CHIP;
  if (b < 0) return;
  pomo.pressed = b;
  pomo.pressedAt = millis();
  pomo.alertUntil = 0;

  switch (b) {
    case BTN_PLAY:
      if (pomo.running) { pomo.remainingMs = pomoRemaining(); pomo.running = false; }
      else              { pomo.endMs = millis() + pomo.remainingMs; pomo.running = true; }
      break;
    case BTN_RESET:                           // restart this phase; again = full reset
      if (!pomo.running && pomo.remainingMs == phaseMs(pomo.phase)) pomo.focusDone = 0, pomoSetPhase(PH_FOCUS);
      else pomoSetPhase(pomo.phase);
      break;
    case BTN_SKIP:
      if (pomo.phase == PH_FOCUS) { pomo.focusDone++; pomoSetPhase(pomo.focusDone % 4 == 0 ? PH_LONG : PH_SHORT); }
      else pomoSetPhase(PH_FOCUS);
      break;
    case BTN_CHIP:
      if (pomo.running) break;
      pomo.preset = (pomo.preset + 1) % PRESET_COUNT;
      prefs.putUChar("pomo", pomo.preset);
      pomoSetPhase(pomo.phase);
      break;
  }
}

// Thick arc around any centre (ringArc is fixed to the screen centre)
static void arcAt(int cx, int cy, float a0, float a1, int rOut, int rIn, uint16_t color) {
  aaRingAt(cx, cy, a0, a1, rOut, rIn, color);
}

static uint16_t dim565(uint16_t c, float k) {
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
  return ((int)(r * k) << 11) | ((int)(g * k) << 5) | (int)(b * k);
}

// Circular "restart" arrow: an open ring running clockwise from 2 o'clock to
// just before 12, with the arrowhead at its end pointing along the ring.
static void drawRestartIcon(int cx, int cy, uint16_t color) {
  const float r = 12, a0 = 60, a1 = 330;
  arcAt(cx, cy, a0, a1, r + 2, r - 2, color);
  float a = a1 * DEG_TO_RAD;
  float px = cx + r * sinf(a), py = cy - r * cosf(a);      // point on the ring
  float ox = sinf(a), oy = -cosf(a);                       // outward
  float tx = cosf(a), ty = sinf(a);                        // clockwise tangent
  aaFillTriangle(px + ox * 7, py + oy * 7, px - ox * 7, py - oy * 7, px + tx * 9, py + ty * 9, color);
}

static void drawPomodoro() {
  static uint32_t lastMs = 0;
  uint32_t now = millis();
  if (now - lastMs < 40) { delay(3); return; }   // ~25 fps
  lastMs = now;

  const uint16_t TRACK = rgb565(30, 32, 36), TEXT = rgb565(235, 238, 242), DIM = rgb565(120, 126, 136);
  const uint16_t BTN = rgb565(40, 43, 50);
  uint16_t col = phaseColor(pomo.phase);
  bool alert = (int32_t)(pomo.alertUntil - now) > 0;
  float pulse = alert ? 0.55f + 0.45f * sinf(now * 0.008f) : 1.0f;
  uint32_t left = pomoRemaining(), total = phaseMs(pomo.phase);

  gfx->fillScreen(0x0000);

  // Ring: what's left of this phase, shrinking clockwise, with a dot at its end
  ringArc(0, 360, 224, 208, TRACK);
  float frac = total ? (float)left / total : 0;
  uint16_t ringCol = dim565(RING_BLUE, pulse);
  if (frac > 0.002f) {
    ringArc(0, 360.0f * frac, 224, 208, ringCol);
    int16_t dx, dy;
    polar(360.0f * frac, 216, dx, dy);
    aaFillCircle(dx, dy, 12, ringCol);
    aaFillCircle(dx, dy, 5, TEXT);
  }

  // Preset chip
  bool chipPressed = pomo.pressed == BTN_CHIP && now - pomo.pressedAt < 150;
  aaFillRoundRect(CX - CHIP_W / 2, CHIP_Y - CHIP_H / 2, CHIP_W, CHIP_H, CHIP_H / 2, chipPressed ? rgb565(70, 74, 84) : BTN);
  char chip[16];
  snprintf(chip, sizeof(chip), "%d / %d", PRESETS[pomo.preset].focus, PRESETS[pomo.preset].shortBrk);
  centerText(chip, F_T14, CHIP_Y, pomo.running ? DIM : TEXT);

  // Phase name, time, session dots
  const char *name = pomo.phase == PH_FOCUS ? "FOCUS" : pomo.phase == PH_SHORT ? "SHORT BREAK" : "LONG BREAK";
  centerText(name, F_T18, CY - 82, dim565(col, pulse));
  char t[8];
  uint32_t secs = (left + 999) / 1000;
  snprintf(t, sizeof(t), "%02lu:%02lu", secs / 60, secs % 60);
  monoDigits(t, F_N62, CY - 6, pomo.running || alert ? TEXT : rgb565(185, 190, 198));
  int inCycle = pomo.focusDone % 4;
  for (int i = 0; i < 4; i++) {
    int x = CX - 39 + i * 26, y = CY + 58;
    if (i < inCycle) aaFillCircle(x, y, 7, col);
    else {
      aaFillCircle(x, y, 7, i == inCycle && pomo.phase == PH_FOCUS ? phaseColor(PH_FOCUS) : rgb565(70, 74, 82));
      aaFillCircle(x, y, 4, 0x0000);
    }
  }

  // Buttons: reset (square), play/pause, skip
  auto flash = [&](int b) { return pomo.pressed == b && now - pomo.pressedAt < 150; };
  int lx = CX - BTN_SIDE_DX, rx = CX + BTN_SIDE_DX;
  aaFillCircle(lx, BTN_Y, BTN_R_SIDE, flash(BTN_RESET) ? rgb565(80, 84, 94) : BTN);
  drawRestartIcon(lx, BTN_Y, TEXT);

  aaFillCircle(rx, BTN_Y, BTN_R_SIDE, flash(BTN_SKIP) ? rgb565(80, 84, 94) : BTN);
  aaFillTriangle(rx - 12, BTN_Y - 13, rx - 12, BTN_Y + 13, rx + 7, BTN_Y, TEXT);
  gfx->fillRect(rx + 8, BTN_Y - 13, 5, 26, TEXT);

  uint16_t mainCol = flash(BTN_PLAY) ? TEXT : dim565(col, alert ? pulse : 1.0f);
  aaFillCircle(CX, BTN_Y, BTN_R_MAIN, mainCol);
  if (pomo.running) {
    aaFillRoundRect(CX - 15, BTN_Y - 17, 10, 34, 3, 0x0000);
    aaFillRoundRect(CX + 5, BTN_Y - 17, 10, 34, 3, 0x0000);
  } else {
    aaFillTriangle(CX - 11, BTN_Y - 19, CX - 11, BTN_Y + 19, CX + 20, BTN_Y, 0x0000);
  }

  drawPageDots();
  gfx->flush();
}

// ---- Speedcube timer ---------------------------------------------------------------
// A random 3x3 scramble (20 moves, WCA style: no face twice in a row, no
// R L R-type repeats on one axis), WCA inspection, a stopwatch and session stats.
//  - Centre button starts the 15 s inspection (or the solve, if inspection is
//    off). During inspection, touching *anywhere* starts the solve. Starting
//    after 15 s adds +2; after 17 s the solve is a DNF (WCA rules). The count
//    turns orange at 8 s and red at 12 s, like a judge's calls.
//  - While solving, touching anywhere stops the clock instantly (on
//    finger-down, so lifting your hand doesn't add time).
//  - Left button = new scramble, right = clear the session, top chip turns
//    inspection on/off (remembered).

static const int CUBE_HISTORY = 50;
static const uint32_t CUBE_DNF = UINT32_MAX;
static const uint32_t INSPECT_MS = 15000, INSPECT_DNF_MS = 17000;
enum Penalty : uint8_t { PEN_NONE, PEN_PLUS2, PEN_DNF };

static struct {
  char     scramble[3][48];                   // three lines of moves
  bool     inspectOn = true, prefsLoaded = false;
  bool     inspecting = false, running = false;
  uint32_t inspectStart = 0, startMs = 0;
  Penalty  penalty = PEN_NONE;                // for the solve in progress / last solve
  uint32_t lastMs = 0;                        // last result incl. +2, or CUBE_DNF
  uint32_t times[CUBE_HISTORY];
  int      count = 0;                         // solves this session
  bool     swallowRelease = false;            // the start/stop touch's release isn't a tap/swipe
  int      pressed = -1;
  uint32_t pressedAt = 0, stoppedAt = 0;
} cube;

static bool cubeRunning() { return cube.running || cube.inspecting; }

static void cubeNewScramble() {
  static const char FACES[] = "UDLRFB";       // axis = index / 2
  static const char *MODS[] = {"", "'", "2"};
  int prev = -1, prev2 = -1;
  char moves[20][3];
  for (int i = 0; i < 20; i++) {
    int f;
    do { f = random(6); }
    while (f == prev || (prev2 >= 0 && f / 2 == prev / 2 && f / 2 == prev2 / 2));
    snprintf(moves[i], 3, "%c%s", FACES[f], MODS[random(3)]);
    prev2 = prev;
    prev = f;
  }
  for (int l = 0; l < 3; l++) {               // 7 / 7 / 6 moves per line
    cube.scramble[l][0] = 0;
    for (int i = l * 7; i < min(20, l * 7 + 7); i++) {
      if (i > l * 7) strcat(cube.scramble[l], "  ");
      strcat(cube.scramble[l], moves[i]);
    }
  }
}

static void fmtTime(uint32_t ms, char *out, size_t n) {
  if (ms == CUBE_DNF) { snprintf(out, n, "DNF"); return; }
  uint32_t cs = ms / 10;
  if (cs >= 6000) snprintf(out, n, "%lu:%02lu.%02lu", cs / 6000, (cs / 100) % 60, cs % 100);
  else            snprintf(out, n, "%lu.%02lu", cs / 100, cs % 100);
}

// WCA average of 5: drop the best and worst, average the middle 3. A DNF counts
// as the worst; two DNFs make the average a DNF. 0 = not enough solves yet.
static uint32_t cubeAo5() {
  if (cube.count < 5) return 0;
  uint32_t sum = 0, lo = UINT32_MAX, hi = 0;
  int dnfs = 0;
  for (int i = 0; i < 5; i++) {
    uint32_t t = cube.times[(cube.count - 1 - i) % CUBE_HISTORY];
    if (t == CUBE_DNF) { dnfs++; hi = CUBE_DNF; continue; }
    sum += t; lo = min(lo, t);
    if (hi != CUBE_DNF) hi = max(hi, t);
  }
  if (dnfs >= 2) return CUBE_DNF;
  return (sum - lo - (dnfs ? 0 : hi)) / 3;
}
static uint32_t cubeBest() {
  uint32_t b = 0;
  for (int i = 0; i < min(cube.count, CUBE_HISTORY); i++)
    if (cube.times[i] != CUBE_DNF && (!b || cube.times[i] < b)) b = cube.times[i];
  return b;
}

static void cubeRecord(uint32_t result) {
  cube.lastMs = result;
  cube.stoppedAt = millis();
  cube.times[cube.count % CUBE_HISTORY] = result;
  cube.count++;
  char t[16]; fmtTime(result, t, sizeof(t));
  Serial.printf("cube: solve %d = %s%s\n", cube.count, t, cube.penalty == PEN_PLUS2 ? " (+2)" : "");
  if (result != CUBE_DNF && cube.count > 1 && cubeBest() == result) Serial.println("cube: new best!");
  cubeNewScramble();
}

static void cubeStartSolve() {
  cube.inspecting = false;
  cube.running = true;
  cube.startMs = millis();
  cube.lastMs = 0;
}

static const int CUBE_BTN_R_MAIN = 44, CUBE_BTN_R_SIDE = 31;
static const int INSPECT_CHIP_Y = CY - 158, INSPECT_CHIP_W = 158, INSPECT_CHIP_H = 26;
enum { CB_SCRAMBLE, CB_START, CB_CLEAR, CB_INSPECT };

// Returns true when the cube screen consumed the touch.
static bool cubeTouch(const TouchEvent &g) {
  if (cube.inspecting) {                      // any touch starts the solve
    if (g.type == G_DOWN) {
      uint32_t used = millis() - cube.inspectStart;
      cube.penalty = used > INSPECT_MS ? PEN_PLUS2 : PEN_NONE;
      cubeStartSolve();
      cube.swallowRelease = true;
    }
    return true;
  }
  if (cube.running) {                         // any touch stops the clock
    if (g.type == G_DOWN) {
      cube.running = false;
      uint32_t t = millis() - cube.startMs;
      cubeRecord(cube.penalty == PEN_PLUS2 ? t + 2000 : t);
      cube.swallowRelease = true;
    }
    return true;
  }
  if (g.type == G_DOWN) return true;
  if (cube.swallowRelease) { cube.swallowRelease = false; return true; }
  if (g.type != G_TAP) return false;

  auto hit = [&](int cx, int cy, int r) { return (g.x - cx) * (g.x - cx) + (g.y - cy) * (g.y - cy) <= r * r; };
  int b = -1;
  if (hit(CX, BTN_Y, CUBE_BTN_R_MAIN + 12))                    b = CB_START;
  else if (hit(CX - BTN_SIDE_DX, BTN_Y, CUBE_BTN_R_SIDE + 14)) b = CB_SCRAMBLE;
  else if (hit(CX + BTN_SIDE_DX, BTN_Y, CUBE_BTN_R_SIDE + 14)) b = CB_CLEAR;
  else if (abs(g.x - CX) < INSPECT_CHIP_W / 2 + 10 && abs(g.y - INSPECT_CHIP_Y) < INSPECT_CHIP_H / 2 + 10) b = CB_INSPECT;
  if (b < 0) return true;
  cube.pressed = b;
  cube.pressedAt = millis();
  switch (b) {
    case CB_START:
      cube.penalty = PEN_NONE;
      cube.lastMs = 0;
      if (cube.inspectOn) { cube.inspecting = true; cube.inspectStart = millis(); }
      else cubeStartSolve();
      break;
    case CB_SCRAMBLE: cubeNewScramble(); break;
    case CB_CLEAR:    cube.count = 0; cube.lastMs = 0; cube.penalty = PEN_NONE; break;
    case CB_INSPECT:
      cube.inspectOn = !cube.inspectOn;
      prefs.putBool("insp", cube.inspectOn);
      break;
  }
  return true;
}

static void drawCube() {
  static uint32_t lastFrame = 0;
  uint32_t now = millis();
  if (now - lastFrame < 33) { delay(2); return; }   // ~30 fps so the hundredths move
  lastFrame = now;
  if (!cube.prefsLoaded) { cube.inspectOn = prefs.getBool("insp", true); cube.prefsLoaded = true; }
  if (!cube.scramble[0][0]) cubeNewScramble();

  const uint16_t TRACK = rgb565(30, 32, 36), TEXT = rgb565(235, 238, 242), DIM = rgb565(120, 126, 136);
  const uint16_t BTN = rgb565(40, 43, 50), CYAN = rgb565(70, 215, 255);
  const uint16_t ORANGE = rgb565(255, 170, 40), RED = rgb565(255, 94, 72);

  // Inspection ran out without a start: DNF
  if (cube.inspecting && now - cube.inspectStart >= INSPECT_DNF_MS) {
    cube.inspecting = false;
    cube.penalty = PEN_DNF;
    cubeRecord(CUBE_DNF);
  }

  gfx->fillScreen(0x0000);
  ringArc(0, 360, 224, 208, TRACK);

  if (cube.inspecting) {
    // ---- Inspection: 15 -> 1, then +2, ring filling up in the warning colour
    uint32_t used = now - cube.inspectStart;
    uint16_t col = used < 8000 ? CYAN : used < 12000 ? ORANGE : RED;
    float frac = min(1.0f, used / (float)INSPECT_MS);
    if (used >= INSPECT_MS) col = dim565(RED, 0.6f + 0.4f * sinf(now * 0.015f));
    if (frac > 0.002f) ringArc(0, 360.0f * frac, 224, 208, col);
    centerText("INSPECTION", F_T18, CY - 82, col);
    if (used < INSPECT_MS) {
      char n[4];
      snprintf(n, sizeof(n), "%lu", (INSPECT_MS - used + 999) / 1000);
      monoDigits(n, F_N62, CY - 6, col);
    } else {
      monoDigits("+2", F_N62, CY - 6, col);
    }
    centerText("TAP ANYWHERE TO START", F_T12, CY + 54, DIM);
    aaFillCircle(CX, BTN_Y, CUBE_BTN_R_MAIN, col);
    aaFillTriangle(CX - 11, BTN_Y - 19, CX - 11, BTN_Y + 19, CX + 20, BTN_Y, 0x0000);
    gfx->flush();
    return;
  }

  // Ring: a sweep that laps once a minute, like a stopwatch hand
  uint32_t shown = cube.running ? now - cube.startMs : cube.lastMs;
  if (cube.running || (cube.lastMs && cube.lastMs != CUBE_DNF)) {
    float deg = fmodf(shown / 1000.0f, 60.0f) * 6.0f;
    if (cube.running && shown >= 60000) ringArc(0, 360, 224, 208, dim565(RING_BLUE, 0.35f));  // past a lap
    if (deg > 0.5f) ringArc(0, deg, 224, 208, RING_BLUE);
    int16_t dx, dy;
    polar(deg, 216, dx, dy);
    aaFillCircle(dx, dy, 12, RING_BLUE);
    aaFillCircle(dx, dy, 5, TEXT);
  }

  if (!cube.running) {
    // Inspection on/off chip, then the scramble
    bool chipFlash = cube.pressed == CB_INSPECT && now - cube.pressedAt < 150;
    aaFillRoundRect(CX - INSPECT_CHIP_W / 2, INSPECT_CHIP_Y - INSPECT_CHIP_H / 2, INSPECT_CHIP_W, INSPECT_CHIP_H,
                       INSPECT_CHIP_H / 2, chipFlash ? rgb565(80, 84, 94) : BTN);
    centerText(cube.inspectOn ? "INSPECTION 15s" : "INSPECTION OFF", F_T10, INSPECT_CHIP_Y,
               cube.inspectOn ? CYAN : DIM);
    for (int l = 0; l < 3; l++) {
      // the bigger font if the line fits inside the ring at this height
      centerText(cube.scramble[l], textWidth(cube.scramble[l], F_T18) <= 300 ? F_T18 : F_T14,
                 CY - 120 + l * 26, TEXT);
    }
  } else {
    centerText("SOLVING", F_T18, CY - 82, CYAN);
    if (cube.penalty == PEN_PLUS2) centerText("+2", F_T14, CY - 56, RED);
  }

  // Time: cyan while running, white when stopped; a fresh best pulses cyan briefly
  bool newBest = !cube.running && cube.lastMs && cube.lastMs != CUBE_DNF && cube.count > 1 &&
                 cubeBest() == cube.lastMs && now - cube.stoppedAt < 3000;
  if (!cube.running && cube.lastMs == CUBE_DNF) {
    centerText("DNF", F_N58, CY - 6, RED);
  } else {
    char t[16];
    fmtTime(shown, t, sizeof(t));
    uint16_t tc = cube.running ? CYAN : newBest ? dim565(CYAN, 0.6f + 0.4f * sinf(now * 0.012f)) : TEXT;
    monoDigits(t, F_N62, CY - 6, tc);
    if (!cube.running && cube.lastMs && cube.penalty == PEN_PLUS2)
      centerText("+2 PENALTY", F_T10, CY - 48, RED);
  }

  // Stats
  if (!cube.running) {
    char st[48], b[16], a[16];
    uint32_t best = cubeBest(), ao5 = cubeAo5();
    if (best) fmtTime(best, b, sizeof(b)); else strcpy(b, "-");
    if (ao5) fmtTime(ao5, a, sizeof(a)); else strcpy(a, "-");
    snprintf(st, sizeof(st), "BEST %s    AO5 %s", b, a);
    centerText(st, F_T12, CY + 54, newBest ? CYAN : DIM);
  } else {
    centerText("TAP ANYWHERE TO STOP", F_T12, CY + 54, DIM);
  }

  // Buttons: new scramble (cube face), start/stop, clear session (restart arrow)
  if (!cube.running) {
    auto flash = [&](int b) { return cube.pressed == b && now - cube.pressedAt < 150; };
    int lx = CX - BTN_SIDE_DX, rx = CX + BTN_SIDE_DX;
    aaFillCircle(lx, BTN_Y, CUBE_BTN_R_SIDE, flash(CB_SCRAMBLE) ? rgb565(80, 84, 94) : BTN);
    for (int i = 0; i < 9; i++)                         // little 3x3 face
      aaFillRoundRect(lx - 14 + (i % 3) * 10, BTN_Y - 14 + (i / 3) * 10, 8, 8, 2, TEXT);
    aaFillCircle(rx, BTN_Y, CUBE_BTN_R_SIDE, flash(CB_CLEAR) ? rgb565(80, 84, 94) : BTN);
    drawRestartIcon(rx, BTN_Y, TEXT);
    aaFillCircle(CX, BTN_Y, CUBE_BTN_R_MAIN, flash(CB_START) ? TEXT : CYAN);
    aaFillTriangle(CX - 11, BTN_Y - 19, CX - 11, BTN_Y + 19, CX + 20, BTN_Y, 0x0000);
  } else {
    aaFillCircle(CX, BTN_Y, CUBE_BTN_R_MAIN, RED);
    aaFillRoundRect(CX - 14, BTN_Y - 14, 28, 28, 4, 0x0000);
  }

  if (!cube.running) drawPageDots();
  gfx->flush();
}

// ---- Wi-Fi setup screen ---------------------------------------------------------------
// Shown when there's no saved Wi-Fi, while a phone is pairing (the 6-digit code
// must be visible), while joining a network the phone sent, and on a long
// press of the eyes. Swipe away to use the other screens; setup keeps working.

static void setupScreenRules() {
  const ProvStatus &p = provStatus();
  static bool first = true;
  static ProvState lastState = PROV_UNCONFIGURED;
  static uint32_t lastPasskey = 0;
  static uint32_t leaveAt = 0;
  if (first) {                                // boot: nothing saved -> show setup
    first = false;
    lastState = p.state;
    if (p.state == PROV_UNCONFIGURED) setScreen(SCR_SETUP);
  }
  if (p.passkey && p.passkey != lastPasskey && !cubeRunning()) setScreen(SCR_SETUP);
  lastPasskey = p.passkey;
  if (p.state != lastState) {
    if (p.fromPhone && !cubeRunning()) setScreen(SCR_SETUP);   // show progress / result
    if (p.state == PROV_CONNECTED && p.fromPhone) leaveAt = millis() + 4000;
    lastState = p.state;
  }
  if (leaveAt && (int32_t)(millis() - leaveAt) >= 0) {
    leaveAt = 0;
    if (screen == SCR_SETUP && !p.passkey) setScreen(SCR_EYES);
  }
}

// Bluetooth rune, drawn with thick lines
static void drawBtIcon(int cx, int cy, int s, uint16_t c) {
  auto thick = [&](int x0, int y0, int x1, int y1) { aaLine(x0, y0, x1, y1, 5, c); };
  int t = cy - s, b = cy + s, h = s / 2, w = s * 11 / 20;
  thick(cx, t, cx, b);                        // spine
  thick(cx, t, cx + w, cy - h);               // upper arrow
  thick(cx + w, cy - h, cx - w, cy + h);
  thick(cx, b, cx + w, cy + h);               // lower arrow
  thick(cx + w, cy + h, cx - w, cy - h);
}

static void drawSetup() {
  static uint32_t lastMs = 0;
  uint32_t now = millis();
  if (now - lastMs < 40) { delay(3); return; }
  lastMs = now;
  const ProvStatus &p = provStatus();
  const uint16_t TRACK = rgb565(30, 32, 36), TEXT = rgb565(235, 238, 242), DIM = rgb565(120, 126, 136);
  const uint16_t CYAN = rgb565(70, 215, 255), GREEN = rgb565(80, 220, 140), RED = rgb565(255, 94, 72);

  gfx->fillScreen(0x0000);
  ringArc(0, 360, 224, 208, TRACK);

  if (p.passkey) {
    // Pairing: the code to type on the phone
    ringArc(0, 360, 224, 208, dim565(CYAN, 0.5f + 0.5f * sinf(now * 0.006f)));
    centerText("PAIRING CODE", F_T14, CY - 92, DIM);
    char code[8];
    snprintf(code, sizeof(code), "%06lu", (unsigned long)p.passkey);
    monoDigits(code, F_N50, CY - 10, CYAN);
    centerText("Enter this code", F_T14, CY + 62, TEXT);
    centerText("on your phone", F_T14, CY + 86, TEXT);
  } else if (p.state == PROV_CONNECTING) {
    float head = fmodf(now * 0.3f, 360.0f);
    ringArc(head - 60, head - 30, 224, 208, dim565(CYAN, 0.35f));
    ringArc(head - 30, head, 224, 208, CYAN);
    centerText("CONNECTING", F_T18, CY - 30, TEXT);
    centerText(p.ssid, F_T14, CY + 10, CYAN);
    static const char *dots[] = {"", ".", "..", "..."};
    centerText(dots[(now / 400) % 4], F_T18, CY + 45, DIM);
  } else if (p.state == PROV_CONNECTED) {
    ringArc(0, 360, 224, 208, dim565(GREEN, 0.8f));
    // check mark
    aaLine(CX - 34, CY - 70, CX - 10, CY - 46, 9, GREEN);
    aaLine(CX - 10, CY - 46, CX + 36, CY - 92, 9, GREEN);
    centerText("CONNECTED", F_T18, CY, TEXT);
    centerText(p.ssid, F_T14, CY + 34, CYAN);
    centerText(p.ip, F_T14, CY + 60, DIM);
    centerText(provDeviceName(), F_T10, CY + 128, DIM);
    centerText("Hold the eyes to see this again", F_T10, CY + 150, rgb565(80, 84, 92));
  } else {
    // Unconfigured or failed: invite the user to the app
    if (p.state == PROV_FAILED) {
      centerText("CAN'T CONNECT", F_T18, CY - 112, RED);
      centerText(p.error, F_T14, CY - 84, TEXT);
    } else {
      centerText("SET UP WI-FI", F_T18, CY - 100, TEXT);
    }
    float glow = 0.55f + 0.45f * sinf(now * 0.004f);
    aaFillCircle(CX, CY - 8, 44, dim565(CYAN, 0.25f * glow));
    drawBtIcon(CX, CY - 8, 26, CYAN);
    centerText("Open the GIF Buddy app", F_T14, CY + 66, TEXT);
    centerText("and tap Add device", F_T14, CY + 90, TEXT);
    centerText(provDeviceName(), F_T12, CY + 130, CYAN);
  }
  gfx->flush();
}

// On the eyes screen, a running timer shows as a thin ring around the edge.
static void eyesOverlay() {
  if (pomo.running) {
    uint32_t total = phaseMs(pomo.phase);
    float frac = total ? (float)pomoRemaining() / total : 0;
    ringArc(0, 360.0f * frac, 229, 224, dim565(RING_BLUE, 0.7f));
  }
  drawPageDots();
}

static void handleGestures() {
  TouchEvent g;
  while (gestureQ && xQueueReceive(gestureQ, &g, 0) == pdTRUE) {
    switch (screen) {
      // Phone-style: screens sit left to right as [gif] eyes pomodoro cube, and
      // dragging right-to-left (G_SWIPE_LEFT) moves to the one on the right.
      case SCR_SETUP:
        if (provStatus().passkey) break;       // keep the pairing code up
        if (g.type == G_SWIPE_LEFT || g.type == G_SWIPE_RIGHT) setScreen(SCR_EYES);
        break;
      case SCR_EYES:
        if (g.type == G_LONG) setScreen(SCR_SETUP);   // hold the eyes for Wi-Fi info / setup
        else if (g.type == G_SWIPE_LEFT) setScreen(SCR_POMO);
        else if (g.type == G_SWIPE_RIGHT && gifReady) setScreen(SCR_GIF);
        break;
      case SCR_POMO:
        if (g.type == G_SWIPE_RIGHT) setScreen(SCR_EYES);
        else if (g.type == G_SWIPE_LEFT) setScreen(SCR_CUBE);
        else if (g.type == G_TAP) pomoTap(g.x, g.y);
        break;
      case SCR_CUBE:
        if (cubeTouch(g)) break;               // the timer used it (start/stop, buttons)
        if (g.type == G_SWIPE_RIGHT) setScreen(SCR_POMO);
        break;
      case SCR_GIF:
        if (g.type == G_SWIPE_LEFT) setScreen(SCR_EYES);
        break;
    }
  }
}

// Wait out a GIF frame's delay, but stop early if a touch came in.
static void gifWait(uint32_t ms) {
  uint32_t until = millis() + ms;
  while ((int32_t)(until - millis()) > 0) {
    if (gestureQ && uxQueueMessagesWaiting(gestureQ)) return;
    delay(min<uint32_t>(5, until - millis()));
  }
}

void loop() {
  static bool pomoInit = false;
  if (!pomoInit) { pomo.preset = prefs.getUChar("pomo", 0) % PRESET_COUNT; pomoSetPhase(PH_FOCUS); pomoInit = true; }

  // Keep the canvas rotation (used for text/shapes) in step with `rotation`
  static uint8_t canvasRotation = 255;
  if (canvasRotation != rotation) {
    gfx->setRotation(rotation);
    canvasRotation = rotation;
  }

  provLoop();
  setupScreenRules();
  handleGestures();
  pomoTick();                                 // the timer keeps running on every screen

  // Loading screen while a new GIF is on its way (from any screen)
  uint32_t since = loadingSinceMs;
  if (gifBusyUploading || (since && millis() - since < LOADING_TIMEOUT_MS)) {
    drawLoading();
    return;
  }
  if (since) {                                // /loading timed out with no upload
    loadingSinceMs = 0;
    if (gifOpened) gifNeedsReopen = true;     // redraw the current GIF cleanly
  }
  if (gifArrived) {
    gifArrived = false;
    setScreen(SCR_GIF);
    gifNeedsReopen = true;
  }

  if (screen == SCR_EYES) { drawEyes(); return; }
  if (screen == SCR_POMO) { drawPomodoro(); return; }
  if (screen == SCR_CUBE) { drawCube(); return; }
  if (screen == SCR_SETUP) { drawSetup(); return; }

  // ---- GIF screen ----
  if (gifNeedsReopen) {
    if (gifOpened) {
      gifClose();
      gifOpened = false;
    }
    if (gifReady && gif.open(gifBuf, (int)gifSize, GIFDraw)) {
      int w = gif.getCanvasWidth();
      int h = gif.getCanvasHeight();
      if (gifScaleFull) {
        float sx = (float)LCD_WIDTH  / w;
        float sy = (float)LCD_HEIGHT / h;
        gifScale   = sx > sy ? sx : sy;   // cover: fill the panel, crop overflow
        gifOriginX = (LCD_WIDTH  - (int)(w * gifScale)) / 2;
        gifOriginY = (LCD_HEIGHT - (int)(h * gifScale)) / 2;
      } else {
        gifScale   = 1.0f;
        gifOriginX = (LCD_WIDTH  - w) / 2;
        gifOriginY = (LCD_HEIGHT - h) / 2;
      }
      gfx->fillScreen(0x0000);
      gfx->flush();
      gifOpened = true;
      prevDisposal = 0;                       // fresh start for disposal tracking
      Serial.printf("gif: opened %dx%d, scale=%.2f origin (%d,%d)\n",
                    w, h, gifScale, gifOriginX, gifOriginY);
    } else {
      Serial.println("gif: open() failed");
    }
    gifNeedsReopen = false;
  }

  if (!gifOpened) { setScreen(SCR_EYES); return; }

  // Each frame should stay on screen for its own delay, *including* the time
  // spent decoding and sending it - so only wait for whatever is left.
  static uint32_t statFrames = 0, statDecode = 0, statFlush = 0, statWanted = 0, statStart = 0;
  uint32_t start = millis();
  int delayMs = 0;
  int rc = gif.playFrame(false, &delayMs);
  uint32_t decoded = millis();
  gfx->flush();
  uint32_t spent = millis() - start;
  if (delayMs <= 10) delayMs = 100;          // same rule browsers/phones use
  statFlush += millis() - decoded;
  if ((uint32_t)delayMs > spent) gifWait(delayMs - spent);

  statFrames++;
  statDecode += decoded - start;
  statWanted += delayMs;
  if (millis() - statStart >= 3000) {
    uint32_t elapsed = millis() - statStart;
    Serial.printf("gif: decode+draw %lu ms + send %lu ms per frame, %lu lines/frame | GIF wants %lu ms, getting %lu ms (%s)\n",
                  statDecode / statFrames, statFlush / statFrames, statLines / statFrames,
                  statWanted / statFrames, elapsed / statFrames,
                  elapsed <= statWanted + statFrames * 3 ? "on time" : "running slow");
    statFrames = statDecode = statFlush = statWanted = statLines = 0;
    statStart = millis();
  }
  if (rc == 0) {
    gif.reset();
    prevDisposal = 0;
    gfx->fillScreen(0x0000);
  } else if (rc < 0) {
    Serial.println("gif: playFrame error, closing");
    gifClose();
    gifOpened = false;
  }
}
