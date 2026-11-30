// Neon cluster hub: ESP32-S3-DevKitC-1 N16R8 (2026-11-29). Owns all cluster state; screens and the knob follow it.
//   Reads:  Haltech broadcast (0x360 rpm ... 0x6F6 trip meter), knob events 0x6A2, park lamps (GPIO2),
//           dimmer (GPIO1 ADC), ignition (GPIO7, only if USE_IGNITION_SENSE).
//   Sends:  0x6A0 odometer/trip, 0x6A1 state, 0x6A3 alerts, 0x6A4 settings (docs/CAN-MAP.md).
//   Drives: buzzer (GPIO6), power-latch hold (GPIO21).
//   Saves:  faces, readout, data order, odometer, trip, last stop in NVS (2 s after a change and at key-off).
// Serial Monitor (115200): status once a second. Bench commands, one per line:
//   t<stop>  tap      (stops: 0 temp, 1 fuel, 2 tach, 3 odo, 4 speedo)   e.g. t3 = ODO -> TRIP -> CAN -> ODO
//   h<stop>  hold     e.g. h3 = reset trip (while TRIP is shown)
//   s<stop>  select   (shows the cue on that stop)
//   n        toggle night (overrides the park-lamp input until the next real change)
//   o<miles> set odometer, e.g. o123416
// Settings from config/cluster-config.md are built in below (reading the file at boot is not implemented yet).
#include <Arduino.h>
#include <Preferences.h>
#include "can_bus.h"
#include "cluster_frames.h"
#include "haltech_can.h"
#include "alerts.h"
#include "buzzer.h"
#include "dimmer.h"
#include "park_lamp.h"

// ---------------- settings ----------------
#define CAN_TX_PIN 4
#define CAN_RX_PIN 5
#define IGN_PIN 7
#define HOLD_PIN 21
#define USE_IGNITION_SENSE 0        // 0 on the bench (GPIO7 unwired = always on). 1 in the car with the power latch.
#define ODO_SEED_MILES 123416       // first boot only (no saved odometer yet)
#define SHUTDOWN_HOLD_MS 1500       // shutdown_hold_ms
#define SAVE_DELAY_MS 2000
#define TRIP_MAX_STEP_M 1000        // a Trip Meter 1 jump bigger than this (or negative) = ECU reset: re-seed, don't count
// 0x6A4 values (config/cluster-config.md)
static const uint8_t SETTINGS[8] = {255, 255, 255, 255, 20, 20, 10, 15};
// -------------------------------------------

static const float M_PER_01MI = 160.9344f;
static HaltechData hd;
static AlertState as; static AlertOutputs ao;
static ParkLamp lamp; static Dimmer dim;
static Preferences prefs;

static bool userAlt[4] = {false, false, false, false};   // temp oil, fuel ethanol, tach boost, speedo data
static uint8_t readout = 0;                             // 0 ODO, 1 TRIP, 2 CAN check (never saved)
static uint8_t dataOrder = 0, lastStop = STOP_TACH;
static double odoM = 0, tripM = 0;                      // metres
static int32_t lastTripRaw = 0; static bool tripSeeded = false;
static uint8_t cueStop = STOP_NONE, cueSeq = 0; static uint32_t cueUntil = 0;
static uint8_t brightness = 255; static bool nightOverride = false, nightOv = false;
static bool shutdown = false; static uint32_t shutdownAt = 0; static bool released = false;
static uint32_t dirtyAt = 0; static bool dirty = false;
static uint8_t lastKnobSeq = 0xFF; static uint32_t knobEvents = 0, lastKnobMs = 0;
static uint8_t alertSeq = 0, last6A1[8], last6A3[8];
static uint32_t bootMs = 0;

static void markDirty() { dirty = true; dirtyAt = millis(); }
static void save() {
  prefs.putBytes("alt", userAlt, 4); prefs.putUChar("readout", readout == 2 ? 0 : readout);
  prefs.putUChar("order", dataOrder); prefs.putUChar("stop", lastStop);
  prefs.putDouble("odo", odoM); prefs.putDouble("trip", tripM);
  dirty = false; Serial.println("state saved");
}
static void load() {
  prefs.begin("cluster", false);
  if (prefs.getBytesLength("alt") == 4) prefs.getBytes("alt", userAlt, 4);
  readout = prefs.getUChar("readout", 0); if (readout > 1) readout = 0;
  dataOrder = prefs.getUChar("order", 0) & 3; lastStop = prefs.getUChar("stop", STOP_TACH);
  odoM = prefs.getDouble("odo", ODO_SEED_MILES * 10.0 * M_PER_01MI); tripM = prefs.getDouble("trip", 0);
}

static int gaugeOfStop(uint8_t st) {   // AlertGauge for a stop, -1 for ODO
  return st == STOP_TEMP ? G_TEMP : st == STOP_FUEL ? G_FUEL : st == STOP_TACH ? G_TACH : st == STOP_SPEEDO ? G_SPEEDO : -1;
}
static int altIdx(uint8_t st) { return st == STOP_TEMP ? 0 : st == STOP_FUEL ? 1 : st == STOP_TACH ? 2 : st == STOP_SPEEDO ? 3 : -1; }

static void cue(uint8_t st, uint32_t ms) { if (cueStop != st) cueSeq++; cueStop = st; cueUntil = millis() + ms; }

static void applyKnob(uint8_t ev, uint8_t st) {
  if (st >= STOP_COUNT) return;
  knobEvents++; lastKnobMs = millis();
  if (ev == EV_SELECT) { cue(st, CUE_TIMEOUT_MS); if (st != lastStop) { lastStop = st; markDirty(); } return; }
  int g = gaugeOfStop(st);
  bool locked = ALERT_LOCK_KEYPAD && g >= 0 && ao.flashing[g];
  if (ev == EV_TAP && !locked) {
    if (st == STOP_ODO) readout = (readout + 1) % 3;
    else userAlt[altIdx(st)] = !userAlt[altIdx(st)];
    markDirty();
  }
  if (ev == EV_HOLD && !locked) {
    if (st == STOP_ODO && readout == 1) { tripM = 0; markDirty(); Serial.println("trip reset"); }
    if (st == STOP_SPEEDO && userAlt[3]) { dataOrder = (dataOrder + 1) & 3; markDirty(); }
  }
  lastStop = st; cue(st, CUE_TIMEOUT_MS);
  Serial.printf("knob %s stop %d -> readout %d alt %d%d%d%d\n", ev == EV_TAP ? "tap" : "hold", st, readout,
                userAlt[0], userAlt[1], userAlt[2], userAlt[3]);
}

static void build6A1(uint8_t d[8]) {
  bool tempOil = userAlt[0], speedoAlt = userAlt[3];
  if (ao.face[G_TEMP] == FACE_TEMP_OIL) tempOil = true;           // alert forces a face (not saved)
  if (ao.face[G_TEMP] == FACE_TEMP_COOLANT) tempOil = false;
  if (ao.face[G_SPEEDO] == FACE_SPEEDO_DATA) speedoAlt = true;
  bool night = nightOverride ? nightOv : lamp.night;
  d[0] = (tempOil ? MODE_TEMP_OIL : 0) | (userAlt[1] ? MODE_FUEL_ETH : 0) | (userAlt[2] ? MODE_TACH_BOOST : 0) |
         (speedoAlt ? MODE_SPEEDO_ALT : 0) | (readout == 1 ? MODE_TRIP : 0) | (readout == 2 ? MODE_CAN_CHECK : 0);
  d[1] = shutdown ? 0 : brightness;
  d[2] = (night ? LIGHT_NIGHT : 0) | (shutdown ? LIGHT_SHUTDOWN : 0) | (millis() - bootMs < 1500 ? LIGHT_START : 0);
  d[3] = dataOrder; d[4] = cueStop; d[5] = cueSeq; d[6] = d[7] = 0;
}
static void put32(uint8_t *d, uint32_t v) { d[0] = v >> 24; d[1] = v >> 16; d[2] = v >> 8; d[3] = v; }

static void serialCommands() {
  static char buf[24]; static int n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { if (n < 23) buf[n++] = c; continue; }
    buf[n] = 0; if (!n) continue; n = 0;
    long v = atol(buf + 1);
    switch (buf[0]) {
      case 't': applyKnob(EV_TAP, v); break;
      case 'h': applyKnob(EV_HOLD, v); break;
      case 's': applyKnob(EV_SELECT, v); break;
      case 'n': nightOverride = true; nightOv = !(nightOv); Serial.printf("night override %d\n", nightOv); break;
      case 'o': if (v > 0) { odoM = v * 10.0 * M_PER_01MI; markDirty(); } break;
      default: Serial.println("commands: t<stop> h<stop> s<stop> n o<miles>");
    }
  }
}

void setup() {
  pinMode(HOLD_PIN, OUTPUT); digitalWrite(HOLD_PIN, HIGH);        // keep the power latch on
  Serial.begin(115200);
  pinMode(PARK_LAMP_PIN, INPUT_PULLUP);                           // external 10k pull-up too; switch/opto pulls low
  pinMode(IGN_PIN, INPUT_PULLUP);
  analogReadResolution(12);
  buzzerBegin();
  load();
  bootMs = millis();
  bool ok = canBegin(CAN_TX_PIN, CAN_RX_PIN);
  Serial.printf("hub ready: CAN %s, odo %.1f mi, trip %.1f mi\n", ok ? "up" : "FAILED", odoM / M_PER_01MI / 10, tripM / M_PER_01MI / 10);
}

void loop() {
  canPoll();
  const uint32_t now = millis();
  twai_message_t m;
  while (canRead(m)) {
    if (m.extd || m.rtr) continue;
    if (m.identifier == ID_KNOB && m.data_length_code >= 3) {
      if (m.data[2] != lastKnobSeq) { lastKnobSeq = m.data[2]; applyKnob(m.data[0], m.data[1]); }
      continue;
    }
    haltechDecode(m.identifier, m.data, m.data_length_code, now, hd);
    if (m.identifier == 0x6F6) {                                  // odometer + trip from Trip Meter 1 deltas
      if (!tripSeeded) { lastTripRaw = hd.tripM; tripSeeded = true; }
      int32_t dm = hd.tripM - lastTripRaw; lastTripRaw = hd.tripM;
      if (dm > 0 && dm <= TRIP_MAX_STEP_M) { odoM += dm; tripM += dm; if (tripM >= 99999.5 * M_PER_01MI) tripM = 0; dirty = true; }
    }
  }
  serialCommands();

  // inputs, sampled at ~50 Hz
  static uint32_t lastIn = 0;
  if (now - lastIn >= 20) {
    lastIn = now;
    if (lamp.update(digitalRead(PARK_LAMP_PIN) == LOW, now)) {
      nightOverride = false; Serial.printf("park-lamp input (GPIO%d) -> %s\n", PARK_LAMP_PIN, lamp.night ? "night" : "day");
    }
    float v = (now - hd.lastVoltsMs < 2000) ? hd.volts : 13.8f;
    brightness = dim.update(analogReadMilliVolts(DIM_PIN), v, nightOverride ? nightOv : lamp.night);
  }

  // alerts + buzzer
  AlertInputs in = {};
  in.rpm = hd.rpm; in.coolantF = cToF(hd.coolantC); in.oilTempF = cToF(hd.oilTempC); in.volts = hd.volts;
  in.afr = hd.lambda * 14.7f; in.oilPsi = hd.oilKpa * 0.145038f;
  in.lastRpmMs = hd.lastRpmMs; in.lastTempMs = hd.lastTempMs; in.lastVoltsMs = hd.lastVoltsMs; in.lastAfrMs = hd.lastAfrMs;
  in.lastOilPMs = hd.lastOilPMs; in.decelCut = hd.decelCut; in.cel = hd.cel; in.fuelRaw = hd.fuelRaw; in.lastFuelMs = hd.lastFuelMs;
  if (hd.lastRpmMs == 0) in.lastRpmMs = now - 100000;            // nothing received yet: everything is stale
  if (hd.lastTempMs == 0) in.lastTempMs = now - 100000;
  if (hd.lastVoltsMs == 0) in.lastVoltsMs = now - 100000;
  if (hd.lastAfrMs == 0) in.lastAfrMs = now - 100000;
  if (hd.lastOilPMs == 0) in.lastOilPMs = now - 100000;
  if (hd.lastFuelMs == 0) in.lastFuelMs = now - 100000;
  alertsUpdate(now, in, as, ao);
  buzzerApply(ao.buzzHz, shutdown ? 0 : ao.buzzDutyPct);

  // cue timeout
  if (cueStop != STOP_NONE && (int32_t)(now - cueUntil) >= 0) { cueStop = STOP_NONE; cueSeq++; }

  // key-off (BEHAVIOR.md section 7)
#if USE_IGNITION_SENSE
  static bool ignOn = true; static uint32_t ignChange = 0; bool raw = digitalRead(IGN_PIN) == LOW;
  if (raw != ignOn) { if (!ignChange) ignChange = now; if (now - ignChange >= 100) { ignOn = raw; ignChange = 0;
      if (!ignOn) { shutdown = true; shutdownAt = now; save(); Serial.println("key-off: fading"); }
      else if (shutdown && !released) { shutdown = false; Serial.println("key-on again during fade"); } } }
  else ignChange = 0;
  if (shutdown && !released && now - shutdownAt >= SHUTDOWN_HOLD_MS) { save(); released = true; digitalWrite(HOLD_PIN, LOW); }
#endif

  // frames
  uint8_t d[8];
  static uint32_t t6A0 = 0, t6A1 = 0, t6A3 = 0, t6A4 = 0;
  build6A1(d);
  if (now - t6A1 >= 100 || memcmp(d, last6A1, 8)) { canSend(ID_STATE, d); memcpy(last6A1, d, 8); t6A1 = now; }
  alertsFrame(ao, alertSeq, d); d[4] = 0;
  bool changed = memcmp(d, last6A3, 8) != 0;
  if (now - t6A3 >= 100 || changed) { memcpy(last6A3, d, 8); d[4] = ++alertSeq; canSend(ID_ALERTS, d); t6A3 = now; }
  if (now - t6A0 >= 100) {
    put32(d, (uint32_t)(odoM / M_PER_01MI)); put32(d + 4, (uint32_t)(tripM / M_PER_01MI)); canSend(ID_DIST, d); t6A0 = now;
  }
  if (now - t6A4 >= 1000) { canSend(ID_SETTINGS, SETTINGS); t6A4 = now; }

  if (dirty && now - dirtyAt >= SAVE_DELAY_MS && !shutdown) {
    static uint32_t lastSave = 0;                                  // distance alone: at most once a minute
    if (now - lastSave >= 60000 || dirtyAt) { save(); lastSave = now; dirtyAt = 0; }
  }

  static uint32_t tStat = 0;
  if (now - tStat >= 1000) {
    tStat = now; canService();
    twai_status_info_t s; canStatus(s);
    Serial.printf("CAN %s rx %lu tx %lu fail %lu txerr %lu rxerr %lu | rpm %.0f cool %.0fF fuel %.1fL | odo %.1f trip %.1f | "
                  "night %d bright %d readout %d cue %d | knob %s\n",
                  canStateName(s.state), canStats.rx, canStats.tx, canStats.txFail, s.tx_error_counter, s.rx_error_counter,
                  hd.rpm, cToF(hd.coolantC), hd.fuelLiters, odoM / M_PER_01MI / 10, tripM / M_PER_01MI / 10,
                  nightOverride ? nightOv : lamp.night, brightness, readout, cueStop == STOP_NONE ? -1 : cueStop,
                  lastKnobMs && now - lastKnobMs < 60000 ? "active" : "quiet");
  }
}
