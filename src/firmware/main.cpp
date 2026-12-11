/* navHUD ESP32-C3FH4 firmware -- landscape, Chinese turn text, rounded-elbow
 * arrows with sharp tips, rounded-card UI, dual theme (day/night).
 *
 * Idle standby (no BLE connection / no navigation data): a static cyberpunk
 * mech motorcycle rendered in RGB565 geometric shapes (neon hex wheels,
 * angular body, magenta energy strip, cyan light blade). A valid NH2 BLE
 * payload switches to the navigation UI; disconnect returns to standby.
 * Theme: there is NO local theme switch. The HUD mirrors the phone's system
 * day/night setting, pushed over BLE as an independent NHT command. A theme
 * change only recolours the current screen. Touch polling is kept as a
 * debounced skeleton for future gesture features (swipe, etc.).
 *
 * Hardware (from user schematic / 定义.xlsx):
 *   MCU   : ESP32-C3FH4 (RISC-V)
 *   LCD   : ST7789 SPI -- SCL=GPIO6 SDA=GPIO7 DC=GPIO10 RST=GPIO8
 *           CS tied to GND, backlight LEDK=GPIO0 (active HIGH)
 *   Touch : I2C capacitive -- SCL=GPIO5 SDA=GPIO4 INT=GPIO3 RST=GPIO2
 *           controller lives inside the LCD module; model unknown, so we
 *           auto-detect GT911 / FT6236 / CST816 by I2C address.
 *
 * BLE transport is unchanged from upstream: characteristic writes are
 * [index][total][payload...] chunks that are reassembled here.
 * Downlink (phone -> HUD, WRITE characteristic):
 *   NH2|<code>|<distance>|<road>|<bottom>|<mode>|<speed>\n   navigation data
 *   code: L R S C U KL KR A
 *   mode: 0 cruise (current road + speed), 1 guidance (turn page);
 *         omitted in older 4-field payloads -> defaults to 1 for compatibility
 *   speed: integer km/h (cruise page; font is TFT built-in ASCII)
 *   NHT|1 -> night mode,  NHT|0 -> day mode   phone system dark/light
 *   Does not affect hasNavData: an in-progress nav screen only recolours.
 *   NHM|HH:MM -> phone wall-clock, drawn top-right on standby/cruise/guidance
 *   (music page deliberately has no clock). Like NHT it never switches pages.
 * Uplink (HUD -> phone, NOTIFY characteristic + 0x2902 CCCD):
 *   NHC|P  play/pause,  NHC|N  next track,  NHC|B  previous track
 *   Emitted when the user taps one of the three music-page buttons.
 *
 * Pages: an AUTO page (nav view when live data arrives, else QJMOTO standby)
 * and a MUSIC page reached by swiping right; swipe left returns to AUTO.
 * A theme command only recolours the CURRENT page; incoming nav data never
 * steals focus from the music page.
 */
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <SPI.h>
#include <Wire.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include "cn_font.h"
#include "qjmoto_logo.h"

// ---------------- display / touch pins ----------------
#define SCREEN_W 320
#define SCREEN_H 240
#define TFT_BL_PIN 0
#define TOUCH_SDA 4
#define TOUCH_SCL 5
#define TOUCH_INT 3
#define TOUCH_RST 2

TFT_eSPI tft = TFT_eSPI();
Preferences prefs;

// ---------------- I2C capacitive touch ----------------
// The panel controller is inside the LCD module. We do a full I2C bus scan
// (not just a few guessed addresses), and additionally use the INT pin as a
// controller-agnostic fallback so theme switching still works even when the
// chip cannot be identified. Detected address + live touch state are drawn
// on screen because the USB-JTAG serial console is not readable on this board.
enum TouchChip { TC_NONE = 0, TC_GT911, TC_FT6236, TC_CST816, TC_GENERIC };
static TouchChip touchChip = TC_NONE;
static uint8_t touchAddr = 0;
static int intIdleLevel = HIGH;
static uint32_t lastIntEdge = 0;
static bool rawTouch = false;          // debounced, live for on-screen indicator

static uint8_t i2cRead8(uint8_t addr, uint8_t reg) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0;
  Wire.requestFrom((int)addr, 1);
  return Wire.available() ? Wire.read() : 0;
}

// GT911 registers are 16-bit; read one byte at a 16-bit register address.
static uint8_t i2cRead16(uint8_t addr, uint16_t reg) {
  Wire.beginTransmission(addr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 0xFF));
  if (Wire.endTransmission(false) != 0) return 0;
  Wire.requestFrom((int)addr, 1);
  return Wire.available() ? Wire.read() : 0;
}

static bool i2cProbe(uint8_t a) {
  Wire.beginTransmission(a);
  return Wire.endTransmission() == 0;
}

static void touchInit() {
  pinMode(TOUCH_RST, OUTPUT);
  pinMode(TOUCH_INT, INPUT_PULLUP);
  digitalWrite(TOUCH_RST, LOW);  delay(10);
  digitalWrite(TOUCH_RST, HIGH); delay(150);

  Wire.begin(TOUCH_SDA, TOUCH_SCL);
  Wire.setClock(100000);

  // Known controllers first, then a full 7-bit bus scan as fallback.
  const uint8_t known[] = {0x5D, 0x14, 0x38, 0x15, 0x6A, 0x48};
  for (uint8_t a : known) {
    if (i2cProbe(a)) { touchAddr = a; break; }
  }
  if (!touchAddr) {
    for (uint8_t a = 0x08; a <= 0x77; a++) {
      if (i2cProbe(a)) { touchAddr = a; break; }
    }
  }

  if (touchAddr == 0x5D || touchAddr == 0x14) {
    touchChip = TC_GT911;
    Wire.beginTransmission(touchAddr);
    Wire.write((uint8_t)0x81); Wire.write((uint8_t)0x4E); Wire.write((uint8_t)0x00);
    Wire.endTransmission();
  } else if (touchAddr == 0x38) {
    touchChip = TC_FT6236;
    i2cRead8(touchAddr, 0x01);
  } else if (touchAddr == 0x15 || touchAddr == 0x6A) {
    touchChip = TC_CST816;
    i2cRead8(touchAddr, 0x01);
  } else if (touchAddr) {
    touchChip = TC_GENERIC;   // unknown controller: probe generic status regs
  } else {
    touchChip = TC_NONE;
  }
  intIdleLevel = digitalRead(TOUCH_INT);
  Serial.printf("Touch: addr=0x%02X chip=%d idle=%d\n",
                touchAddr, (int)touchChip, intIdleLevel);
}

// Return true while at least one finger is down.
static bool touchPressed() {
  bool i2c = false;
  if (touchChip == TC_GT911) {
    uint8_t st = i2cRead16(touchAddr, 0x814E);
    int points = st & 0x0F;
    if (st & 0x80) {
      Wire.beginTransmission(touchAddr);
      Wire.write((uint8_t)0x81); Wire.write((uint8_t)0x4E); Wire.write((uint8_t)0x00);
      Wire.endTransmission();
    }
    i2c = points > 0;
  } else if (touchChip == TC_FT6236) {
    i2c = (i2cRead8(touchAddr, 0x02) & 0x0F) > 0;
  } else if (touchChip != TC_NONE) {
    // CST816 / generic: 0x01 = gesture, 0x02 = touch point count.
    uint8_t g = i2cRead8(touchAddr, 0x01);
    uint8_t n = i2cRead8(touchAddr, 0x02);
    i2c = ((g & 0x0F) != 0) || ((n & 0x0F) != 0);
  }

  // INT pin fallback: any level change from idle counts as activity. Many
  // capacitive controllers emit a short pulse instead of a steady level, so
  // hold the "active" state for 350 ms after the last edge.
  if (digitalRead(TOUCH_INT) != intIdleLevel) lastIntEdge = millis();
  bool intActive = lastIntEdge && (millis() - lastIntEdge) < 350;

  return i2c || intActive;
}

// ---------------- touch coordinates / gestures ----------------
// Burst reads for the coordinate registers (8-bit and 16-bit register address).
static bool i2cReadBuf8(uint8_t addr, uint8_t reg, uint8_t *buf, uint8_t n) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)addr, (int)n) < n) return false;
  for (uint8_t i = 0; i < n; i++) buf[i] = (uint8_t)Wire.read();
  return true;
}
static bool i2cReadBuf16(uint8_t addr, uint16_t reg, uint8_t *buf, uint8_t n) {
  Wire.beginTransmission(addr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 0xFF));
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)addr, (int)n) < n) return false;
  for (uint8_t i = 0; i < n; i++) buf[i] = (uint8_t)Wire.read();
  return true;
}

// The panel reports coordinates in its native portrait space (240x320) while
// the UI is landscape (320x240). These switches correct the mapping; flip them
// after a real-device check if taps land on the wrong button.
#ifndef TOUCH_SWAP_XY
#define TOUCH_SWAP_XY 1
#endif
#ifndef TOUCH_INVERT_X
#define TOUCH_INVERT_X 0
#endif
#ifndef TOUCH_INVERT_Y
#define TOUCH_INVERT_Y 0
#endif

// Returns true when a finger with valid coordinates is down. `gesture` is the
// CST816 hardware gesture register (0 = none). Deliberately does NOT clear the
// GT911 status register -- touchPressed() still owns that, so both readers see
// the same sample.
static bool readTouchPoint(int &sx, int &sy, uint8_t &gesture) {
  gesture = 0;
  int rx = -1, ry = -1;
  if (touchChip == TC_GT911) {
    // Read the point-1 coordinate registers directly. They hold the last
    // sampled position while a finger is down, independent of the status
    // register (which touchPressed() clears every poll).
    uint8_t b[4];
    if (i2cReadBuf16(touchAddr, 0x8150, b, 4)) {
      rx = (int)b[0] | ((int)b[1] << 8);
      ry = (int)b[2] | ((int)b[3] << 8);
    }
  } else if (touchChip != TC_NONE) {
    // FT6236 / CST816 / generic share the 0x03..0x06 XH XL YH YL layout.
    uint8_t g = i2cRead8(touchAddr, 0x01);
    gesture = g;
    uint8_t b[4];
    if (i2cReadBuf8(touchAddr, 0x03, b, 4)) {
      rx = ((int)(b[0] & 0x0F) << 8) | b[1];
      ry = ((int)(b[2] & 0x0F) << 8) | b[3];
    } else {
      // Some clones reject burst reads; fall back to single-byte reads.
      uint8_t b0 = i2cRead8(touchAddr, 0x03);
      uint8_t b1 = i2cRead8(touchAddr, 0x04);
      uint8_t b2 = i2cRead8(touchAddr, 0x05);
      uint8_t b3 = i2cRead8(touchAddr, 0x06);
      rx = ((int)(b0 & 0x0F) << 8) | b1;
      ry = ((int)(b2 & 0x0F) << 8) | b3;
    }
  }
  if (rx < 0 || ry < 0) return false;
#if TOUCH_SWAP_XY
  sx = ry; sy = rx;
#else
  sx = rx; sy = ry;
#endif
#if TOUCH_INVERT_X
  sx = SCREEN_W - 1 - sx;
#endif
#if TOUCH_INVERT_Y
  sy = SCREEN_H - 1 - sy;
#endif
  return true;
}

// ---------------- BLE ----------------
#define SERVICE_UUID "4fafc201-1fb5-459e-8fcc-c2d9c331914b"
#define CHARACTERISTIC_UUID "beb5483e-abe1-4688-b7f5-ea07361b26a8"
// Uplink characteristic: HUD notifies the phone with short NHC commands.
#define TX_CHARACTERISTIC_UUID "beb5483e-abe1-4688-b7f5-ea07361b26a9"
static constexpr size_t CHUNK_PAYLOAD = 128;
BLECharacteristic *rxCharacteristic;
BLECharacteristic *txCharacteristic;
BLE2902 *txCccd;
volatile bool bleBusy = false;
bool isConnected = false;

// Send one music command up to the phone. Single packet, no chunking.
// BLE2902::getNotifications() reflects the phone's CCCD subscription, so this
// silently no-ops until the app has subscribed.
static void sendMusicCmd(const char *code) {
  if (!isConnected || !txCharacteristic) return;
  if (txCccd && !txCccd->getNotifications()) return;
  char buf[8];
  snprintf(buf, sizeof(buf), "NHC|%s", code);
  txCharacteristic->setValue((uint8_t *)buf, strlen(buf));
  txCharacteristic->notify();
  Serial.printf("NHC -> %s\n", code);
}

// ---------------- theme ----------------
struct Theme {
  uint16_t bg, fg, topBg, line, accent, dim, dot;
};
static Theme dayTheme, nightTheme;
static bool nightMode = false;

void buildThemes() {
  // Display polarity is corrected in platformio.ini via TFT_INVERSION_ON
  // (this ST7789 module needs the opposite polarity to the default). With
  // that set, the panel shows exactly the colours below, matching the
  // design preview: night = black bg / white text / dark cards,
  // day = white bg / black text / light cards.
  dayTheme   = {TFT_WHITE, TFT_BLACK, tft.color565(0xF1, 0xEF, 0xE8),
                tft.color565(0xB4, 0xB2, 0xA9), tft.color565(0x18, 0x5F, 0xA5),
                tft.color565(0x5F, 0x5E, 0x5A), tft.color565(0x1D, 0x9E, 0x75)};
  nightTheme = {TFT_BLACK, TFT_WHITE, tft.color565(0x10, 0x12, 0x18),
                tft.color565(0x44, 0x44, 0x41), tft.color565(0x85, 0xB7, 0xEB),
                tft.color565(0xB4, 0xB2, 0xA9), tft.color565(0x5D, 0xCA, 0xA5)};
}
static Theme &T() { return nightMode ? nightTheme : dayTheme; }

// ---------------- state to render ----------------
struct NavState {
  String code = "L";
  String dist = "";
  String road = "";
  String bottom = "";
  int    mode = 1;    // 0 = cruise (road + speed), 1 = guidance (turn page)
  int    speed = 0;   // km/h, integer from the phone's NaviInfo.currentSpeed
};
static NavState nav;

// Phone wall clock, pushed as NHM|HH:MM once a second. Empty until the first
// arrival; drawn top-right on standby / cruise / guidance, not on music.
static String clockHM = "";

// ---------------- display mode ----------------
// true once a valid NH2 navigation payload has arrived. Until then (and after
// BLE disconnect) the screen shows the QJMOTO standby page.
static bool hasNavData = false;

// Page state machine. AUTO = nav view when live data arrives, else standby.
// MUSIC = the music-control page, entered by a right swipe, left swipe exits.
// A theme command only recolours the current page; incoming nav data is
// recorded but never steals focus away from the music page.
enum UiPage { PAGE_AUTO = 0, PAGE_MUSIC = 1 };
static UiPage uiPage = PAGE_AUTO;

// ---------------- Chinese glyph rendering ----------------
static int findGlyph(uint32_t key) {
  for (uint16_t i = 0; i < CN_GLYPH_COUNT; i++) {
    if (pgm_read_dword(&CN_MAP[i].key) == key) return (int)i;
  }
  return -1;
}

static void drawGlyph(int index, int x, int y, uint8_t scale,
                      uint16_t fg, uint16_t bg) {
  if (index < 0) return;
  const uint8_t rowBytes = (CN_GLYPH_W + 7) / 8;
  for (int r = 0; r < CN_GLYPH_H; r++) {
    for (int b = 0; b < rowBytes; b++) {
      uint8_t byte = pgm_read_byte(CN_BITS + index * CN_GLYPH_BYTES + r * rowBytes + b);
      for (int bit = 0; bit < 8; bit++) {
        int cx = x + (b * 8 + bit) * scale;
        int cy = y + r * scale;
        tft.fillRect(cx, cy, scale, scale, (byte & (0x80 >> bit)) ? fg : bg);
      }
    }
  }
}

// Draw a UTF-8 string. Chinese uses embedded glyphs; ASCII uses TFT_eSPI font.
// Returns x after the last drawn character.
static int drawUtf8(int x, int y, const String &s, uint8_t scale,
                    uint16_t fg, uint16_t bg, int rightLimit = SCREEN_W) {
  const uint8_t *p = (const uint8_t *)s.c_str();
  while (*p) {
    uint32_t cp; int len;
    uint8_t b = *p;
    if (b < 0x80) { cp = b; len = 1; }
    else if ((b & 0xE0) == 0xC0) { cp = ((uint32_t)(b & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
    else if ((b & 0xF0) == 0xE0) { cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
    else { p++; continue; }

    if (cp < 0x80) {
      int adv = 6 * (scale * 2);
      if (x + adv > rightLimit) break;
      tft.drawChar(x, y, (char)cp, fg, bg, scale * 2);
      x += adv;
    } else {
      int adv = CN_GLYPH_W * scale + 2;
      if (x + adv > rightLimit + 8) break;
      int gi = findGlyph(cp);
      if (gi >= 0) drawGlyph(gi, x, y, scale, fg, bg);
      else tft.fillRect(x, y, CN_GLYPH_W * scale, CN_GLYPH_H * scale, bg);
      x += adv;
    }
    p += len;
  }
  return x;
}

// Pixel width of a UTF-8 string at a given scale, using the SAME advance
// rules as drawUtf8 (ASCII 6*(scale*2), Han CN_GLYPH_W*scale+2). Used to pick
// the largest scale that actually fits a band, so long road names like
// "海琼高速" are never silently truncated ("海琼高").
static int utf8WidthAt(const String &s, uint8_t scale) {
  int w = 0;
  const uint8_t *p = (const uint8_t *)s.c_str();
  while (*p) {
    uint8_t b = *p;
    if (b < 0x80) { w += 6 * (scale * 2); p += 1; }
    else if ((b & 0xE0) == 0xC0) { w += CN_GLYPH_W * scale + 2; p += 2; }
    else if ((b & 0xF0) == 0xE0) { w += CN_GLYPH_W * scale + 2; p += 3; }
    else p++;
  }
  return w;
}

// Largest scale in [1..maxScale] whose measured width fits within availWidth.
static uint8_t fitScale(const String &s, uint8_t maxScale, int availWidth) {
  for (int sc = maxScale; sc >= 1; sc--) {
    if (utf8WidthAt(s, (uint8_t)sc) <= availWidth) return (uint8_t)sc;
  }
  return 1;
}

// ---- arbitrary pixel-size glyph scaling (cruise road cards) ----
// The integer drawUtf8 scale only allows 24px or 48px Han glyphs. A 7-char
// name at 48px is 350px wide and cannot fit the 320px screen, so it fell back
// to 24px. These helpers scale the 24x24 bitmap to ANY pixel height, so a
// name can grow to the largest size that truly fits -- no clipping, no waste.
static void drawGlyphPx(int index, int x, int y, int px,
                        uint16_t fg, uint16_t bg) {
  const uint8_t rowBytes = (CN_GLYPH_W + 7) / 8;
  for (int r = 0; r < CN_GLYPH_H; r++) {
    int y0 = y + (r * px) / CN_GLYPH_H;
    int y1 = y + ((r + 1) * px) / CN_GLYPH_H;
    int hh = y1 - y0;
    if (hh <= 0) continue;
    for (int col = 0; col < CN_GLYPH_W; col++) {
      int x0 = x + (col * px) / CN_GLYPH_W;
      int x1 = x + ((col + 1) * px) / CN_GLYPH_W;
      int ww = x1 - x0;
      if (ww <= 0) continue;
      uint8_t byte = pgm_read_byte(CN_BITS + index * CN_GLYPH_BYTES +
                                   r * rowBytes + (col >> 3));
      tft.fillRect(x0, y0, ww, hh,
                   (byte & (0x80 >> (col & 7))) ? fg : bg);
    }
  }
}

// Width of a string when Han glyphs are px tall (ASCII uses TFT font px/8).
static int textWidthPx(const String &s, int px) {
  int as = max(1, px / 8);
  int w = 0;
  const uint8_t *p = (const uint8_t *)s.c_str();
  while (*p) {
    uint8_t b = *p;
    if (b < 0x80) { w += 6 * as; p += 1; }
    else if ((b & 0xE0) == 0xC0) { w += px + 1; p += 2; }
    else if ((b & 0xF0) == 0xE0) { w += px + 1; p += 3; }
    else p++;
  }
  return w;
}

// Draw a UTF-8 string with Han glyphs at arbitrary px height.
static void drawUtf8Px(int x, int y, const String &s, int px,
                       uint16_t fg, uint16_t bg, int rightLimit) {
  int as = max(1, px / 8);
  const uint8_t *p = (const uint8_t *)s.c_str();
  while (*p) {
    uint32_t cp; int len; uint8_t b = *p;
    if (b < 0x80) { cp = b; len = 1; }
    else if ((b & 0xE0) == 0xC0) { cp = ((uint32_t)(b & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
    else if ((b & 0xF0) == 0xE0) { cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
    else { p++; continue; }
    if (cp < 0x80) {
      int adv = 6 * as;
      if (x + adv > rightLimit) break;
      tft.drawChar(x, y, (char)cp, fg, bg, as);
      x += adv;
    } else {
      int adv = px + 1;
      if (x + adv > rightLimit + 4) break;
      int gi = findGlyph(cp);
      if (gi >= 0) drawGlyphPx(gi, x, y, px, fg, bg);
      else tft.fillRect(x, y, px, px, bg);
      x += adv;
    }
    p += len;
  }
}

// ---------------- small Chinese glyph set (14x14) for badge / bottom bar ----------------
static int findGlyphSmall(uint32_t key) {
  for (uint16_t i = 0; i < CNS_GLYPH_COUNT; i++) {
    if (pgm_read_dword(&CNS_MAP[i].key) == key) return (int)i;
  }
  return -1;
}

static void drawGlyphSmall(int index, int x, int y, uint16_t fg, uint16_t bg) {
  if (index < 0) return;
  const uint8_t rowBytes = (CNS_GLYPH_W + 7) / 8;
  for (int r = 0; r < CNS_GLYPH_H; r++) {
    for (int b = 0; b < rowBytes; b++) {
      uint8_t byte = pgm_read_byte(CNS_BITS + index * CNS_GLYPH_BYTES + r * rowBytes + b);
      for (int bit = 0; bit < 8; bit++) {
        int col = b * 8 + bit;
        if (col >= CNS_GLYPH_W) break;  // last byte has unused bits
        tft.fillRect(x + col, y + r, 1, 1, (byte & (0x80 >> bit)) ? fg : bg);
      }
    }
  }
}

static int drawUtf8Small(int x, int y, const String &s, uint16_t fg, uint16_t bg,
                         int rightLimit = SCREEN_W) {
  const uint8_t *p = (const uint8_t *)s.c_str();
  while (*p) {
    uint32_t cp; int len;
    uint8_t b = *p;
    if (b < 0x80) { cp = b; len = 1; }
    else if ((b & 0xE0) == 0xC0) { cp = ((uint32_t)(b & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
    else if ((b & 0xF0) == 0xE0) { cp = ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
    else { p++; continue; }

    if (cp < 0x80) {
      if (x + 6 > rightLimit) break;
      tft.drawChar(x, y, (char)cp, fg, bg, 1);
      x += 6;
    } else {
      int adv = CNS_GLYPH_W + 2;
      if (x + adv > rightLimit + 4) break;
      int gi = findGlyphSmall(cp);
      if (gi >= 0) drawGlyphSmall(gi, x, y, fg, bg);
      else tft.fillRect(x, y, CNS_GLYPH_W, CNS_GLYPH_H, bg);
      x += adv;
    }
    p += len;
  }
  return x;
}

// ---------------- arrows: true rounded elbows + sharp triangular head ----------------
// Straight segments are thick round-capped lines; bends are real circular arcs
// (sampled as overlapping discs) so the corner is smoothly rounded rather
// than two square-ended bars meeting. The head is a sharp isosceles triangle
// whose base exactly meets the stroke, so the tip stays pointed.
static void roundLine(int x0, int y0, int x1, int y1, int t, uint16_t c) {
  int steps = max(abs(x1 - x0), abs(y1 - y0));
  if (steps == 0) { tft.fillCircle(x0, y0, t / 2, c); return; }
  for (int i = 0; i <= steps; i++) {
    int x = x0 + (x1 - x0) * i / steps;
    int y = y0 + (y1 - y0) * i / steps;
    tft.fillRect(x - t / 2, y - t / 2, t, t, c);
  }
  tft.fillCircle(x0, y0, t / 2, c);
  tft.fillCircle(x1, y1, t / 2, c);
}

// Circular arc drawn as a thick stroke. a0 -> a1 in radians (any direction).
static void roundArc(int cx, int cy, double r, double a0, double a1,
                     int t, uint16_t c) {
  int steps = max(8, (int)(fabs(a1 - a0) * r / 2.0));
  for (int i = 0; i <= steps; i++) {
    double a = a0 + (a1 - a0) * i / steps;
    tft.fillCircle((int)(cx + cos(a) * r), (int)(cy + sin(a) * r), t / 2, c);
  }
}

// Sharp triangular head. (bx,by) is computed back from the tip along the
// heading, so the triangle joins the stroke without a gap.
static void arrowHead(int tx, int ty, double ang, double len, double halfW,
                      uint16_t c) {
  double bx = tx - cos(ang) * len, by = ty - sin(ang) * len;
  int x1 = (int)(bx - cos(ang + 1.5708) * halfW);
  int y1 = (int)(by - sin(ang + 1.5708) * halfW);
  int x2 = (int)(bx - cos(ang - 1.5708) * halfW);
  int y2 = (int)(by - sin(ang - 1.5708) * halfW);
  tft.fillTriangle(tx, ty, x1, y1, x2, y2, c);
}

static void drawArrow(const String &code, int cx, int cy, int size, uint16_t c) {
  const double PIx = 3.14159265;
  const int q = size / 2;
  const int t = max(10, (int)(size * 0.155));   // stroke width
  const double R = size * 0.30;                 // elbow radius
  const double headLen = size * 0.30;
  const double halfW = t * 0.95;

  if (code == "L") {
    // up the right-hand stem, rounded 90 deg elbow, then left to a sharp head
    int stemX = cx + (int)R;
    int bendY = cy - (int)(q * 0.18);
    roundLine(stemX, cy + q, stemX, bendY, t, c);
    roundArc(cx, bendY, R, 0, -PIx / 2, t, c);
    int tipY = bendY - (int)R;
    int baseX = cx - q + (int)headLen;
    roundLine(cx, tipY, baseX, tipY, t, c);
    arrowHead(cx - q, tipY, PIx, headLen, halfW, c);
  } else if (code == "R") {
    int stemX = cx - (int)R;
    int bendY = cy - (int)(q * 0.18);
    roundLine(stemX, cy + q, stemX, bendY, t, c);
    roundArc(cx, bendY, R, PIx, 3 * PIx / 2, t, c);  // fixed: was -3*PIx/2 (270-degree detour)
    int tipY = bendY - (int)R;
    int baseX = cx + q - (int)headLen;
    roundLine(cx, tipY, baseX, tipY, t, c);
    arrowHead(cx + q, tipY, 0, headLen, halfW, c);
  } else if (code == "U") {
    // U-turn: right stem up, semicircular top, left stem down, head down
    double rr = R * 0.92;
    int cyc = cy - (int)(q * 0.22);
    int sx = cx + (int)rr;
    roundLine(sx, cy + q, sx, cyc, t, c);
    roundArc(cx, cyc, rr, 0, -PIx, t, c);
    int ex = cx - (int)rr;
    int baseY = cy + q - (int)headLen;
    roundLine(ex, cyc, ex, baseY, t, c);
    arrowHead(ex, cy + q, PIx / 2, headLen, halfW, c);
  } else if (code == "KL" || code == "KR") {
    // slight diagonal turn: short stem + rounded bend toward the head
    double ang = (code == "KL") ? -2.356 : -0.785;
    int sx = cx + (int)((code == "KL") ? q * 0.45 : -q * 0.45);
    roundLine(sx, cy + q, sx, cy + (int)(q * 0.05), t, c);
    int ex = cx + (int)((code == "KL") ? -q * 0.55 : q * 0.55);
    int ey = cy - (int)(q * 0.55);
    int bx = ex - (int)(cos(ang) * headLen);
    int by = ey - (int)(sin(ang) * headLen);
    roundLine(sx, cy + (int)(q * 0.05), bx, by, t, c);
    tft.fillCircle(bx, by, t / 2, c);
    arrowHead(ex, ey, ang, headLen, halfW, c);
  } else if (code == "A") {
    // arrive: short downward arrow landing on a rounded finish bar
    int tipY = cy + (int)(q * 0.45);
    int baseY = tipY - (int)headLen;
    roundLine(cx, cy - (int)(q * 0.75), cx, baseY, t, c);
    arrowHead(cx, tipY, PIx / 2, headLen, halfW, c);
    tft.fillRoundRect(cx - (int)(q * 0.72), cy + (int)(q * 0.72),
                      (int)(q * 1.44), max(6, t / 3), max(2, t / 6), c);
  } else {
    // straight / continue: vertical shaft + sharp upward head
    int baseY = cy - q + (int)headLen;
    roundLine(cx, cy + q, cx, baseY, t, c);
    arrowHead(cx, cy - q, -PIx / 2, headLen, halfW, c);
  }
}

// ---------------- cyberpunk mech motorcycle standby art ----------------
// Drawn purely from geometric primitives in RGB565, so the bike stays fully
// coloured in BOTH day and night themes (only the surrounding UI recolours).
struct MotoPt { int x, y; };

static void motoFillPoly(const MotoPt *p, int n, uint16_t c) {
  for (int i = 1; i < n - 1; i++)
    tft.fillTriangle(p[0].x, p[0].y, p[i].x, p[i].y, p[i+1].x, p[i+1].y, c);
}
static void motoStrokePoly(const MotoPt *p, int n, uint16_t c) {
  for (int i = 0; i < n; i++) {
    int j = (i + 1) % n;
    tft.drawLine(p[i].x, p[i].y, p[j].x, p[j].y, c);
  }
}
static void motoHex(int cx, int cy, int r, MotoPt *out) {
  for (int i = 0; i < 6; i++) {
    double a = -1.57079633 + i * 1.04719755;   // -90deg + i*60deg
    out[i].x = (int)(cx + cos(a) * r);
    out[i].y = (int)(cy + sin(a) * r);
  }
}
static void motoThickLine(int x0, int y0, int x1, int y1, int w, uint16_t c) {
  int steps = max(abs(x1 - x0), abs(y1 - y0));
  if (steps == 0) { tft.fillCircle(x0, y0, w / 2, c); return; }
  for (int i = 0; i <= steps; i++) {
    int x = x0 + (x1 - x0) * i / steps;
    int y = y0 + (y1 - y0) * i / steps;
    tft.fillCircle(x, y, max(1, w / 2), c);
  }
}
// glowing hexagonal hub: dark tire -> cyan outer hex -> magenta inner hex ->
// crossed spokes -> bright cyan core
static void motoWheel(int cx, int cy, int r,
                      uint16_t neon, uint16_t neon2, uint16_t core) {
  MotoPt h[6];
  tft.fillCircle(cx, cy, r, TFT_BLACK);
  motoHex(cx, cy, r - 1, h);
  motoStrokePoly(h, 6, neon);
  motoHex(cx, cy, (int)(r * 0.60), h);
  motoStrokePoly(h, 6, neon2);
  for (int i = 0; i < 3; i++) {
    double a = i * 1.04719755;
    int dx = (int)(cos(a) * (r - 6)), dy = (int)(sin(a) * (r - 6));
    tft.drawLine(cx - dx, cy - dy, cx + dx, cy + dy, neon);
  }
  tft.fillCircle(cx, cy, 5, core);
  tft.fillCircle(cx, cy, 2, TFT_WHITE);
}

static void drawMotoStandby() {
  uint16_t cyan  = tft.color565(0x00, 0xE0, 0xFF);
  uint16_t cyanD = tft.color565(0x00, 0x68, 0x80);
  uint16_t mag   = tft.color565(0xFF, 0x2D, 0x8A);
  uint16_t body  = tft.color565(0x1C, 0x22, 0x2E);   // near-black angular body
  uint16_t body2 = tft.color565(0x34, 0x3E, 0x50);
  uint16_t steel = tft.color565(0x8A, 0x96, 0xA8);
  uint16_t lite  = tft.color565(0xE8, 0xFF, 0xFF);

  int wy = 170, wr = 33;      // wheel centre-y / radius
  int rx = 92, fx = 238;      // rear / front wheel centre-x

  // neon ground line under the bike
  tft.drawLine(36, wy + wr + 8, 288, wy + wr + 8, cyanD);
  tft.drawLine(60, wy + wr + 11, 264, wy + wr + 11, tft.color565(0x00, 0x33, 0x40));

  // ---- rear tail section (convex quad) ----
  MotoPt tail[] = {{60, 142}, {56, 120}, {112, 116}, {106, 142}};
  motoFillPoly(tail, 4, body); motoStrokePoly(tail, 4, cyan);
  // upturned tail fin + twin antennas
  MotoPt fin[] = {{56, 122}, {44, 104}, {66, 112}};
  motoFillPoly(fin, 3, body2); motoStrokePoly(fin, 3, cyan);
  tft.drawLine(52, 112, 38, 86, cyan);
  tft.drawLine(60, 112, 54, 82, mag);
  tft.fillCircle(38, 86, 3, lite);
  tft.fillCircle(54, 82, 3, mag);

  // ---- main fuel tank / chassis (convex hull) ----
  MotoPt tank[] = {{106, 118}, {146, 102}, {190, 110}, {202, 138},
                   {150, 150}, {108, 140}};
  motoFillPoly(tank, 6, body); motoStrokePoly(tank, 6, cyan);
  // angular highlight planes on the tank
  MotoPt hl[] = {{116, 120}, {146, 106}, {150, 118}, {120, 130}};
  motoFillPoly(hl, 4, body2);
  MotoPt hl2[] = {{156, 108}, {186, 114}, {178, 126}, {152, 120}};
  motoFillPoly(hl2, 4, body2);

  // ---- seat (dark padded) ----
  tft.fillRoundRect(74, 106, 48, 13, 6, TFT_BLACK);
  tft.drawRoundRect(74, 106, 48, 13, 6, cyanD);

  // ---- magenta energy strip along the flank ----
  tft.fillRoundRect(118, 134, 62, 6, 3, mag);
  tft.fillRoundRect(122, 135, 24, 4, 2, lite);
  tft.fillCircle(186, 137, 4, mag);

  // ---- forward nose fairing + sharp light blade ----
  MotoPt nose[] = {{190, 110}, {216, 126}, {224, 150}, {202, 138}};
  motoFillPoly(nose, 4, body); motoStrokePoly(nose, 4, cyan);
  MotoPt blade[] = {{216, 126}, {254, 132}, {222, 142}};
  motoFillPoly(blade, 3, lite);
  tft.drawLine(218, 130, 250, 133, cyan);
  tft.fillTriangle(252, 132, 262, 130, 252, 136, cyan);

  // ---- engine block + cooling fins ----
  tft.fillRect(126, 144, 54, 20, body2);
  tft.drawRect(126, 144, 54, 20, steel);
  for (int i = 0; i < 4; i++) tft.drawFastHLine(130, 148 + i * 4, 46, steel);

  // ---- front fork (thick cyan strut) + rear swingarm ----
  motoThickLine(216, 138, fx, wy, 6, cyanD);
  motoThickLine(214, 138, fx, wy, 2, cyan);
  motoThickLine(112, 150, rx, wy, 5, steel);

  // ---- handlebar + small mirror ----
  tft.drawLine(206, 112, 226, 96, steel);
  tft.drawLine(226, 96, 234, 100, steel);
  tft.fillCircle(234, 100, 3, mag);

  // ---- glowing hex wheels (drawn last so they sit on top of forks) ----
  motoWheel(rx, wy, wr, cyan, mag, cyan);
  motoWheel(fx, wy, wr, cyan, mag, cyan);
}

// maneuver word shown as Chinese text
static const char *maneuverWord(const String &code) {
  if (code == "L") return "左转";
  if (code == "R") return "右转";
  if (code == "S") return "直行";
  if (code == "C") return "继续行驶";
  if (code == "U") return "掉头";
  if (code == "KL") return "靠左";
  if (code == "KR") return "靠右";
  if (code == "A") return "到达目的地";
  return "直行";
}

// ---------------- navigation view: full repaint + differential repaint ----------------
// BLE pushes arrive several times per second while navigating, and a full
// repaint used to clear the whole screen and re-draw thousands of glyph pixels
// every time -- visible as a flash. Now only the regions whose content changed
// are erased and redrawn. Regions are non-overlapping so a partial update can
// never wipe a neighbouring field.
//
// Layout bands (320x240 landscape):
//   top bar    y   0.. 34   (full width)
//   maneuver   y  44.. 98   (x 10..200)
//   distance   y 100..162   (x 10..200)
//   arrow      y  50..180   (x 202..318)
//   road       y 178..230   (full width)
static String lastCode = "\x01";   // impossible value -> force first full paint
static String lastDist = "\x01";
static String lastRoad = "\x01";
static String lastBottom = "\x01";
static bool   lastNight = false;
static bool   lastConnected = false;

// Wall clock centered at the top, built-in ASCII font size 3 (18px/char).
// "HH:MM" is 5 chars = 90px, horizontally centered on the 320px screen.
// L_BASELINE has a zero offset for the built-in font, so y is the glyph top.
static void drawClockText(Theme &th) {
  if (!clockHM.length()) return;
  int w = clockHM.length() * 18;         // 6px * size3 per char
  tft.setTextDatum(L_BASELINE);
  tft.setTextSize(3);
  tft.setTextColor(th.dim, th.bg);
  tft.drawString(clockHM, (SCREEN_W - w) / 2, 6);
}

// Clock changes once a minute. Repaint ONLY the centered top strip so the rest
// of the screen (and the differential nav/cruise cache) is never touched -> no
// flash. Music page deliberately shows no clock.
static void refreshClock() {
  if (uiPage == PAGE_MUSIC) return;
  Theme &th = T();
  tft.fillRect((SCREEN_W - 104) / 2, 2, 104, 32, th.bg);
  drawClockText(th);
}

static void drawNavTopBar() {
  Theme &th = T();
  // Connection dot only -- no background strip (user requested a clean bar).
  tft.fillCircle(16, 17, 4, isConnected ? th.dot : th.dim);
  drawClockText(th);
}

static void drawNavManeuver() {
  Theme &th = T();
  const char *word = maneuverWord(nav.code);
  int wchars = 0;
  for (const uint8_t *p = (const uint8_t *)word; *p; ) {
    if ((*p & 0xE0) == 0xC0) { wchars++; p += 2; }
    else if ((*p & 0xF0) == 0xE0) { wchars++; p += 3; }
    else p++;
  }
  tft.setTextColor(th.fg, th.bg);
  tft.setTextSize(2);
  drawUtf8(10, 48, word, wchars >= 4 ? 1 : 2, th.fg, th.bg, 196);
}

static void drawNavDistance() {
  Theme &th = T();
  String distNum = nav.dist;
  const char *distUnit = nullptr;
  if (distNum.endsWith("km")) {
    distNum.remove(distNum.length() - 2);
    distUnit = "公里";
  } else if (distNum.endsWith("m")) {
    distNum.remove(distNum.length() - 1);
    distUnit = "米";
  }
  tft.setTextDatum(L_BASELINE);  // keep baseline stable; top bar no longer sets it
  tft.setTextSize(4);
  tft.setTextColor(th.accent, th.bg);
  int dx = 12;
  tft.drawString(distNum, dx, 121);
  dx += distNum.length() * 24 + 6;
  tft.setTextSize(2);
  if (distUnit != nullptr) {
    drawUtf8(dx, 127, distUnit, 1, th.accent, th.bg, SCREEN_W - 10);
  }
}

static void drawNavArrow() {
  drawArrow(nav.code, 256, 118, 108, T().accent);
}

static void drawNavRoad() {
  Theme &th = T();
  int roadChars = 0;
  for (const uint8_t *p = (const uint8_t *)nav.road.c_str(); *p; ) {
    if ((*p & 0xE0) == 0xC0) { roadChars++; p += 2; }
    else if ((*p & 0xF0) == 0xE0) { roadChars++; p += 3; }
    else p++;
  }
  uint8_t roadScale = roadChars <= 6 ? 2 : 1;
  drawUtf8(10, roadScale == 2 ? 178 : 182, nav.road, roadScale,
           th.dim, th.bg, SCREEN_W - 10);
}

static void renderNavFull() {
  Theme &th = T();
  tft.fillScreen(th.bg);
  drawNavTopBar();
  drawNavManeuver();
  drawNavDistance();
  drawNavArrow();
  drawNavRoad();
  lastCode = nav.code;
  lastDist = nav.dist;
  lastRoad = nav.road;
  lastBottom = nav.bottom;
  lastNight = nightMode;
  lastConnected = isConnected;
}

static void renderNav() {
  // A theme switch recolours every band, and a BLE reconnect changes the top
  // bar dot -- both need a full repaint. Everything else is incremental.
  if (nightMode != lastNight || isConnected != lastConnected) {
    renderNavFull();
    return;
  }

  bool codeChanged = (nav.code != lastCode);
  bool distChanged = (nav.dist != lastDist);
  bool roadChanged = (nav.road != lastRoad || nav.bottom != lastBottom);
  if (!codeChanged && !distChanged && !roadChanged) return;  // nothing to do

  Theme &th = T();
  // Non-overlapping bands: top bar y0..34, upper unit y36..177, road y178..232.
  // The maneuver word, distance and arrow all live in the upper unit; distance
  // ticks several times a second repaint only this cheap band (native fonts +
  // a few glyphs) and NEVER the road strip -- the expensive one (a dozen Han
  // glyphs, ~576 pixel fills each) is left untouched.
  if (codeChanged || distChanged) {
    tft.fillRect(4, 36, SCREEN_W - 8, 142, th.bg);  // upper unit y36..177
    // The arrow's stem bottom reaches ~y180, 3 rows into the road band. A 2x
    // road name is at most 6 glyphs (~156px from x10), so x194..318 at y178..
    // 180 is free of road pixels -- safe to clear when the arrow shape changes.
    if (codeChanged) tft.fillRect(194, 178, 124, 3, th.bg);
    drawNavManeuver();
    drawNavDistance();
    drawNavArrow();
    lastCode = nav.code;
    lastDist = nav.dist;
  }
  if (roadChanged) {
    tft.fillRect(4, 178, SCREEN_W - 8, 54, th.bg);  // road strip y178..231
    drawNavRoad();
    drawNavArrow();   // restore the arrow's bottom rows erased by this strip
    lastRoad = nav.road;
    lastBottom = nav.bottom;
  }
}

// ---------------- cruise page (speed + current road + next-turn road) ----------------
// mode=0 layout (320x240 landscape):
//   top bar       y  0..34   BLE dot + wall clock
//   speed band    y 36..118  "当前车速" + big number + km/h + straight arrow
//   current card  y119..165  current road name (light card, 46px, tight pad)
//   next card     y165..239  "N 米进入" hint + next road name (amber card, 74px)
static String lastCruiseRoad = "\x01";
static String lastCruiseBottom = "\x01";
static String lastCruiseCode = "\x01";   // latched next-junction turn (badge)
static int  lastCruiseDistBucket = -1;   // distance rounded to the nearest 500 m
static int  lastCruiseNamePx = 0;        // shared pixel height for BOTH road names
static int  lastSpeedBucket = -1;        // speed / 10; repaint on a decade cross
static int  lastCruiseSpeed = -1;        // exact value shown, for zero-speed snap
static bool lastCruiseNight = false;
static bool lastCruiseConnected = false;

// nav.dist arrives as "537m" or "1.2km" from the phone's formatDistance().
static int parseDistMeters(const String &d) {
  if (d.endsWith("km")) return (int)(d.substring(0, d.length() - 2).toFloat() * 1000);
  if (d.endsWith("m"))  return d.substring(0, d.length() - 1).toInt();
  return 0;
}
// One reading per 500 m band, so a moving vehicle does not redraw every metre.
static int distBucket500(const String &d) {
  int m = parseDistMeters(d);
  return m <= 0 ? 0 : ((m + 250) / 500) * 500;
}

// Erase + redraw just the speed band. Kept separate so a decade change does
// not touch the two road cards (the expensive bands).
static void drawCruiseSpeed() {
  Theme &th = T();
  tft.fillRect(4, 36, SCREEN_W - 8, 82, th.bg);     // speed area y36..118
  // Caption via full GB2312 font (the small glyph set lacks these chars).
  drawUtf8(12, 36, "当前车速", 1, th.dim, th.bg, SCREEN_W - 10);
  int spd = nav.speed;
  String spdText = String(spd);
  uint8_t digitSize = spdText.length() >= 3 ? 6 : 7; // adapt to digit count
  // Built-in font with L_BASELINE has a zero baseline offset: drawString's y
  // is the TOP of the glyph. Keep the number inside y36..118 so the cards
  // starting at y122 can never erase its lower half.
  tft.setTextDatum(L_BASELINE);
  tft.setTextSize(digitSize);
  tft.setTextColor(th.accent, th.bg);
  int sx = 12;
  tft.drawString(spdText, sx, 62);
  sx += spdText.length() * 6 * digitSize + 6;        // built-in font: 6px wide @1x
  tft.setTextSize(2);
  tft.setTextColor(th.dim, th.bg);
  tft.drawString("km/h", sx, 100);                   // bottom aligns with digits
  // Straight-ahead arrow stays on the right of the speed band.
  drawArrow("S", 248, 76, 72, th.accent);
}

// Both road names use ONE shared pixel height so they are guaranteed equal.
// Pick the largest px that lets BOTH full names fit the usable width. Unlike
// the old integer scale (24px or 48px only), 7-char names can now grow to ~41px.
static int roadNamePx() {
  const int CAP = 42;                 // height budget: current card 46px - 4px pad
  const int availW = SCREEN_W - 16;   // x=10 .. 314
  for (int px = CAP; px >= 16; px--) {
    if (textWidthPx(nav.road, px) <= availW &&
        textWidthPx(nav.bottom, px) <= availW)
      return px;
  }
  return 16;
}

// Card 1: current road (light card y119..165, 46px). Small top/bottom pad.
static void drawCruiseRoad(int px) {
  Theme &th = T();
  tft.fillRect(4, 119, SCREEN_W - 8, 46, th.topBg);
  int y = 119 + (46 - px) / 2;       // centre vertically, tight pad
  drawUtf8Px(10, y, nav.road, px, th.fg, th.topBg, SCREEN_W - 6);
}

// Card 2: amber card y165..239 (74px). Top line "N 米进入" (24px, digits and
// Han at the SAME height/start so they align), then next-turn road name at the
// SAME px as card 1. Both gaps are derived so nothing sticks to the card top.
static void drawCruiseNext(int px) {
  Theme &th = T();
  uint16_t card = nightMode ? tft.color565(0x3A, 0x2A, 0x10)
                            : tft.color565(0xFA, 0xEE, 0xDA);
  uint16_t ink  = nightMode ? tft.color565(0xF0, 0xA8, 0x30)
                            : tft.color565(0x7A, 0x45, 0x05);
  tft.fillRect(4, 165, SCREEN_W - 8, 74, card);       // next card y165..239
  int contentH = 24 + 2 + px;                         // hint + gap + name
  int topY = 165 + (74 - contentH) / 2;               // equal top/bottom pad
  int bucket = distBucket500(nav.dist);
  // Digits: built-in font size 3 => 24px tall, 18px advance per char.
  String num = String(bucket);
  tft.setTextDatum(L_BASELINE);
  tft.setTextSize(3);
  tft.setTextColor(ink, card);
  tft.drawString(num, 10, topY);                      // y is glyph top
  int numW = num.length() * 18;
  // "米进入" at px=24 via the arbitrary-size path -> 24px tall, same top.
  drawUtf8Px(10 + numW + 6, topY, "米进入", 24, ink, card, SCREEN_W - 6);
  // Turn badge pinned to the RIGHT END of this distance line. nav.code is the
  // latched next-junction turn from the phone (traffic-light STRAIGHT never
  // blanks it); S/unknown -> no badge. Day: deep-blue pill + white ink. Night:
  // light-blue pill + dark ink, so both themes stay legible.
  const char *badge = nullptr;
  if      (nav.code == "L")  badge = "左转";
  else if (nav.code == "R")  badge = "右转";
  else if (nav.code == "KL") badge = "靠左";
  else if (nav.code == "KR") badge = "靠右";
  else if (nav.code == "U")  badge = "掉头";
  if (badge) {
    const int bw = 58, bh = 25;
    int bx = SCREEN_W - 4 - 8 - bw;   // 8px inside the card's right edge
    int by = topY - 1;                // align pill with the 24px distance line
    uint16_t badgeBg  = nightMode ? tft.color565(0x85, 0xB7, 0xEB)
                                  : tft.color565(0x18, 0x5F, 0xA5);
    uint16_t badgeInk = nightMode ? tft.color565(0x10, 0x12, 0x18) : TFT_WHITE;
    tft.fillRoundRect(bx, by, bw, bh, 12, badgeBg);
    drawUtf8Px(bx + 4, by, badge, 24, badgeInk, badgeBg, bx + bw - 2);
  }
  // Next-turn road name below the hint, SAME px as card 1.
  drawUtf8Px(10, topY + 24 + 2, nav.bottom, px, ink, card, SCREEN_W - 6);
}

static void renderCruiseFull() {
  Theme &th = T();
  tft.fillScreen(th.bg);
  drawNavTopBar();          // BLE dot + centred wall clock
  drawCruiseSpeed();
  int px = roadNamePx();
  drawCruiseRoad(px);
  drawCruiseNext(px);
  lastCruiseRoad = nav.road;
  lastCruiseBottom = nav.bottom;
  lastCruiseCode = nav.code;
  lastCruiseDistBucket = distBucket500(nav.dist);
  lastCruiseNamePx = px;
  lastSpeedBucket = nav.speed / 10;
  lastCruiseSpeed = nav.speed;
  lastCruiseNight = nightMode;
  lastCruiseConnected = isConnected;
}

static void renderCruise() {
  // Theme / reconnect recolour everything -> full repaint.
  if (nightMode != lastCruiseNight || isConnected != lastCruiseConnected) {
    renderCruiseFull();
    return;
  }
  bool roadChanged = (nav.road != lastCruiseRoad);
  int  bucket500 = distBucket500(nav.dist);
  bool codeChanged = (nav.code != lastCruiseCode);
  bool nextChanged = (bucket500 != lastCruiseDistBucket) ||
                     (nav.bottom != lastCruiseBottom) || codeChanged;
  // A px-size change affects BOTH cards, so repaint them together.
  bool scaleChanged = false;
  int px = roadNamePx();
  if (px != lastCruiseNamePx) scaleChanged = true;
  // Repaint speed when crossing a 10 km/h decade or snapping to/from zero.
  bool bucketChanged = (nav.speed / 10 != lastSpeedBucket) ||
                       ((nav.speed == 0) != (lastCruiseSpeed == 0));
  if (!roadChanged && !nextChanged && !scaleChanged && !bucketChanged) return;
  if (bucketChanged) {
    drawCruiseSpeed();
    lastSpeedBucket = nav.speed / 10;
    lastCruiseSpeed = nav.speed;
  }
  if (roadChanged || nextChanged || scaleChanged) {
    drawCruiseRoad(px);
    drawCruiseNext(px);
    lastCruiseRoad = nav.road;
    lastCruiseBottom = nav.bottom;
    lastCruiseCode = nav.code;
    lastCruiseDistBucket = bucket500;
    lastCruiseNamePx = px;
  }
}

// ---------------- idle standby screen (no BLE / no nav data) ----------------
// Draw the smooth 1-bit QJMOTO logo (272x64) centred at (cx,cy), one 1px rect
// per ink pixel. Called only on state changes, not per frame.
static void drawQjmotoLogo(int cx, int cy, uint16_t c) {
  int x0 = cx - QJM_LOGO_W / 2;
  int y0 = cy - QJM_LOGO_H / 2;
  for (int r = 0; r < QJM_LOGO_H; r++) {
    for (int b = 0; b < QJM_LOGO_ROW_BYTES; b++) {
      uint8_t byte = pgm_read_byte(QJM_LOGO_BITS + r * QJM_LOGO_ROW_BYTES + b);
      for (int bit = 0; bit < 8; bit++) {
        int col = b * 8 + bit;
        if (col >= QJM_LOGO_W) break;
        if (byte & (0x80 >> bit)) tft.fillRect(x0 + col, y0 + r, 1, 1, c);
      }
    }
  }
}

// "Rush / speed lines" decoration around the wordmark (design A).
static void fillQuad(int x0, int y0, int x1, int y1,
                     int x2, int y2, int x3, int y3, uint16_t c) {
  tft.fillTriangle(x0, y0, x1, y1, x2, y2, c);
  tft.fillTriangle(x0, y0, x2, y2, x3, y3, c);
}
static void drawDiamond(int cx, int cy, int r, uint16_t c) {
  tft.fillTriangle(cx, cy - r, cx + r, cy, cx - r, cy, c);
  tft.fillTriangle(cx, cy + r, cx + r, cy, cx - r, cy, c);
}

static void drawStandbyDeco() {
  uint16_t track1, track2, conv, line1, line2, line3, topLine, diamond;
  if (nightMode) {
    track1  = tft.color565(0x0C, 0x27, 0x31);
    track2  = tft.color565(0x0A, 0x20, 0x29);
    conv    = tft.color565(0x1A, 0x41, 0x50);
    line1   = tft.color565(0x85, 0xB7, 0xEB);
    line2   = tft.color565(0x4A, 0x80, 0xB8);
    line3   = tft.color565(0x2E, 0x56, 0x78);
    topLine = tft.color565(0x1F, 0x4A, 0x5A);
    diamond = tft.color565(0x85, 0xB7, 0xEB);
  } else {
    track1  = tft.color565(0xF1, 0xEF, 0xE8);
    track2  = tft.color565(0xE8, 0xE6, 0xDF);
    conv    = tft.color565(0xD3, 0xD1, 0xC7);
    line1   = tft.color565(0x18, 0x5F, 0xA5);
    line2   = tft.color565(0x3E, 0x7C, 0xB8);
    line3   = tft.color565(0x7A, 0xA6, 0xCE);
    topLine = tft.color565(0xB4, 0xB2, 0xA9);
    diamond = tft.color565(0x18, 0x5F, 0xA5);
  }

  // three diagonal dark track bands in the background
  fillQuad(0, 205, 110, 78, 150, 78, 40, 205, track1);
  fillQuad(48, 240, 168, 96, 200, 96, 80, 240, track2);
  fillQuad(232, 240, 320, 148, 320, 188, 260, 240, track1);

  // perspective lines converging toward the wordmark from the bottom edge
  motoThickLine(0, 240, 138, 172, 2, conv);
  motoThickLine(320, 240, 182, 172, 2, conv);
  motoThickLine(60, 240, 150, 176, 2, conv);
  motoThickLine(260, 240, 170, 176, 2, conv);

  // thin top rule + centre diamond
  tft.drawFastHLine(105, 60, 110, topLine);
  drawDiamond(160, 60, 6, diamond);
}

static void renderStandby() {
  Theme &th = T();
  tft.fillScreen(th.bg);

  // background decoration first, so the logo and top bar sit on top of it
  drawStandbyDeco();

  // big smooth QJMOTO brand wordmark, centred slightly high to leave room
  // for the fading speed lines underneath
  drawQjmotoLogo(SCREEN_W / 2, 116, th.fg);

  // three fading horizontal speed lines below the wordmark
  uint16_t s1, s2, s3;
  if (nightMode) {
    s1 = tft.color565(0x85, 0xB7, 0xEB);
    s2 = tft.color565(0x4A, 0x80, 0xB8);
    s3 = tft.color565(0x2E, 0x56, 0x78);
  } else {
    s1 = tft.color565(0x18, 0x5F, 0xA5);
    s2 = tft.color565(0x3E, 0x7C, 0xB8);
    s3 = tft.color565(0x7A, 0xA6, 0xCE);
  }
  tft.fillRect(70, 152, 180, 2, s1);
  tft.fillRect(95, 161, 130, 2, s2);
  tft.fillRect(120, 170, 80, 2, s3);

  // top bar: BLE dot + wall clock, no background strip.
  tft.fillCircle(16, 17, 4, isConnected ? th.dot : th.dim);
  drawClockText(th);
}

// ---------------- music control page (B: outlined ring buttons) ----------------
// Three hollow rings. Play/pause is the biggest and uses the theme accent;
// previous/next are smaller with a dim outline. Icons are solid/outline
// triangles drawn with lines, so no glyph font is needed for them.
static const int MUSIC_CY = 122;
static const int MUSIC_PREV_X = 66;
static const int MUSIC_PLAY_X = 160;
static const int MUSIC_NEXT_X = 254;
static const int MUSIC_PREV_R = 26;
static const int MUSIC_PLAY_R = 34;
static const int MUSIC_NEXT_R = 26;

static void drawRing(int cx, int cy, int r, uint16_t c) {
  tft.drawCircle(cx, cy, r, c);
  tft.drawCircle(cx, cy, r - 1, c);
}

static void drawOutlineTriangle(int x0, int y0, int x1, int y1,
                                int x2, int y2, uint16_t c) {
  tft.drawLine(x0, y0, x1, y1, c);
  tft.drawLine(x1, y1, x2, y2, c);
  tft.drawLine(x2, y2, x0, y0, c);
}

static void renderMusic() {
  Theme &th = T();
  tft.fillScreen(th.bg);

  // top bar: BLE dot + page title, no background strip
  tft.fillCircle(16, 17, 4, isConnected ? th.dot : th.dim);
  drawUtf8Small(30, 9, "音乐控制", th.accent, th.bg, 200);

  // rings: side buttons dim, centre button accent
  drawRing(MUSIC_PREV_X, MUSIC_CY, MUSIC_PREV_R, th.dim);
  drawRing(MUSIC_PLAY_X, MUSIC_CY, MUSIC_PLAY_R, th.accent);
  drawRing(MUSIC_NEXT_X, MUSIC_CY, MUSIC_NEXT_R, th.dim);

  // previous: bar on the left + left-pointing outline triangle (mirror of next)
  tft.fillRect(MUSIC_PREV_X - 11, MUSIC_CY - 9, 2, 18, th.dim);
  drawOutlineTriangle(MUSIC_PREV_X + 10, MUSIC_CY - 10,
                      MUSIC_PREV_X + 10, MUSIC_CY + 10,
                      MUSIC_PREV_X - 6, MUSIC_CY, th.dim);

  // next: right-pointing outline triangle + bar on the right
  drawOutlineTriangle(MUSIC_NEXT_X - 10, MUSIC_CY - 10,
                      MUSIC_NEXT_X - 10, MUSIC_CY + 10,
                      MUSIC_NEXT_X + 6, MUSIC_CY, th.dim);
  tft.fillRect(MUSIC_NEXT_X + 9, MUSIC_CY - 9, 2, 18, th.dim);

  // play/pause: hollow outlined triangle, same stroke style as the side keys
  // but in the theme accent. The HUD has no playback state, so this stays a
  // play triangle; the phone toggles play/pause on each tap.
  drawOutlineTriangle(MUSIC_PLAY_X - 10, MUSIC_CY - 14,
                      MUSIC_PLAY_X - 10, MUSIC_CY + 14,
                      MUSIC_PLAY_X + 16, MUSIC_CY, th.accent);

  // bottom hint matches the real gesture: any horizontal swipe flips the page
  drawUtf8Small(132, 206, "滑动返回", th.dim, th.bg, SCREEN_W - 10);

  // tiny page indicator dots (AUTO dim, MUSIC accent)
  tft.fillCircle(154, 230, 2, th.dim);
  tft.fillCircle(166, 230, 2, th.accent);
}

// ---------------- render dispatcher ----------------
// MUSIC wins over everything: once entered, nav data and theme commands only
// recolour/update state, they never switch the visible page. AUTO renders the
// nav view when live data has arrived, otherwise the QJMOTO standby page.
// Track which screen is currently on the panel: coming back to nav from
// standby/music means the framebuffer holds a different page, so a full
// repaint is mandatory (a differential update would leave ghost pixels).
static int lastScreen = -1;  // -1 unknown, 0 standby, 1 cruise, 2 guidance, 3 music
static void render() {
  if (uiPage == PAGE_MUSIC) { renderMusic(); lastScreen = 3; return; }
  if (hasNavData && isConnected) {
    int want = (nav.mode == 0) ? 1 : 2;   // cruise vs guidance
    if (lastScreen != want) {
      // Switching page (or entering nav from standby/music) needs a full
      // repaint so no pixels from the previous page survive.
      if (want == 1) renderCruiseFull();
      else renderNavFull();
    } else {
      if (want == 1) renderCruise();
      else renderNav();
    }
    lastScreen = want;
  } else {
    renderStandby();
    lastScreen = 0;
  }
}

// ---------------- navigation payload parse ----------------
static void parseAndShow(const std::vector<uint8_t> &buf) {
  std::string s((const char *)buf.data(), buf.size());
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();

  // Theme command from the phone (mirrors its system dark/light setting).
  // Deliberately does NOT touch hasNavData: a theme change must only
  // recolour whatever screen is currently shown, never drop the nav view.
  if (s.rfind("NHT|", 0) == 0) {
    bool wantNight = (s.size() >= 5 && s[4] == '1');
    if (nightMode != wantNight) {
      nightMode = wantNight;
      prefs.putUChar("theme", nightMode ? 1 : 0);  // default for next boot
      render();
      Serial.print("Theme <- phone: ");
      Serial.println(nightMode ? "night" : "day");
    }
    return;
  }

  // Wall clock from the phone (NHM|HH:MM). Like NHT it never touches
  // hasNavData or the page state: it only repaints the small top-right strip.
  if (s.rfind("NHM|", 0) == 0) {
    String want = (s.size() > 4) ? String(s.substr(4, 5).c_str()) : String("");
    if (want != clockHM && want.length() == 5) {
      clockHM = want;
      refreshClock();
    }
    return;
  }

  if (s.rfind("NH2|", 0) != 0) {
    // Unknown payload: fall back to the standby screen.
    hasNavData = false;
    render();
    return;
  }
  hasNavData = true;   // valid navigation data arrived -> show nav view

  String parts[6];
  int idx = 0;
  int start = 4;
  for (size_t i = 4; i <= s.size(); i++) {
    if (i == s.size() || s[i] == '|') {
      if (idx < 6) parts[idx++] = String(s.substr(start, i - start).c_str());
      start = i + 1;
    }
  }
  nav.code = parts[0].length() ? parts[0] : "S";
  nav.dist = parts[1];
  nav.road = parts[2];
  nav.bottom = parts[3];
  if (!nav.bottom.length()) nav.bottom = "navHUD";
  // Optional mode/speed fields: older 4-field payloads -> guidance page.
  nav.mode = (idx >= 5 && parts[4] == "0") ? 0 : 1;
  nav.speed = (idx >= 6) ? constrain(parts[5].toInt(), 0, 299) : 0;
  Serial.printf("NAV code=%s dist=%s road=%s mode=%d speed=%d\n",
                nav.code.c_str(), nav.dist.c_str(), nav.road.c_str(),
                nav.mode, nav.speed);
  render();
}

// ---------------- touch polling: swipe + tap gestures ----------------
// Day/night comes from the phone (NHT). Touch now drives page navigation:
//   swipe right -> music page, swipe left -> back to AUTO
//   on the music page a short tap inside a ring sends NHC|B/P/N
// Coordinates come from readTouchPoint(); the INT pin is only a fallback for
// detecting that *some* touch happened when the controller cannot be read.
static uint32_t stableSince = 0;
static uint32_t lastPoll = 0;

struct GestureTrack {
  bool down = false;
  bool coordValid = false;
  int startX = 0, startY = 0, lastX = 0, lastY = 0;
  uint32_t startMs = 0;
  uint8_t gesture = 0;   // CST816 hardware gesture code seen during the press
};
static GestureTrack gt;

static bool inRing(int x, int y, int cx, int r) {
  int dx = x - cx, dy = y - MUSIC_CY;
  return dx * dx + dy * dy <= r * r;
}

static void handleMusicTap(int x, int y) {
  if (inRing(x, y, MUSIC_PLAY_X, MUSIC_PLAY_R + 6)) { sendMusicCmd("P"); return; }
  if (inRing(x, y, MUSIC_PREV_X, MUSIC_PREV_R + 6)) { sendMusicCmd("B"); return; }
  if (inRing(x, y, MUSIC_NEXT_X, MUSIC_NEXT_R + 6)) { sendMusicCmd("N"); return; }
}

static void handleRelease(uint32_t now) {
  uint32_t dur = now - gt.startMs;
  int dx = gt.lastX - gt.startX;
  int dy = gt.lastY - gt.startY;
  bool swipe = false, right = false;

  if (gt.coordValid && (dx > 30 || dx < -30) && abs(dx) > abs(dy)) {
    swipe = true; right = dx > 0;
  } else if (!gt.coordValid && gt.gesture) {
    // CST816 hardware gesture fallback. Common encodings:
    //   0x04 = right, 0x03 = left  (CST816S)
    //   0x02 = right, 0x01 = left  (some clones)
    if (gt.gesture == 0x04 || gt.gesture == 0x02) { swipe = true; right = true; }
    else if (gt.gesture == 0x03 || gt.gesture == 0x01) { swipe = true; right = false; }
  }

  Serial.printf("Touch release dur=%u coord=%d (%d,%d)->(%d,%d) dx=%d dy=%d g=0x%02X swipe=%d right=%d\n",
                dur, (int)gt.coordValid, gt.startX, gt.startY, gt.lastX, gt.lastY,
                dx, dy, gt.gesture, (int)swipe, (int)right);

  if (swipe) {
    // TOUCH_SWAP_XY / INVERT_* have never been calibrated on this panel. If
    // the mapping is mirrored, a right swipe reads as a left one and the
    // strict rule would make the page impossible to reach. Treat ANY
    // horizontal swipe as a page flip (AUTO -> MUSIC, MUSIC -> AUTO); the
    // direction is printed above so strict right/left can be restored later.
    uiPage = (uiPage == PAGE_MUSIC) ? PAGE_AUTO : PAGE_MUSIC;
    render();
    Serial.printf("Swipe %s -> page=%d\n", right ? "RIGHT" : "LEFT", (int)uiPage);
    return;
  }

  // Last-resort fallback: no coordinates AND no hardware gesture (touch
  // controller unidentified or I2C unreadable). A long press is the only
  // distinguishable input left, so use it to flip the page. This branch is
  // unreachable on a normally working panel.
  if (!gt.coordValid && !gt.gesture && dur > 600 && dur < 3000) {
    uiPage = (uiPage == PAGE_MUSIC) ? PAGE_AUTO : PAGE_MUSIC;
    render();
    Serial.println("Touch fallback: long-press page flip");
    return;
  }

  // short tap with little movement -> button hit test on the music page
  if (uiPage == PAGE_MUSIC && gt.coordValid && dur < 700 &&
      abs(dx) < 24 && abs(dy) < 24) {
    handleMusicTap(gt.lastX, gt.lastY);
  }
}

static void touchPoll() {
  uint32_t now = millis();
  if (now - lastPoll < 20) return;
  lastPoll = now;

  int x = -1, y = -1;
  uint8_t g = 0;
  bool haveXY = readTouchPoint(x, y, g);
  bool t = touchPressed();   // INT pin fallback included

  if (t != rawTouch) { rawTouch = t; stableSince = now; }
  if (now - stableSince < 100) return;  // 100ms debounce

  if (rawTouch && !gt.down) {
    // press started
    gt.down = true;
    gt.startMs = now;
    gt.coordValid = haveXY;
    gt.startX = gt.lastX = haveXY ? x : 0;
    gt.startY = gt.lastY = haveXY ? y : 0;
    gt.gesture = g;
    Serial.printf("Touch press chip=%d addr=0x%02X xy=(%d,%d) valid=%d g=0x%02X page=%d\n",
                  (int)touchChip, touchAddr, x, y, (int)haveXY, g, (int)uiPage);
  } else if (rawTouch && gt.down) {
    // finger still down: track the latest position / hardware gesture
    if (haveXY) {
      if (!gt.coordValid) {
        // First usable sample arrived after the press started. Adopt it as
        // the gesture origin, otherwise dx/dy would be measured from (0,0)
        // and every press would look like a huge swipe.
        gt.startX = x; gt.startY = y;
      }
      gt.lastX = x; gt.lastY = y; gt.coordValid = true;
    }
    if (g) gt.gesture = g;
  } else if (!rawTouch && gt.down) {
    // finger released
    gt.down = false;
    handleRelease(now);
    gt.coordValid = false;
    gt.gesture = 0;
  }
}

// ---------------- BLE callbacks ----------------
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *) override {
    isConnected = true; Serial.println("BLE connected"); render();
  }
  void onDisconnect(BLEServer *) override {
    isConnected = false;
    hasNavData = false;
    uiPage = PAGE_AUTO;   // drop back to the standby page on disconnect
    Serial.println("BLE disconnected"); render();
    BLEDevice::startAdvertising();
  }
};

class RxCallbacks : public BLECharacteristicCallbacks {
  std::vector<uint8_t> rxBuffer;
  std::vector<bool> received;
  uint8_t expectedChunks = 0;
  bool receiving = false;

  void reset() { rxBuffer.clear(); received.clear(); expectedChunks = 0; receiving = false; }

  void onWrite(BLECharacteristic *ch) override {
    bleBusy = true;
    // CRITICAL: keep the raw bytes as std::string. The packet header's first
    // byte is the chunk index (0x00 for the first packet). Constructing an
    // Arduino String from c_str() truncates at that NUL and drops everything,
    // so always use std::string here (getValue() returns std::string on the
    // pinned Arduino-ESP32 core 2.0.17). This was the bug that silently
    // discarded every BLE push.
    std::string value = ch->getValue();
    size_t vlen = value.size();
    if (vlen < 2) { bleBusy = false; return; }
    const uint8_t chunkIndex = (uint8_t)value[0];
    const uint8_t totalChunks = (uint8_t)value[1];
    const uint8_t *payload = reinterpret_cast<const uint8_t *>(&value[2]);
    const size_t payloadLen = vlen - 2;

    if (!receiving) {
      expectedChunks = totalChunks;
      received.assign(totalChunks, false);
      rxBuffer.resize((size_t)totalChunks * CHUNK_PAYLOAD);
      receiving = true;
      Serial.printf("Transfer start: %d chunks\n", totalChunks);
    }
    if (totalChunks != expectedChunks || chunkIndex >= expectedChunks) { reset(); bleBusy = false; return; }
    if (received[chunkIndex]) { bleBusy = false; return; }

    memcpy(rxBuffer.data() + (size_t)chunkIndex * CHUNK_PAYLOAD, payload, payloadLen);
    received[chunkIndex] = true;
    for (bool ok : received) if (!ok) { bleBusy = false; return; }

    rxBuffer.resize((size_t)(expectedChunks - 1) * CHUNK_PAYLOAD + payloadLen);
    parseAndShow(rxBuffer);
    bleBusy = false;
    reset();
  }
};

static void BLEinit() {
  BLEDevice::init("navHUD");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks);
  BLEService *service = server->createService(SERVICE_UUID);
  rxCharacteristic = service->createCharacteristic(
      CHARACTERISTIC_UUID,
      BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rxCharacteristic->setCallbacks(new RxCallbacks());

  // Uplink notify characteristic (HUD -> phone). BLE2902 CCCD starts with
  // notifications disabled; the app enables them by writing 0x0001.
  txCharacteristic = service->createCharacteristic(
      TX_CHARACTERISTIC_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  txCccd = new BLE2902();
  txCharacteristic->addDescriptor(txCccd);
  txCharacteristic->setValue("NHC|READY");

  service->start();
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
  Serial.println("BLE advertising started");
}

void setup() {
  Serial.begin(115200);
  // setCpuFrequencyMhz(80) removed: on ESP32-C3 the USB-JTAG CDC serial
  // baud rate tracks the CPU clock, so downclocking made all application
  // Serial output unreadable (only ROM bootloader logs came through).
  // Keeping the default 160MHz restores serial diagnostics.

  pinMode(TFT_BL_PIN, OUTPUT);
  digitalWrite(TFT_BL_PIN, HIGH);  // LEDK high = backlight on
  Serial.println("BOOT: backlight on");

  tft.init();
  Serial.println("BOOT: tft.init done");
  tft.setRotation(1);  // landscape 320x240 (ST7789 is 240x320 portrait)
  tft.fillScreen(TFT_BLACK);
  Serial.println("BOOT: fillScreen done");
  buildThemes();

  touchInit();  // I2C capacitive touch on GPIO4/5/3/2

  prefs.begin("navhud", false);
  nightMode = prefs.getUChar("theme", 0) != 0;

  hasNavData = false;         // start on the motorcycle standby screen
  render();
  BLEinit();
}

void loop() {
  touchPoll();
  delay(5);
}
