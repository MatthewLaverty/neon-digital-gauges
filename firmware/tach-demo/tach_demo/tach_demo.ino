// Neon tach for the Waveshare ESP32-S3-LCD-2.8C (480x480 round, ST7701 RGB panel).
// On the cluster CAN bus (2026-11-29): needle from Haltech 0x360, night / brightness / shutdown fade / selection cue
// from the hub's 0x6A1, live ODO or TRIP readout from 0x6A0. CAN board #2: GPIO43 (UART TXD) -> CTX, GPIO44 (RXD) -> CRX.
// Without CAN it falls back to the original demo: if no 0x360 arrives for 1 s the needle runs the simulation below,
// and without the hub (no 0x6A1 for 2 s) the BOOT click toggles day / night and the readout shows ODO 123416.
// Not done yet on this screen: boost face (0x6A1 bit 2 is ignored), alert flashing (0x6A3).
// BOOT button:  click        = day / night (only while no hub is heard)
//               double-click = mode: DRIVE (simulated driving) -> SWEEP (continuous 0-8000-0) -> HOLD (needle still)
//               long press   = sweep speed: 2 s -> 1 s -> 0.5 s -> 0.25 s per 0-8000 pass
// FPS is shown at the bottom of the screen and printed to the Serial Monitor (115200) once a second.
// Display, IO-expander and I2C files are Waveshare's (from the ESP32-S3-LCD-2.8C demo), unchanged except for removing LVGL
// and using two frame buffers.
// Speed (2026-10-25): panel clock lowered to about 60 Hz, needle drawn by firmware/gauge/needle_render.h (spans, fixed point,
// art in internal RAM), frames synced to the panel, frame-rate lock (default 30). Settings are just below.
#include <Arduino.h>
#include <math.h>
#include "Display_ST7701.h"
#include "TCA9554PWR.h"
#include "I2C_Driver.h"
#include "tach_art.h"
#include "needle_render.h"   // copy of firmware/gauge/needle_render.h (tools/sync_shared.sh)
#include <AnimatedGIF.h>      // Library Manager: "AnimatedGIF" by Larry Bank
#include "startup_gif.h"      // owner-supplied startup animation (firmware/tach-demo/startup.gif)
#include "can_bus.h"          // copies of firmware/gauge/*.h (tools/sync_shared.sh)
#include "cluster_frames.h"
#include "haltech_can.h"

// Startup sequence (owner 2026-10-26, power-on only, never repeated): fade the GIF in, play it ONCE, zoomed to fill
// the full 480 px height (x1.33; the sides are cropped and the round screen clips the corners). The GIF is cut before the white "neon" card
// (ends on the white car "Hi." frame, 6.27 s); after its last frame it fades quickly to black, then the face fades up
// within 1 s.
// Set STARTUP_GIF 0 to skip it. Needs Tools > Partition Scheme > Custom (uses partitions.csv in this folder).
#define STARTUP_GIF 1
#define STARTUP_FADEIN_MS 500
#define STARTUP_FADEOUT_MS 300            // quick fade to black after the last GIF frame
#define FACE_FADEIN_MS 1000

struct Box { int x0, y0, x1, y1; };      // x1/y1 exclusive

// ---------------- settings ----------------
// Backlight 0-100 (Waveshare scale: 100 = fully on, as in Waveshare's own demo; 80 was about 78 % duty).
#define BACKLIGHT_PCT 100
// Panel pixel clock. Waveshare ships 30 MHz (about 108 Hz refresh), which spends most of the PSRAM bandwidth and CPU
// feeding the screen. 16.7 MHz gives about 60 Hz. The Serial Monitor prints the measured refresh ("panel Hz").
#define PCLK_HZ 16700000
// Frame-rate lock: 30 (default), 60, or 0 = unlocked (as fast as it can draw, still synced to the panel).
#define FPS_LOCK 30
// Print time per step (restore / needle / wait) once a second: 1 = on.
#define TIMING_PRINTS 1
#define CAN_TX_PIN 43
#define CAN_RX_PIN 44
#define RPM_STALE_MS 1000               // no 0x360 this long: back to the simulated needle
#define FADE_MS 1000                    // shutdown_fade_ms; also the slew for brightness changes
#define CUE_MAX_PX 8                    // cue_width_max_px
#define CUE_MIN_PX 4                    // cue_width_min_px
#define CUE_PULSE_MS 1000               // cue_pulse_ms
#define CUE_ODO_PAD 6                   // cue_odo_padding_px
#define CUE_ODO_R 8                     // cue_odo_corner_radius_px
// -------------------------------------------

static const int W = 480, H = 480, BTN_BOOT = 0;
static uint16_t *faceDay, *faceNight;     // working faces in PSRAM (base + live readout)
static uint16_t *baseDay, *baseNight;     // decoded art, never drawn on
static uint16_t *fb[2];                   // the panel's two frame buffers
static int back = 1;
static uint32_t faceFadeStart = 0;          // millis() when the face fade-up began; 0 = done
static AnimatedGIF gif;
static SemaphoreHandle_t frameDone;       // given by the driver when a frame buffer is no longer being read
static volatile uint32_t panelFrames = 0;
static bool night = false, nightPrev = true;
enum Mode { DRIVE, SWEEP, HOLD };
static Mode mode = DRIVE;
static float sweepPassS[] = {2.0f, 1.0f, 0.5f, 0.25f}; static int sweepIdx = 0;

float rpmToAngle(float rpm) { return -115.6f + rpm * 0.02885f; }   // 0 = up, + = clockwise (same as the art tools)

void decodeRLE(const uint16_t *r, size_t n, uint16_t *dst) {
  for (size_t i = 0; i < n; i += 2) { uint16_t c = r[i], v = r[i + 1]; while (c--) *dst++ = v; }
}

// ---- tiny 3x5 digit font for the FPS readout
static const uint16_t DIG[10] = {0x7B6F,0x2C97,0x73E7,0x73CF,0x5BC9,0x79CF,0x79EF,0x7249,0x7BEF,0x7BCF};
void drawNum(uint16_t *dst, int x, int y, int v, int s, uint16_t col) {
  char b[8]; snprintf(b, sizeof b, "%d", v);
  for (int k = 0; b[k]; k++) {
    uint16_t m = DIG[b[k] - '0'];
    for (int r = 0; r < 5; r++) for (int c = 0; c < 3; c++) if (m & (1 << (14 - (r * 3 + c))))
      for (int yy = 0; yy < s; yy++) for (int xx = 0; xx < s; xx++) dst[(y + r * s + yy) * W + x + k * 4 * s + c * s + xx] = col;
  }
}
static const Box FPS_BOX = {222, 446, 258, 461};
void restoreBox(uint16_t *dst, const uint16_t *face, Box b) {
  for (int y = b.y0; y < b.y1; y++) memcpy(dst + y * W + b.x0, face + y * W + b.x0, (b.x1 - b.x0) * 2);
}

// ---- needle/hub art copied to internal RAM (fast), renderer shared with the gauge firmware
template <typename T> T *toInternal(const T *src, size_t n) {
  T *d = (T *)heap_caps_malloc(n * sizeof(T), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!d) return (T *)src;                                   // fall back to flash if internal RAM is short
  memcpy(d, src, n * sizeof(T)); return d;
}
static nr::Art needleDay, needleNight, hubArt;
static nr::Renderer<480, 480, 2> R;
static nr::Renderer<480, 480, 2> RB;      // boost needle (drawn under the tach needle; the tach hub covers its pivot)
static nr::Art bneedleDay, bneedleNight;
static bool boostShown = false;
float boostToAngle(float mpa) { if (mpa < BOOST_MPA_MIN) mpa = BOOST_MPA_MIN; if (mpa > BOOST_MPA_MAX) mpa = BOOST_MPA_MAX; return BOOST_A0 + (mpa - BOOST_MPA_MIN) * BOOST_DEG_PER_MPA; }

// ---- simulated rpm
float driveRpm(uint32_t ms) {
  float t = fmodf(ms / 1000.0f, 20.0f);
  if (t < 4) return 850 + 30 * sinf(ms / 90.0f);                                   // idle
  if (t < 5) return 850 + (t - 4) * 3000;                                           // blip
  if (t < 6) return 3850 - (t - 5) * 3000;
  if (t < 7) return 850 + 30 * sinf(ms / 90.0f);
  float p = t - 7;                                                                  // pull through the gears
  float g[4][2] = {{2500, 7800}, {5200, 7800}, {5600, 7800}, {5900, 7000}}; float seg = 2.8f;
  int k = min(3, (int)(p / seg)); float f = fminf(1, (p - k * seg) / (seg - 0.3f));
  if (p >= 4 * seg) return 850 + 30 * sinf(ms / 90.0f);
  return g[k][0] + (g[k][1] - g[k][0]) * f;
}
float sweepRpm(uint32_t ms) {
  float pass = sweepPassS[sweepIdx] * 1000.0f, ph = fmodf(ms, 2 * pass) / pass;     // 0..2
  return 8000.0f * (ph < 1 ? ph : 2 - ph);
}

// ---- CAN state
static HaltechData hd; static ClusterState hub; static ClusterDist dist;
static uint8_t peakPct = BACKLIGHT_PCT;   // 0x6A4 byte 0 scaled to 0-100

static inline uint16_t c565(const uint8_t *c) { return ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3); }
static void blendMask(uint16_t *img, const uint8_t *m, int w, int h, int x0, int y0, uint16_t col) {
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { uint8_t a = m[y * w + x]; if (a) {
    uint16_t &p = img[(y0 + y) * W + x0 + x]; p = nr::blend565(p, col, a); } }
}
// Live ODO / TRIP readout (layout from tools/odo/seg7.py, scaled with the face): baked into the working faces.
static void drawReadout(uint16_t *face, const uint16_t *base, bool trip, uint32_t v01) {
  for (int y = RO_BOX_Y0; y < RO_BOX_Y1; y++) memcpy(face + y * W + RO_BOX_X0, base + y * W + RO_BOX_X0, (RO_BOX_X1 - RO_BOX_X0) * 2);
  char s[12];
  if (trip) snprintf(s, sizeof s, "%lu", (unsigned long)(v01 % 100000)); else snprintf(s, sizeof s, "%lu", (unsigned long)((v01 / 10) % 1000000));
  if (trip && strlen(s) < 2) { s[2] = 0; s[1] = s[0]; s[0] = '0'; }   // 0.x
  const int n = strlen(s);
  const float wt = (n - 1) * RO_PITCH + RO_CELL_W; const int x0 = (int)lrintf(RO_XC - wt / 2), y0 = (int)lrintf(RO_YC - RO_H / 2.0f);
  const uint16_t col = c565(RO_RGB);
  for (int i = 0; i < n; i++) blendMask(face, RO_DIGITS[s[i] - '0'], RO_DIGIT_W, RO_H, x0 + (int)lrintf(i * RO_PITCH), y0, col);
  if (trip) {                                                    // decimal point in the gap after the second-to-last cell
    float cx = x0 + (n - 2) * RO_PITCH + RO_CELL_W + (RO_PITCH - RO_CELL_W) / 2; int r = (int)ceilf(RO_DP / 2);
    for (int y = y0 + RO_H - 2 * r; y < y0 + RO_H; y++) for (int x = (int)(cx - r); x < (int)(cx + r); x++) face[y * W + x] = col;
  }
  const uint8_t *lm = trip ? leg_trip : leg_odo; const int lw = trip ? LEG_TRIP_W : LEG_ODO_W, lh = trip ? LEG_TRIP_H : LEG_ODO_H;
  blendMask(face, lm, lw, lh, (int)lrintf(RO_XC - lw / 2.0f), y0 - LEG_GAP - lh, c565(RO_LEGEND_RGB));
}

// Selection cue (BEHAVIOR.md section 1): ring just inside the overlay opening, or a rounded box around the readout.
static const float RING_RO = OPENING_R_PX - 1.0f;
static const int CB_X0 = RO_BOX_X0 - CUE_ODO_PAD - CUE_MAX_PX, CB_Y0 = RO_BOX_Y0 - CUE_ODO_PAD - CUE_MAX_PX;
static const int CB_X1 = RO_BOX_X1 + CUE_ODO_PAD + CUE_MAX_PX, CB_Y1 = RO_BOX_Y1 + CUE_ODO_PAD + CUE_MAX_PX;
static void ringSpans(uint16_t *dst, const uint16_t *face, float ro, float ri, uint16_t col) {   // face != null: restore
  for (int y = 0; y < H; y++) {
    float dy = y + 0.5f - 240.0f; if (fabsf(dy) >= ro) continue;
    int xo = (int)(sqrtf(ro * ro - dy * dy)), xi = fabsf(dy) < ri ? (int)(sqrtf(ri * ri - dy * dy)) : 0;
    int a0 = 240 - xo, a1 = 240 - xi, b0 = 240 + xi, b1 = 240 + xo; if (a0 < 0) a0 = 0; if (b1 > W) b1 = W;
    uint16_t *r = dst + y * W;
    if (face) { memcpy(r + a0, face + y * W + a0, (a1 - a0) * 2); memcpy(r + b0, face + y * W + b0, (b1 - b0) * 2); }
    else { for (int x = a0; x < a1; x++) r[x] = col; for (int x = b0; x < b1; x++) r[x] = col; }
  }
}
static bool inRRect(float x, float y, float x0, float y0, float x1, float y1, float r) {
  if (x < x0 || x >= x1 || y < y0 || y >= y1) return false;
  float cx = x < x0 + r ? x0 + r : x > x1 - r ? x1 - r : x, cy = y < y0 + r ? y0 + r : y > y1 - r ? y1 - r : y;
  return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r;
}
static void odoCue(uint16_t *dst, int w, uint16_t col) {
  const float x0 = RO_BOX_X0 - CUE_ODO_PAD - w, y0 = RO_BOX_Y0 - CUE_ODO_PAD - w, x1 = RO_BOX_X1 + CUE_ODO_PAD + w, y1 = RO_BOX_Y1 + CUE_ODO_PAD + w;
  for (int y = CB_Y0; y < CB_Y1; y++) for (int x = CB_X0; x < CB_X1; x++) {
    float px = x + 0.5f, py = y + 0.5f;
    if (inRRect(px, py, x0, y0, x1, y1, CUE_ODO_R + w) && !inRRect(px, py, x0 + w, y0 + w, x1 - w, y1 - w, CUE_ODO_R)) dst[y * W + x] = col;
  }
}

// ---- BOOT button: click / double-click / long press
int buttonEvent() {   // 0 none, 1 click, 2 double, 3 long
  static bool was = false; static uint32_t downAt = 0, upAt = 0; static int clicks = 0; static bool longDone = false;
  bool down = digitalRead(BTN_BOOT) == LOW; uint32_t now = millis();
  if (down && !was) { downAt = now; longDone = false; }
  if (down && !longDone && now - downAt > 800) { longDone = true; clicks = 0; was = down; return 3; }
  if (!down && was && !longDone && now - downAt > 30) { clicks++; upAt = now; }
  was = down;
  if (clicks && !down && now - upAt > 300) { int c = clicks; clicks = 0; return c >= 2 ? 2 : 1; }
  return 0;
}

static bool IRAM_ATTR onFrameDone(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  BaseType_t woken = pdFALSE; panelFrames++;
  xSemaphoreGiveFromISR(frameDone, &woken); return woken == pdTRUE;
}

static void present(uint16_t *dst) {          // show a full frame buffer and wait until the other one is free
  xSemaphoreTake(frameDone, 0);
  esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, W, H, dst);
  xSemaphoreTake(frameDone, pdMS_TO_TICKS(50));
  back ^= 1;
}

static void startupBacklight(uint32_t el, uint32_t fadeAt) {   // fadeAt = 0 until the last frame has been shown
  static int last = -1; int pct;
  if (fadeAt && el >= fadeAt) pct = el >= fadeAt + STARTUP_FADEOUT_MS ? 0 : BACKLIGHT_PCT - BACKLIGHT_PCT * (el - fadeAt) / STARTUP_FADEOUT_MS;
  else if (el < STARTUP_FADEIN_MS) pct = BACKLIGHT_PCT * el / STARTUP_FADEIN_MS;
  else pct = BACKLIGHT_PCT;
  if (pct != last) { Set_Backlight(pct); last = pct; }
}

static void playStartup() {
  memset(fb[0], 0, W * H * 2); memset(fb[1], 0, W * H * 2);
  gif.begin(GIF_PALETTE_RGB565_LE);
  if (!gif.open((uint8_t *)startup_gif, STARTUP_GIF_LEN, nullptr)) { Serial.println("startup gif: open failed"); return; }
  const int cw = gif.getCanvasWidth(), ch = gif.getCanvasHeight();
  // canvas: 8-bit indices (cw*ch) followed by the composited RGB565 frame (cw*ch*2), kept between frames
  uint8_t *buf = (uint8_t *)heap_caps_malloc(cw * ch * 3 + cw * 2, MALLOC_CAP_SPIRAM);
  if (!buf) { gif.close(); Serial.println("startup gif: no PSRAM"); return; }
  memset(buf, 0, cw * ch * 3 + cw * 2);
  gif.setDrawType(GIF_DRAW_COOKED); gif.setFrameBuf(buf);
  const uint16_t *rgb = (const uint16_t *)(buf + cw * ch);
  // zoom to fill the full screen height (owner 2026-10-26), centred; the sides are cropped. Nearest-pixel mapping.
  static int16_t xmap[W]; static int16_t ymap[H];
  const float zs = (float)H / ch;                                // 480 / 360 = 1.333
  const float xoff = (cw * zs - W) / 2.0f;                       // output pixels cropped off each side
  for (int x = 0; x < W; x++) { int sx = (int)((x + xoff + 0.5f) / zs); xmap[x] = (sx >= 0 && sx < cw) ? sx : -1; }
  for (int y = 0; y < H; y++) { int sy = (int)((y + 0.5f) / zs); ymap[y] = sy < ch ? sy : ch - 1; }
  const uint32_t t0 = millis(); uint32_t due = t0; int frames = 0;
  for (;;) {                                                     // play once; never loops
    int delayMs = 0; int r = gif.playFrame(false, &delayMs);
    if (r < 0) { Serial.printf("startup gif: decode error %d\n", gif.getLastError()); break; }
    uint16_t *dst = fb[back];
    for (int y = 0; y < H; y++) {
      uint16_t *d = dst + y * W;
      if (y && ymap[y] == ymap[y - 1]) { memcpy(d, d - W, W * 2); continue; }   // repeated source row
      const uint16_t *srow = rgb + ymap[y] * cw;
      for (int x = 0; x < W; x++) d[x] = xmap[x] >= 0 ? srow[xmap[x]] : 0;
    }
    while ((int32_t)(millis() - due) < 0) { startupBacklight(millis() - t0, 0); delay(1); }
    startupBacklight(millis() - t0, 0);
    present(dst); frames++;
    due += delayMs > 0 ? delayMs : 60;
    if ((int32_t)(millis() - due) > 200) due = millis();       // decoding fell behind: resync instead of racing
    if (r == 0) break;                                           // that was the last frame
  }
  // hold the last frame for its delay, then fade quickly to black
  while ((int32_t)(millis() - due) < 0) { startupBacklight(millis() - t0, 0); delay(1); }
  const uint32_t fadeAt = millis() - t0;
  while (millis() - t0 < fadeAt + STARTUP_FADEOUT_MS) { startupBacklight(millis() - t0, fadeAt); delay(1); }
  Set_Backlight(0);
  gif.close(); heap_caps_free(buf);
  Serial.printf("startup gif: %d frames in %lu ms\n", frames, (unsigned long)(millis() - t0));
}

void setup() {
  Serial.begin(115200);
  pinMode(BTN_BOOT, INPUT_PULLUP);
  I2C_Init();
  // The TCA9554 expander powers up with every output latch HIGH (TI datasheet: Output Port default 1111 1111), and
  // EXIO8 drives the board's onboard buzzer. Set the latch with the buzzer off BEFORE making the pins outputs, so it
  // never sounds. (Waveshare's own demo turns EXIO8 off in setup; the first version of this sketch missed it.)
  Set_EXIOS(0x7F);                            // writes the output latch: EXIO8 (bit 7) low = buzzer off; EXIO1-7 keep their high default
  TCA9554PWR_Init(0x00);                      // all EXIO pins outputs
  Set_EXIO(EXIO_PIN8, Low);                   // and once more, explicitly
  Backlight_Init(); Set_Backlight(STARTUP_GIF ? 0 : BACKLIGHT_PCT);   // dark until the startup sequence fades in
  LCD_Init();
  if (!psramFound()) { Serial.println("PSRAM MISSING: set Tools > PSRAM > OPI PSRAM"); }
  faceDay = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  faceNight = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  baseDay = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  baseNight = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  decodeRLE(face_day_rle, sizeof(face_day_rle) / 2, baseDay);
  decodeRLE(face_night_rle, sizeof(face_night_rle) / 2, baseNight);
  memcpy(faceDay, baseDay, W * H * 2); memcpy(faceNight, baseNight, W * H * 2);
  drawReadout(faceDay, baseDay, false, 1234160); drawReadout(faceNight, baseNight, false, 1234160);
  Serial.printf("CAN %s (TX %d, RX %d)\n", canBegin(CAN_TX_PIN, CAN_RX_PIN) ? "up" : "FAILED", CAN_TX_PIN, CAN_RX_PIN);
  void *f0 = nullptr, *f1 = nullptr;
  esp_lcd_rgb_panel_get_frame_buffer(panel_handle, 2, &f0, &f1); fb[0] = (uint16_t *)f0; fb[1] = (uint16_t *)f1;
  esp_lcd_rgb_panel_set_pclk(panel_handle, PCLK_HZ);
  frameDone = xSemaphoreCreateBinary();
  esp_lcd_rgb_panel_event_callbacks_t cbs = {};
  cbs.on_frame_buf_complete = onFrameDone;
  esp_lcd_rgb_panel_register_event_callbacks(panel_handle, &cbs, nullptr);
  const size_t NN = NEEDLE_W * NEEDLE_H, HN = HUB_W * HUB_H;
  needleDay = {toInternal(needle_day_rgb, NN), toInternal(needle_day_a, NN), NEEDLE_W, NEEDLE_H, NEEDLE_PIVOT_X, NEEDLE_PIVOT_Y};
  needleNight = {toInternal(needle_night_rgb, NN), toInternal(needle_night_a, NN), NEEDLE_W, NEEDLE_H, NEEDLE_PIVOT_X, NEEDLE_PIVOT_Y};
  hubArt = {toInternal(hub_rgb, HN), toInternal(hub_a, HN), HUB_W, HUB_H, 0, 0};
  R.begin(FACE_PIVOT_X, FACE_PIVOT_Y, &hubArt);
  const size_t BN = BNEEDLE_W * BNEEDLE_H;
  bneedleDay = {toInternal(bneedle_day_rgb, BN), toInternal(bneedle_day_a, BN), BNEEDLE_W, BNEEDLE_H, BNEEDLE_PIVOT_X, BNEEDLE_PIVOT_Y};
  bneedleNight = {toInternal(bneedle_night_rgb, BN), toInternal(bneedle_night_a, BN), BNEEDLE_W, BNEEDLE_H, BNEEDLE_PIVOT_X, BNEEDLE_PIVOT_Y};
  RB.begin(FACE_PIVOT_X, FACE_PIVOT_Y, nullptr);
  Serial.printf("tach ready: fb %p %p\n", f0, f1);
#if STARTUP_GIF
  playStartup();                                // power-on only; loop() then fades the face up
  faceFadeStart = millis(); if (!faceFadeStart) faceFadeStart = 1;
#endif
}

void loop() {
  canPoll();
  static uint32_t frames = 0, fpsT = 0, nextUs = 0, lastPanel = 0; static int fps = 0; static float holdRpm = 3000;
  static uint32_t tRestore = 0, tNeedle = 0, tWait = 0, tPace = 0;
  // ---- CAN in
  static bool localNight = false; static bool roTrip = false; static uint32_t roVal = 1234160; static bool roDirty[2] = {false, false};
  { twai_message_t m; uint32_t nowMs = millis();
    while (canRead(m)) {
      if (m.extd || m.data_length_code < 8) continue;
      if (m.identifier == ID_STATE) decodeState(m.data, nowMs, hub);
      else if (m.identifier == ID_DIST) decodeDist(m.data, nowMs, dist);
      else if (m.identifier == ID_SETTINGS) peakPct = m.data[0] * 100 / 255;
      else haltechDecode(m.identifier, m.data, m.data_length_code, nowMs, hd);
    } }
  const bool hubOn = hubAlive(hub, millis());
  int e = buttonEvent();
  if (e == 1 && !hubOn) localNight = !localNight;
  // hub lost: keep its last palette, not day (bus errors flipped screens white, 2026-11-29)
  if (hubOn) localNight = hub.light & LIGHT_NIGHT;
  night = hubOn ? (hub.light & LIGHT_NIGHT) : localNight;
  { bool trip = hub.seen && (hub.mode & MODE_TRIP); uint32_t v = dist.seen ? (trip ? dist.trip01 : dist.odo01) : 1234160;
    if (!dist.seen) trip = false;
    if (trip != roTrip || (trip ? v : v / 10) != (roTrip ? roVal : roVal / 10)) {
      roTrip = trip; roVal = v;
      drawReadout(faceDay, baseDay, trip, v); drawReadout(faceNight, baseNight, trip, v); roDirty[0] = roDirty[1] = true;
    } }
  static bool fullReq = false;
  { const bool boost = hub.seen && (hub.mode & MODE_TACH_BOOST);   // last hub state, held through dropouts          // knob tap on the tach stop
    if (boost != boostShown) {
      boostShown = boost;
      if (boost) { decodeRLE(face_boost_day_rle, sizeof(face_boost_day_rle) / 2, baseDay); decodeRLE(face_boost_night_rle, sizeof(face_boost_night_rle) / 2, baseNight); }
      else       { decodeRLE(face_day_rle, sizeof(face_day_rle) / 2, baseDay); decodeRLE(face_night_rle, sizeof(face_night_rle) / 2, baseNight); }
      memcpy(faceDay, baseDay, W * H * 2); memcpy(faceNight, baseNight, W * H * 2);
      drawReadout(faceDay, baseDay, roTrip, roVal); drawReadout(faceNight, baseNight, roTrip, roVal);
      fullReq = true;
    } }
  if (e == 2) { mode = (Mode)((mode + 1) % 3); Serial.printf("mode %s\n", mode == DRIVE ? "DRIVE" : mode == SWEEP ? "SWEEP" : "HOLD"); }
  if (e == 3) { sweepIdx = (sweepIdx + 1) % 4; Serial.printf("sweep pass %.2f s\n", sweepPassS[sweepIdx]); }

  uint32_t t0 = micros();
  if (FPS_LOCK > 0) {                                        // pace to the lock rate
    const uint32_t period = 1000000UL / FPS_LOCK;
    if ((int32_t)(t0 - nextUs) < 0) delayMicroseconds(nextUs - t0);
    uint32_t now = micros();
    nextUs = ((int32_t)(now - nextUs) > (int32_t)period) ? now + period : nextUs + period;
  }
  uint32_t t1 = micros(); tPace += t1 - t0;

  uint32_t now = millis();
  const bool canRpm = hd.lastRpmMs && now - hd.lastRpmMs < RPM_STALE_MS;
  float rpm = canRpm ? hd.rpm : mode == DRIVE ? driveRpm(now) : mode == SWEEP ? sweepRpm(now) : holdRpm;
  if (rpm > 8000) rpm = 8000;
  if (mode != HOLD) holdRpm = rpm;

  uint16_t *dst = fb[back]; const uint16_t *face = night ? faceNight : faceDay;
  static bool full[2] = {true, true};
  if (night != nightPrev || fullReq) { full[0] = full[1] = true; nightPrev = night; fullReq = false; }
  if (full[back]) { memcpy(dst, face, W * H * 2); full[back] = false; for (int y = 0; y < H; y++) { R.dirty[back][y] = {0, 0}; RB.dirty[back][y] = {0, 0}; } }
  else {
    RB.restore(dst, face, back); R.restore(dst, face, back); restoreBox(dst, face, FPS_BOX);
    if (roDirty[back]) { restoreBox(dst, face, {RO_BOX_X0, RO_BOX_Y0, RO_BOX_X1, RO_BOX_Y1}); roDirty[back] = false; }
  }
  // selection cue: restore where it was drawn in this buffer, draw it again on top of everything
  static uint8_t cueDrawn[2] = {STOP_NONE, STOP_NONE}; static uint8_t cueSeqSeen = 0; static uint32_t cuePhase0 = 0;
  if (cueDrawn[back] == STOP_TACH) ringSpans(dst, face, RING_RO + 0.5f, RING_RO - CUE_MAX_PX - 1, 0);
  if (cueDrawn[back] == STOP_ODO) restoreBox(dst, face, {CB_X0, CB_Y0, CB_X1, CB_Y1});
  cueDrawn[back] = STOP_NONE;
  uint32_t t2 = micros(); tRestore += t2 - t1;
  if (boostShown) {                                                   // MAP (0x360, kPa abs) minus baro; demo follows rpm
    float mpa = canRpm ? (hd.mapKpa - hd.baroKpa) / 1000.0f : -0.065f + (rpm - 850.0f) / 7150.0f * 0.20f;
    static float sB = BOOST_MPA_MIN; sB += (mpa - sB) * 0.35f;
    RB.draw(dst, night ? bneedleNight : bneedleDay, boostToAngle(sB), back);
  }
  R.draw(dst, night ? needleNight : needleDay, rpmToAngle(rpm), back);
  drawNum(dst, FPS_BOX.x0 + 2, FPS_BOX.y0, fps, 3, night ? 0xFB20 : 0x8410);
  if (hubOn && (hub.cue == STOP_TACH || hub.cue == STOP_ODO)) {
    if (hub.cueSeq != cueSeqSeen) { cueSeqSeen = hub.cueSeq; cuePhase0 = now; }
    float ph = (float)((now - cuePhase0) % CUE_PULSE_MS) / CUE_PULSE_MS;       // 8 -> 4 -> 8 px
    int w = (int)lrintf(CUE_MIN_PX + (CUE_MAX_PX - CUE_MIN_PX) * fabsf(1.0f - 2.0f * ph));
    static const uint8_t RED_DAY[3] = {232, 77, 61}, RED_NIGHT[3] = {240, 5, 50};
    uint16_t col = c565(night ? RED_NIGHT : RED_DAY);
    if (hub.cue == STOP_TACH) ringSpans(dst, nullptr, RING_RO, RING_RO - w, col); else odoCue(dst, w, col);
    cueDrawn[back] = hub.cue;
  }
  uint32_t t3 = micros(); tNeedle += t3 - t2;

  xSemaphoreTake(frameDone, 0);                              // clear a stale signal
  esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, W, H, dst);  // dst is a frame buffer: the panel switches to it
  xSemaphoreTake(frameDone, pdMS_TO_TICKS(50));              // wait until the old buffer is no longer on screen
  back ^= 1;
  tWait += micros() - t3;
  static float blNow = BACKLIGHT_PCT; static int blSet = -1;
  float blWant = hubOn ? peakPct * hub.brightness / 255.0f : peakPct;     // hub sends 0 during the shutdown fade
  if (faceFadeStart) {                           // face fade-up after the startup animation (face is already drawn)
    uint32_t el = millis() - faceFadeStart;
    if (el >= FACE_FADEIN_MS) faceFadeStart = 0; else blWant = blWant * el / FACE_FADEIN_MS;
    blNow = blWant;
  } else {                                       // slew: full range in FADE_MS
    float stepPct = 100.0f * (1000.0f / (FPS_LOCK > 0 ? FPS_LOCK : 60)) / FADE_MS;
    blNow += fmaxf(-stepPct, fminf(stepPct, blWant - blNow));
  }
  if ((int)blNow != blSet) { blSet = (int)blNow; Set_Backlight(blSet); }

  frames++;
  if (now - fpsT >= 1000) {
    uint32_t dt = now - fpsT; fps = frames * 1000 / dt;
    uint32_t pf = panelFrames; int panelHz = (pf - lastPanel) * 1000 / dt; lastPanel = pf;
    canService(); twai_status_info_t cs; canStatus(cs);
    Serial.printf("fps %d  panel Hz %d  rpm %.0f (%s)  mode %d  %s  | CAN %s rx %lu txerr %lu rxerr %lu hub %s cue %d\n", fps, panelHz, rpm,
                  canRpm ? "CAN" : "sim", mode, night ? "night" : "day", canStateName(cs.state), (unsigned long)canStats.rx,
                  (unsigned long)cs.tx_error_counter, (unsigned long)cs.rx_error_counter, hubOn ? "ok" : "none", hubOn ? (int)hub.cue : -1);
    if (TIMING_PRINTS && frames) Serial.printf("  per frame (ms): pace %.1f  restore %.1f  needle %.1f  wait-for-panel %.1f\n",
        tPace / 1000.0f / frames, tRestore / 1000.0f / frames, tNeedle / 1000.0f / frames, tWait / 1000.0f / frames);
    frames = 0; fpsT = now; tRestore = tNeedle = tWait = tPace = 0;
  }
}
