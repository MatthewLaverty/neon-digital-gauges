// Thin TWAI (CAN) wrapper shared by the hub, knob, tach and 5" sketches (2026-11-29).
// 1 Mbit/s, 11-bit IDs, accept everything. Arduino-ESP32 core 3.x (ESP-IDF 5.x legacy TWAI driver).
// Copied into each sketch folder by tools/sync_shared.sh.
#pragma once
#ifdef ARDUINO
#include <Arduino.h>
#include "driver/twai.h"

struct CanStats {
  uint32_t rx = 0, tx = 0, txFail = 0, recoveries = 0;
  uint32_t lastRxMs = 0;
};

static CanStats canStats;
static bool canUp = false;

// Start the controller. Returns false if the driver would not install (wrong pins, already in use).
static inline bool canBegin(int txPin, int rxPin, int txQueue = 16, int rxQueue = 64) {
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT((gpio_num_t)txPin, (gpio_num_t)rxPin, TWAI_MODE_NORMAL);
  g.tx_queue_len = txQueue; g.rx_queue_len = rxQueue;
  g.alerts_enabled = TWAI_ALERT_NONE;
  twai_timing_config_t t = TWAI_TIMING_CONFIG_1MBITS();
  twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
  if (twai_driver_install(&g, &t, &f) != ESP_OK) return false;
  canUp = twai_start() == ESP_OK;
  return canUp;
}

// Queue one standard frame; never blocks. A full queue (nobody ACKing) counts as a failure.
static inline bool canSend(uint32_t id, const uint8_t *d, uint8_t len = 8) {
  if (!canUp) return false;
  twai_message_t m = {};
  m.identifier = id; m.data_length_code = len; memcpy(m.data, d, len);
  bool ok = twai_transmit(&m, 0) == ESP_OK;
  if (ok) canStats.tx++; else canStats.txFail++;
  return ok;
}

// Read one frame if available (non-blocking).
static inline bool canRead(twai_message_t &m) {
  if (!canUp || twai_receive(&m, 0) != ESP_OK) return false;
  canStats.rx++; canStats.lastRxMs = millis();
  return true;
}

// Call about once a second: restarts the controller after bus-off (for example, a wire pulled on the bench).
static inline void canService() {
  if (!canUp) return;
  twai_status_info_t s;
  if (twai_get_status_info(&s) != ESP_OK) return;
  if (s.state == TWAI_STATE_BUS_OFF) { twai_initiate_recovery(); canStats.recoveries++; Serial.printf("CAN bus-off (%lu so far): recovering\n", (unsigned long)canStats.recoveries); }
  else if (s.state == TWAI_STATE_STOPPED) { twai_start(); Serial.println("CAN back on the bus"); }
}
// Call every loop: checks for bus-off every 20 ms, so a node is back on the bus within a few tens of ms instead of
// up to 2 s (the 1 s check plus restart was as long as the 2 s hub-heard timeout, 2026-11-29).
static inline void canPoll() { static uint32_t t = 0; uint32_t n = millis(); if (n - t >= 20) { t = n; canService(); } }

static inline void canStatus(twai_status_info_t &s) { if (canUp) twai_get_status_info(&s); else memset(&s, 0, sizeof s); }
static inline const char *canStateName(int st) {
  return st == TWAI_STATE_RUNNING ? "running" : st == TWAI_STATE_BUS_OFF ? "BUS-OFF" :
         st == TWAI_STATE_RECOVERING ? "recovering" : "stopped";
}
#endif
