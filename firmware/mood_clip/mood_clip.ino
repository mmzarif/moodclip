/*
 * Interactive Mood Hair Clip
 * Target: Adafruit ESP32-S3 Reverse TFT Feather (PID 5691)
 *     or: LilyGO T-Display S3 (select the "LilyGo T-Display-S3" board)
 * Battery: Adafruit Lithium Ion Polymer, 350-500 mAh, JST-PH 2-pin
 *
 * A wearable 240x135 display that shows your current mood as chunky pixel text
 * with an animated face, so people know whether you're "hangry" or "fed"
 * without having to ask.
 *
 * Inspired by @meshtimes' interactive hair clip (original used a LilyGO
 * T-Display S3). This is an independent reimplementation. The two-state
 * theme model and the halloween palette/ghost come from the IEEE Rising
 * Stars badge project (code/themes.txt).
 *
 * ── Controls ─────────────────────────────────────────────────────────────
 *   D2 tap          toggle mood within the current theme  (A <-> B)
 *   D1 tap          next theme  (food -> halloween -> ... -> photo, if one is set)
 *   D0 tap          toggle auto-cycle (mood flips on a timer)
 *   D0 hold 1.5s    deep sleep  (tap D2 to wake — ext0 is single-pin)
 *   D1+D2 together  cycle brightness
 *
 *   T-Display S3 has two buttons (BOOT = GPIO0, KEY = GPIO14):
 *   KEY press       toggle mood within the current theme
 *   BOOT press      next theme
 *   (no auto-cycle, sleep or brightness controls on this board)
 *
 * ── Photos over Bluetooth ───────────────────────────────────────────────
 *   The clip advertises as "MoodClip". The web page at
 *   mmzarif.github.io/moodclip/ crops a photo to the panel, connects with Web
 *   Bluetooth and sends it. When a browser connects, the panel shows a 4-digit
 *   code the sender must type in, so a stranger nearby can't push a photo to
 *   your head. Up to MAX_PHOTOS photos are kept, CRC-checked and saved to the
 *   FAT partition (so they survive reboots and deep sleep). They're the last
 *   "theme": D1 reaches them, D2 steps through them, auto-cycle is a slideshow.
 *
 *   GATT protocol (all integers little-endian; `code` is the on-screen code):
 *     INFO   read    "W,H,rgb565le,MAX,TW,TH"   (TW x TH = thumbnail size)
 *     CTRL   write   'S' code u16, len u32, crc32 u32, slot u8  begin upload
 *                        (slot 0xFF = first free slot)
 *                    'C'                       commit (verify + save + show)
 *                    'L' code                  -> "list:<mask hex>:<shown hex>"
 *                    'T' code, slot            -> "thumb:<slot>:<bytes>", then
 *                                                 read THUMB until done
 *                    'V' code, slot            show this photo now
 *                    'X' code, slot            delete this photo
 *     DATA   write   u32 offset, then pixel bytes       (W*H*2 bytes in total)
 *     THUMB  read    u16 offset, then up to 160 bytes of RGB565 thumbnail
 *     STATUS notify  one reply per CTRL write: "ready" | "ok" | "list:..." |
 *                    "thumb:..." | "err:<why>"
 *
 * ── Board-specific gotchas this code handles ──────────────────────────────
 *   - The three buttons have DIFFERENT polarities. D0 is also the BOOT pin and
 *     is active-LOW with a pullup; D1/D2 are wired to 3V3 and are active-HIGH
 *     with NO external pulldowns, so they need INPUT_PULLDOWN or they float and
 *     register phantom presses.
 *   - TFT_I2C_POWER (GPIO7) gates the LDO feeding both the display and the I2C
 *     rail. It must be HIGH before the TFT or the MAX17048 fuel gauge respond.
 *   - INPUT_PULLDOWN is NOT retained across deep sleep. Waking on D2 requires
 *     rtc_gpio_pulldown_en() or the pin floats high and wakes instantly.
 *   - Rendering goes through a GFXcanvas16 and one drawRGBBitmap() blit.
 *     Drawing straight to the TFT flickers badly on animation.
 */

#if defined(ARDUINO_LILYGO_T_DISPLAY_S3)
#define BOARD_TDISPLAY_S3 1
#endif

#include <Adafruit_GFX.h>
#ifdef BOARD_TDISPLAY_S3
#include <Arduino_GFX_Library.h>   // 8-bit parallel ST7789; Adafruit's is SPI-only
#else
#include <Adafruit_ST7789.h>
#include <Adafruit_MAX1704X.h>
#include <Adafruit_NeoPixel.h>
#endif
#include <Preferences.h>
#include <FFat.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include <esp_heap_caps.h>
#include <esp_sleep.h>
#include "driver/rtc_io.h"
#include "driver/gpio.h"

// ───────────────────────── types ─────────────────────────
//
// These MUST be declared before the first function definition in the sketch.
// The Arduino builder injects auto-generated prototypes immediately above the
// first function it finds, so a later function taking `Face` or `Btn` as a
// parameter would get a prototype emitted before the type exists:
//   error: 'Face' has not been declared
// (arduino-cli #2696; `static` does not exempt a function from generation.)

enum Face : uint8_t {
  FACE_FROWN, FACE_SMILE, FACE_FLAT, FACE_WINK,
  FACE_STAR, FACE_SLEEPY, FACE_DEAD, FACE_HEART, FACE_SHOCK,
  FACE_SPOOKY, FACE_NEMO, FACE_DORY, FACE_NONE
};

struct Mood {
  const char* text;      // label; '\n' splits it into stacked lines
  uint16_t    bg;
  uint16_t    fg;
  Face        face;
  uint16_t    blinkMs;   // 0 = never blink
  uint8_t     textSize = 0;  // 0 = auto-fit; otherwise fixed, scrolls if too wide
};

// A theme is a pair of moods you toggle between — the same two-state idea as the
// IEEE Rising Stars badge's themes.txt, where each line is
//   name | WORD A | sub A | WORD B | sub B | bgA,fgA,faceA | bgB,fgB,faceB
// Here the sub-captions are folded into the scrolling label, since this display
// shows one line.
struct Theme {
  const char* name;
  Mood        a;         // first state
  Mood        b;         // after tapping D2
};

struct Btn {
  uint8_t  pin;
  bool     stable = false;
  bool     lastRaw = false;
  uint32_t edgeMs = 0;
  uint32_t downMs = 0;
  bool     longFired = false;
};

// Forward declarations. Same reason as the types above: the Arduino builder emits
// generated prototypes ahead of the first function definition, so any function
// whose signature names a custom type needs a real prototype here.
void enterDeepSleep();
static void drawFace(int16_t x, int16_t y, int16_t s, Face f, uint16_t col,
                     bool blinking);
static bool update(Btn& b, uint32_t now, bool* released, bool* held1500);

// ───────────────────────── hardware ─────────────────────────

#ifdef BOARD_TDISPLAY_S3
// T-Display S3: ST7789 170x320 on an 8-bit i80 bus. GPIO15 gates the LCD rail
// when running from the battery (USB powers it regardless), so it must be HIGH.
static const uint8_t PIN_POWER_ON = 15;
static const uint8_t PIN_BL       = 38;
static const uint8_t PIN_BAT_ADC  = 4;   // behind a 1:2 divider
// ESP32LCD8 drives the S3's LCD peripheral with DMA. PAR8Q bit-bangs the bus and
// took ~33 ms per frame, which starved button polling.
Arduino_DataBus* lcdBus = new Arduino_ESP32LCD8(
    7 /*DC*/, 6 /*CS*/, 8 /*WR*/, 9 /*RD*/, 39, 40, 41, 42, 45, 46, 47, 48);
// The 170-px panel sits in the middle of the controller's 240-px RAM: offset 35.
Arduino_GFX* lcd = new Arduino_ST7789(lcdBus, 5 /*RST*/, 1 /*rotation*/,
                                      true /*IPS*/, 170, 320, 35, 0, 35, 0);

static const int16_t W = 320;    // landscape, rotation 1
static const int16_t H = 170;
#else
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
Adafruit_MAX17048 fuelGauge;
Adafruit_NeoPixel pixel(1, PIN_NEOPIXEL, NEO_GRB + NEO_KHZ800);
static const uint8_t PIN_BL = TFT_BACKLITE;

static const int16_t W = 240;    // landscape, rotation 3
static const int16_t H = 135;
#endif
Preferences prefs;

// Text column geometry. Shared between render() and applyMood() so the scroll
// entry point matches the wrap point — setting scrollX = W instead left the
// label 76 px off the right edge, i.e. ~1.1 s of empty panel after every change.
#ifdef BOARD_TDISPLAY_S3
static const int16_t FACE_SCALE = 4;   // the bigger panel takes everything up a size
#else
static const int16_t FACE_SCALE = 3;
#endif
static const int16_t INK_X0 = 3, INK_Y0 = 5, INK_X1 = 19, INK_Y1 = 21;
static const int16_t INK_W = (INK_X1 - INK_X0) * FACE_SCALE;   // 48
static const int16_t INK_H = (INK_Y1 - INK_Y0) * FACE_SCALE;   // 48
static const int16_t TEXT_LEFT = 14 + INK_W + 10;              // 72
static const int16_t TEXT_W = W - TEXT_LEFT - 4;               // 164
static const int16_t TEXT_SIZE = FACE_SCALE;
static const int16_t GLYPH_W = 6 * TEXT_SIZE;                  // 18

// 240*135*2 = 64,800 bytes (320*170*2 = 108,800 on the T-Display). Comfortable
// in the S3's 512 KB SRAM.
GFXcanvas16 canvas(W, H);

static inline void blit() {
#ifdef BOARD_TDISPLAY_S3
  lcd->draw16bitRGBBitmap(0, 0, canvas.getBuffer(), W, H);
#else
  tft.drawRGBBitmap(0, 0, canvas.getBuffer(), W, H);
#endif
}

#ifdef BOARD_TDISPLAY_S3
// Both T-Display buttons are active LOW with external pullups.
static const uint8_t BTN_BOOT = 0;   // left of the USB port; also the BOOT strap
static const uint8_t BTN_KEY  = 14;

static inline bool btnDown(uint8_t pin) { return digitalRead(pin) == LOW; }
#else
// Buttons. Note the polarity difference — this is not a typo.
static const uint8_t BTN_MODE = 0;   // D0, active LOW  (shared with BOOT)
static const uint8_t BTN_PREV = 1;   // D1, active HIGH
static const uint8_t BTN_NEXT = 2;   // D2, active HIGH

static inline bool btnDown(uint8_t pin) {
  return (pin == BTN_MODE) ? (digitalRead(pin) == LOW)
                           : (digitalRead(pin) == HIGH);
}
#endif

// ───────────────────────── colour helpers ─────────────────────────

static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

// 24-bit hex, the way the badge's themes.txt writes colours, converted to the
// display's RGB565 at compile time.
static constexpr uint16_t hex(uint32_t c) {
  return (uint16_t)((((c >> 16) & 0xFF) & 0xF8) << 8 |
                    (((c >> 8) & 0xFF) & 0xFC) << 3 |
                    ((c & 0xFF) >> 3));
}

// Palette from the reference build: hot pink for hangry, lime for fed.
static const uint16_t C_PINK    = rgb(255, 105, 180);
static const uint16_t C_LIME    = rgb(160, 255,  40);
static const uint16_t C_INK     = rgb( 26,  20,  35);
static const uint16_t C_CORAL   = rgb(255, 120, 100);   // low-battery warning

// Halloween colours lifted directly from the IEEE Rising Stars badge themes.txt:
//   halloween | SPOOKED! | BOO | NOT SCARED | BRING CANDY
//             | FF6A00,000000,spooky | 1A0033,FF9E40,smile
static const uint16_t C_PUMPKIN  = hex(0xFF6A00);
static const uint16_t C_BLACK    = hex(0x000000);
static const uint16_t C_NIGHT    = hex(0x1A0033);
static const uint16_t C_CANDLE   = hex(0xFF9E40);

// Finding Nemo: a clownfish on reef water, a blue tang on the deep.
static const uint16_t C_OCEAN    = hex(0x0096C7);
static const uint16_t C_ABYSS    = hex(0x0B1D51);
static const uint16_t C_CLOWN    = hex(0xFF7F11);
static const uint16_t C_TANG     = hex(0x2B6BFF);
static const uint16_t C_SUNNY    = hex(0xFFD23F);
static const uint16_t C_WHITE    = hex(0xFFFFFF);

// ───────────────────────── themes ─────────────────────────
//
// D2 toggles between the two moods of the active theme.
// D1 switches theme.
//
// Faces are drawn as chunky filled rects so they read as pixel art at any scale,
// matching the reference's blocky aesthetic. (Face/Mood/Theme are declared at the
// top of the file — see the note there.)
//
// Labels are the badge's WORDs. They're auto-shrunk to fit rather than scrolled
// (see fitTextSize in render): at size 3 the column holds only nine characters,
// so concatenating the sub-captions made every label scroll, and you'd catch it
// mid-phrase instead of reading it at a glance. Shrinking keeps the real wording
// and keeps it still — which is what you want on something worn on your head.
static const Theme THEMES[] = {
  { "food",
    { "hangry",     C_PINK,    C_INK,    FACE_FROWN,  3200 },
    { "fed",        C_LIME,    C_INK,    FACE_SMILE,  4200 } },

  { "halloween",
    { "spooked!",   C_PUMPKIN, C_BLACK,  FACE_SPOOKY, 2600 },
    { "not\nscared", C_NIGHT,   C_CANDLE, FACE_SMILE,  4200 } },

  { "nemo",
    { "nemo",       C_OCEAN,   C_WHITE,  FACE_NEMO,   3400 },
    { "dory",       C_ABYSS,   C_SUNNY,  FACE_DORY,   2800 } },
};
static const uint8_t THEME_COUNT = sizeof(THEMES) / sizeof(THEMES[0]);

static inline const Mood& activeMood(uint8_t theme, uint8_t state) {
  return state ? THEMES[theme].b : THEMES[theme].a;
}

// ───────────────────────── state ─────────────────────────

RTC_DATA_ATTR uint8_t rtcTheme = 0;     // survive deep sleep
RTC_DATA_ATTR uint8_t rtcState = 0;
RTC_DATA_ATTR bool    rtcPhoto = false;
RTC_DATA_ATTR uint8_t rtcSlot  = 0;

struct {
  uint8_t  theme       = 0;             // index into THEMES
  uint8_t  moodState   = 0;             // 0 = mood A, 1 = mood B
  bool     showPhoto   = false;         // photo "theme" — after the last real one
  uint8_t  photoSlot   = 0;             // which stored photo the photo theme shows
  bool     autoCycle   = false;
  uint32_t autoPeriodMs = 30000;
  uint8_t  brightness  = 3;             // index into BRIGHT_LEVELS
  int16_t  scrollX     = 0;
  uint32_t lastFrameMs = 0;
  uint32_t lastMoodMs  = 0;
  uint32_t blinkUntil  = 0;
  uint32_t nextBlinkMs = 0;
  float    battPct     = 100.0f;
  float    battVolts   = 4.2f;
  bool     gaugeOK     = false;
  bool     lowBatt     = false;
  uint32_t dirtyAt     = 0;             // deferred settings write
  bool     showBadge   = false;         // brief overlay after a change
  uint32_t badgeUntil  = 0;
  // Owns its bytes. Storing a const char* here was a real bug: the brightness
  // badge passes a stack buffer from handleButtons(), which dies on return
  // while render() keeps reading it for ~900 ms.
  char     badgeText[24] = {0};
  uint32_t pixelUntil  = 0;             // 0 = pixel already dark
} st;

static const uint8_t BRIGHT_LEVELS[] = { 12, 40, 90, 160, 255 };
static const uint8_t BRIGHT_COUNT = sizeof(BRIGHT_LEVELS);

// ───────────────────────── photo storage ─────────────────────────
//
// Each photo is a raw W*H RGB565 frame in the canvas's own (little-endian) byte
// order, stored as /p<slot>.rgb, so showing one is a file read and a memcpy.
// Only the photo on screen is held in RAM. Uploads land in a second buffer, so
// a failed or abandoned upload never shows a half-written image. Both buffers
// live in PSRAM when the board has it, keeping the internal heap free for the
// Bluetooth stack.
static const size_t  PHOTO_BYTES  = (size_t)W * H * 2;
static const uint8_t MAX_PHOTOS   = 10;     // ~650 KB on the Feather's 960 KB FAT
static const uint8_t SLOT_NONE    = 0xFF;   // also "first free slot" in an upload
static const char*   PHOTO_TMP    = "/photo.tmp";
static const char*   PHOTO_LEGACY = "/photo.rgb";   // from the single-photo firmware

static uint16_t* photoBuf     = nullptr;    // the photo on screen
static uint8_t   photoBufSlot = SLOT_NONE;  // which slot photoBuf holds
static uint8_t*  rxBuf        = nullptr;    // upload in progress
static bool      fsOK         = false;
static volatile uint16_t photoMask = 0;     // bit n set = slot n holds a photo

static void* bigAlloc(size_t n) {
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_malloc(n, MALLOC_CAP_8BIT);
  return p;
}

static void photoPath(char* out, size_t n, uint8_t slot) {
  snprintf(out, n, "/p%u.rgb", (unsigned)slot);
}
static inline bool slotUsed(uint8_t s) {
  return s < MAX_PHOTOS && ((photoMask >> s) & 1);
}
static inline uint8_t photoCount() { return __builtin_popcount(photoMask); }
// 1-based position of a slot among the stored photos, for "photo 2/5".
static inline uint8_t photoOrdinal(uint8_t s) {
  return __builtin_popcount(photoMask & ((1u << s) - 1)) + 1;
}

// Next stored photo after `from`, wrapping; `from` itself if it's the only one.
static uint8_t nextSlot(uint8_t from) {
  for (uint8_t i = 1; i <= MAX_PHOTOS; i++) {
    uint8_t s = (uint8_t)((from + i) % MAX_PHOTOS);
    if (slotUsed(s)) return s;
  }
  return SLOT_NONE;
}

static uint8_t freeSlot() {
  for (uint8_t s = 0; s < MAX_PHOTOS; s++)
    if (!slotUsed(s)) return s;
  return SLOT_NONE;
}

// Find the stored photos. Also adopts a photo from the single-photo firmware.
static void photoScan() {
  uint16_t m = 0;
  if (fsOK) {
    char p[16];
    if (FFat.exists(PHOTO_LEGACY)) {
      photoPath(p, sizeof(p), 0);
      if (FFat.exists(p)) FFat.remove(PHOTO_LEGACY);
      else FFat.rename(PHOTO_LEGACY, p);
    }
    for (uint8_t s = 0; s < MAX_PHOTOS; s++) {
      photoPath(p, sizeof(p), s);
      if (!FFat.exists(p)) continue;
      File f = FFat.open(p, "r");
      if (f && f.size() == PHOTO_BYTES) m |= (1u << s);
      if (f) f.close();
    }
  }
  photoMask = m;
}

static bool photoRead(uint8_t slot, uint8_t* dst) {
  if (!fsOK || !slotUsed(slot)) return false;
  char p[16];
  photoPath(p, sizeof(p), slot);
  File f = FFat.open(p, "r");
  if (!f) return false;
  const bool ok = f.read(dst, PHOTO_BYTES) == PHOTO_BYTES;
  f.close();
  return ok;
}

// Put a stored photo in photoBuf (a no-op if it's already there).
static bool photoShowSlot(uint8_t slot) {
  if (!slotUsed(slot)) return false;
  if (photoBuf && photoBufSlot == slot) { st.photoSlot = slot; return true; }
  if (!photoBuf) photoBuf = (uint16_t*)bigAlloc(PHOTO_BYTES);
  if (!photoBuf) return false;
  if (!photoRead(slot, (uint8_t*)photoBuf)) { photoBufSlot = SLOT_NONE; return false; }
  photoBufSlot = slot;
  st.photoSlot = slot;
  return true;
}

// Write to a temp file and rename, so pulling power mid-save can't leave a
// truncated photo behind.
static const char* photoWrite(uint8_t slot, const uint8_t* src) {
  if (!fsOK) return "err:nofs";
  char p[16];
  photoPath(p, sizeof(p), slot);
  // Replacing a slot briefly needs room for both copies.
  if (FFat.totalBytes() - FFat.usedBytes() < PHOTO_BYTES + 8192) return "err:space";
  File f = FFat.open(PHOTO_TMP, "w");
  if (!f) return "err:save";
  const bool ok = f.write(src, PHOTO_BYTES) == PHOTO_BYTES;
  f.close();
  if (!ok) { FFat.remove(PHOTO_TMP); return "err:save"; }
  FFat.remove(p);
  if (!FFat.rename(PHOTO_TMP, p)) return "err:save";
  photoMask |= (1u << slot);
  return nullptr;
}

static void photoDelete(uint8_t slot) {
  char p[16];
  photoPath(p, sizeof(p), slot);
  if (fsOK) FFat.remove(p);
  photoMask &= ~(1u << slot);
  if (photoBufSlot == slot) photoBufSlot = SLOT_NONE;
}

void enterDeepSleep();

// ───────────────────────── persistencevoid enterDeepSleep();

// ───────────────────────── persistence ─────────────────────────

static void saveSettings() {
  prefs.begin("mood", false);
  prefs.putUChar("theme", st.theme);
  prefs.putUChar("state", st.moodState);
  prefs.putBool("auto", st.autoCycle);
  prefs.putUChar("bright", st.brightness);
  prefs.putULong("period", st.autoPeriodMs);
  prefs.putBool("photo", st.showPhoto);
  prefs.putUChar("pslot", st.photoSlot);
  prefs.end();
}

static void loadSettings() {
  prefs.begin("mood", true);
  st.theme        = prefs.getUChar("theme", 0);
  st.moodState    = prefs.getUChar("state", 0);
  st.autoCycle    = prefs.getBool("auto", false);
  st.brightness   = prefs.getUChar("bright", 3);
  st.autoPeriodMs = prefs.getULong("period", 30000);
  st.showPhoto    = prefs.getBool("photo", false);   // validated once the files load
  st.photoSlot    = prefs.getUChar("pslot", 0);
  prefs.end();
  if (st.theme >= THEME_COUNT) st.theme = 0;
  if (st.moodState > 1) st.moodState = 0;
  if (st.brightness >= BRIGHT_COUNT) st.brightness = 3;
  if (st.autoPeriodMs < 5000 || st.autoPeriodMs > 600000) st.autoPeriodMs = 30000;
}

static void applyBacklight() {
  // The backlight pin drives a low-side switch on both boards, so PWM works directly.
  analogWrite(PIN_BL, BRIGHT_LEVELS[st.brightness]);
}

static void badge(const char* msg) {
  strlcpy(st.badgeText, msg, sizeof(st.badgeText));   // copy, never alias
  st.showBadge = true;
  st.badgeUntil = millis() + 900;
}

// Refresh everything derived from (theme, moodState).
//
// `persist` is false for automatic (timer-driven) toggles: auto-cycle fires every
// 30 s, and the 2.5 s coalescing window can't merge events that far apart, so
// marking dirty every time meant ~2,880 flash commits a day for no benefit.
static void applyMood(bool announce, bool persist = true) {
  rtcTheme = st.theme;
  rtcState = st.moodState;
  rtcPhoto = st.showPhoto;
  rtcSlot  = st.photoSlot;
  st.scrollX = TEXT_W;           // re-enter at the column's right edge
  st.lastMoodMs = millis();
  st.nextBlinkMs = millis() + activeMood(st.theme, st.moodState).blinkMs;
  if (persist) st.dirtyAt = millis();
#ifndef BOARD_TDISPLAY_S3
  if (announce && !st.showPhoto) {
    // tint the onboard NeoPixel to match — a tiny bit of extra delight
    uint16_t c = activeMood(st.theme, st.moodState).bg;
    uint8_t r = ((c >> 11) & 0x1F) << 3;
    uint8_t g = ((c >> 5) & 0x3F) << 2;
    uint8_t b = (c & 0x1F) << 3;
    pixel.setPixelColor(0, pixel.Color(r / 6, g / 6, b / 6));   // dim
    pixel.show();
    st.pixelUntil = millis() + 600;     // flash, don't latch
  }
#endif
}

static void photoBadge() {
  char b[24];
  snprintf(b, sizeof(b), "photo %u/%u", photoOrdinal(st.photoSlot), photoCount());
  badge(b);
}

// D2 on the photo theme (and the auto-cycle slideshow): the next stored photo.
static void nextPhoto(bool announce) {
  const uint8_t s = nextSlot(st.photoSlot);
  if (s == SLOT_NONE || s == st.photoSlot) {
    if (announce) badge(s == SLOT_NONE ? "no photos" : "only 1 photo");
    return;
  }
  if (!photoShowSlot(s)) {
    if (announce) badge("photo failed");
    return;
  }
  applyMood(false, announce);   // persists the slot; resets the slideshow timer
  if (announce) photoBadge();
  Serial.printf("[photo] showing slot %u\n", s);
}

// D2: flip between the active theme's two moods, or step through photos.
static void toggleMood(bool persist = true) {
  if (st.showPhoto) {
    nextPhoto(persist);
    return;
  }
  st.moodState ^= 1;
  applyMood(true, persist);
  Serial.printf("[mood] %s / %s\n", THEMES[st.theme].name,
                activeMood(st.theme, st.moodState).text);
}

// D1: next theme. Keeps the current A/B position so switching theme mid-mood
// lands on the comparable state rather than always resetting to A.
// The stored photos are one extra stop after the last theme.
static void nextTheme() {
  if (st.showPhoto) {
    st.showPhoto = false;
    st.theme = 0;
  } else if (st.theme + 1 >= THEME_COUNT && photoMask) {
    const uint8_t s = slotUsed(st.photoSlot) ? st.photoSlot : nextSlot(st.photoSlot);
    if (photoShowSlot(s)) st.showPhoto = true;
    else st.theme = 0;
  } else {
    st.theme = (st.theme + 1) % THEME_COUNT;
  }
  applyMood(true);
  if (st.showPhoto) photoBadge();
  else badge(THEMES[st.theme].name);
  Serial.printf("[theme] %s\n", st.showPhoto ? "photo" : THEMES[st.theme].name);
}

// ───────────────────────── photos over BLE ─────────────────────────
//
// See the protocol in the header comment. GATT callbacks run on the Bluetooth
// task, so they only copy bytes and queue work; anything touching flash or the
// on-screen buffer happens in loop() via bleService().

#define MC_UUID(n) "41ab84" n "-da84-4441-a223-74aa03b239d3"
static const char* SVC_UUID    = MC_UUID("00");
static const char* INFO_UUID   = MC_UUID("01");
static const char* CTRL_UUID   = MC_UUID("02");
static const char* DATA_UUID   = MC_UUID("03");
static const char* STATUS_UUID = MC_UUID("04");
static const char* THUMB_UUID  = MC_UUID("05");

// Thumbnails are a 5x box-filtered copy: 48x27 on the Feather. They're read in
// pieces small enough for iOS's 185-byte MTU, so no read ever needs splitting.
static const int16_t THUMB_DIV = 5;
static const int16_t TW = W / THUMB_DIV, TH = H / THUMB_DIV;
static const size_t  THUMB_BYTES = (size_t)TW * TH * 2;
static const size_t  THUMB_CHUNK = 160;
static uint8_t thumbBuf[THUMB_BYTES];
static volatile uint16_t thumbLen = 0, thumbPos = 0;

static BLECharacteristic* statusChr = nullptr;

static struct {
  volatile bool     connected = false;
  volatile bool     authed    = false;   // sent the right code this connection
  volatile uint16_t code      = 0;       // shown on the panel while connected
  volatile bool     receiving = false;
  volatile uint32_t expectCrc = 0;
  volatile uint32_t gotBytes  = 0;
  volatile uint8_t  upSlot    = 0;
  volatile bool     commitReq = false;
  volatile uint32_t commitAt  = 0;
  volatile char     req       = 0;       // 'T', 'V' or 'X' waiting for loop()
  volatile uint8_t  reqSlot   = 0;
} ble;

static inline uint16_t rd16(const uint8_t* p) { return p[0] | (p[1] << 8); }
static inline uint32_t rd32(const uint8_t* p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Standard CRC-32 (zlib / IEEE), matching the web page's implementation.
static uint32_t crc32(const uint8_t* p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  while (n--) {
    c ^= *p++;
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
  }
  return ~c;
}

static void bleStatus(const char* s) {
  if (!statusChr) return;
  statusChr->setValue((uint8_t*)s, strlen(s));
  if (ble.connected) statusChr->notify();
}

// Shrink a stored photo into thumbBuf. Reads THUMB_DIV rows at a time, so it
// never needs a second full-size buffer.
static bool buildThumb(uint8_t slot) {
  static uint16_t rows[W * THUMB_DIV];
  const bool inRam = photoBuf && photoBufSlot == slot;
  File f;
  if (!inRam) {
    char p[16];
    photoPath(p, sizeof(p), slot);
    if (!fsOK || !slotUsed(slot) || !(f = FFat.open(p, "r"))) return false;
  }
  for (int16_t ty = 0; ty < TH; ty++) {
    const uint16_t* src;
    if (inRam) {
      src = photoBuf + (size_t)ty * THUMB_DIV * W;
    } else {
      if (f.read((uint8_t*)rows, sizeof(rows)) != sizeof(rows)) { f.close(); return false; }
      src = rows;
    }
    for (int16_t tx = 0; tx < TW; tx++) {
      uint32_t r = 0, g = 0, b = 0;
      for (int16_t dy = 0; dy < THUMB_DIV; dy++) {
        for (int16_t dx = 0; dx < THUMB_DIV; dx++) {
          const uint16_t c = src[dy * W + tx * THUMB_DIV + dx];
          r += c >> 11; g += (c >> 5) & 0x3F; b += c & 0x1F;
        }
      }
      const uint16_t n = THUMB_DIV * THUMB_DIV;
      const uint16_t c = ((r / n) << 11) | ((g / n) << 5) | (b / n);
      const size_t o = ((size_t)ty * TW + tx) * 2;
      thumbBuf[o] = c & 0xFF;
      thumbBuf[o + 1] = c >> 8;
    }
  }
  if (!inRam) f.close();
  return true;
}

class ServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer*) override {
    ble.code = 1000 + (esp_random() % 9000);
    ble.authed = false;
    ble.receiving = false;
    ble.connected = true;
    Serial.printf("[ble] connected, code %u\n", ble.code);
  }
  void onDisconnect(BLEServer*) override {
    ble.connected = false;
    ble.authed = false;
    ble.receiving = false;
    Serial.println("[ble] disconnected");
    BLEDevice::startAdvertising();
  }
};

class CtrlCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    const uint8_t* d = c->getData();
    const size_t n = c->getLength();
    if (n < 1) return;
    const char cmd = (char)d[0];

    if (cmd == 'C') {                        // commit
      if (!ble.receiving) { bleStatus("err:state"); return; }
      // Leave `receiving` set: unacknowledged DATA writes can still be queued
      // behind this one, and bleService() waits for them before verifying.
      ble.commitAt = millis();
      ble.commitReq = true;
      return;
    }

    // Everything else carries the on-screen code.
    if (n < 3 || rd16(d + 1) != ble.code) { bleStatus("err:code"); return; }
    ble.authed = true;

    if (cmd == 'L') {
      char buf[24];
      snprintf(buf, sizeof(buf), "list:%04x:%02x", (unsigned)photoMask,
               st.showPhoto ? st.photoSlot : SLOT_NONE);
      bleStatus(buf);
    } else if (cmd == 'S') {                 // start: len, crc, slot
      if (n < 12) { bleStatus("err:bad"); return; }
      if (rd32(d + 3) != PHOTO_BYTES) { bleStatus("err:size"); return; }
      if (ble.commitReq || ble.req) { bleStatus("err:busy"); return; }
      uint8_t slot = d[11];
      if (slot == SLOT_NONE) slot = freeSlot();
      if (slot == SLOT_NONE) { bleStatus("err:full"); return; }
      if (slot >= MAX_PHOTOS) { bleStatus("err:bad"); return; }
      if (!rxBuf) rxBuf = (uint8_t*)bigAlloc(PHOTO_BYTES);
      if (!rxBuf) { bleStatus("err:mem"); return; }
      ble.upSlot = slot;
      ble.expectCrc = rd32(d + 7);
      ble.gotBytes = 0;
      ble.receiving = true;
      bleStatus("ready");
    } else if (cmd == 'T' || cmd == 'V' || cmd == 'X') {
      if (n < 4 || d[3] >= MAX_PHOTOS) { bleStatus("err:bad"); return; }
      if (ble.req || ble.commitReq) { bleStatus("err:busy"); return; }
      ble.reqSlot = d[3];
      ble.req = cmd;
    } else {
      bleStatus("err:bad");
    }
  }
};

class DataCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    if (!ble.receiving || !rxBuf) return;
    const uint8_t* d = c->getData();
    const size_t n = c->getLength();
    if (n <= 4) return;
    const uint32_t off = rd32(d), len = n - 4;
    if (off > PHOTO_BYTES || len > PHOTO_BYTES - off) return;
    memcpy(rxBuf + off, d + 4, len);
    ble.gotBytes += len;
  }
};

// Each read returns the next piece of the thumbnail, prefixed with its offset.
class ThumbCB : public BLECharacteristicCallbacks {
  void onRead(BLECharacteristic* c) override {
    uint8_t pkt[2 + THUMB_CHUNK];
    const uint16_t off = thumbPos;
    const size_t len = (off < thumbLen) ? min(THUMB_CHUNK, (size_t)(thumbLen - off)) : 0;
    pkt[0] = off & 0xFF;
    pkt[1] = off >> 8;
    if (len) memcpy(pkt + 2, thumbBuf + off, len);
    thumbPos = off + len;
    c->setValue(pkt, 2 + len);
  }
};

static void bleInit() {
  BLEDevice::init("MoodClip");
  BLEDevice::setMTU(517);
  BLEServer* srv = BLEDevice::createServer();
  srv->setCallbacks(new ServerCB());

  BLEService* svc = srv->createService(SVC_UUID);
  BLECharacteristic* info =
      svc->createCharacteristic(INFO_UUID, BLECharacteristic::PROPERTY_READ);
  char infoStr[40];
  snprintf(infoStr, sizeof(infoStr), "%d,%d,rgb565le,%u,%d,%d", W, H,
           (unsigned)MAX_PHOTOS, TW, TH);
  info->setValue(infoStr);

  svc->createCharacteristic(CTRL_UUID, BLECharacteristic::PROPERTY_WRITE)
      ->setCallbacks(new CtrlCB());
  svc->createCharacteristic(DATA_UUID, BLECharacteristic::PROPERTY_WRITE |
                                       BLECharacteristic::PROPERTY_WRITE_NR)
      ->setCallbacks(new DataCB());
  statusChr = svc->createCharacteristic(
      STATUS_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  statusChr->addDescriptor(new BLE2902());
  statusChr->setValue("idle");
  svc->createCharacteristic(THUMB_UUID, BLECharacteristic::PROPERTY_READ)
      ->setCallbacks(new ThumbCB());
  svc->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SVC_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

// Called from loop(): finish whatever the BLE task queued up.
static void bleService() {
  // A commit can overtake the last unacknowledged DATA writes; give them a moment.
  if (ble.commitReq && ble.gotBytes < PHOTO_BYTES && millis() - ble.commitAt < 4000)
    return;

  if (ble.commitReq) {
    ble.commitReq = false;
    ble.receiving = false;
    const uint8_t slot = ble.upSlot;
    const char* err = nullptr;
    if (ble.gotBytes < PHOTO_BYTES) err = "err:short";
    else if (crc32(rxBuf, PHOTO_BYTES) != ble.expectCrc) err = "err:crc";
    else err = photoWrite(slot, rxBuf);
    if (err) {
      bleStatus(err);
    } else {
      // Show it. The received frame becomes the on-screen buffer, and the old
      // one becomes the next upload's landing buffer — no copy, no re-read.
      uint8_t* old = (uint8_t*)photoBuf;
      photoBuf = (uint16_t*)rxBuf;
      rxBuf = old;
      photoBufSlot = slot;
      st.photoSlot = slot;
      st.showPhoto = true;
      applyMood(true);
      badge("new photo!");
      bleStatus("ok");
      Serial.printf("[photo] saved to slot %u (%u stored)\n", slot, photoCount());
    }
  }

  if (!ble.req) return;
  const char cmd = ble.req;
  const uint8_t slot = ble.reqSlot;

  if (cmd == 'T') {
    if (slotUsed(slot) && buildThumb(slot)) {
      thumbLen = THUMB_BYTES;
      thumbPos = 0;
      char buf[24];
      snprintf(buf, sizeof(buf), "thumb:%u:%u", slot, (unsigned)THUMB_BYTES);
      bleStatus(buf);
    } else {
      bleStatus("err:empty");
    }
  } else if (cmd == 'V') {
    if (photoShowSlot(slot)) {
      st.showPhoto = true;
      applyMood(true);
      photoBadge();
      bleStatus("ok");
    } else {
      bleStatus("err:empty");
    }
  } else if (cmd == 'X') {
    if (!slotUsed(slot)) {
      bleStatus("err:empty");
    } else {
      photoDelete(slot);
      if (st.showPhoto && st.photoSlot == slot) {
        // Move on to the next photo, or back to the moods if that was the last.
        const uint8_t s = nextSlot(slot);
        if (s == SLOT_NONE || !photoShowSlot(s)) st.showPhoto = false;
        applyMood(true);
      }
      badge("photo deleted");
      bleStatus("ok");
      Serial.printf("[photo] deleted slot %u (%u left)\n", slot, photoCount());
    }
  }
  ble.req = 0;
}

// Drawn on top of everything: the pairing code, or upload progress.
static void drawBleOverlay() {
  if (ble.connected && !ble.authed) {
    const int16_t cw = 140, ch = 66;
    const int16_t x = (W - cw) / 2, y = (H - ch) / 2;
    canvas.fillRoundRect(x, y, cw, ch, 8, C_INK);
    canvas.drawRoundRect(x, y, cw, ch, 8, C_WHITE);
    canvas.setTextSize(1);
    canvas.setTextColor(C_WHITE);
    canvas.setCursor(x + (cw - 10 * 6) / 2, y + 9);
    canvas.print("photo code");
    char buf[8];
    snprintf(buf, sizeof(buf), "%04u", (unsigned)ble.code);
    canvas.setTextSize(4);
    canvas.setTextColor(C_SUNNY);
    canvas.setCursor(x + (cw - 4 * 24) / 2 + 2, y + 26);
    canvas.print(buf);
  } else if (ble.receiving) {
    const uint32_t pct = min<uint32_t>(100, ble.gotBytes * 100 / PHOTO_BYTES);
    const int16_t bx = 12, bw = W - 24, by = H - 26, bh = 16;
    canvas.fillRoundRect(bx - 2, by - 2, bw + 4, bh + 4, 4, C_INK);
    canvas.fillRect(bx, by, (int16_t)(bw * pct / 100), bh, C_LIME);
    char buf[24];
    snprintf(buf, sizeof(buf), "receiving %lu%%", (unsigned long)pct);
    canvas.setTextSize(1);
    canvas.setTextColor(C_WHITE);
    canvas.setCursor(bx + (bw - (int16_t)strlen(buf) * 6) / 2, by + 4);
    canvas.print(buf);
  }
}

// ───────────────────────── face drawing ─────────────────────────
//
// Coordinates are in a 24x24 box; `s` scales it up. Everything is rects so the
// result stays crisp and pixel-flavoured rather than smoothly antialiased.

// Set by render() to draw the face flipped left-to-right. The faces' ink spans
// x:3..20, so mirroring about 11.5 keeps a flipped face in the same footprint.
static bool faceMirror = false;

static void px(int16_t x, int16_t y, int16_t s, int16_t bx, int16_t by,
               int16_t w, int16_t h, uint16_t col) {
  if (faceMirror) bx = 23 - bx - w;
  canvas.fillRect(x + bx * s, y + by * s, w * s, h * s, col);
}

static void drawFace(int16_t x, int16_t y, int16_t s, Face f, uint16_t col,
                     bool blinking) {
  if (f == FACE_NONE) return;

  // Ghost, ported from the IEEE badge's "spooky" face: domed head, straight
  // sides, scalloped hem, hollow eyes and mouth. Drawn as per-row spans rather
  // than the usual rect primitives, because the dome and the three bumps along
  // the bottom need curvature — the blocky rect vocabulary can't express them.
  if (f == FACE_SPOOKY) {
    const int16_t cx = 11;              // body centre within the 24-wide box
    const int16_t halfW = 8;            // straight-side half width
    const int16_t top = 3;              // dome apex
    const int16_t shoulder = 11;        // dome meets the straight sides here
    const int16_t hem = 18;             // where the scallops begin

    for (int16_t by = top; by <= hem; by++) {
      int16_t half;
      if (by < shoulder) {
        // half-disc dome
        int16_t dy = shoulder - by;
        int16_t r2 = halfW * halfW - dy * dy;
        half = (r2 > 0) ? (int16_t)(sqrtf((float)r2) + 0.5f) : 0;
      } else {
        half = halfW;
      }
      if (half > 0) px(x, y, s, cx - half, by, half * 2, 1, col);
    }

    // three scalloped bumps along the hem
    for (int16_t i = 0; i < 3; i++) {
      int16_t bx = cx - halfW + 3 + i * 5;
      px(x, y, s, bx - 2, hem + 1, 4, 1, col);
      px(x, y, s, bx - 1, hem + 2, 2, 1, col);
    }

    // punch the eyes and mouth back out — bg, so the face reads as hollow.
    // Blinking closes the eyes to slits, same idiom as the other faces.
    const uint16_t bg = activeMood(st.theme, st.moodState).bg;
    if (blinking) {
      px(x, y, s, 6, 10, 3, 1, bg);
      px(x, y, s, 13, 10, 3, 1, bg);
    } else {
      px(x, y, s, 6, 8, 3, 4, bg);
      px(x, y, s, 13, 8, 3, 4, bg);
    }
    px(x, y, s, 9, 14, 4, 3, bg);       // open wailing mouth
    return;
  }

  // Fish, facing right toward the label. Like the ghost, these need curvature,
  // so the body is per-row spans of an ellipse. They also carry their own
  // colours — Nemo is orange and Dory is blue no matter what the text colour is.
  if (f == FACE_NEMO || f == FACE_DORY) {
    const bool nemo = (f == FACE_NEMO);
    const uint16_t body = nemo ? C_CLOWN : C_TANG;
    const uint16_t tail = nemo ? C_CLOWN : C_SUNNY;
    const float cx = 13.0f, cy = 12.5f, rx = 6.5f, ry = 5.0f;

    // tail: a fan widening to the left, joined to the body at x=7
    px(x, y, s, 3, 7, 2, 12, tail);
    px(x, y, s, 5, 9, 1, 8, tail);
    px(x, y, s, 6, 11, 1, 4, tail);

    // dorsal and belly fins
    px(x, y, s, 11, 6, 4, 2, body);
    px(x, y, s, 12, 17, 3, 1, body);

    for (int16_t by = 8; by <= 17; by++) {
      float dy = (by + 0.5f - cy) / ry;
      int16_t half = (int16_t)(rx * sqrtf(fmaxf(0.0f, 1.0f - dy * dy)) + 0.5f);
      int16_t x0 = (int16_t)(cx - half), x1 = (int16_t)(cx + half);
      if (x1 <= x0) continue;
      px(x, y, s, x0, by, x1 - x0, 1, body);
      if (nemo) {
        // two white bands, clipped to this row of the body
        for (int16_t sx : {9, 14}) {
          int16_t a = max(sx, x0), b = min<int16_t>(sx + 2, x1);
          if (b > a) px(x, y, s, a, by, b - a, 1, C_WHITE);
        }
      }
    }

    if (!nemo) {
      // Dory's black swoosh along the upper flank
      px(x, y, s, 11, 9, 5, 1, C_BLACK);
      px(x, y, s, 9, 10, 6, 1, C_BLACK);
      px(x, y, s, 9, 11, 3, 1, C_BLACK);
    }

    if (blinking) px(x, y, s, 16, 11, 2, 1, C_BLACK);
    else          px(x, y, s, 16, 10, 2, 2, C_BLACK);
    return;
  }

  // eyes
  if (blinking || f == FACE_SLEEPY) {
    px(x, y, s, 3, 9, 5, 1, col);
    px(x, y, s, 14, 9, 5, 1, col);
  } else if (f == FACE_STAR) {
    // four-point sparkle eyes
    for (int16_t ex : {3, 14}) {
      px(x, y, s, ex + 2, 5, 1, 5, col);
      px(x, y, s, ex, 7, 5, 1, col);
    }
  } else if (f == FACE_WINK) {
    px(x, y, s, 3, 6, 4, 4, col);
    px(x, y, s, 14, 9, 5, 1, col);          // winking eye
  } else if (f == FACE_DEAD) {
    for (int16_t ex : {3, 14}) {            // x-shaped eyes
      for (int16_t k = 0; k < 4; k++) {
        px(x, y, s, ex + k, 6 + k, 1, 1, col);
        px(x, y, s, ex + 3 - k, 6 + k, 1, 1, col);
      }
    }
  } else if (f == FACE_HEART) {
    for (int16_t ex : {3, 14}) {
      px(x, y, s, ex,     6, 2, 1, col);
      px(x, y, s, ex + 3, 6, 2, 1, col);
      px(x, y, s, ex,     7, 5, 2, col);
      px(x, y, s, ex + 1, 9, 3, 1, col);
      px(x, y, s, ex + 2, 10, 1, 1, col);
    }
  } else if (f == FACE_SHOCK) {
    px(x, y, s, 3, 5, 5, 6, col);
    px(x, y, s, 14, 5, 5, 6, col);
  } else {
    px(x, y, s, 3, 6, 4, 4, col);
    px(x, y, s, 14, 6, 4, 4, col);
  }

  // mouth
  switch (f) {
    case FACE_SMILE:
    case FACE_STAR:
    case FACE_HEART:
      px(x, y, s, 5,  16, 1, 2, col);
      px(x, y, s, 6,  18, 10, 1, col);
      px(x, y, s, 16, 16, 1, 2, col);
      break;
    case FACE_FROWN:
      px(x, y, s, 5,  19, 1, 2, col);
      px(x, y, s, 6,  17, 10, 1, col);
      px(x, y, s, 16, 19, 1, 2, col);
      break;
    case FACE_WINK:
      px(x, y, s, 6,  17, 9, 1, col);
      px(x, y, s, 15, 18, 1, 1, col);
      break;
    case FACE_SHOCK:
      px(x, y, s, 9,  16, 4, 4, col);
      break;
    case FACE_SLEEPY:
      px(x, y, s, 8,  18, 6, 1, col);
      break;
    case FACE_DEAD:
      px(x, y, s, 7,  17, 8, 1, col);
      px(x, y, s, 9,  18, 1, 1, col);
      px(x, y, s, 12, 18, 1, 1, col);
      break;
    case FACE_FLAT:
    default:
      px(x, y, s, 7, 18, 9, 1, col);
      break;
  }
}

// ───────────────────────── rendering ─────────────────────────

static void drawBatteryPip(uint16_t fg) {
  // small unobtrusive indicator, top-right
  const int16_t bw = 22, bh = 10, bx = W - bw - 5, by = 4;
  canvas.drawRect(bx, by, bw, bh, fg);
  canvas.fillRect(bx + bw, by + 3, 2, 4, fg);
  int16_t fillw = (int16_t)((bw - 4) * (st.battPct / 100.0f));
  if (fillw < 0) fillw = 0;
  if (fillw > bw - 4) fillw = bw - 4;
  canvas.fillRect(bx + 2, by + 2, fillw, bh - 4, fg);
}

// Face + label for a mood. Overlays shared with the photo screen are in render().
static void renderMood(const Mood& m, uint16_t bg, uint16_t fg) {
  canvas.fillScreen(bg);

  bool blinking = (millis() < st.blinkUntil);

  // Face art only occupies x:3..19, y:5..21 of its nominal 24x24 box, so
  // centring on the raw box leaves it visually high and left. Offset by the
  // real ink bounds instead.
  const int16_t faceScale = FACE_SCALE;
  int16_t faceX = 14 - INK_X0 * faceScale;            // ink starts ~14px in
  int16_t faceY = (H - INK_H) / 2 - INK_Y0 * faceScale;

  // The ghost floats: a slow sine bob, well inside the panel's vertical slack.
  if (m.face == FACE_SPOOKY)
    faceY += (int16_t)lroundf(8.0f * sinf((millis() % 1600) * (2.0f * PI / 1600.0f)));

  // The fish swim back and forth, turning to face the way they're heading, with
  // a small bob at twice the rate so they wiggle as they go. The swing stays
  // well clear of the label: even the furthest-right ink ends ~55 px before it.
  if (m.face == FACE_NEMO || m.face == FACE_DORY) {
    const float ph = (millis() % 3200) * (2.0f * PI / 3200.0f);
    faceX += (int16_t)lroundf(14.0f * sinf(ph));
    faceY += (int16_t)lroundf(3.0f * sinf(2.0f * ph));
    faceMirror = cosf(ph) < 0.0f;      // heading left
  }

  // Label, auto-shrunk to fit the column — the badge's fit_scale() idea. Size 3
  // gives chunky 18x24 px glyphs but only fits nine characters, so a longer word
  // steps down a size rather than scrolling past. Only a label too long even at
  // size 1 falls back to scrolling.
  //
  // A mood with a fixed textSize skips the shrink and scrolls instead, and a
  // '\n' in the label stacks lines. Stacked lines scroll together as one block.
  const int16_t textLeft = TEXT_LEFT;
  const int16_t textW = TEXT_W;

  static const uint8_t MAX_LINES = 3;
  const char* lineStart[MAX_LINES];
  int16_t lineLen[MAX_LINES];
  int16_t lines = 0, longest = 0;
  for (const char* p = m.text; lines < MAX_LINES; ) {
    const char* nl = strchr(p, '\n');
    lineStart[lines] = p;
    lineLen[lines] = nl ? (int16_t)(nl - p) : (int16_t)strlen(p);
    if (lineLen[lines] > longest) longest = lineLen[lines];
    lines++;
    if (!nl) break;
    p = nl + 1;
  }

  int16_t tsize = m.textSize ? m.textSize : TEXT_SIZE;
  if (!m.textSize)
    while (tsize > 1 && longest * 6 * tsize > textW) tsize--;
  int16_t textPx = longest * 6 * tsize;

  const bool scrolls = (textPx > textW);
  const int16_t lineH = 8 * tsize, lineGap = 2 * tsize;
  const int16_t blockH = lines * lineH + (lines - 1) * lineGap;

  canvas.setTextWrap(false);
  canvas.setTextSize(tsize);
  canvas.setTextColor(fg);
  for (int16_t i = 0; i < lines; i++) {
    const int16_t px = lineLen[i] * 6 * tsize;
    // Centre the ink, not the cell: the gap from the face's right edge to the
    // first glyph equals the gap from the last glyph to the panel's edge. Each
    // glyph cell carries one blank column on its right, hence the - tsize.
    const int16_t faceRight = 14 + INK_W;
    const int16_t tx = scrolls ? (textLeft + st.scrollX)
                               : (faceRight + W - (px - tsize)) / 2;
    canvas.setCursor(tx, (H - blockH) / 2 + i * (lineH + lineGap));
    canvas.write((const uint8_t*)lineStart[i], lineLen[i]);
  }

  // Mask whatever bled left of the text column, then draw the face on top, so
  // the label looks like it slides out from behind the face. The face lives
  // entirely inside the masked strip, so it only needs drawing once — here.
  canvas.fillRect(0, 0, textLeft, H, bg);
  drawFace(faceX, faceY, faceScale, m.face, fg, blinking);
  faceMirror = false;

  // Advance scroll only for labels that actually overflow. The text is fully
  // hidden once its right edge passes the mask (scrollX < -textPx), then it
  // re-enters from the right of the column.
  if (scrolls) {
    st.scrollX -= 2;
    if (st.scrollX < -textPx) st.scrollX = textW;
  }
}

static void render() {
  const Mood& m = activeMood(st.theme, st.moodState);
  uint16_t bg = m.bg, fg = m.fg;

  // Low battery overrides the palette so it's unmistakable.
  if (st.lowBatt) { bg = C_INK; fg = C_CORAL; }

  const bool photo = st.showPhoto && photoBuf;
  if (photo) {
    memcpy(canvas.getBuffer(), photoBuf, PHOTO_BYTES);
    bg = C_BLACK;
    fg = C_WHITE;
    // The photo can be any colour under the battery pip, so give it a backing.
    canvas.fillRect(W - 31, 2, 30, 14, C_BLACK);
  } else {
    renderMood(m, bg, fg);
  }

  if (st.lowBatt) {
    if (photo) canvas.fillRect(TEXT_LEFT - 3, H - 17, 23 * 6 + 6, 14, C_BLACK);
    canvas.setTextSize(1);
    canvas.setTextColor(C_CORAL);
    canvas.setCursor(TEXT_LEFT, H - 14);
    canvas.print("low battery - charge me");
  }

  drawBatteryPip(fg);

  // auto-cycle indicator
  if (st.autoCycle) {
    canvas.fillCircle(6, 6, 3, fg);
  }

  // transient badge overlay (mode changes, brightness)
  if (st.showBadge && st.badgeText[0]) {
    int16_t bwid = (int16_t)strlen(st.badgeText) * 6 + 10;
    // shift up when the low-battery line is showing, or they collide
    int16_t bx = (W - bwid) / 2, by = st.lowBatt ? (H - 44) : (H - 24);
    canvas.fillRect(bx, by, bwid, 16, fg);
    canvas.setTextSize(1);
    canvas.setTextColor(bg);
    canvas.setCursor(bx + 5, by + 5);
    canvas.print(st.badgeText);
  }

  drawBleOverlay();
  blit();
}

// ───────────────────────── battery ─────────────────────────

static void readBattery() {
#ifdef BOARD_TDISPLAY_S3
  // No fuel gauge: read the divided cell voltage and map it onto a rough LiPo
  // curve. On USB with no cell the charger output reads ~4.2 V+, i.e. "full".
  uint32_t mv = 0;
  for (int i = 0; i < 8; i++) mv += analogReadMilliVolts(PIN_BAT_ADC);
  float v = (mv / 8) * 2 / 1000.0f;
  if (v < 1.0f) return;
  st.battVolts = v;
  st.battPct = (v - 3.3f) / (4.15f - 3.3f) * 100.0f;
#else
  if (!st.gaugeOK) return;
  float v = fuelGauge.cellVoltage();
  // Adafruit_BusIO returns 0 (not NaN) on an I2C read failure, so an isnan()
  // check alone lets 0.0 V through — which latches lowBatt permanently, since
  // the 3.65 V release threshold is unreachable from zero. Reject both.
  if (isnan(v) || v < 1.0f) return;
  st.battVolts = v;
  st.battPct = fuelGauge.cellPercent();
#endif
  if (st.battPct < 0) st.battPct = 0;
  if (st.battPct > 100) st.battPct = 100;

  if (st.battVolts < 3.45f && !st.lowBatt) {
    st.lowBatt = true;
  } else if (st.battVolts > 3.65f && st.lowBatt) {
    st.lowBatt = false;              // hysteresis
  }
}

// ───────────────────────── buttons ─────────────────────────
// (Btn is declared at the top of the file — see the note there.)

#ifdef BOARD_TDISPLAY_S3
static Btn bBoot{BTN_BOOT}, bKey{BTN_KEY};
static inline bool anyBtnDown() { return btnDown(BTN_BOOT) || btnDown(BTN_KEY); }
#else
static Btn bMode{BTN_MODE}, bPrev{BTN_PREV}, bNext{BTN_NEXT};
static inline bool anyBtnDown() {
  return btnDown(BTN_MODE) || btnDown(BTN_PREV) || btnDown(BTN_NEXT);
}
#endif
static bool btnHeldAtBoot = false;

static bool update(Btn& b, uint32_t now, bool* released, bool* held1500) {
  bool raw = btnDown(b.pin);
  if (raw != b.lastRaw) { b.edgeMs = now; b.lastRaw = raw; }
  bool changed = false;
  if (now - b.edgeMs > 25 && raw != b.stable) {
    b.stable = raw;
    changed = true;
    if (raw) { b.downMs = now; b.longFired = false; }
    else if (released && !b.longFired && now - b.downMs < 700) *released = true;
  }
  if (held1500 && b.stable && !b.longFired && now - b.downMs > 1500) {
    b.longFired = true;
    *held1500 = true;
  }
  return changed;
}

static void handleButtons() {
  uint32_t now = millis();

  // Ignore a button still held from the boot-time gesture until it's released.
  if (btnHeldAtBoot) {
    if (!anyBtnDown()) btnHeldAtBoot = false;
    return;
  }

#ifdef BOARD_TDISPLAY_S3
  // One job per button, fired on press so it feels instant. No holds, no combos.
  if (update(bKey, now, nullptr, nullptr) && bKey.stable) toggleMood();
  if (update(bBoot, now, nullptr, nullptr) && bBoot.stable) nextTheme();
#else

  bool modeTap = false, modeHold = false, prevTap = false, nextTap = false;
  update(bMode, now, &modeTap, &modeHold);
  update(bPrev, now, &prevTap, nullptr);
  update(bNext, now, &nextTap, nullptr);

  // D1+D2 together cycles brightness. Releasing a two-button combo produces a
  // release event on each pin, which would otherwise land as prev+next taps and
  // jump the mood around — so swallow taps until BOTH are back up.
  static bool comboLatched = false;
  if (bPrev.stable && bNext.stable) {
    if (!comboLatched) {
      comboLatched = true;
      st.brightness = (st.brightness + 1) % BRIGHT_COUNT;
      applyBacklight();
      char buf[24];
      snprintf(buf, sizeof(buf), "brightness %u/%u", st.brightness + 1, BRIGHT_COUNT);
      badge(buf);
      st.dirtyAt = now;
    }
    return;
  }
  if (comboLatched) {
    if (!bPrev.stable && !bNext.stable) comboLatched = false;
    return;                    // discard the trailing release taps
  }

  if (modeHold) { enterDeepSleep(); return; }

  if (nextTap) toggleMood();     // D2: flip mood within the theme
  if (prevTap) nextTheme();      // D1: next theme

  if (modeTap) {
    st.autoCycle = !st.autoCycle;
    st.lastMoodMs = now;
    badge(st.autoCycle ? "auto-cycle on" : "auto-cycle off");
    st.dirtyAt = now;
  }
#endif
}

// ───────────────────────── sleep ─────────────────────────

void enterDeepSleep() {
  // Show a goodbye frame so it doesn't just cut out mid-animation.
  canvas.fillScreen(C_INK);
  canvas.setTextSize(2);
  canvas.setTextColor(C_CANDLE);
  canvas.setCursor(48, H / 2 - 8);
  canvas.print("sleeping...");
  blit();
  delay(700);

  saveSettings();

#ifdef BOARD_TDISPLAY_S3
  analogWrite(PIN_BL, 0);     // analogWrite, not digitalWrite — see below
  lcd->displayOff();
  digitalWrite(PIN_POWER_ON, LOW);

  while (anyBtnDown()) delay(10);
  delay(80);

  // Wake on KEY (GPIO14, active LOW). BOOT can't be the wake pin: holding it
  // low through the wake reset drops the chip into download mode.
  rtc_gpio_pullup_en(GPIO_NUM_14);
  rtc_gpio_pulldown_dis(GPIO_NUM_14);
  esp_sleep_enable_ext0_wakeup(GPIO_NUM_14, 0);

  gpio_hold_en((gpio_num_t)PIN_POWER_ON);
  gpio_hold_en((gpio_num_t)PIN_BL);
  gpio_deep_sleep_hold_en();

  esp_deep_sleep_start();
#else
  pixel.clear();
  pixel.show();

  // Kill every rail we control. All are enabled by default, so each must be
  // cleared explicitly or the "sleeping" board keeps drawing milliamps.
  //
  // The backlight must be turned off through analogWrite, NOT digitalWrite:
  // applyBacklight() handed GPIO45 to the LEDC peripheral, and core 3.x's
  // digitalWrite refuses to touch a pin it no longer owns (it just logs an
  // error). The LEDC channel would keep driving its last duty and the backlight
  // — by far the biggest load — would stay lit through "deep sleep".
  analogWrite(TFT_BACKLITE, 0);
  digitalWrite(TFT_I2C_POWER, LOW);
  pinMode(NEOPIXEL_POWER, OUTPUT);
  digitalWrite(NEOPIXEL_POWER, LOW);

  // Wait for release so a still-held button can't immediately re-trigger.
  while (anyBtnDown()) delay(10);
  delay(80);

  // Wake on D2 (active HIGH). INPUT_PULLDOWN does NOT survive deep sleep, so the
  // pulldown has to be re-established in the RTC domain or GPIO2 floats high and
  // the board wakes the instant it sleeps.
  rtc_gpio_pulldown_en(GPIO_NUM_2);
  rtc_gpio_pullup_dis(GPIO_NUM_2);
  esp_sleep_enable_ext0_wakeup(GPIO_NUM_2, 1);   // 1 = wake on HIGH

  // Latch the power-enable pins LOW. Pads go high-impedance at sleep entry
  // unless held, which would let the LDO enable inputs float and partially
  // re-power the display/I2C rail — quietly blowing the standby current budget.
  // Holds release automatically on wake (a deep-sleep wake is a reset, and
  // setup() reconfigures both pins).
  gpio_hold_en((gpio_num_t)TFT_I2C_POWER);
  gpio_hold_en((gpio_num_t)NEOPIXEL_POWER);
  gpio_deep_sleep_hold_en();

  esp_deep_sleep_start();
#endif
}

// ───────────────────────── setup / loop ─────────────────────────

void setup() {
  Serial.begin(115200);

#ifdef BOARD_TDISPLAY_S3
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    rtc_gpio_deinit(GPIO_NUM_14);
  }
  gpio_hold_dis((gpio_num_t)PIN_POWER_ON);
  gpio_hold_dis((gpio_num_t)PIN_BL);

  pinMode(PIN_POWER_ON, OUTPUT);
  digitalWrite(PIN_POWER_ON, HIGH);
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, LOW);           // stay dark until the first frame is ready
  delay(10);

  pinMode(BTN_BOOT, INPUT_PULLUP);
  pinMode(BTN_KEY, INPUT_PULLUP);

  lcd->begin();
  lcd->fillScreen(0x0000);
#else
  // ext0 leaves the pad in RTC-IO mode; release it before normal GPIO use.
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    rtc_gpio_deinit(GPIO_NUM_2);
  }

  // Power the TFT + I2C rail BEFORE touching the display or fuel gauge.
  pinMode(TFT_I2C_POWER, OUTPUT);
  digitalWrite(TFT_I2C_POWER, HIGH);
  pinMode(TFT_BACKLITE, OUTPUT);
  digitalWrite(TFT_BACKLITE, LOW);     // stay dark until the first frame is ready
  delay(10);

  // Polarity differs per button — see the header comment.
  pinMode(BTN_MODE, INPUT_PULLUP);
  pinMode(BTN_PREV, INPUT_PULLDOWN);
  pinMode(BTN_NEXT, INPUT_PULLDOWN);

  pinMode(NEOPIXEL_POWER, OUTPUT);
  digitalWrite(NEOPIXEL_POWER, HIGH);
  pixel.begin();
  pixel.setBrightness(40);
  pixel.clear();
  pixel.show();

  tft.init(135, 240);        // native portrait dimensions
  tft.setRotation(3);        // -> 240x135 landscape, buttons along the bottom
  tft.fillScreen(ST77XX_BLACK);
#endif

  loadSettings();
#ifdef BOARD_TDISPLAY_S3
  st.autoCycle = false;   // no control for it here, so a stale NVS value can't strand it on
#endif

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    st.theme     = (rtcTheme < THEME_COUNT) ? rtcTheme : 0;
    st.moodState = (rtcState <= 1) ? rtcState : 0;
    st.showPhoto = rtcPhoto;
    st.photoSlot = rtcSlot;
  }

  // First boot formats the FAT partition, which takes a few seconds once.
  fsOK = FFat.begin(true);
  if (!fsOK) Serial.println("[photo] FFat mount failed - photos won't persist");
  photoScan();
  if (st.showPhoto) {
    const uint8_t s = slotUsed(st.photoSlot) ? st.photoSlot : nextSlot(st.photoSlot);
    if (s == SLOT_NONE || !photoShowSlot(s)) st.showPhoto = false;
  }
  Serial.printf("[photo] %u stored, psram=%u\n", photoCount(),
                (unsigned)ESP.getPsramSize());

  bleInit();

#ifdef BOARD_TDISPLAY_S3
  readBattery();
#else
  st.gaugeOK = fuelGauge.begin();
  if (st.gaugeOK) {
    readBattery();
  } else {
    Serial.println("[batt] MAX17048 not found - is a cell plugged in?");
    // Older boards (pre Feb 2023) shipped an LC709203F at 0x0B instead.
  }
#endif

  applyMood(false, /*persist=*/false);   // nothing changed; don't write flash
  applyBacklight();

  btnHeldAtBoot = anyBtnDown();

  Serial.printf("[boot] mood=%s auto=%d batt=%.2fV %.0f%%\n",
                activeMood(st.theme, st.moodState).text,
                st.autoCycle, st.battVolts, st.battPct);
}

void loop() {
  uint32_t now = millis();

  handleButtons();
  bleService();

  // ~33 fps is plenty for scrolling text and keeps the SPI bus relaxed.
  if (now - st.lastFrameMs >= 30) {
    st.lastFrameMs = now;

    // schedule/clear blinks
    const Mood& m = activeMood(st.theme, st.moodState);
    if (m.blinkMs && now >= st.nextBlinkMs) {
      st.blinkUntil = now + 130;
      st.nextBlinkMs = now + m.blinkMs;
    }

    if (st.showBadge && now > st.badgeUntil) st.showBadge = false;

    // The mood-change pixel flash is on its own timer. Without this it latched
    // on at the last mood's colour and sat glowing on a head-worn clip.
#ifndef BOARD_TDISPLAY_S3
    if (st.pixelUntil && now > st.pixelUntil) {
      st.pixelUntil = 0;
      pixel.clear();
      pixel.show();
    }
#endif

    render();
  }

  if (st.autoCycle && now - st.lastMoodMs > st.autoPeriodMs) {
    toggleMood(/*persist=*/false);
  }

  static uint32_t lastBatt = 0;
  if (now - lastBatt > 10000) { lastBatt = now; readBattery(); }

  // Coalesce flash writes: button mashing shouldn't hammer NVS.
  if (st.dirtyAt && now - st.dirtyAt > 2500) {
    saveSettings();
    st.dirtyAt = 0;
  }

  delay(1);   // yield
}
