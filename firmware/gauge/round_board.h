// Round-screen board layer for the gauge sketches (2026-11-30). One sketch builds for either board; Tools > Board picks it:
//   ESP32S3 Dev Module -> Waveshare ESP32-S3-Touch-LCD-2.8C   480x480 ST7701 RGB panel (bench-proven)
//   ESP32P4 Dev Module -> Waveshare/UeeKKoo ESP32-P4 ...-4C   720x720 JD9365 MIPI-DSI panel (NOT yet run on hardware)
// API: board::begin(pct), board::fb[2] (the panel's two frame buffers), board::present(buf) (show buf, wait until the
// other buffer is free), board::backlight(pct 0-100), board::panelFrames (counted in the frame-done interrupt).
// Copy of firmware/gauge/round_board.h -- edit there, then run tools/sync_shared.sh.
#pragma once
#include <Arduino.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_lcd_panel_ops.h"

#if CONFIG_IDF_TARGET_ESP32S3
#include "Display_ST7701.h"   // Waveshare 2.8C demo files (in this sketch folder)
#include "TCA9554PWR.h"
#include "I2C_Driver.h"
#define BOARD_W 480
#define BOARD_H 480
#define BOARD_NAME "ESP32-S3 2.8C (480)"
#ifndef PCLK_HZ
#define PCLK_HZ 16700000      // Waveshare ships 30 MHz (~108 Hz refresh); 16.7 MHz is ~60 Hz and frees PSRAM bandwidth
#endif
#elif CONFIG_IDF_TARGET_ESP32P4
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_ldo_regulator.h"
#include "jd9365_4in_init.h"
#define BOARD_W 720
#define BOARD_H 720
#define BOARD_NAME "ESP32-P4 4C (720)"
// Pins and panel values from Waveshare's ESP32-P4-WIFI6-Touch-LCD-XC repo (displays_config.h SCREEN_4INCH_DSI, ESP-IDF
// demos). Backlight on GPIO26 is active low (Waveshare TEST_LCD_BK_LIGHT_ON_LEVEL 0); the reset pin is lcd_rst = 27.
#define P4_LCD_RST 27
#define P4_LCD_BL 26
#define P4_DPI_MHZ 80         // Waveshare prefer_speed; 720x720 at these porches is ~(760x760) -> ~138 Hz max refresh
#define P4_LANE_MBPS 1500
#else
#error "Pick ESP32S3 Dev Module (2.8C) or ESP32P4 Dev Module (4C) under Tools > Board"
#endif

namespace board {
static uint16_t *fb[2];
static volatile uint32_t panelFrames = 0;
static SemaphoreHandle_t frameDone;
static esp_lcd_panel_handle_t panel;

#if CONFIG_IDF_TARGET_ESP32S3
static bool IRAM_ATTR onDone(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *) {
  BaseType_t w = pdFALSE; panelFrames++; xSemaphoreGiveFromISR(frameDone, &w); return w == pdTRUE;
}
static void backlight(int pct) { Set_Backlight(pct); }
static void begin(int pct) {
  I2C_Init();
  // The TCA9554 powers up with every output latch HIGH and EXIO8 drives the onboard buzzer: set the latch with the
  // buzzer off BEFORE making the pins outputs (Waveshare's demo turns EXIO8 off in setup).
  Set_EXIOS(0x7F); TCA9554PWR_Init(0x00); Set_EXIO(EXIO_PIN8, Low);
  Backlight_Init(); Set_Backlight(pct);
  LCD_Init(); panel = panel_handle;
  void *f0 = nullptr, *f1 = nullptr;
  esp_lcd_rgb_panel_get_frame_buffer(panel, 2, &f0, &f1); fb[0] = (uint16_t *)f0; fb[1] = (uint16_t *)f1;
  esp_lcd_rgb_panel_set_pclk(panel, PCLK_HZ);
  frameDone = xSemaphoreCreateBinary();
  esp_lcd_rgb_panel_event_callbacks_t cbs = {}; cbs.on_frame_buf_complete = onDone;
  esp_lcd_rgb_panel_register_event_callbacks(panel, &cbs, nullptr);
}
#else
static bool IRAM_ATTR onDone(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t *, void *) {
  BaseType_t w = pdFALSE; panelFrames++; xSemaphoreGiveFromISR(frameDone, &w); return w == pdTRUE;
}
static void backlight(int pct) {   // active low: 100 % = pin low all the time
  if (pct < 0) pct = 0; if (pct > 100) pct = 100;
  ledcWrite(P4_LCD_BL, 1023 - pct * 1023 / 100);
}
static void begin(int pct) {
  ledcAttach(P4_LCD_BL, 20000, 10); backlight(pct);
  esp_ldo_channel_handle_t ldo = nullptr;                          // MIPI DSI PHY supply: LDO channel 3, 2.5 V
  esp_ldo_channel_config_t lc = {}; lc.chan_id = 3; lc.voltage_mv = 2500;
  ESP_ERROR_CHECK(esp_ldo_acquire_channel(&lc, &ldo));
  pinMode(P4_LCD_RST, OUTPUT); digitalWrite(P4_LCD_RST, HIGH); delay(10);
  digitalWrite(P4_LCD_RST, LOW); delay(10); digitalWrite(P4_LCD_RST, HIGH); delay(120);
  esp_lcd_dsi_bus_config_t bc = {}; bc.bus_id = 0; bc.num_data_lanes = 2;
  bc.phy_clk_src = static_cast<mipi_dsi_phy_pllref_clock_source_t>(0); bc.lane_bit_rate_mbps = P4_LANE_MBPS;
  esp_lcd_dsi_bus_handle_t bus = nullptr; ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bc, &bus));
  esp_lcd_dbi_io_config_t ic = {}; ic.virtual_channel = 0; ic.lcd_cmd_bits = 8; ic.lcd_param_bits = 8;
  esp_lcd_panel_io_handle_t io = nullptr; ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(bus, &ic, &io));
  esp_lcd_dpi_panel_config_t dc = {};
  dc.virtual_channel = 0; dc.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT; dc.dpi_clock_freq_mhz = P4_DPI_MHZ;
  dc.pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565; dc.num_fbs = 2;
  dc.video_timing.h_size = BOARD_W; dc.video_timing.v_size = BOARD_H;
  dc.video_timing.hsync_pulse_width = 20; dc.video_timing.hsync_back_porch = 20; dc.video_timing.hsync_front_porch = 40;
  dc.video_timing.vsync_pulse_width = 4; dc.video_timing.vsync_back_porch = 12; dc.video_timing.vsync_front_porch = 24;
  dc.flags.use_dma2d = true;
  ESP_ERROR_CHECK(esp_lcd_new_panel_dpi(bus, &dc, &panel));
  for (size_t i = 0; i < sizeof(JD9365_INIT);) {                   // command, count, delay, data...
    const uint8_t cmd = JD9365_INIT[i], n = JD9365_INIT[i + 1], dl = JD9365_INIT[i + 2];
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io, cmd, &JD9365_INIT[i + 3], n));
    if (dl) delay(dl);
    i += 3 + n;
  }
  ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
  void *f0 = nullptr, *f1 = nullptr;
  ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel, 2, &f0, &f1)); fb[0] = (uint16_t *)f0; fb[1] = (uint16_t *)f1;
  memset(f0, 0, BOARD_W * BOARD_H * 2); memset(f1, 0, BOARD_W * BOARD_H * 2);
  frameDone = xSemaphoreCreateBinary();
  esp_lcd_dpi_panel_event_callbacks_t cbs = {}; cbs.on_frame_buf_complete = onDone;
  ESP_ERROR_CHECK(esp_lcd_dpi_panel_register_event_callbacks(panel, &cbs, nullptr));
}
#endif

// Show a full frame buffer (the panel switches to it) and wait until the old one is no longer being read.
static void present(uint16_t *buf) {
  xSemaphoreTake(frameDone, 0);
  esp_lcd_panel_draw_bitmap(panel, 0, 0, BOARD_W, BOARD_H, buf);
  xSemaphoreTake(frameDone, pdMS_TO_TICKS(50));
}
}  // namespace board
