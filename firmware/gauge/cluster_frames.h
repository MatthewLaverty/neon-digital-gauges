// Cluster CAN frames sent by the hub and the knob (docs/CAN-MAP.md). Shared by every sketch; plain C++, no Arduino calls.
#pragma once
#include <stdint.h>

#define ID_DIST     0x6A0   // hub: odometer + trip, 10 Hz
#define ID_STATE    0x6A1   // hub: faces, brightness, lighting, cue, 10 Hz and on change
#define ID_KNOB     0x6A2   // knob: events
#define ID_ALERTS   0x6A3   // hub: alerts and lamps, 10 Hz and on change
#define ID_SETTINGS 0x6A4   // hub: display settings, 1 Hz

// Stop IDs used in 0x6A2 byte 1 and 0x6A1 byte 4 (fixed IDs; the knob's turn order is separate, see select_order).
enum Stop : uint8_t { STOP_TEMP = 0, STOP_FUEL = 1, STOP_TACH = 2, STOP_ODO = 3, STOP_SPEEDO = 4, STOP_COUNT = 5, STOP_NONE = 0xFF };

// 0x6A2 byte 0
enum KnobEvent : uint8_t { EV_TAP = 1, EV_HOLD = 2, EV_SELECT = 3 };   // SELECT = knob landed on a stop (turn or wake)

// 0x6A1 byte 0
#define MODE_TEMP_OIL   0x01
#define MODE_FUEL_ETH   0x02
#define MODE_TACH_BOOST 0x04
#define MODE_SPEEDO_ALT 0x08
#define MODE_TRIP       0x10   // readout shows TRIP (else ODO)
#define MODE_CAN_CHECK  0x20   // CAN check view: 5" shows the CAN monitor, knob shows its CAN face (2026-11-29)
// 0x6A1 byte 2
#define LIGHT_NIGHT     0x01
#define LIGHT_SHUTDOWN  0x02
#define LIGHT_START     0x04

// One timeout for the red selection box (hub) and the knob screen sleep, restarted by every knob input (2026-11-29).
#define CUE_TIMEOUT_MS 15000

struct ClusterState {               // decoded 0x6A1
  uint8_t mode = 0, brightness = 255, light = 0, dataOrder = 0, cue = STOP_NONE, cueSeq = 0;
  uint32_t lastMs = 0; bool seen = false;
};
static inline void decodeState(const uint8_t *d, uint32_t now, ClusterState &s) {
  s.mode = d[0]; s.brightness = d[1]; s.light = d[2]; s.dataOrder = d[3]; s.cue = d[4]; s.cueSeq = d[5];
  s.lastMs = now; s.seen = true;
}
struct ClusterDist { uint32_t odo01 = 0, trip01 = 0; uint32_t lastMs = 0; bool seen = false; };   // 0.1 mi
static inline uint32_t be32(const uint8_t *d) { return ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) | ((uint32_t)d[2] << 8) | d[3]; }
static inline void decodeDist(const uint8_t *d, uint32_t now, ClusterDist &s) { s.odo01 = be32(d); s.trip01 = be32(d + 4); s.lastMs = now; s.seen = true; }
struct ClusterAlerts { uint8_t flashing = 0; bool redOn = false; bool lowFuel = false, cel = false; uint32_t lastMs = 0; };
static inline void decodeAlerts(const uint8_t *d, uint32_t now, ClusterAlerts &a) {
  a.flashing = d[0]; a.redOn = d[1] & 1; a.lowFuel = d[2] & 1; a.cel = d[2] & 2; a.lastMs = now;
}
static inline bool hubAlive(const ClusterState &s, uint32_t now) { return s.seen && now - s.lastMs < 2000; }
