// Neon temp + fuel gauges for the Waveshare ESP32-S3-Touch-LCD-5 (800x480 RGB panel, CH422G expander, GT911 touch,
// onboard CAN transceiver), 2026-11-29.
//   Gauges : temp (coolant, or oil when the hub sets 0x6A1 bit 0) and fuel (level, or ethanol with its E% readout when
//            bit 1 is set). Needles from Haltech 0x3E0 / 0x3E1 / 0x3E2. Night palette, selection cue rings and the
//            low-fuel / check-engine lamps from the hub (0x6A1, 0x6A3). No Haltech data for 2 s: needles sweep slowly (demo).
//   CAN CHECK view: a live list of every CAN ID heard (rate, age, data) plus controller error counters. Turn it on
//            with the knob (ODO/TRIP stop, tap until CAN CHECK; hub sets 0x6A1 bit 5) or, on the bench, hold a finger
//            on the screen for 2 s (again to leave). BOOT can't be used: GPIO0 is an LCD data line on this board.
//   Touch, short tap: day / night, only while no hub is heard (bench).
// Not done yet on this screen: alert flashing (0x6A3 bytes 0-1). Backlight is on/off only (DISP on the CH422G), so
// brightness and the dimmer can't dim it; the shutdown fade switches it off at the end of the fade.
// Tools: ESP32S3 Dev Module, Flash 16MB (or 8MB to match your board), PSRAM OPI, USB CDC On Boot Enabled,
//        Partition Scheme: the default is fine (the sketch is about 0.95 MB).
// Needs: ESP32 Arduino core 3.x, LovyanGFX (used only to draw text for the CAN CHECK view).
#include <Arduino.h>
#include <Wire.h>
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include <LovyanGFX.hpp>
#include "five_art.h"
#include "needle_render.h"      // copies of firmware/gauge/*.h (tools/sync_shared.sh)
#include "can_bus.h"
#include "cluster_frames.h"
#include "haltech_can.h"

// ---------------- settings ----------------
#define CAN_TX_PIN 15
#define CAN_RX_PIN 16
#define PCLK_HZ 16000000          // Waveshare's value for this panel (ESP32_Display_Panel board file)
#define FPS_LOCK 30
// Needle scales (placeholders until the owner picks them): linear between the C and H ticks.
#define COOLANT_C_F 100.0f
#define COOLANT_H_F 260.0f
#define OILTEMP_C_F 100.0f
#define OILTEMP_H_F 320.0f
#define TANK_L 47.3f              // 1999 Neon: 12.5 US gal (check against your tank); E..F = 0..TANK_L
#define NEEDLE_SMOOTH 0.15f       // per frame; CAN data arrives at 5 Hz
#define DATA_STALE_MS 2000
#define CUE_MAX_PX 8
#define CUE_MIN_PX 4
#define CUE_PULSE_MS 1000
#define FADE_MS 1000
#define MONITOR_REFRESH_MS 250
// -------------------------------------------

static const int W = 800, H = 480;
static const int I2C_SDA = 8, I2C_SCL = 9, TP_INT = 4;
static esp_lcd_panel_handle_t panel = nullptr;
static uint16_t *fb[2], *face;            // two panel frame buffers + the working face (all PSRAM)
static int back = 1;
static SemaphoreHandle_t frameDone;
static volatile uint32_t panelFrames = 0;
static nr::Renderer<800, 480, 2> Rt, Rf;  // temp and fuel needles
static nr::Art ndl[2][2], hubs[2];        // [gauge][night]
static bool full[2] = {true, true};

static HaltechData hd; static ClusterState hub; static ClusterAlerts al;
static bool localNight = false, localMonitor = false;

// ---------------- CH422G expander (I2C commands: 0x24 = mode, 0x38 = outputs IO0-7) ----------------
#define EXIO_TP_RST 0x02
#define EXIO_DISP   0x04
#define EXIO_LCD_RST 0x08
#define EXIO_SD_CS  0x10
static uint8_t exio = 0;
static void chWrite(uint8_t addr, uint8_t v) { Wire.beginTransmission(addr); Wire.write(v); Wire.endTransmission(); }
static void exioSet(uint8_t v) { exio = v; chWrite(0x38, v); }
static void backlightOn(bool on) { exioSet(on ? (exio | EXIO_DISP) : (exio & ~EXIO_DISP)); }

// ---------------- GT911 touch (one finger is enough) ----------------
static uint8_t gtAddr = 0;
static bool gtRead(uint16_t reg, uint8_t *b, int n) {
  Wire.beginTransmission(gtAddr); Wire.write(reg >> 8); Wire.write(reg & 0xFF);
  if (Wire.endTransmission() != 0) return false;
  return Wire.requestFrom((int)gtAddr, n) == n && Wire.readBytes(b, n) == (size_t)n;
}
static void gtWrite(uint16_t reg, uint8_t v) { Wire.beginTransmission(gtAddr); Wire.write(reg >> 8); Wire.write(reg & 0xFF); Wire.write(v); Wire.endTransmission(); }
static bool touched() {
  if (!gtAddr) return false;
  uint8_t st; if (!gtRead(0x814E, &st, 1)) return false;
  bool down = (st & 0x80) && (st & 0x0F);
  if (st & 0x80) gtWrite(0x814E, 0);
  static bool last = false; if (st & 0x80) last = down;
  return last;
}

// ---------------- panel ----------------
static bool IRAM_ATTR onFrameDone(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  BaseType_t woken = pdFALSE; panelFrames++; xSemaphoreGiveFromISR(frameDone, &woken); return woken == pdTRUE;
}
static void panelInit() {
  esp_lcd_rgb_panel_config_t c = {};
  c.clk_src = LCD_CLK_SRC_DEFAULT;
  c.timings.pclk_hz = PCLK_HZ; c.timings.h_res = W; c.timings.v_res = H;
  c.timings.hsync_pulse_width = 4; c.timings.hsync_back_porch = 8; c.timings.hsync_front_porch = 8;
  c.timings.vsync_pulse_width = 4; c.timings.vsync_back_porch = 8; c.timings.vsync_front_porch = 8;
  c.timings.flags.pclk_active_neg = 1;
  c.data_width = 16; c.bits_per_pixel = 16; c.num_fbs = 2; c.bounce_buffer_size_px = W * 10;
  c.hsync_gpio_num = 46; c.vsync_gpio_num = 3; c.de_gpio_num = 5; c.pclk_gpio_num = 7; c.disp_gpio_num = -1;
  const int d[16] = {14, 38, 18, 17, 10,  39, 0, 45, 48, 47, 21,  1, 2, 42, 41, 40};   // B3-B7, G2-G7, R3-R7 (wiki)
  for (int i = 0; i < 16; i++) c.data_gpio_nums[i] = d[i];
  c.flags.fb_in_psram = 1;
  ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&c, &panel));
  ESP_ERROR_CHECK(esp_lcd_panel_reset(panel)); ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
  void *f0, *f1; esp_lcd_rgb_panel_get_frame_buffer(panel, 2, &f0, &f1); fb[0] = (uint16_t *)f0; fb[1] = (uint16_t *)f1;
  frameDone = xSemaphoreCreateBinary();
  esp_lcd_rgb_panel_event_callbacks_t cbs = {}; cbs.on_frame_buf_complete = onFrameDone;
  esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, nullptr);
}
static void present(uint16_t *dst) {
  xSemaphoreTake(frameDone, 0);
  esp_lcd_panel_draw_bitmap(panel, 0, 0, W, H, dst);
  xSemaphoreTake(frameDone, pdMS_TO_TICKS(60));
  back ^= 1;
}

// ---------------- face building ----------------
static inline uint16_t c565(uint8_t r, uint8_t g, uint8_t b) { return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); }
static void decodeRegion(const uint16_t *r, size_t n, int x0, int w) {
  int x = 0, y = 0;
  for (size_t i = 0; i < n; i += 2) {
    uint16_t cnt = r[i], v = r[i + 1];
    while (cnt--) { face[y * W + x0 + x] = v; if (++x == w) { x = 0; y++; } }
  }
}
static void blendMask(const uint8_t *m, int w, int h, int x0, int y0, uint16_t col) {
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { uint8_t a = m[y * w + x];
    if (a) { uint16_t &p = face[(y0 + y) * W + x0 + x]; p = nr::blend565(p, col, a); } }
}
struct Shown { int8_t tempAlt = -1, fuelAlt = -1, night = -1, lowFuel = -1, cel = -1; int eth = -1; } shown;
#define RLE(a) a, sizeof(a) / 2
static void buildFaces(bool night, bool tempAlt, bool fuelAlt, bool lowFuel, bool cel, int ethPct) {
  if (shown.night != night || shown.tempAlt != tempAlt) {
    if (tempAlt) { if (night) decodeRegion(RLE(face_temp1_night), TEMP_X0, TEMP_W); else decodeRegion(RLE(face_temp1_day), TEMP_X0, TEMP_W); }
    else         { if (night) decodeRegion(RLE(face_temp0_night), TEMP_X0, TEMP_W); else decodeRegion(RLE(face_temp0_day), TEMP_X0, TEMP_W); }
    full[0] = full[1] = true;
  }
  if (shown.night != night || shown.fuelAlt != fuelAlt || shown.lowFuel != lowFuel || shown.cel != cel || (fuelAlt && shown.eth != ethPct)) {
    if (fuelAlt) { if (night) decodeRegion(RLE(face_fuel1_night), FUEL_X0, FUEL_W); else decodeRegion(RLE(face_fuel1_day), FUEL_X0, FUEL_W); }
    else         { if (night) decodeRegion(RLE(face_fuel0_night), FUEL_X0, FUEL_W); else decodeRegion(RLE(face_fuel0_day), FUEL_X0, FUEL_W); }
    const uint16_t lamp = c565(LAMP_RGB[0], LAMP_RGB[1], LAMP_RGB[2]);
    if (!fuelAlt && lowFuel) blendMask(lamp_fuel, LAMP_FUEL_W, LAMP_FUEL_H, FUEL_X0 + LAMP_FUEL_X, LAMP_FUEL_Y, lamp);
    if (cel) { if (fuelAlt) blendMask(lamp_cel_eth, LAMP_CEL_ETH_W, LAMP_CEL_ETH_H, FUEL_X0 + LAMP_CEL_ETH_X, LAMP_CEL_ETH_Y, lamp);
               else blendMask(lamp_cel, LAMP_CEL_W, LAMP_CEL_H, FUEL_X0 + LAMP_CEL_X, LAMP_CEL_Y, lamp); }
    if (fuelAlt) {                                              // E% readout inside the ring
      int p = ethPct < 0 ? 0 : ethPct > 100 ? 100 : ethPct; const uint32_t *o = eth_glyph_off[p];
      blendMask(eth_glyphs + o[0], o[1], o[2], FUEL_X0 + (int)lrintf(ETH_RING_X - o[1] / 2.0f), (int)lrintf(ETH_RING_Y - o[2] / 2.0f),
                night ? c565(250, 100, 20) : 0xFFFF);
    }
    full[0] = full[1] = true;
  }
  shown.night = night; shown.tempAlt = tempAlt; shown.fuelAlt = fuelAlt; shown.lowFuel = lowFuel; shown.cel = cel; shown.eth = ethPct;
}

// ---------------- selection cue: outline of this gauge's half of the overlay opening ----------------
static bool rrRow(float y, float x0, float y0, float x1, float y1, float r, int &a, int &b) {
  if (y < y0 || y >= y1) return false;
  float in = 0, dy = y < y0 + r ? y0 + r - y : y > y1 - r ? y - (y1 - r) : 0;
  if (dy > 0) in = r - sqrtf(fmaxf(0, r * r - dy * dy));
  a = (int)lrintf(x0 + in); b = (int)lrintf(x1 - in); return b > a;
}
static void cueBox(uint8_t st, float &x0, float &y0, float &x1, float &y1) {
  y0 = HOLE_Y0; y1 = HOLE_Y1;
  if (st == STOP_TEMP) { x0 = HOLE_X0; x1 = SPLIT_X - 2; } else { x0 = SPLIT_X + 2; x1 = HOLE_X1; }
}
static void cueDraw(uint16_t *dst, uint8_t st, int w, uint16_t col, bool restore) {   // restore: copy the face back
  float x0, y0, x1, y1; cueBox(st, x0, y0, x1, y1);
  for (int y = (int)y0; y < (int)ceilf(y1) && y < H; y++) {
    int oa, ob, ia, ib; float py = y + 0.5f;
    if (!rrRow(py, x0, y0, x1, y1, HOLE_R, oa, ob)) continue;
    bool inner = rrRow(py, x0 + w, y0 + w, x1 - w, y1 - w, fmaxf(HOLE_R - w, 0), ia, ib);
    if (oa < 0) oa = 0; if (ob > W) ob = W;
    uint16_t *r = dst + y * W; const uint16_t *f = face + y * W;
    auto span = [&](int a, int b) { if (b <= a) return; if (restore) memcpy(r + a, f + a, (b - a) * 2); else for (int x = a; x < b; x++) r[x] = col; };
    if (inner) { span(oa, ia); span(ib, ob); } else span(oa, ob);
  }
}

// ---------------- CAN CHECK view ----------------
struct IdStat { uint16_t id; uint32_t count, lastMs, winCount; float hz; uint8_t len, d[8]; };
static IdStat ids[48]; static int nIds = 0;
static void noteFrame(const twai_message_t &m, uint32_t now) {
  int i = 0; while (i < nIds && ids[i].id != m.identifier) i++;
  if (i == nIds) { if (nIds == 48) return; ids[nIds++] = {(uint16_t)m.identifier, 0, 0, 0, 0, 0, {0}};
    for (int j = nIds - 1; j > 0 && ids[j].id < ids[j - 1].id; j--) { IdStat t = ids[j]; ids[j] = ids[j - 1]; ids[j - 1] = t; i = j - 1; } }
  for (i = 0; i < nIds && ids[i].id != m.identifier; i++) {}
  IdStat &s = ids[i]; s.count++; s.winCount++; s.lastMs = now; s.len = m.data_length_code; memcpy(s.d, m.data, 8);
}
static const char *idName(uint16_t id) {
  switch (id) {
    case 0x360: return "Haltech RPM"; case 0x361: return "Haltech oil P"; case 0x368: return "Haltech lambda";
    case 0x370: return "Haltech speed"; case 0x372: return "Haltech battery"; case 0x3E0: return "Haltech temps";
    case 0x3E1: return "Haltech ethanol"; case 0x3E2: return "Haltech fuel"; case 0x3E4: return "Haltech flags";
    case 0x6F6: return "Haltech trip"; case ID_DIST: return "hub odo/trip"; case ID_STATE: return "hub state";
    case ID_KNOB: return "knob event"; case ID_ALERTS: return "hub alerts"; case ID_SETTINGS: return "hub settings";
  }
  return "";
}
static LGFX_Sprite mon;
static void drawMonitor(uint32_t now) {
  static uint32_t lastRate = 0;
  if (now - lastRate >= 1000) { float dt = (now - lastRate) / 1000.0f; for (int i = 0; i < nIds; i++) { ids[i].hz = ids[i].winCount / dt; ids[i].winCount = 0; } lastRate = now; }
  const bool night = hubAlive(hub, now) ? (hub.light & LIGHT_NIGHT) : localNight;
  const uint32_t fg = night ? mon.color888(250, 100, 20) : mon.color888(255, 255, 255), dim = night ? mon.color888(150, 60, 10) : mon.color888(150, 150, 150);
  const uint32_t bad = mon.color888(240, 5, 50);
  mon.fillScreen(0); mon.setFont(&fonts::FreeMonoBold9pt7b); mon.setTextDatum(textdatum_t::top_left);
  twai_status_info_t s; canStatus(s);
  char b[96]; int y = 14;
  mon.setTextColor(fg); mon.drawString("CAN CHECK  1 Mbit/s  (5\" node: GPIO15/16, onboard transceiver)", 16, y); y += 24;
  mon.setTextColor(s.state == TWAI_STATE_RUNNING ? fg : bad);
  snprintf(b, sizeof b, "bus %-10s  TEC %3lu  REC %3lu  bus err %lu  rx missed %lu  arb lost %lu  recoveries %lu", canStateName(s.state),
           (unsigned long)s.tx_error_counter, (unsigned long)s.rx_error_counter, (unsigned long)s.bus_error_count,
           (unsigned long)s.rx_missed_count, (unsigned long)s.arb_lost_count, (unsigned long)canStats.recoveries);
  mon.drawString(b, 16, y); y += 22;
  auto ageOf = [&](uint16_t id) -> int32_t { for (int i = 0; i < nIds; i++) if (ids[i].id == id) return now - ids[i].lastMs; return -1; };
  struct { const char *n; uint16_t id; } nodes[] = {{"Haltech", 0x360}, {"hub", ID_STATE}, {"knob", ID_KNOB}};
  int x = 16;
  for (auto &nd : nodes) {
    int32_t a = ageOf(nd.id); bool ok = a >= 0 && a < (nd.id == ID_KNOB ? 600000 : 1500);
    snprintf(b, sizeof b, "%s %s", nd.n, a < 0 ? "never heard" : ok ? "OK" : "silent"); mon.setTextColor(ok ? fg : bad);
    mon.drawString(b, x, y); x += 250;
  }
  y += 30;
  mon.setTextColor(dim); mon.drawString("ID     name              Hz    age ms    count  data", 16, y); y += 22;
  for (int i = 0; i < nIds && y < H - 22; i++) {
    IdStat &t = ids[i]; uint32_t age = now - t.lastMs;
    int n = snprintf(b, sizeof b, "0x%03X  %-16s %5.1f %8lu %8lu ", t.id, idName(t.id), t.hz, (unsigned long)(age > 99999999 ? 99999999 : age), (unsigned long)t.count);
    for (int k = 0; k < t.len && n < (int)sizeof b - 4; k++) n += snprintf(b + n, sizeof b - n, " %02X", t.d[k]);
    mon.setTextColor(age > 2000 ? dim : fg); mon.drawString(b, 16, y); y += 21;
  }
  if (!nIds) { mon.setTextColor(bad); mon.drawString("no frames received", 16, y); }
  mon.setTextColor(dim); mon.drawString(localMonitor ? "touch and hold 2 s to leave" : "knob: tap the ODO/TRIP stop to leave", 16, H - 22);
  // LovyanGFX sprites store RGB565 big-endian; the panel wants native order
  const uint16_t *src = (const uint16_t *)mon.getBuffer(); uint16_t *dst = fb[back];
  for (int i = 0; i < W * H; i++) dst[i] = __builtin_bswap16(src[i]);
  present(dst);
}

// ---------------- setup / loop ----------------
static float angleTemp(float f, bool oil) {
  float c = oil ? OILTEMP_C_F : COOLANT_C_F, h = oil ? OILTEMP_H_F : COOLANT_H_F, t = (f - c) / (h - c);
  t = t < 0 ? 0 : t > 1 ? 1 : t; return TEMP_ANGLE_C + t * (TEMP_ANGLE_H - TEMP_ANGLE_C);
}
static float angleFuel(float frac) { frac = frac < 0 ? 0 : frac > 1 ? 1 : frac; return FUEL_ANGLE_E + frac * (FUEL_ANGLE_F - FUEL_ANGLE_E); }

void setup() {
  Serial.begin(115200);
  Wire.begin(I2C_SDA, I2C_SCL, 400000);
  chWrite(0x24, 0x01);                                            // CH422G: IO0-7 as outputs
  pinMode(TP_INT, OUTPUT); digitalWrite(TP_INT, LOW);              // GT911 address 0x5D: INT low through reset
  exioSet(EXIO_SD_CS); delay(20);                                  // LCD + touch in reset, backlight off
  exioSet(EXIO_SD_CS | EXIO_LCD_RST | EXIO_TP_RST); delay(60);
  pinMode(TP_INT, INPUT);
  for (uint8_t a : {0x5D, 0x14}) { Wire.beginTransmission(a); if (Wire.endTransmission() == 0) { gtAddr = a; break; } }
  if (!psramFound()) Serial.println("PSRAM MISSING: set Tools > PSRAM > OPI PSRAM");
  face = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM); memset(face, 0, W * H * 2);
  panelInit(); memset(fb[0], 0, W * H * 2); memset(fb[1], 0, W * H * 2);
  mon.setPsram(true); mon.setColorDepth(16); mon.createSprite(W, H);
  ndl[0][0] = {needle_temp_day_rgb, needle_temp_day_a, NEEDLE_TEMP_W, NEEDLE_TEMP_H, NEEDLE_TEMP_PX, NEEDLE_TEMP_PY};
  ndl[0][1] = {needle_temp_night_rgb, needle_temp_night_a, NEEDLE_TEMP_W, NEEDLE_TEMP_H, NEEDLE_TEMP_PX, NEEDLE_TEMP_PY};
  ndl[1][0] = {needle_fuel_day_rgb, needle_fuel_day_a, NEEDLE_FUEL_W, NEEDLE_FUEL_H, NEEDLE_FUEL_PX, NEEDLE_FUEL_PY};
  ndl[1][1] = {needle_fuel_night_rgb, needle_fuel_night_a, NEEDLE_FUEL_W, NEEDLE_FUEL_H, NEEDLE_FUEL_PX, NEEDLE_FUEL_PY};
  hubs[0] = {hub_temp_rgb, hub_temp_a, HUB_TEMP_W, HUB_TEMP_W, 0, 0}; hubs[1] = {hub_fuel_rgb, hub_fuel_a, HUB_FUEL_W, HUB_FUEL_W, 0, 0};
  Rt.begin(TEMP_PIVOT_X, TEMP_PIVOT_Y, &hubs[0]); Rf.begin(FUEL_PIVOT_X, FUEL_PIVOT_Y, &hubs[1]);
  buildFaces(false, false, false, false, false, 0);
  bool ok = canBegin(CAN_TX_PIN, CAN_RX_PIN);
  backlightOn(true);
  Serial.printf("5in ready: CAN %s, touch %s\n", ok ? "up" : "FAILED", gtAddr ? (gtAddr == 0x5D ? "GT911 0x5D" : "GT911 0x14") : "not found");
}

void loop() {
  canPoll();
  static uint32_t nextUs = 0;
  const uint32_t period = 1000000UL / FPS_LOCK; uint32_t t0 = micros();
  if ((int32_t)(t0 - nextUs) < 0) delayMicroseconds(nextUs - t0);
  nextUs = ((int32_t)(micros() - nextUs) > (int32_t)period) ? micros() + period : nextUs + period;
  const uint32_t now = millis();

  twai_message_t m;
  while (canRead(m)) {
    if (m.extd || m.rtr) continue;
    noteFrame(m, now);
    if (m.data_length_code < 8 && m.identifier != ID_KNOB) continue;
    if (m.identifier == ID_STATE) decodeState(m.data, now, hub);
    else if (m.identifier == ID_ALERTS) decodeAlerts(m.data, now, al);
    else haltechDecode(m.identifier, m.data, m.data_length_code, now, hd);
  }
  const bool hubOn = hubAlive(hub, now);
  // hub lost: keep its last palette, not day (bus errors flipped screens white, 2026-11-29)
  if (hubOn) localNight = hub.light & LIGHT_NIGHT;
  static int8_t hubWas = -1;
  if (hubOn != hubWas) { if (hubWas >= 0) Serial.printf("5in: hub %s\n", hubOn ? "heard again" : "LOST (no 0x6A1 for 2 s) -> local day"); hubWas = hubOn; }

  // touch: tap = day/night (no hub), hold 2 s = CAN CHECK view on/off
  static bool tWas = false; static uint32_t tDown = 0; static bool tHeld = false; static uint32_t tPoll = 0;
  if (now - tPoll >= 30) {
    tPoll = now; bool t = touched();
    if (t && !tWas) { tDown = now; tHeld = false; }
    if (t && !tHeld && now - tDown >= 2000) { tHeld = true; localMonitor = !localMonitor; full[0] = full[1] = true; }
    if (!t && tWas && !tHeld && now - tDown < 600 && !hubOn) localNight = !localNight;
    tWas = t;
  }
  const bool night = hubOn ? (hub.light & LIGHT_NIGHT) : localNight;
  const bool monitor = localMonitor || (hubOn && (hub.mode & MODE_CAN_CHECK));

  // backlight: on/off only; off at the end of the shutdown fade
  static uint32_t offSince = 0; static bool blOn = true;
  bool wantOff = hubOn && ((hub.light & LIGHT_SHUTDOWN) || hub.brightness == 0);
  if (wantOff) { if (!offSince) offSince = now; } else offSince = 0;
  bool on = !(wantOff && now - offSince >= FADE_MS);
  if (on != blOn) { blOn = on; backlightOn(on); }

  static uint32_t tStat = 0, frames = 0;
  if (now - tStat >= 1000) {
    canService(); twai_status_info_t s; canStatus(s);
    Serial.printf("5in: fps %lu  CAN %s rx %lu TEC %lu REC %lu  hub %s  coolant %.0fF fuel %.1fL eth %.0f%%  %s%s\n",
                  (unsigned long)frames, canStateName(s.state), (unsigned long)canStats.rx, (unsigned long)s.tx_error_counter,
                  (unsigned long)s.rx_error_counter, hubOn ? "ok" : "none", cToF(hd.coolantC), hd.fuelLiters, hd.ethanolPct,
                  night ? "night" : "day", monitor ? "  [CAN CHECK]" : "");
    frames = 0; tStat = now;
  }
  frames++;

  if (monitor) {
    static uint32_t lastMon = 0;
    if (now - lastMon >= MONITOR_REFRESH_MS) { lastMon = now; drawMonitor(now); full[0] = full[1] = true; }
    return;
  }

  // values -> angles (demo sweep when the Haltech is silent)
  const bool tempAlt = hub.seen && (hub.mode & MODE_TEMP_OIL), fuelAlt = hub.seen && (hub.mode & MODE_FUEL_ETH);   // held through dropouts
  float aT, aF; const bool demo = !hd.lastTempMs || now - hd.lastTempMs > DATA_STALE_MS;
  if (demo) { float ph = 0.5f - 0.5f * cosf(now / 4000.0f); aT = TEMP_ANGLE_C + ph * (TEMP_ANGLE_H - TEMP_ANGLE_C); aF = FUEL_ANGLE_E + ph * (FUEL_ANGLE_F - FUEL_ANGLE_E); }
  else {
    aT = angleTemp(cToF(tempAlt ? hd.oilTempC : hd.coolantC), tempAlt);
    aF = fuelAlt ? angleFuel(hd.ethanolPct / 100.0f) : angleFuel(hd.fuelLiters / TANK_L);
  }
  static float sT = TEMP_ANGLE_C, sF = FUEL_ANGLE_E;
  sT += (aT - sT) * NEEDLE_SMOOTH; sF += (aF - sF) * NEEDLE_SMOOTH;

  buildFaces(night, tempAlt, fuelAlt, hubOn && now - al.lastMs < 2000 && al.lowFuel, hubOn && now - al.lastMs < 2000 && al.cel,
             (int)lrintf(hd.ethanolPct));

  uint16_t *dst = fb[back];
  static uint8_t cueDrawn[2] = {STOP_NONE, STOP_NONE};
  if (full[back]) {
    memcpy(dst, face, W * H * 2); full[back] = false;
    for (int y = 0; y < H; y++) { Rt.dirty[back][y] = {0, 0}; Rf.dirty[back][y] = {0, 0}; }
  } else {
    Rt.restore(dst, face, back); Rf.restore(dst, face, back);
    if (cueDrawn[back] != STOP_NONE) cueDraw(dst, cueDrawn[back], CUE_MAX_PX + 1, 0, true);
  }
  cueDrawn[back] = STOP_NONE;
  Rt.draw(dst, ndl[0][night], sT, back); Rf.draw(dst, ndl[1][night], sF, back);
  if (hubOn && (hub.cue == STOP_TEMP || hub.cue == STOP_FUEL)) {
    static uint8_t seqSeen = 0; static uint32_t ph0 = 0;
    if (hub.cueSeq != seqSeen) { seqSeen = hub.cueSeq; ph0 = now; }
    float ph = (float)((now - ph0) % CUE_PULSE_MS) / CUE_PULSE_MS;
    int w = (int)lrintf(CUE_MIN_PX + (CUE_MAX_PX - CUE_MIN_PX) * fabsf(1.0f - 2.0f * ph));
    cueDraw(dst, hub.cue, w, night ? c565(240, 5, 50) : c565(232, 77, 61), false);
    cueDrawn[back] = hub.cue;
  }
  present(dst);
}
