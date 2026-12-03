// Neon speedometer (0-150 mph face) for a round Waveshare board (2026-11-30):
//   ESP32-S3-Touch-LCD-2.8C (480x480): bench layout test on the screen we have (art scaled so the face fills the screen).
//   ESP32-P4 ...-4C        (720x720): the real speedo opening (overlay v4, O100 mm). NOT yet run on hardware.
// Tools > Board picks the build (round_board.h). Art: tools/alt-faces/export_round_art.py speedo 2.8c | 4c.
// Behavior: needle from Haltech 0x370 vehicle speed (simulated if absent > 1 s); day/night and brightness from the hub
// (0x6A1, 0x6A4); red selection ring around the hub when the knob is on the speedo stop; knob tap on the speedo stop shows the data face
// (Air / Oil / Speed / Volts, hub picks the order). No startup animation and no ODO readout on this screen (the tach has them).
// BOOT button (without a hub): click = day/night, double-click = DRIVE / SWEEP / HOLD, long press = sweep speed.
#include <Arduino.h>
#include <math.h>
#define PCLK_HZ 16700000      // 2.8C panel clock (about 60 Hz)
#include "round_board.h"      // copies of firmware/gauge/*.h (tools/sync_shared.sh)
#if BOARD_W == 480
#include "speedo_art_480.h"
#else
#include "speedo_art_720.h"
#endif
#include "needle_render.h"
#include "can_bus.h"
#include "cluster_frames.h"
#include "haltech_can.h"

// ---------------- settings ----------------
#define BACKLIGHT_PCT 100
#define FPS_LOCK 30                     // every round gauge runs 30
#define TIMING_PRINTS 0
#if BOARD_W == 480
#define CAN_TX_PIN 43                   // 2.8C UART header TX/RX
#define CAN_RX_PIN 44
#else
#define CAN_TX_PIN 4                    // 4C 40-pin header pin 26 (GPIO4) / pin 28 (GPIO5); meter-check the header power pins first
#define CAN_RX_PIN 5
#endif
#if CONFIG_IDF_TARGET_ESP32S3
#define BTN_BOOT 0
#else
#define BTN_BOOT 35                     // 4C BOOT key (Waveshare XC schematic)
#endif
#define STALE_MS 1000                   // no 0x370 this long: simulated needle; data values show "--"
#define FADE_MS 1000                    // brightness slew (full range)
#define CUE_MAX_PX 8
#define CUE_MIN_PX 4
#define CUE_PULSE_MS 1000
#define DATA_MS 200                     // data face redraw at most 5 Hz, only when a shown value changes
// -------------------------------------------

static const int W = BOARD_W, H = BOARD_H;
float mphToAngle(float mph) { return -115.4f + mph * 1.5427f; }   // measured on the face: 0 mph -115.4, 150 mph +116.0 (0 = up, + = clockwise)

static uint16_t *faceDay, *faceNight, *dataBuf;   // PSRAM
static int back = 1;
static nr::Art needleDay, needleNight, hubArt;
static nr::Renderer<BOARD_W, BOARD_H, 2> R;
enum Mode { DRIVE, SWEEP, HOLD };
static Mode mode = DRIVE;
static float sweepPassS[] = {4.0f, 2.0f, 1.0f, 0.5f}; static int sweepIdx = 0;
static HaltechData hd; static ClusterState hub;
static uint8_t peakPct = BACKLIGHT_PCT;

void decodeRLE(const uint16_t *r, size_t n, uint16_t *dst) {
  for (size_t i = 0; i < n; i += 2) { uint16_t c = r[i], v = r[i + 1]; while (c--) *dst++ = v; }
}
template <typename T> T *toInternal(const T *src, size_t n) {
  T *d = (T *)heap_caps_malloc(n * sizeof(T), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!d) return (T *)src; memcpy(d, src, n * sizeof(T)); return d;
}
static inline uint16_t c565(const uint8_t *c) { return ((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3); }

// ---- simulated speed
float driveMph(uint32_t ms) {                 // 0-60 pull, cruise, brake, repeat (24 s)
  float t = fmodf(ms / 1000.0f, 24.0f);
  if (t < 2) return 0;
  if (t < 9) return 72.0f * (1 - expf(-(t - 2) / 3.0f));
  if (t < 15) return 72.0f * (1 - expf(-7 / 3.0f)) + 3 * sinf(t);
  if (t < 20) { float v0 = 72.0f * (1 - expf(-7 / 3.0f)) + 3 * sinf(15); return fmaxf(0, v0 * (1 - (t - 15) / 5)); }
  return 0;
}
float sweepMph(uint32_t ms) {
  float pass = sweepPassS[sweepIdx] * 1000.0f, ph = fmodf(ms, 2 * pass) / pass;
  return 150.0f * (ph < 1 ? ph : 2 - ph);
}

// Selection cue (owner 2026-12-02): pulsing ring around the needle hub, outer edge at the night halo's visible edge
// (1.65 hub radii, art/night_palette.json), drawn under the needle. Was a ring at the overlay opening, hidden by the bezel.
#define CUE_HALO_RADII 1.65f
static const float RING_RO = HUB_R_PX * CUE_HALO_RADII;
static const float EDGE_RO = OPENING_R_PX - 1.0f;   // data face has no needle: keep the original ring just inside the opening
static void ringSpans(uint16_t *dst, const uint16_t *face, float cx, float cy, float ro, float ri, uint16_t col) {   // face != null: restore
  for (int y = (int)(cy - ro) - 1; y <= (int)(cy + ro) + 1; y++) {
    if (y < 0 || y >= H) continue;
    float dy = y + 0.5f - cy; if (fabsf(dy) >= ro) continue;
    int xo = (int)(sqrtf(ro * ro - dy * dy)), xi = fabsf(dy) < ri ? (int)(sqrtf(ri * ri - dy * dy)) : 0;
    int a0 = (int)cx - xo, a1 = (int)cx - xi, b0 = (int)cx + xi, b1 = (int)cx + xo; if (a0 < 0) a0 = 0; if (b1 > W) b1 = W;
    uint16_t *r = dst + y * W;
    if (face) { memcpy(r + a0, face + y * W + a0, (a1 - a0) * 2); memcpy(r + b0, face + y * W + b0, (b1 - b0) * 2); }
    else { for (int x = a0; x < a1; x++) r[x] = col; for (int x = b0; x < b1; x++) r[x] = col; }
  }
}

// ---- data face (layout from tools/alt-faces/speedo_data_face.py, exported per screen)
static void blendGlyph(uint16_t *img, const DfGlyph &g, int px, int py, uint16_t col) {   // pen at (px, baseline py)
  for (int y = 0; y < g.h; y++) { int yy = py + g.dy + y; if (yy < 0 || yy >= H) continue;
    for (int x = 0; x < g.w; x++) { int xx = px + g.dx + x; uint8_t a = g.m[y * g.w + x]; if (a && xx >= 0 && xx < W) {
      uint16_t &p = img[yy * W + xx]; p = nr::blend565(p, col, a); } } }
}
static void drawValue(uint16_t *img, const DfGlyph *font, const char *s, float xc, int base, uint16_t col) {
  static const char CH[] = "0123456789.-"; float wt = 0;
  for (const char *c = s; *c; c++) { const char *k = strchr(CH, *c); if (k) wt += font[k - CH].adv; }
  float pen = xc - wt / 2;
  for (const char *c = s; *c; c++) { const char *k = strchr(CH, *c); if (!k) continue; const DfGlyph &g = font[k - CH];
    blendGlyph(img, g, (int)lrintf(pen), base, col); pen += g.adv; }
}
static void renderData(uint16_t *img, bool night, const char *val[4], uint8_t order) {
  const uint16_t fg = night ? c565(DF_NIGHT_RGB) : 0x0000, bg = night ? 0x0000 : 0xFFFF;
  const float c = W / 2.0f, r = W / 2.0f, ri = r - DF_RING;
  for (int y = 0; y < H; y++) {                         // window: circle cut flat at DF_YB; night adds an orange ring
    uint16_t *row = img + y * W; float dy = y + 0.5f - c;
    for (int x = 0; x < W; x++) {
      float dx = x + 0.5f - c, d2 = dx * dx + dy * dy;
      row[x] = (d2 > r * r || y >= DF_YB) ? 0x0000 : (night && (d2 > ri * ri || y >= DF_YB - DF_RING)) ? fg : bg;
    }
  }
  for (int y = DF_SEP_Y; y < DF_SEP_Y + DF_SEP; y++) for (int x = W / 8; x < W * 7 / 8; x++) img[y * W + x] = fg;
  static const DfGlyph *TITLES[4] = {&DF_TITLE_AIR, &DF_TITLE_OIL, &DF_TITLE_SPEED, &DF_TITLE_VOLTS};
  for (int row = 0; row < 4; row++) {
    int k = (row + order) & 3;                          // hub rotates the list up by one per knob tap
    blendGlyph(img, *TITLES[k], (int)lrintf(DF_TITLE_X), DF_BASE[row], fg);
    drawValue(img, row == 0 ? DF_FONT0 : DF_FONT1, val[k], DF_VALUE_XC, DF_BASE[row], fg);
  }
}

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

void setup() {
  Serial.begin(115200);
  pinMode(BTN_BOOT, INPUT_PULLUP);
  board::begin(0);                                   // dark until the first frame is up
  Serial.printf("speedo: board %s\n", BOARD_NAME);
  if (!psramFound()) Serial.println("PSRAM MISSING: set Tools > PSRAM (OPI PSRAM on the S3, Enabled on the P4)");
  faceDay = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  faceNight = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  dataBuf = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM);
  decodeRLE(face_day_rle, sizeof(face_day_rle) / 2, faceDay);
  decodeRLE(face_night_rle, sizeof(face_night_rle) / 2, faceNight);
  Serial.printf("CAN %s (TX %d, RX %d)\n", canBegin(CAN_TX_PIN, CAN_RX_PIN) ? "up" : "FAILED", CAN_TX_PIN, CAN_RX_PIN);
  const size_t NN = NEEDLE_W * NEEDLE_H, HN = HUB_W * HUB_H;
  needleDay = {toInternal(needle_day_rgb, NN), toInternal(needle_day_a, NN), NEEDLE_W, NEEDLE_H, NEEDLE_PIVOT_X, NEEDLE_PIVOT_Y};
  needleNight = {toInternal(needle_night_rgb, NN), toInternal(needle_night_a, NN), NEEDLE_W, NEEDLE_H, NEEDLE_PIVOT_X, NEEDLE_PIVOT_Y};
  hubArt = {toInternal(hub_rgb, HN), toInternal(hub_a, HN), HUB_W, HUB_H, 0, 0};
  R.begin(FACE_PIVOT_X, FACE_PIVOT_Y, &hubArt);
  Serial.printf("speedo ready: fb %p %p\n", board::fb[0], board::fb[1]);
}

void loop() {
  canPoll();
  static uint32_t frames = 0, fpsT = 0, nextUs = 0, lastPanel = 0; static int fps = 0; static float holdMph = 60;
  static bool localNight = false, night = false, nightPrev = true;
  { twai_message_t m; uint32_t nowMs = millis();
    while (canRead(m)) {
      if (m.extd || m.data_length_code < 8) continue;
      if (m.identifier == ID_STATE) decodeState(m.data, nowMs, hub);
      else if (m.identifier == ID_SETTINGS) peakPct = m.data[0] * 100 / 255;
      else haltechDecode(m.identifier, m.data, m.data_length_code, nowMs, hd);
    } }
  const uint32_t now = millis();
  const bool hubOn = hubAlive(hub, now);
  int e = buttonEvent();
  if (e == 1 && !hubOn) localNight = !localNight;
  if (hubOn) localNight = hub.light & LIGHT_NIGHT;      // hub lost: keep its last palette
  night = localNight;
  if (e == 2) { mode = (Mode)((mode + 1) % 3); Serial.printf("mode %s\n", mode == DRIVE ? "DRIVE" : mode == SWEEP ? "SWEEP" : "HOLD"); }
  if (e == 3) { sweepIdx = (sweepIdx + 1) % 4; Serial.printf("sweep pass %.2f s\n", sweepPassS[sweepIdx]); }

  uint32_t t0 = micros();
  if (FPS_LOCK > 0) {
    const uint32_t period = 1000000UL / FPS_LOCK;
    if ((int32_t)(t0 - nextUs) < 0) delayMicroseconds(nextUs - t0);
    uint32_t n = micros(); nextUs = ((int32_t)(n - nextUs) > (int32_t)period) ? n + period : nextUs + period;
  }
  const bool canSpd = hd.lastSpeedMs && now - hd.lastSpeedMs < STALE_MS;
  float mph = canSpd ? hd.speedKph * 0.621371f : mode == DRIVE ? driveMph(now) : mode == SWEEP ? sweepMph(now) : holdMph;
  if (mph < 0) mph = 0; if (mph > 150) mph = 150;
  if (mode != HOLD) holdMph = mph;

  // ---- data face (knob tap on the speedo stop), held through hub dropouts like the other alternate faces
  const bool dataShown = hub.seen && (hub.mode & MODE_SPEEDO_ALT);
  static bool dataPrev = false; static uint32_t dataT = 0; static char shown[4][8] = {}; static uint8_t orderShown = 0xFF; static bool dataNight = false;
  bool full = false;
  static bool fullPending[2] = {true, true};
  if (dataShown) {
    char v[4][8]; const bool fresh[4] = {hd.lastAfrMs && now - hd.lastAfrMs < STALE_MS, hd.lastOilPMs && now - hd.lastOilPMs < STALE_MS,
                                        canSpd, hd.lastVoltsMs && now - hd.lastVoltsMs < STALE_MS};
    if (fresh[0]) snprintf(v[0], 8, "%.1f", hd.lambda * 14.7f); else strcpy(v[0], "--");
    if (fresh[1]) snprintf(v[1], 8, "%.0f", fmaxf(0, hd.oilKpa * 0.145038f)); else strcpy(v[1], "--");
    if (fresh[2]) snprintf(v[2], 8, "%.0f", hd.speedKph * 0.621371f); else strcpy(v[2], "--");
    if (fresh[3]) snprintf(v[3], 8, "%.1f", hd.volts); else strcpy(v[3], "--");
    bool changed = !dataPrev || night != dataNight || hub.dataOrder != orderShown || memcmp(v, shown, sizeof v);
    if (changed && (!dataPrev || night != dataNight || hub.dataOrder != orderShown || now - dataT >= DATA_MS)) {
      memcpy(shown, v, sizeof v); orderShown = hub.dataOrder & 3; dataNight = night; dataT = now;
      const char *vp[4] = {shown[0], shown[1], shown[2], shown[3]};
      renderData(dataBuf, night, vp, orderShown); full = true;
    }
  } else if (dataPrev) full = true;
  dataPrev = dataShown;
  if (night != nightPrev) { full = true; nightPrev = night; }
  if (full) fullPending[0] = fullPending[1] = true;

  uint16_t *dst = board::fb[back]; const uint16_t *face = dataShown ? dataBuf : night ? faceNight : faceDay;
  if (fullPending[back]) { memcpy(dst, face, W * H * 2); fullPending[back] = false; for (int y = 0; y < H; y++) R.dirty[back][y] = {0, 0}; }
  else if (!dataShown) R.restore(dst, face, back);
  static bool cueDrawn[2] = {false, false}; static uint8_t cueSeqSeen = 0; static uint32_t cuePhase0 = 0;
  static bool cueEdge[2] = {false, false};                                    // which ring this buffer holds (edge = data face)
  if (cueDrawn[back]) {
    if (cueEdge[back]) ringSpans(dst, face, W / 2.0f, H / 2.0f, EDGE_RO + 1.0f, EDGE_RO - CUE_MAX_PX - 1, 0);
    else ringSpans(dst, face, FACE_PIVOT_X, FACE_PIVOT_Y, RING_RO + 1.0f, RING_RO - CUE_MAX_PX - 1, 0);
    cueDrawn[back] = false;
  }
  if (hubOn && hub.cue == STOP_SPEEDO) {                                      // needle face: hub ring under the needle; data face: edge ring
    if (hub.cueSeq != cueSeqSeen) { cueSeqSeen = hub.cueSeq; cuePhase0 = now; }
    float ph = (float)((now - cuePhase0) % CUE_PULSE_MS) / CUE_PULSE_MS;       // 8 -> 4 -> 8 px
    int w = (int)lrintf(CUE_MIN_PX + (CUE_MAX_PX - CUE_MIN_PX) * fabsf(1.0f - 2.0f * ph));
    static const uint8_t RED_DAY[3] = {232, 77, 61}, RED_NIGHT[3] = {240, 5, 50};
    if (dataShown) ringSpans(dst, nullptr, W / 2.0f, H / 2.0f, EDGE_RO, EDGE_RO - w, c565(night ? RED_NIGHT : RED_DAY));
    else ringSpans(dst, nullptr, FACE_PIVOT_X, FACE_PIVOT_Y, RING_RO, RING_RO - w, c565(night ? RED_NIGHT : RED_DAY));
    cueDrawn[back] = true; cueEdge[back] = dataShown;
  }
  if (!dataShown) R.draw(dst, night ? needleNight : needleDay, mphToAngle(mph), back);
  board::present(dst); back ^= 1;

  static float blNow = 0; static int blSet = -1;
  float blWant = hubOn ? peakPct * hub.brightness / 255.0f : peakPct;
  float stepPct = 100.0f * (1000.0f / FPS_LOCK) / FADE_MS;
  blNow += fmaxf(-stepPct, fminf(stepPct, blWant - blNow));
  if ((int)blNow != blSet) { blSet = (int)blNow; board::backlight(blSet); }

  frames++;
  if (now - fpsT >= 1000) {
    uint32_t dt = now - fpsT; fps = frames * 1000 / dt;
    uint32_t pf = board::panelFrames; int panelHz = (pf - lastPanel) * 1000 / dt; lastPanel = pf;
    canService(); twai_status_info_t cs; canStatus(cs);
    Serial.printf("fps %d  panel Hz %d  mph %.0f (%s)  mode %d  %s%s  | CAN %s rx %lu txerr %lu rxerr %lu hub %s cue %d\n", fps, panelHz, mph,
                  canSpd ? "CAN" : "sim", mode, night ? "night" : "day", dataShown ? " data" : "", canStateName(cs.state),
                  (unsigned long)canStats.rx, (unsigned long)cs.tx_error_counter, (unsigned long)cs.rx_error_counter,
                  hubOn ? "ok" : "none", hubOn ? (int)hub.cue : -1);
    frames = 0; fpsT = now;
  }
}
