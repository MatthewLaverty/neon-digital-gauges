// Haltech CAN Broadcast Protocol V2.35 decoders (verify on bench, W1.5)
// Bus: 1 Mbit/s, 11-bit IDs, big-endian. Byte positions: docs/CAN-MAP.md.
#pragma once
#include <stdint.h>

static inline uint16_t be16(const uint8_t *d) { return (uint16_t)((d[0] << 8) | d[1]); }

struct HaltechData {
  float mapKpa = 101.3f, baroKpa = 101.3f;   // MAP: 0x360 bytes 2-3 (Haltech Broadcast Protocol V2)
  float rpm = 0, coolantC = 0, oilTempC = 0, ethanolPct = 0, fuelLiters = 0, speedKph = 0;
  float oilKpa = 0, lambda = 0, volts = 0;
  bool decelCut = false, cel = false;
  int32_t tripM = 0; uint16_t fuelRaw = 0;
  uint32_t lastRpmMs = 0, lastTempMs = 0, lastFuelMs = 0, lastEthMs = 0, lastSpeedMs = 0;
  uint32_t lastOilPMs = 0, lastAfrMs = 0, lastVoltsMs = 0, lastFlagsMs = 0, lastTripMs = 0;
};

// Call from the TWAI receive loop. Returns true if the frame was used.
static inline bool haltechDecode(uint32_t id, const uint8_t *d, uint8_t len, uint32_t nowMs, HaltechData &h) {
  if (len < 8) return false;
  switch (id) {
    case 0x360: h.rpm = be16(&d[0]); h.mapKpa = be16(&d[2]) * 0.1f; h.lastRpmMs = nowMs; return true;   // MAP: kPa absolute x10
    case 0x361: h.oilKpa = be16(&d[2]) / 10.0f - 101.3f; h.lastOilPMs = nowMs; return true;
    case 0x368: h.lambda = be16(&d[0]) / 1000.0f; h.lastAfrMs = nowMs; return true;
    case 0x370: h.speedKph = be16(&d[0]) / 10.0f; h.lastSpeedMs = nowMs; return true;
    case 0x372: h.volts = be16(&d[0]) / 10.0f; h.lastVoltsMs = nowMs;
      { float b = be16(&d[6]) / 10.0f; if (b > 60 && b < 110) h.baroKpa = b; } return true;   // bytes 6-7 baro, kPa x10 (FTY Racing / KrispyGauge tables; confirm in Haltech's PDF)
    case 0x3E0: h.coolantC = be16(&d[0]) / 10.0f - 273.15f;
                h.oilTempC = be16(&d[6]) / 10.0f - 273.15f; h.lastTempMs = nowMs; return true;
    case 0x3E1: h.ethanolPct = be16(&d[4]) / 10.0f; h.lastEthMs = nowMs; return true;
    case 0x3E2: h.fuelRaw = be16(&d[0]); h.fuelLiters = h.fuelRaw / 10.0f; h.lastFuelMs = nowMs; return true;
    case 0x3E4: h.decelCut = (d[1] >> 4) & 1; h.cel = (d[7] >> 7) & 1; h.lastFlagsMs = nowMs; return true;
    case 0x6F6: h.tripM = (int32_t)(((uint32_t)d[4] << 24) | ((uint32_t)d[5] << 16) | ((uint32_t)d[6] << 8) | d[7]);
                h.lastTripMs = nowMs; return true;
  }
  return false;
}
static inline float cToF(float c) { return c * 1.8f + 32.0f; }
