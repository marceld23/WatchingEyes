// display_config.h — LovyanGFX setup for the Waveshare ESP32-S3-LCD-1.28.
//
// Round 1.28" IPS, 240x240, GC9A01A controller on SPI.
//
// Pin map for the Waveshare ESP32-S3-LCD-1.28 (SKU 26541). These values are
// taken from a known-working project on the SAME board (TFT_eSPI setup):
//   RST=12, BL=40, HSPI (SPI3), 40 MHz. https://www.waveshare.com/wiki/ESP32-S3-LCD-1.28

#pragma once

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

// --- Waveshare ESP32-S3-LCD-1.28 pin map ---
static const int PIN_LCD_SCLK = 10;
static const int PIN_LCD_MOSI = 11;
static const int PIN_LCD_MISO = -1;  // not wired
static const int PIN_LCD_DC = 8;
static const int PIN_LCD_CS = 9;
static const int PIN_LCD_RST = 12;
static const int PIN_LCD_BL = 40;  // backlight, active HIGH

class WaveshareLCD : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01 _panel;
  lgfx::Bus_SPI _bus;

 public:
  WaveshareLCD() {
    {  // SPI bus
      auto cfg = _bus.config();
      cfg.spi_host = SPI3_HOST;  // HSPI — the FSPI default is unreliable on S3
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = true;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_LCD_SCLK;
      cfg.pin_mosi = PIN_LCD_MOSI;
      cfg.pin_miso = PIN_LCD_MISO;
      cfg.pin_dc = PIN_LCD_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {  // GC9A01 panel
      auto cfg = _panel.config();
      cfg.pin_cs = PIN_LCD_CS;
      cfg.pin_rst = PIN_LCD_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 240;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = false;
      cfg.invert = true;  // GC9A01 panels are typically inverted
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    // Backlight is driven directly as a plain GPIO in the sketch (see eye_main),
    // not via LovyanGFX Light_PWM — that proved unreliable on this board/core.
    setPanel(&_panel);
  }
};
