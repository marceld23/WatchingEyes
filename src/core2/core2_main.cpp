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

#include <ArduinoJson.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_random.h>
#include <esp_wifi.h>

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

enum Tab { TAB_AIM, TAB_COLOR, TAB_ACTION, TAB_COUNT };
static Tab g_tab = TAB_AIM;
static const char* kTabNames[TAB_COUNT] = {"AIM", "COLOR", "ACTION"};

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
    d.setTextSize(2);
    d.drawString(kTabNames[i], x + tw / 2, TAB_H / 2);
  }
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

static void drawContent() {
  switch (g_tab) {
    case TAB_AIM: drawAimTab(); break;
    case TAB_COLOR: drawColorTab(); break;
    case TAB_ACTION: drawActionTab(); break;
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
  g_padSpr.setColorDepth(16);
  g_padSpr.createSprite(PAD_BOX, PAD_BOX);
  g_statusSpr.setColorDepth(16);
  g_statusSpr.createSprite(320, 240 - STAT_Y);

  initEspNow();
  loadColor();  // restore saved iris color and broadcast it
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
