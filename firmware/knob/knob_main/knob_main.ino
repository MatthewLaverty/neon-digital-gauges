// Neon knob, functional (2026-11-29): Elecrow CrowPanel 1.28" rotary (ESP32-S3, GC9A01 240x240) on the cluster CAN bus.
// The hub owns the state. The knob sends events (0x6A2) and shows what the hub reports (0x6A1, 0x6A0).
//   Turn  : next/previous stop in SELECT_ORDER (temp, fuel, speedo, tach, ODO/TRIP); the hub cues that gauge
//   Tap   : that gauge's alternate face. ODO/TRIP stop: ODO -> TRIP -> CAN CHECK -> ODO
//   Hold 2 s (screen inverts 0.5 s when there is an action): TRIP shown = reset trip; speedo data face = rotate order
//   BOOT  : day / night, only while no hub is heard (bench)
// The first turn or press after the cue has timed out only wakes the screen and re-shows the cue (BEHAVIOR.md 1 and 4).
// No hub on the bus (no 0x6A1 for 2 s): the knob still works on its own, like the demo.
// CAN: knob I2C connector, IO38 -> CAN board CTX, IO39 -> CAN board CRX (docs/bench/POC-WIRING.md).
// Needs: ESP32 Arduino core 3.x, LovyanGFX. Tools: ESP32S3 Dev Module, PSRAM OPI, USB CDC On Boot Enabled.
#include <LovyanGFX.hpp>
#include "knob_art.h"
#include "can_bus.h"
#include "cluster_frames.h"

// ---------------- settings ----------------
#define CAN_TX_PIN 38
#define CAN_RX_PIN 39
#define REVERSE_ROTATION false        // set true if turning clockwise moves the wrong way
#define SLEEP_MS CUE_TIMEOUT_MS       // knob sleep = red-box timeout (cluster_frames.h), restarted by every input
#define WAKE_STOP STOP_TEMP           // after sleep the knob wakes on the temp gauge, showing its active face
#define PEAK_BRIGHTNESS 255           // knob_peak_brightness
static const uint8_t SELECT_ORDER[] = {STOP_TEMP, STOP_FUEL, STOP_SPEEDO, STOP_TACH, STOP_ODO};
// -------------------------------------------

static const int PIN_ENC_A = 45, PIN_ENC_B = 42, PIN_BTN = 41, PIN_BL = 46;
static const int PIN_BOOT_BTN = 0;
static const int PIN_PWR1 = 1, PIN_PWR2 = 2, PIN_PWR_LED = 40;
static const int W = 240, N_ORDER = sizeof(SELECT_ORDER);

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01 panel; lgfx::Bus_SPI bus;
 public:
  LGFX() {
    auto b = bus.config();
    b.spi_host = SPI2_HOST; b.freq_write = 80000000; b.freq_read = 20000000; b.spi_3wire = true;
    b.pin_sclk = 10; b.pin_mosi = 11; b.pin_miso = -1; b.pin_dc = 3;
    bus.config(b); panel.setBus(&bus);
    auto p = panel.config();
    p.pin_cs = 9; p.pin_rst = 14; p.memory_width = W; p.memory_height = W; p.panel_width = W; p.panel_height = W;
    p.invert = true; p.readable = false; p.bus_shared = false;
    panel.config(p); setPanel(&panel);
  }
};
LGFX gfx;
LGFX_Sprite canvas(&gfx), canFace(&gfx);

// ---- faces per stop: [0 = default, 1 = alternate]; ODO stop uses ODO / TRIP / CAN face
struct Img { const uint8_t *d; uint32_t n; LGFX_Sprite *s; };
#define IMG(x) { x, sizeof(x), nullptr }
Img faces[STOP_COUNT][2] = {
  { IMG(img_temp), IMG(img_temp_oil) }, { IMG(img_fuel), IMG(img_fuel_e85) }, { IMG(img_tach), IMG(img_tach_boost) },
  { IMG(img_odo), IMG(img_trip) },      { IMG(img_speedo), IMG(img_speedo_data) } };
Img facesNight[STOP_COUNT][2] = {
  { IMG(img_temp_night), IMG(img_temp_oil_night) }, { IMG(img_fuel_night), IMG(img_fuel_e85_night) },
  { IMG(img_tach_night), IMG(img_tach_boost_night) }, { IMG(img_odo), IMG(img_trip) },   // ODO/TRIP is orange in both
  { IMG(img_speedo_night), IMG(img_speedo_data_night) } };
Img tripZero = IMG(img_trip_zero);

// ---- state (mirrors the hub's 0x6A1 when the hub is on the bus)
static ClusterState hub; static ClusterDist dist;
static bool localNight = false; static uint8_t localMode = 0; static bool localTripReset = false;
static int idx = 0;                                  // position in SELECT_ORDER
static uint8_t seq = 0; static uint32_t ownEventMs = 0;
static uint32_t lastInputMs = 0; static bool asleep = false;
static uint32_t rxWindow = 0, rxRate = 0;            // frames per second the knob hears

static uint8_t stopAt(int i) { return SELECT_ORDER[(i + N_ORDER) % N_ORDER]; }
static bool alive() { return hubAlive(hub, millis()); }
static uint8_t mode() { return alive() && millis() - ownEventMs > 400 ? hub.mode : localMode; }
static bool night() { return alive() ? (hub.light & LIGHT_NIGHT) : localNight; }
static bool altOf(uint8_t st) {
  uint8_t m = mode();
  switch (st) {
    case STOP_TEMP: return m & MODE_TEMP_OIL; case STOP_FUEL: return m & MODE_FUEL_ETH;
    case STOP_TACH: return m & MODE_TACH_BOOST; case STOP_SPEEDO: return m & MODE_SPEEDO_ALT;
    default: return m & MODE_TRIP;
  }
}
static bool canCheck() { return mode() & MODE_CAN_CHECK; }

LGFX_Sprite *load(Img &im) {
  LGFX_Sprite *s = new LGFX_Sprite(&gfx); s->setPsram(true); s->setColorDepth(16); s->createSprite(W, W);
  s->fillScreen(TFT_BLACK); s->drawJpg(im.d, im.n, 0, 0); im.s = s; return s;
}

// CAN CHECK face: what this knob hears, drawn in the ODO orange
void drawCanFace() {
  const uint32_t ORANGE = gfx.color888(255, 89, 0), DIM = gfx.color888(150, 60, 10);
  canFace.fillScreen(TFT_BLACK);
  canFace.setTextDatum(textdatum_t::middle_center);
  canFace.setTextColor(ORANGE); canFace.setFont(&fonts::FreeSansBold12pt7b); canFace.drawString("CAN CHECK", 120, 52);
  twai_status_info_t s; canStatus(s);
  canFace.setFont(&fonts::FreeSans9pt7b);
  char b[40];
  canFace.setTextColor(s.state == TWAI_STATE_RUNNING ? ORANGE : TFT_RED);
  snprintf(b, sizeof b, "bus %s", canStateName(s.state)); canFace.drawString(b, 120, 90);
  canFace.setTextColor(ORANGE);
  snprintf(b, sizeof b, "%lu frames/s", (unsigned long)rxRate); canFace.drawString(b, 120, 115);
  snprintf(b, sizeof b, "hub %s", alive() ? "OK" : "not heard"); canFace.drawString(b, 120, 140);
  canFace.setTextColor(DIM);
  snprintf(b, sizeof b, "err tx %lu rx %lu", (unsigned long)s.tx_error_counter, (unsigned long)s.rx_error_counter);
  canFace.drawString(b, 120, 168);
  canFace.drawString("5\" shows the full list", 120, 192);
}

LGFX_Sprite *face(uint8_t st) {
  if (st == STOP_ODO && canCheck()) return &canFace;
  bool a = altOf(st);
  if (st == STOP_ODO && a && (alive() ? (dist.seen && dist.trip01 == 0) : localTripReset)) return tripZero.s;
  return (night() ? facesNight : faces)[st][a ? 1 : 0].s;
}
void show(LGFX_Sprite *s) { s->pushSprite(0, 0); }

// slide: dx/dy = direction the old image leaves (-1/+1)
void encPoll();
void slide(LGFX_Sprite *from, LGFX_Sprite *to, int dx, int dy) {
  const int STEPS = 10;
  for (int i = 1; i <= STEPS; i++) {
    float t = (float)i / STEPS; t = t * t * (3 - 2 * t);
    int o = (int)(t * W);
    canvas.fillScreen(TFT_BLACK);
    from->pushSprite(&canvas, dx * o, dy * o);
    to->pushSprite(&canvas, dx * o - dx * W, dy * o - dy * W);
    canvas.pushSprite(0, 0); encPoll();
  }
  show(to);
}

// ---- encoder (Elecrow's quadrature table: 4 quarter-steps per detent)
static const int8_t QT[16] = {0,-1,1,0, 1,0,0,-1, -1,0,0,1, 0,1,-1,0};
// Polled, as in the demo that worked on the bench. The interrupt version (a09e38f, 91be4ba) counted contact bounce:
// lost and extra steps (2026-11-29). slide() also polls between frames so a turn during the animation isn't lost.
static uint8_t encLast = 0; static int8_t encQ = 0; static int encSteps = 0;
void encPoll() {
  uint8_t s = (digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B);
  encQ += QT[(encLast << 2) | s]; encLast = s;
  if (encQ >= 4) { encQ = 0; encSteps++; } else if (encQ <= -4) { encQ = 0; encSteps--; }
}
static void encFlush() { encSteps = 0; }
int readEncoder() {                                  // one detent per call; extra detents wait for the next loop
  encPoll(); int r = 0;
  if (encSteps > 0) { encSteps--; r = 1; } else if (encSteps < 0) { encSteps++; r = -1; }
  return r;
}

void sendEvent(uint8_t ev, uint8_t st) {
  uint8_t d[8] = {ev, st, ++seq, 0, 0, 0, 0, 0};
  canSend(ID_KNOB, d);
  if (ev != EV_SELECT) ownEventMs = millis();   // only a tap or hold changes faces; a turn keeps showing the hub's state
}
static void applyLocal(uint8_t ev, uint8_t st) {     // what the hub would do; used while no hub is heard
  if (ev == EV_TAP) {
    if (st == STOP_ODO) {
      uint8_t r = (localMode & MODE_CAN_CHECK) ? 0 : (localMode & MODE_TRIP) ? 2 : 1;
      localMode &= ~(MODE_TRIP | MODE_CAN_CHECK); localMode |= r == 1 ? MODE_TRIP : r == 2 ? MODE_CAN_CHECK : 0;
    } else localMode ^= st == STOP_TEMP ? MODE_TEMP_OIL : st == STOP_FUEL ? MODE_FUEL_ETH : st == STOP_TACH ? MODE_TACH_BOOST : MODE_SPEEDO_ALT;
  }
  if (ev == EV_HOLD && st == STOP_ODO && (localMode & MODE_TRIP)) localTripReset = true;
}
bool hasHoldAction(uint8_t st) { return (st == STOP_ODO && altOf(st) && !canCheck()) || (st == STOP_SPEEDO && altOf(st)); }

void backlight(uint8_t v) { ledcWrite(PIN_BL, v); }
uint8_t targetBrightness() {
  uint32_t b = alive() ? hub.brightness : 255;
  if (alive() && (hub.light & LIGHT_SHUTDOWN)) b = 0;
  return (uint8_t)(b * PEAK_BRIGHTNESS / 255);
}

// returns true if this input should act; false = it only woke the knob (first input after sleep is swallowed)
bool wakeGate(uint32_t now) {
  lastInputMs = now;
  if (!asleep) return true;
  asleep = false;
  for (int i = 0; i < N_ORDER; i++) if (SELECT_ORDER[i] == WAKE_STOP) idx = i;
  show(face(stopAt(idx))); backlight(targetBrightness());   // draw first, then light: no flash of the old gauge
  sendEvent(EV_SELECT, stopAt(idx));                         // the cluster screens box the temp gauge
  encFlush();                                                // the rest of a wake turn doesn't move off temp
  return false;
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_PWR_LED, OUTPUT); digitalWrite(PIN_PWR_LED, LOW);
  pinMode(PIN_PWR1, OUTPUT); pinMode(PIN_PWR2, OUTPUT); digitalWrite(PIN_PWR1, HIGH); digitalWrite(PIN_PWR2, HIGH);
  pinMode(PIN_ENC_A, INPUT); pinMode(PIN_ENC_B, INPUT); pinMode(PIN_BTN, INPUT_PULLUP);
  ledcAttach(PIN_BL, 5000, 8); backlight(0);
  gfx.init(); gfx.fillScreen(TFT_BLACK);
  canvas.setPsram(true); canvas.setColorDepth(16); canvas.createSprite(W, W);
  canFace.setPsram(true); canFace.setColorDepth(16); canFace.createSprite(W, W);
  for (int g = 0; g < STOP_COUNT; g++) { load(faces[g][0]); load(faces[g][1]); }
  for (int g = 0; g < STOP_COUNT; g++) {
    if (g == STOP_ODO) { facesNight[g][0].s = faces[g][0].s; facesNight[g][1].s = faces[g][1].s; continue; }
    load(facesNight[g][0]); load(facesNight[g][1]);
  }
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  load(tripZero);
  bool ok = canBegin(CAN_TX_PIN, CAN_RX_PIN);
  encLast = (digitalRead(PIN_ENC_A) << 1) | digitalRead(PIN_ENC_B);
  drawCanFace();
  show(face(stopAt(idx))); backlight(targetBrightness());
  lastInputMs = millis();
  Serial.printf("knob ready: CAN %s, PSRAM %s\n", ok ? "up" : "FAILED", psramFound() ? "ok" : "MISSING (Tools > PSRAM > OPI PSRAM)");
}

uint32_t pressAt = 0; bool pressed = false, holdDone = false, pressActs = true;
void loop() {
  canPoll();
  const uint32_t now = millis();
  // ---- CAN in
  twai_message_t m; bool redraw = false;
  uint8_t prevMode = mode(); bool prevNight = night(); bool prevAlive = alive(); uint32_t prevTrip = dist.trip01;
  while (canRead(m)) {
    rxWindow++;
    if (m.extd || m.data_length_code < 6) continue;
    if (m.identifier == ID_STATE) decodeState(m.data, now, hub);
    else if (m.identifier == ID_DIST && m.data_length_code == 8) decodeDist(m.data, now, dist);
  }
  // hub lost: keep its last palette, not day (bus errors flipped screens white, 2026-11-29)
  if (alive()) { localNight = hub.light & LIGHT_NIGHT; if (millis() - ownEventMs > 400) localMode = hub.mode; }   // and its faces
  static bool aliveLogged = false;   // the 2 s timeout expires between loops, so compare against the last logged state
  if (alive() != aliveLogged) { aliveLogged = alive(); Serial.printf("knob: hub %s\n", alive() ? "heard again" : "LOST (no 0x6A1 for 2 s) -> holding last state"); }
  if (alive() && prevAlive && night() != prevNight) Serial.printf("knob: hub says %s\n", night() ? "night" : "day");
  if (mode() != prevMode || night() != prevNight || alive() != prevAlive || (dist.trip01 == 0) != (prevTrip == 0)) redraw = true;

  static uint32_t tSec = 0;
  if (now - tSec >= 1000) {
    rxRate = rxWindow * 1000 / (now - tSec); rxWindow = 0; tSec = now; canService();
    if (stopAt(idx) == STOP_ODO && canCheck()) redraw = true;      // refresh the CAN face once a second
    twai_status_info_t s; canStatus(s);
    Serial.printf("knob: stop %d  CAN %s %lu/s  hub %s  mode 0x%02X  night %d\n", stopAt(idx), canStateName(s.state),
                  (unsigned long)rxRate, alive() ? "ok" : "none", mode(), night());
  }

  // ---- BOOT: day/night (bench, no hub only)
  static bool bootWas = false; static uint32_t bootAt = 0;
  bool boot = digitalRead(PIN_BOOT_BTN) == LOW;
  if (boot && !bootWas && now - bootAt > 200 && !alive()) { bootAt = now; localNight = !localNight; redraw = true; }
  bootWas = boot;

  // ---- brightness / sleep
  static uint8_t blNow = 255;
  uint8_t want = asleep ? 0 : targetBrightness();
  if (!asleep && now - lastInputMs > SLEEP_MS) { asleep = true; want = 0; }
  if (want != blNow) { blNow = want; backlight(want); }

  // ---- turn
  // ignore the encoder while the button is down and 150 ms after release: pressing the shaft can rock it a detent
  static uint32_t relAt = 0;
  int step = readEncoder();
  if (pressed || now - relAt < 150) { if (step) encFlush(); step = 0; }
  if (step) {
    if (REVERSE_ROTATION) step = -step;
    if (wakeGate(now)) {
      int nxt = (idx + step + N_ORDER) % N_ORDER;
      if (stopAt(nxt) == STOP_ODO && canCheck()) drawCanFace();
      sendEvent(EV_SELECT, stopAt(nxt)); lastInputMs = millis();   // send first: the screens cue during the slide
      slide(face(stopAt(idx)), face(stopAt(nxt)), -step, 0);
      idx = nxt;
    }
    redraw = false;
  }

  // ---- press: tap / hold
  bool down = digitalRead(PIN_BTN) == LOW;
  if (down && !pressed) { pressed = true; pressAt = now; holdDone = false; pressActs = wakeGate(now); delay(20); }
  if (down && pressed && pressActs && !holdDone && now - pressAt >= 2000) {
    holdDone = true; uint8_t st = stopAt(idx);
    if (hasHoldAction(st)) {
      gfx.invertDisplay(true); delay(500); gfx.invertDisplay(false);    // LovyanGFX XORs with invert = true
      sendEvent(EV_HOLD, st); if (!alive()) applyLocal(EV_HOLD, st);
      lastInputMs = millis(); redraw = true;
    }
  }
  if (!down && pressed) {
    pressed = false; relAt = millis(); delay(20);
    if (pressActs && !holdDone && now - pressAt >= 30) {
      uint8_t st = stopAt(idx); LGFX_Sprite *from = face(st);
      bool wasAlt = altOf(st);
      localMode = mode(); applyLocal(EV_TAP, st);                    // optimistic; the hub's next 0x6A1 confirms it
      sendEvent(EV_TAP, st); lastInputMs = millis();
      if (st == STOP_ODO && canCheck()) drawCanFace();
      slide(from, face(st), 0, (st == STOP_ODO ? true : !wasAlt) ? -1 : 1);
    }
    redraw = false;
  }

  if (redraw && !asleep) {
    if (stopAt(idx) == STOP_ODO && canCheck()) drawCanFace();
    show(face(stopAt(idx)));
  }
}
