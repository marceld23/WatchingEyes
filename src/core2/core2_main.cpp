// core2_main.cpp — M5Stack Core2 controller, radio hub and configurator.
//
// Broadcasts to both eyes over ESP-NOW on three layers (see gaze_protocol.h):
//   GAZE   — where to look. Source: UnitV2 camera (Mode A) OR the touch pad (Mode B).
//   CONFIG — appearance (iris color), chosen on the COLOR tab, persisted in NVS.
//   ACTION — expressions (blink/wink/roll/cross/...), fired from the ACTION tab.
//
// The mode is chosen dynamically: while fresh UnitV2 JSON arrives we are in Mode
// A; if it goes silent we fall back to the touch pad. COLOR and ACTION work in
// BOTH modes — config and actions sit on independent layers, so they stay
// compatible with a live camera driving the gaze.
//
// SOUND plays sound effects on a Bluetooth speaker (or the built-in speaker as a
// fallback, see audio.h). SETUP holds the Bluetooth pairing page and the AUTO
// mode, which fires random sounds, expressions and colors (see auto_mode.h).

#include <ArduinoJson.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_random.h>
#include <esp_wifi.h>

#include "audio.h"
#include "auto_mode.h"
#include "gaze_protocol.h"

// ----------------------------------------------------------------------------
// UnitV2 UART link (Core2 Grove Port A / bottom HY2.0-4P)
// ----------------------------------------------------------------------------
// Core2 Port A signal pins. If you see no JSON, swap RX/TX — the usual culprit.
static const int UNITV2_RX_PIN = 33;  // <- UnitV2 TX
static const int UNITV2_TX_PIN = 32;  // -> UnitV2 RX
static const uint32_t UNITV2_BAUD = 115200;

// UnitV2 object-recognition coordinate space (verify against your model output).
static const int IMG_W = 640;
static const int IMG_H = 480;

static const uint32_t CAMERA_TIMEOUT_MS = 3000;  // no JSON -> fall back to touch

// Gaze is sent event-driven: only when it changes by more than this deadband (to
// ignore camera bounding-box jitter), plus a slow keepalive so a static stare
// doesn't decay into the eye's idle look-around. Keepalive MUST stay below the
// eye's SIGNAL_TIMEOUT_MS (1500 ms) — 1000 ms leaves a safe margin.
static const int GAZE_DEADBAND = 8;               // out of the -1000..1000 range
static const uint32_t GAZE_KEEPALIVE_MS = 1000;

// ----------------------------------------------------------------------------
// Gaze / mode state
// ----------------------------------------------------------------------------
static uint16_t g_frameId = 0;
static uint32_t g_lastCameraMs = 0;
static uint32_t g_lastSendMs = 0;
static uint32_t g_lastConfigMs = 0;
static String g_lineBuf;

static int16_t g_gazeX = 0;
static int16_t g_gazeY = 0;
static uint8_t g_confidence = 0;
static bool g_detected = false;
static GazeSource g_source = GAZE_SRC_NONE;
static String g_simBuf;  // line buffer for JSON injected over USB (UnitV2 simulator)

enum Mode { MODE_CAMERA, MODE_TOUCH };
static Mode g_mode = MODE_TOUCH;

// ----------------------------------------------------------------------------
// Appearance config (persisted in NVS)
// ----------------------------------------------------------------------------
static uint8_t g_irisR = 0x20, g_irisG = 0x60, g_irisB = 0xFF;
static int g_colorSel = 0;
static Preferences g_prefs;

// ----------------------------------------------------------------------------
// UI layout (320x240, rotation 1)
// ----------------------------------------------------------------------------
static const int TAB_H = 32;
static const int STAT_Y = 220;
static const int CONTENT_Y0 = TAB_H;
static const int CONTENT_Y1 = STAT_Y;

enum Tab { TAB_AIM, TAB_COLOR, TAB_ACTION, TAB_SOUND, TAB_SETUP, TAB_COUNT };
static Tab g_tab = TAB_AIM;
static const char* kTabNames[TAB_COUNT] = {"AIM", "COLOR", "ACT", "SOUND", "SETUP"};

// Aim pad
static const int PAD_CX = 160;
static const int PAD_CY = 132;
static const int PAD_R = 78;
static const int PAD_HALF = 86;            // sprite half-size (covers pad + dot)
static const int PAD_BOX = PAD_HALF * 2;   // 172

// Off-screen sprites for the dynamic areas -> flicker-free updates.
static LGFX_Sprite g_padSpr(&M5.Display);
static LGFX_Sprite g_statusSpr(&M5.Display);

struct Swatch {
  const char* name;
  uint8_t r, g, b;
};
static const Swatch PALETTE[8] = {
    {"Blue", 0x20, 0x60, 0xFF}, {"Cyan", 0x10, 0xD0, 0xE0},
    {"Green", 0x30, 0xC0, 0x40}, {"Amber", 0xF0, 0xA0, 0x10},
    {"Red", 0xE0, 0x30, 0x30}, {"Violet", 0xA0, 0x40, 0xF0},
    {"Hazel", 0x90, 0x60, 0x20}, {"Gray", 0x90, 0x90, 0xA0},
};

struct ActBtn {
  const char* label;
  uint8_t action;
};
static const ActBtn ACTIONS[8] = {
    {"Blink", ACT_BLINK},     {"Wink L", ACT_WINK_LEFT},
    {"Wink R", ACT_WINK_RIGHT}, {"Roll", ACT_ROLL},
    {"Cross", ACT_CROSS},     {"Wide", ACT_WIDE},
    {"Squint", ACT_SQUINT},   {"Look", ACT_LOOK_AROUND},
};

// 4x2 grid geometry inside the content area
static const int GRID_COLS = 4;
static const int GRID_ROWS = 2;
static int cellW() { return 320 / GRID_COLS; }
static int cellH() { return (CONTENT_Y1 - CONTENT_Y0) / GRID_ROWS; }
static int cellX(int i) { return (i % GRID_COLS) * cellW(); }
static int cellY(int i) { return CONTENT_Y0 + (i / GRID_COLS) * cellH(); }

// brief button-press flash
static int g_flashCell = -1;
static uint32_t g_flashUntil = 0;

// Sound tab: 3x2 tiles per page, control row below
static const int SND_COLS = 3;
static const int SND_ROWS = 2;
static const int SND_PER_PAGE = SND_COLS * SND_ROWS;
static const int SND_CTRL_Y = 158;
static int g_soundSel = 0;
static int g_soundPage = 0;

// Setup tab: segment row selects the AUTO or BLUETOOTH page
static const int SEG_H = 28;
static const int SETUP_Y0 = CONTENT_Y0 + SEG_H + 4;
enum SetupPage { SETUP_AUTO, SETUP_BT };
static SetupPage g_setupPage = SETUP_AUTO;

// Bluetooth device list
static const int BT_LIST_Y = 120;
static const int BT_ROW_H = 24;
static const int BT_ROWS = 4;
static int g_btScroll = 0;

// UI fonts for the new tabs (the original tabs use the built-in Font0 + size)
static const lgfx::IFont* FONT_UI = &fonts::FreeSansBold9pt7b;
static const lgfx::IFont* FONT_SMALL = &fonts::FreeSans9pt7b;

struct Rect {
  int x, y, w, h;
  bool hit(int tx, int ty) const { return tx >= x && tx < x + w && ty >= y && ty < y + h; }
};

// Setup / AUTO page controls
static const Rect AUTO_MAIN = {6, SETUP_Y0 + 2, 308, 44};
static const Rect AUTO_TOGGLES[3] = {{6, SETUP_Y0 + 54, 100, 42},
                                     {110, SETUP_Y0 + 54, 100, 42},
                                     {214, SETUP_Y0 + 54, 100, 42}};
static const Rect AUTO_PACE[automode::PACE_COUNT] = {{70, SETUP_Y0 + 104, 80, 40},
                                                     {152, SETUP_Y0 + 104, 80, 40},
                                                     {234, SETUP_Y0 + 104, 80, 40}};
// Setup / BLUETOOTH page controls
static const Rect BT_SCAN_BTN = {4, 88, 100, 28};
static const Rect BT_FORGET_BTN = {108, 88, 100, 28};
static const Rect BT_UP_BTN = {216, 88, 48, 28};
static const Rect BT_DOWN_BTN = {268, 88, 48, 28};

// ----------------------------------------------------------------------------
// ESP-NOW
// ----------------------------------------------------------------------------
static void initEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(GAZE_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("[core2] esp_now_init failed");
    return;
  }
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, GAZE_BROADCAST_ADDR, 6);
  peer.channel = GAZE_WIFI_CHANNEL;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("[core2] add broadcast peer failed");
  }
  Serial.printf("[core2] ESP-NOW ready, channel %u, MAC %s\n", GAZE_WIFI_CHANNEL,
                WiFi.macAddress().c_str());
}

static void sendGaze() {
  GazePacket pkt;
  pkt.msgType = MSG_GAZE;
  pkt.frameId = ++g_frameId;
  pkt.gazeX = g_gazeX;
  pkt.gazeY = g_gazeY;
  pkt.confidence = g_confidence;
  pkt.detected = g_detected ? 1 : 0;
  pkt.source = (uint8_t)g_source;
  esp_now_send(GAZE_BROADCAST_ADDR, (const uint8_t*)&pkt, sizeof(pkt));
}

static void sendConfig() {
  ConfigPacket pkt;
  pkt.msgType = MSG_CONFIG;
  pkt.irisR = g_irisR;
  pkt.irisG = g_irisG;
  pkt.irisB = g_irisB;
  esp_now_send(GAZE_BROADCAST_ADDR, (const uint8_t*)&pkt, sizeof(pkt));
}

static void sendAction(uint8_t action) {
  static uint16_t actionId = 0;
  ActionPacket pkt;
  pkt.msgType = MSG_ACTION;
  pkt.action = action;
  pkt.actionId = ++actionId;
  pkt.durationMs = 0;  // let the eye choose a sensible default
  // send a few times — actions are one-shot, dedupe by id on the eye
  for (int i = 0; i < 3; i++) {
    esp_now_send(GAZE_BROADCAST_ADDR, (const uint8_t*)&pkt, sizeof(pkt));
    delay(2);
  }
}

// ----------------------------------------------------------------------------
// Config persistence
// ----------------------------------------------------------------------------
static void applyColor(int idx, bool persist) {
  idx = constrain(idx, 0, (int)(sizeof(PALETTE) / sizeof(PALETTE[0])) - 1);
  g_colorSel = idx;
  g_irisR = PALETTE[idx].r;
  g_irisG = PALETTE[idx].g;
  g_irisB = PALETTE[idx].b;
  sendConfig();
  if (persist) {
    g_prefs.putInt("color", idx);
  }
}

static void loadColor() {
  g_prefs.begin("watchingeyes", false);
  g_colorSel = g_prefs.getInt("color", 0);
  applyColor(g_colorSel, false);
}

static void drawColorTab();

// AUTO mode hooks: temporary colors are not persisted.
static void autoRandomColor() {
  const int n = sizeof(PALETTE) / sizeof(PALETTE[0]);
  int idx = (g_colorSel + 1 + (int)(esp_random() % (n - 1))) % n;  // never the current one
  applyColor(idx, false);
  if (g_tab == TAB_COLOR) drawColorTab();
}

static void autoRestoreColor() {
  applyColor(g_prefs.getInt("color", 0), false);
  if (g_tab == TAB_COLOR) drawColorTab();
}

// ----------------------------------------------------------------------------
// Mode A — UnitV2 JSON over UART
// ----------------------------------------------------------------------------
static bool parseUnitV2Line(const String& line) {
  StaticJsonDocument<2048> doc;
  if (deserializeJson(doc, line)) return false;
  if (!doc.containsKey("obj")) return false;

  JsonArray objs = doc["obj"].as<JsonArray>();
  float bestProb = -1.0f;
  int bestCx = 0, bestCy = 0;
  for (JsonObject o : objs) {
    float prob = o["prob"] | 0.0f;
    if (prob <= bestProb) continue;
    int x = o["x"] | 0, y = o["y"] | 0, w = o["w"] | 0, h = o["h"] | 0;
    bestProb = prob;
    bestCx = x + w / 2;
    bestCy = y + h / 2;
  }

  g_lastCameraMs = millis();
  g_source = GAZE_SRC_CAMERA;
  if (bestProb < 0) {  // valid frame, nothing detected
    g_detected = false;
    g_confidence = 0;
    return true;
  }
  g_gazeX = constrain((int16_t)map(bestCx, 0, IMG_W, GAZE_MIN, GAZE_MAX), GAZE_MIN, GAZE_MAX);
  g_gazeY = constrain((int16_t)map(bestCy, 0, IMG_H, GAZE_MIN, GAZE_MAX), GAZE_MIN, GAZE_MAX);
  g_confidence = (uint8_t)constrain((int)(bestProb * 100), 0, 100);
  g_detected = true;
  return true;
}

static void pollUnitV2() {
  while (Serial2.available()) {
    char c = (char)Serial2.read();
    if (c == '\n' || c == '\r') {
      if (g_lineBuf.length() > 1) parseUnitV2Line(g_lineBuf);
      g_lineBuf = "";
    } else if (g_lineBuf.length() < 2000) {
      g_lineBuf += c;
    }
  }
}

// Same JSON path, but fed from the USB serial (UART0 / COM port). Lets the
// `tools/unitv2_sim.py` simulator drive camera mode over the existing USB cable,
// with no UnitV2 and no USB-TTL adapter. Harmless in normal use (no JSON on USB).
static void pollSimSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (g_simBuf.length() > 1) parseUnitV2Line(g_simBuf);
      g_simBuf = "";
    } else if (g_simBuf.length() < 2000) {
      g_simBuf += c;
    }
  }
}

// ----------------------------------------------------------------------------
// Drawing helpers
// ----------------------------------------------------------------------------
static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return M5.Display.color565(r, g, b);
}

static void drawTabBar() {
  auto& d = M5.Display;
  int tw = 320 / TAB_COUNT;
  for (int i = 0; i < TAB_COUNT; i++) {
    int x = i * tw;
    bool sel = (i == g_tab);
    d.fillRect(x, 0, tw, TAB_H, sel ? TFT_NAVY : 0x18C3);
    d.drawRect(x, 0, tw, TAB_H, TFT_BLACK);
    d.setTextDatum(textdatum_t::middle_center);
    d.setTextColor(sel ? TFT_WHITE : TFT_LIGHTGREY);
    d.setFont(FONT_UI);
    d.setTextSize(1);
    d.drawString(kTabNames[i], x + tw / 2, TAB_H / 2);
  }
  d.setFont(&fonts::Font0);
}

// Rounded button with a centered label in the UI font.
static void drawButton(const Rect& r, const char* label, uint16_t fill, uint16_t text = TFT_WHITE,
                       const lgfx::IFont* font = FONT_UI) {
  auto& d = M5.Display;
  d.fillRoundRect(r.x, r.y, r.w, r.h, 6, fill);
  d.drawRoundRect(r.x, r.y, r.w, r.h, 6, 0x4208);
  d.setFont(font);
  d.setTextSize(1);
  d.setTextColor(text);
  d.setTextDatum(textdatum_t::middle_center);
  d.drawString(label, r.x + r.w / 2, r.y + r.h / 2);
}

// "chuckle" -> "Chuckle"
static void prettyName(const char* in, char* out, size_t n) {
  strlcpy(out, in, n);
  for (char* p = out; *p; p++)
    if (*p == '_') *p = ' ';
  if (out[0] >= 'a' && out[0] <= 'z') out[0] -= 32;
}

// Render the aim pad + target dot into the off-screen sprite, then blit it in a
// single pass -> no flicker.
static void renderPad() {
  auto& s = g_padSpr;
  const int c = PAD_HALF;
  s.fillSprite(TFT_BLACK);
  s.drawCircle(c, c, PAD_R, TFT_DARKGREY);
  s.drawCircle(c, c, PAD_R / 2, 0x2104);
  s.drawLine(c - PAD_R, c, c + PAD_R, c, 0x2104);
  s.drawLine(c, c - PAD_R, c, c + PAD_R, 0x2104);
  int dx = c + (int)((g_gazeX / 1000.0f) * PAD_R);
  int dy = c + (int)((g_gazeY / 1000.0f) * PAD_R);
  s.fillCircle(dx, dy, 8, g_detected ? TFT_GREEN : TFT_DARKGREY);
  s.pushSprite(PAD_CX - PAD_HALF, PAD_CY - PAD_HALF);
}

static void drawAimTab() {
  auto& d = M5.Display;
  d.fillRect(0, CONTENT_Y0, 320, CONTENT_Y1 - CONTENT_Y0, TFT_BLACK);
  if (g_mode == MODE_CAMERA) {
    d.setTextDatum(textdatum_t::middle_center);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setTextSize(2);
    d.drawString("Camera driving gaze", 160, PAD_CY - 10);
    d.setTextSize(1);
    d.drawString("(UnitV2 detected)", 160, PAD_CY + 14);
  } else {
    d.setTextDatum(textdatum_t::top_center);
    d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    d.setTextSize(1);
    d.drawString("Touch the pad to aim the eyes", 160, CONTENT_Y0 + 4);
    renderPad();
  }
}

static void drawAimMarker() {
  if (g_mode != MODE_TOUCH || g_tab != TAB_AIM) return;
  renderPad();
}

static void drawColorTab() {
  auto& d = M5.Display;
  d.fillRect(0, CONTENT_Y0, 320, CONTENT_Y1 - CONTENT_Y0, TFT_BLACK);
  for (int i = 0; i < 8; i++) {
    int x = cellX(i), y = cellY(i), w = cellW(), h = cellH();
    uint16_t col = rgb565(PALETTE[i].r, PALETTE[i].g, PALETTE[i].b);
    d.fillRoundRect(x + 4, y + 4, w - 8, h - 8, 6, col);
    if (i == g_colorSel) {
      d.drawRoundRect(x + 2, y + 2, w - 4, h - 4, 7, TFT_WHITE);
      d.drawRoundRect(x + 3, y + 3, w - 6, h - 6, 6, TFT_WHITE);
    }
    // label with contrasting text
    int lum = (PALETTE[i].r * 30 + PALETTE[i].g * 59 + PALETTE[i].b * 11) / 100;
    d.setTextColor(lum > 128 ? TFT_BLACK : TFT_WHITE);
    d.setTextDatum(textdatum_t::middle_center);
    d.setTextSize(1);
    d.drawString(PALETTE[i].name, x + w / 2, y + h / 2);
  }
}

static void drawActionTab() {
  auto& d = M5.Display;
  d.fillRect(0, CONTENT_Y0, 320, CONTENT_Y1 - CONTENT_Y0, TFT_BLACK);
  for (int i = 0; i < 8; i++) {
    int x = cellX(i), y = cellY(i), w = cellW(), h = cellH();
    bool flash = (i == g_flashCell);
    d.fillRoundRect(x + 4, y + 4, w - 8, h - 8, 6, flash ? TFT_ORANGE : TFT_DARKGREY);
    d.drawRoundRect(x + 4, y + 4, w - 8, h - 8, 6, 0x4208);
    d.setTextColor(TFT_WHITE);
    d.setTextDatum(textdatum_t::middle_center);
    d.setTextSize(2);
    d.drawString(ACTIONS[i].label, x + w / 2, y + h / 2);
  }
}

// ---- SOUND tab ----
static int soundPages() {
  int n = audio::soundCount();
  return n <= 0 ? 1 : (n + SND_PER_PAGE - 1) / SND_PER_PAGE;
}

static Rect soundTile(int slot) {
  int w = 320 / SND_COLS, h = (SND_CTRL_Y - CONTENT_Y0) / SND_ROWS;
  return {(slot % SND_COLS) * w + 3, CONTENT_Y0 + (slot / SND_COLS) * h + 3, w - 6, h - 6};
}

static const Rect SND_VOL_DOWN = {3, SND_CTRL_Y + 3, 54, 56};
static const Rect SND_INFO = {60, SND_CTRL_Y + 3, 74, 56};
static const Rect SND_PLAY = {137, SND_CTRL_Y + 3, 123, 56};
static const Rect SND_VOL_UP = {263, SND_CTRL_Y + 3, 54, 56};

static void drawSoundTab() {
  auto& d = M5.Display;
  d.fillRect(0, CONTENT_Y0, 320, CONTENT_Y1 - CONTENT_Y0, TFT_BLACK);

  int n = audio::soundCount();
  if (n == 0) {
    d.setFont(FONT_SMALL);
    d.setTextColor(TFT_LIGHTGREY);
    d.setTextDatum(textdatum_t::middle_center);
    d.drawString("No sounds on flash.", 160, 80);
    d.drawString("Run: pio run -t uploadfs", 160, 104);
  }

  int playing = audio::playingIndex();
  for (int slot = 0; slot < SND_PER_PAGE; slot++) {
    int i = g_soundPage * SND_PER_PAGE + slot;
    if (i >= n) break;
    Rect r = soundTile(slot);
    char name[24];
    prettyName(audio::soundName(i), name, sizeof(name));
    drawButton(r, name, i == playing ? TFT_ORANGE : TFT_DARKGREY);
    if (i == g_soundSel) {
      d.drawRoundRect(r.x - 2, r.y - 2, r.w + 4, r.h + 4, 7, TFT_WHITE);
      d.drawRoundRect(r.x - 1, r.y - 1, r.w + 2, r.h + 2, 6, TFT_WHITE);
    }
  }

  // controls: volume -, info (volume / page), play/stop, volume +
  drawButton(SND_VOL_DOWN, "-", 0x2945);
  drawButton(SND_VOL_UP, "+", 0x2945);
  bool busy = audio::isPlaying();
  drawButton(SND_PLAY, busy ? "STOP" : "PLAY", busy ? TFT_RED : TFT_DARKGREEN);

  d.fillRoundRect(SND_INFO.x, SND_INFO.y, SND_INFO.w, SND_INFO.h, 6, 0x10A2);
  d.setFont(FONT_SMALL);
  d.setTextColor(TFT_WHITE);
  d.setTextDatum(textdatum_t::middle_center);
  char buf[16];
  snprintf(buf, sizeof(buf), "Vol %d", audio::volume());
  d.drawString(buf, SND_INFO.x + SND_INFO.w / 2, SND_INFO.y + 16);
  if (soundPages() > 1) {
    snprintf(buf, sizeof(buf), "%d/%d >", g_soundPage + 1, soundPages());
    d.setTextColor(TFT_CYAN);
  } else {
    strlcpy(buf, audio::btState() == audio::BT_CONNECTED ? "BT" : "Spk", sizeof(buf));
    d.setTextColor(TFT_LIGHTGREY);
  }
  d.drawString(buf, SND_INFO.x + SND_INFO.w / 2, SND_INFO.y + 40);
  d.setFont(&fonts::Font0);
}

// ---- SETUP tab ----
static void drawSegments() {
  auto& d = M5.Display;
  const char* labels[2] = {"AUTO", "BLUETOOTH"};
  for (int i = 0; i < 2; i++) {
    Rect r = {i * 160 + 4, CONTENT_Y0 + 3, 152, SEG_H - 2};
    bool sel = (i == g_setupPage);
    drawButton(r, labels[i], sel ? TFT_NAVY : 0x18C3, sel ? TFT_WHITE : TFT_LIGHTGREY);
  }
  d.setFont(&fonts::Font0);
}

static void drawAutoPage() {
  auto& d = M5.Display;
  d.fillRect(0, SETUP_Y0, 320, CONTENT_Y1 - SETUP_Y0, TFT_BLACK);
  bool on = automode::enabled();
  drawButton(AUTO_MAIN, on ? "AUTO MODE: ON" : "AUTO MODE: OFF", on ? TFT_DARKGREEN : TFT_DARKGREY);

  const char* names[3] = {"Sounds", "Eyes", "Colors"};
  bool states[3] = {automode::sounds(), automode::eyes(), automode::colors()};
  for (int i = 0; i < 3; i++) {
    drawButton(AUTO_TOGGLES[i], names[i], states[i] ? 0x03EF : 0x2104,
               states[i] ? TFT_WHITE : TFT_DARKGREY);
  }

  d.setFont(FONT_SMALL);
  d.setTextColor(TFT_LIGHTGREY);
  d.setTextDatum(textdatum_t::middle_left);
  d.drawString("Pause", 8, AUTO_PACE[0].y + AUTO_PACE[0].h / 2);
  for (int p = 0; p < automode::PACE_COUNT; p++) {
    bool sel = (p == automode::pace());
    drawButton(AUTO_PACE[p], automode::paceName((automode::Pace)p), sel ? TFT_NAVY : 0x2104,
               sel ? TFT_WHITE : TFT_LIGHTGREY, FONT_SMALL);
  }
  d.setFont(&fonts::Font0);
}

static void drawUpDown(const Rect& r, bool up) {
  auto& d = M5.Display;
  drawButton(r, "", 0x2945);
  int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
  if (up)
    d.fillTriangle(cx - 8, cy + 5, cx + 8, cy + 5, cx, cy - 6, TFT_WHITE);
  else
    d.fillTriangle(cx - 8, cy - 5, cx + 8, cy - 5, cx, cy + 6, TFT_WHITE);
}

static void drawBtPage() {
  auto& d = M5.Display;
  d.fillRect(0, SETUP_Y0, 320, CONTENT_Y1 - SETUP_Y0, TFT_BLACK);

  // status line
  char line[56];
  uint16_t col = TFT_LIGHTGREY;
  const char* peer = audio::btPeerName();
  switch (audio::btState()) {
    case audio::BT_CONNECTED:
      snprintf(line, sizeof(line), "Connected: %s", peer);
      col = TFT_GREEN;
      break;
    case audio::BT_CONNECTING:
      snprintf(line, sizeof(line), "Connecting: %s", peer);
      col = TFT_YELLOW;
      break;
    case audio::BT_SCANNING:
      strlcpy(line, "Scanning... tap a speaker", sizeof(line));
      col = TFT_CYAN;
      break;
    default:
      if (audio::btHasPeer())
        snprintf(line, sizeof(line), "Waiting for: %s", peer);
      else
        strlcpy(line, "No speaker - press SCAN", sizeof(line));
      break;
  }
  d.setFont(FONT_SMALL);
  d.setTextColor(col);
  d.setTextDatum(textdatum_t::middle_left);
  d.drawString(line, 6, SETUP_Y0 + 9);

  bool scanning = audio::btState() == audio::BT_SCANNING;
  drawButton(BT_SCAN_BTN, scanning ? "..." : "SCAN", scanning ? 0x2104 : TFT_NAVY);
  drawButton(BT_FORGET_BTN, "FORGET", audio::btHasPeer() ? 0x8000 : 0x2104,
             audio::btHasPeer() ? TFT_WHITE : TFT_DARKGREY);
  drawUpDown(BT_UP_BTN, true);
  drawUpDown(BT_DOWN_BTN, false);

  // device list
  int n = audio::btDeviceCount();
  g_btScroll = constrain(g_btScroll, 0, max(0, n - BT_ROWS));
  for (int row = 0; row < BT_ROWS; row++) {
    int i = g_btScroll + row;
    int y = BT_LIST_Y + row * BT_ROW_H;
    d.fillRect(4, y, 312, BT_ROW_H - 2, row % 2 ? 0x1082 : 0x18E3);
    audio::BtDevice dev;
    if (!audio::btDevice(i, dev)) continue;
    bool isPeer = audio::btIsPeer(dev.addr);
    d.setFont(FONT_SMALL);
    d.setTextDatum(textdatum_t::middle_left);
    d.setTextColor(isPeer ? TFT_GREEN : TFT_WHITE);
    d.drawString(dev.name, 10, y + BT_ROW_H / 2 - 1);
    char rssi[12];
    snprintf(rssi, sizeof(rssi), "%d dBm", dev.rssi);
    d.setFont(&fonts::Font0);
    d.setTextDatum(textdatum_t::middle_right);
    d.setTextColor(TFT_DARKGREY);
    d.drawString(rssi, 310, y + BT_ROW_H / 2 - 1);
  }
  if (n == 0 && !scanning) {
    d.setFont(FONT_SMALL);
    d.setTextColor(TFT_DARKGREY);
    d.setTextDatum(textdatum_t::middle_center);
    d.drawString("Put the speaker in pairing mode", 160, BT_LIST_Y + BT_ROW_H + 10);
  }
  d.setFont(&fonts::Font0);
}

static void drawSetupTab() {
  M5.Display.fillRect(0, CONTENT_Y0, 320, CONTENT_Y1 - CONTENT_Y0, TFT_BLACK);
  drawSegments();
  if (g_setupPage == SETUP_AUTO)
    drawAutoPage();
  else
    drawBtPage();
}

static void drawContent() {
  switch (g_tab) {
    case TAB_AIM: drawAimTab(); break;
    case TAB_COLOR: drawColorTab(); break;
    case TAB_ACTION: drawActionTab(); break;
    case TAB_SOUND: drawSoundTab(); break;
    case TAB_SETUP: drawSetupTab(); break;
    default: break;
  }
}

// Small battery glyph drawn into a sprite at (x, y).
static void drawBatteryGlyph(LGFX_Sprite& s, int x, int y, int level, bool charging) {
  uint16_t col = charging ? TFT_CYAN
                          : (level > 50 ? TFT_GREEN : (level > 20 ? TFT_YELLOW : TFT_RED));
  s.drawRect(x, y, 26, 12, TFT_WHITE);
  s.fillRect(x + 26, y + 3, 2, 6, TFT_WHITE);  // positive terminal nub
  int fillw = level < 0 ? 0 : (level * 22 / 100);
  if (fillw > 0) s.fillRect(x + 2, y + 2, fillw, 8, col);
  if (charging) {  // little lightning tick
    s.drawLine(x + 13, y + 2, x + 10, y + 7, TFT_WHITE);
    s.drawLine(x + 10, y + 7, x + 15, y + 5, TFT_WHITE);
    s.drawLine(x + 15, y + 5, x + 12, y + 10, TFT_WHITE);
  }
}

static void drawStatus() {
  auto& s = g_statusSpr;
  s.fillSprite(TFT_BLACK);

  // left: mode / gaze / iris color
  s.setTextDatum(textdatum_t::middle_left);
  s.setTextColor(TFT_CYAN);
  s.setTextSize(1);
  char buf[48];
  snprintf(buf, sizeof(buf), "%-5s %5d,%5d d%d %s", g_mode == MODE_CAMERA ? "CAM" : "TOUCH",
           g_gazeX, g_gazeY, g_detected ? 1 : 0, PALETTE[g_colorSel].name);
  s.drawString(buf, 6, 10);

  // middle: bluetooth / auto / playing indicators
  audio::BtState bt = audio::btState();
  s.setTextColor(bt == audio::BT_CONNECTED ? TFT_BLUE
                 : bt == audio::BT_IDLE    ? 0x4208
                                           : TFT_YELLOW);
  s.drawString("BT", 176, 10);
  if (automode::enabled()) {
    s.setTextColor(TFT_GREEN);
    s.drawString("AUTO", 194, 10);
  }
  if (audio::isPlaying()) {
    s.setTextColor(TFT_ORANGE);
    s.drawString(audio::output() == audio::OUT_SPEAKER ? "SPK" : "SND", 222, 10);
  }

  // right: battery percentage + glyph
  int level = M5.Power.getBatteryLevel();
  bool charging = M5.Power.isCharging();
  char pb[8];
  if (level < 0)
    strcpy(pb, "--");
  else
    snprintf(pb, sizeof(pb), "%d%%", level);
  s.setTextDatum(textdatum_t::middle_right);
  s.setTextColor(TFT_WHITE);
  s.drawString(pb, 282, 10);
  drawBatteryGlyph(s, 288, 4, level, charging);

  s.pushSprite(0, STAT_Y);
}

static void redrawAll() {
  M5.Display.fillScreen(TFT_BLACK);
  drawTabBar();
  drawContent();
  drawStatus();
}

// ----------------------------------------------------------------------------
// Touch handling
// ----------------------------------------------------------------------------
static int gridHit(int tx, int ty) {
  if (ty < CONTENT_Y0 || ty >= CONTENT_Y1) return -1;
  int col = tx / cellW();
  int row = (ty - CONTENT_Y0) / cellH();
  if (col < 0 || col >= GRID_COLS || row < 0 || row >= GRID_ROWS) return -1;
  return row * GRID_COLS + col;
}

static void handleSoundTouch(int tx, int ty) {
  int n = audio::soundCount();
  for (int slot = 0; slot < SND_PER_PAGE; slot++) {
    int i = g_soundPage * SND_PER_PAGE + slot;
    if (i < n && soundTile(slot).hit(tx, ty)) {
      g_soundSel = i;
      drawSoundTab();
      return;
    }
  }
  if (SND_PLAY.hit(tx, ty)) {
    if (audio::isPlaying())
      audio::stop();
    else
      audio::play(g_soundSel);
  } else if (SND_VOL_DOWN.hit(tx, ty)) {
    audio::setVolume(audio::volume() - 1);
  } else if (SND_VOL_UP.hit(tx, ty)) {
    audio::setVolume(audio::volume() + 1);
  } else if (SND_INFO.hit(tx, ty) && soundPages() > 1) {
    g_soundPage = (g_soundPage + 1) % soundPages();
  } else {
    return;
  }
  drawSoundTab();
}

static void handleSetupTouch(int tx, int ty) {
  if (ty < SETUP_Y0) {  // segment row
    SetupPage p = tx < 160 ? SETUP_AUTO : SETUP_BT;
    if (p != g_setupPage) {
      g_setupPage = p;
      drawSetupTab();
    }
    return;
  }

  if (g_setupPage == SETUP_AUTO) {
    if (AUTO_MAIN.hit(tx, ty)) {
      automode::setEnabled(!automode::enabled());
    } else if (AUTO_TOGGLES[0].hit(tx, ty)) {
      automode::setSounds(!automode::sounds());
    } else if (AUTO_TOGGLES[1].hit(tx, ty)) {
      automode::setEyes(!automode::eyes());
    } else if (AUTO_TOGGLES[2].hit(tx, ty)) {
      automode::setColors(!automode::colors());
    } else {
      int p = -1;
      for (int i = 0; i < automode::PACE_COUNT; i++)
        if (AUTO_PACE[i].hit(tx, ty)) p = i;
      if (p < 0) return;
      automode::setPace((automode::Pace)p);
    }
    drawAutoPage();
    drawStatus();
    return;
  }

  // Bluetooth page
  if (BT_SCAN_BTN.hit(tx, ty)) {
    g_btScroll = 0;
    audio::btScan();
  } else if (BT_FORGET_BTN.hit(tx, ty)) {
    audio::btForget();
  } else if (BT_UP_BTN.hit(tx, ty)) {
    g_btScroll = max(0, g_btScroll - 1);
  } else if (BT_DOWN_BTN.hit(tx, ty)) {
    g_btScroll++;  // clamped while drawing
  } else if (ty >= BT_LIST_Y && ty < BT_LIST_Y + BT_ROWS * BT_ROW_H) {
    int i = g_btScroll + (ty - BT_LIST_Y) / BT_ROW_H;
    if (i >= audio::btDeviceCount()) return;
    audio::btConnect(i);
  } else {
    return;
  }
  drawBtPage();
}

static void handleTouch() {
  M5.update();
  auto t = M5.Touch.getDetail();

  // ---- tab bar: discrete tap ----
  if (t.wasPressed() && t.y < TAB_H) {
    int tw = 320 / TAB_COUNT;
    int idx = t.x / tw;
    if (idx >= 0 && idx < TAB_COUNT && (Tab)idx != g_tab) {
      g_tab = (Tab)idx;
      drawTabBar();
      drawContent();
    }
    return;
  }

  // ---- content area ----
  if (g_tab == TAB_AIM && g_mode == MODE_TOUCH && t.isPressed()) {
    int dx = t.x - PAD_CX, dy = t.y - PAD_CY;
    float dist = sqrtf((float)(dx * dx + dy * dy));
    if (dist <= PAD_R + 12) {
      if (dist > PAD_R) {
        dx = (int)(dx * PAD_R / dist);
        dy = (int)(dy * PAD_R / dist);
        dist = PAD_R;
      }
      g_gazeX = constrain((int16_t)(dx * 1000 / PAD_R), GAZE_MIN, GAZE_MAX);
      g_gazeY = constrain((int16_t)(dy * 1000 / PAD_R), GAZE_MIN, GAZE_MAX);
      g_confidence = 100;
      g_detected = dist > 10;  // tap dead-center -> recenter / idle
      g_source = GAZE_SRC_TOUCH;
    }
  } else if (g_tab == TAB_COLOR && t.wasPressed()) {
    int i = gridHit(t.x, t.y);
    if (i >= 0 && i < 8) {
      applyColor(i, true);
      drawColorTab();
    }
  } else if (g_tab == TAB_ACTION && t.wasPressed()) {
    int i = gridHit(t.x, t.y);
    if (i >= 0 && i < 8) {
      sendAction(ACTIONS[i].action);
      g_flashCell = i;
      g_flashUntil = millis() + 150;
      drawActionTab();
    }
  } else if (g_tab == TAB_SOUND && t.wasPressed()) {
    handleSoundTouch(t.x, t.y);
  } else if (g_tab == TAB_SETUP && t.wasPressed()) {
    handleSetupTouch(t.x, t.y);
  }
}

// ----------------------------------------------------------------------------
// Setup / loop
// ----------------------------------------------------------------------------
void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  Serial.begin(115200);

  Serial2.begin(UNITV2_BAUD, SERIAL_8N1, UNITV2_RX_PIN, UNITV2_TX_PIN);

  M5.Display.setRotation(1);  // landscape, 320x240

  // off-screen buffers for flicker-free dynamic areas
  // in PSRAM: internal RAM is needed by Wi-Fi + the Bluetooth stack
  g_padSpr.setPsram(true);
  g_padSpr.setColorDepth(16);
  g_padSpr.createSprite(PAD_BOX, PAD_BOX);
  g_statusSpr.setPsram(true);
  g_statusSpr.setColorDepth(16);
  g_statusSpr.createSprite(320, 240 - STAT_Y);

  initEspNow();
  loadColor();  // restore saved iris color and broadcast it
  audio::begin();  // after ESP-NOW: Wi-Fi and Bluetooth share the radio (coexistence)
  automode::begin({sendAction, autoRandomColor, autoRestoreColor});
  redrawAll();

  Serial.println("[core2] started");
}

void loop() {
  uint32_t now = millis();

  pollUnitV2();
  pollSimSerial();  // accept simulated UnitV2 JSON over USB (tools/unitv2_sim.py)

  // Signed millis() comparison: parseUnitV2Line() (called above) sets
  // g_lastCameraMs = millis() AFTER `now` was captured, so it can be a few ms
  // ahead of `now`. An unsigned (now - g_lastCameraMs) would then underflow and
  // falsely read as "stale", flipping the mode every loop. The (int32_t) cast
  // makes a small negative delta read correctly as fresh.
  bool cameraFresh =
      g_lastCameraMs != 0 && (int32_t)(now - g_lastCameraMs) < (int32_t)CAMERA_TIMEOUT_MS;

  // ---- dynamic mode transition (UI tabs stay valid in both modes) ----
  Mode wanted = cameraFresh ? MODE_CAMERA : MODE_TOUCH;
  if (wanted != g_mode) {
    g_mode = wanted;
    if (g_mode == MODE_TOUCH) g_source = GAZE_SRC_TOUCH;
    if (g_tab == TAB_AIM) drawAimTab();  // only the AIM tab differs by mode
    drawStatus();
  }

  handleTouch();
  audio::update();
  automode::update(now);

  // redraw SOUND / SETUP-BT when playback or Bluetooth state changes underneath
  static int lastPlaying = -2;
  int playing = audio::isPlaying() ? audio::playingIndex() : -1;
  if (playing != lastPlaying) {
    lastPlaying = playing;
    if (g_tab == TAB_SOUND) drawSoundTab();
  }
  static uint32_t lastBtVersion = 0;
  static uint32_t lastBtDraw = 0;
  if (audio::btListVersion() != lastBtVersion && now - lastBtDraw > 300) {
    lastBtVersion = audio::btListVersion();
    lastBtDraw = now;
    if (g_tab == TAB_SETUP && g_setupPage == SETUP_BT) drawBtPage();
  }

  // clear action button flash
  if (g_flashCell >= 0 && (int32_t)(now - g_flashUntil) >= 0) {
    g_flashCell = -1;
    if (g_tab == TAB_ACTION) drawActionTab();
  }

  // ---- broadcast gaze only when it changes (+ slow keepalive) ----
  static int16_t lastTxX = 0, lastTxY = 0;
  static uint8_t lastTxDet = 0xFF, lastTxSrc = 0xFF;
  bool gazeChanged = abs(g_gazeX - lastTxX) > GAZE_DEADBAND ||
                     abs(g_gazeY - lastTxY) > GAZE_DEADBAND ||
                     (g_detected ? 1 : 0) != lastTxDet ||
                     (uint8_t)g_source != lastTxSrc;
  if (gazeChanged || (now - g_lastSendMs) >= GAZE_KEEPALIVE_MS) {
    sendGaze();
    g_lastSendMs = now;
    lastTxX = g_gazeX;
    lastTxY = g_gazeY;
    lastTxDet = g_detected ? 1 : 0;
    lastTxSrc = (uint8_t)g_source;
  }

  // ---- config: sent immediately on change (applyColor). A slow heartbeat keeps
  //      eyes that are powered on AFTER the Core2 in sync with the saved color. ----
  if (now - g_lastConfigMs >= 2000) {
    sendConfig();
    g_lastConfigMs = now;
  }

  // ---- autonomous SYNCHRONIZED blink: the Core2 conducts idle blinks so BOTH
  //      eyes blink together. A broadcast ACT_BLINK reaches them within ms, whereas
  //      each eye's own random blink timer drifts independently. Eyes fall back to
  //      self-blinking only when they hear no Core2 (true standalone). ----
  static uint32_t nextBlinkMs = 0;
  if (nextBlinkMs == 0) nextBlinkMs = now + 5000;
  if ((int32_t)(now - nextBlinkMs) >= 0) {
    sendAction(ACT_BLINK);
    nextBlinkMs = now + 5000 + (esp_random() % 7000);  // 5 .. 12 s (half as often)
  }

  // ---- periodic UI refresh ----
  static uint32_t lastUi = 0;
  if (now - lastUi > 60) {
    drawAimMarker();
    lastUi = now;
  }
  static uint32_t lastStatus = 0;
  if (now - lastStatus > 250) {
    drawStatus();
    lastStatus = now;
  }
}
