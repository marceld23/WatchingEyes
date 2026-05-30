// eye_main.cpp — Waveshare ESP32-S3-LCD-1.28 "eye".
//
// Receives messages over ESP-NOW from the Core2 and renders an animated eye:
//   GAZE   -> pupil follows the gaze direction (camera or touch driven)
//   CONFIG -> sets appearance (iris color)
//   ACTION -> plays a transient expression (blink, wink, roll, cross, ...) as an
//             overlay, then resumes following the gaze. This keeps actions fully
//             compatible with a live UnitV2 camera stream underneath.
//
// Build with -D EYE_LEFT or -D EYE_RIGHT (set per env in platformio.ini).

#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

#include "display_config.h"
#include "gaze_protocol.h"

#if defined(EYE_LEFT)
static const char* kEyeName = "LEFT";
static const bool kIsLeft = true;
#elif defined(EYE_RIGHT)
static const char* kEyeName = "RIGHT";
static const bool kIsLeft = false;
#else
#error "Define EYE_LEFT or EYE_RIGHT (set via build_flags in platformio.ini)"
#endif

// ----------------------------------------------------------------------------
// Display
// ----------------------------------------------------------------------------
static WaveshareLCD lcd;
static LGFX_Sprite canvas(&lcd);  // off-screen buffer for flicker-free drawing

static const int SCREEN = 240;
static const int CX = SCREEN / 2;  // 120
static const int CY = SCREEN / 2;

// Eye geometry (pixels)
static const int SCLERA_R = 116;
static const int IRIS_R = 54;
static const int PUPIL_R = 26;
static const int MAX_PUPIL_OFFSET = 46;  // how far the pupil can travel from center

// Colors
static const uint16_t COL_BG = 0x0000;      // black
static const uint16_t COL_SCLERA = 0xFFFF;  // white
static const uint16_t COL_PUPIL = 0x0000;   // black
static const uint16_t COL_HILITE = 0xFFFF;  // catch-light

// Iris color is configurable (CONFIG messages). Defaults to blue.
static uint16_t g_irisColor = 0x041F;
static uint16_t g_irisRing = 0x021A;

static uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
static void setIrisColor(uint8_t r, uint8_t g, uint8_t b) {
  g_irisColor = rgb565(r, g, b);
  g_irisRing = rgb565(r / 2, g / 2, b / 2);  // darker rim
}

// ----------------------------------------------------------------------------
// Shared state updated from the ESP-NOW receive callback
// ----------------------------------------------------------------------------
struct NetState {
  volatile int16_t gazeX = 0;
  volatile int16_t gazeY = 0;
  volatile bool detected = false;
  volatile uint32_t lastPacketMs = 0;

  // appearance (applied in loop)
  volatile bool configDirty = false;
  volatile uint8_t cfgR = 0, cfgG = 0, cfgB = 0;

  // pending action
  volatile uint8_t action = ACT_NONE;
  volatile uint16_t actionId = 0;
  volatile uint16_t actionDur = 0;
  volatile bool actionPending = false;
};
static NetState g_net;

static const uint32_t SIGNAL_TIMEOUT_MS = 1500;  // no gaze packets -> go idle

// ----------------------------------------------------------------------------
// ESP-NOW receive
// ----------------------------------------------------------------------------
static void handlePacket(const uint8_t* data, int len) {
  if (len < 1) return;
  switch (data[0]) {
    case MSG_GAZE: {
      if (len != (int)sizeof(GazePacket)) return;
      GazePacket pkt;
      memcpy(&pkt, data, sizeof(pkt));
      g_net.gazeX = constrain(pkt.gazeX, GAZE_MIN, GAZE_MAX);
      g_net.gazeY = constrain(pkt.gazeY, GAZE_MIN, GAZE_MAX);
      g_net.detected = pkt.detected != 0;
      g_net.lastPacketMs = millis();
      break;
    }
    case MSG_CONFIG: {
      if (len != (int)sizeof(ConfigPacket)) return;
      ConfigPacket pkt;
      memcpy(&pkt, data, sizeof(pkt));
      g_net.cfgR = pkt.irisR;
      g_net.cfgG = pkt.irisG;
      g_net.cfgB = pkt.irisB;
      g_net.configDirty = true;
      break;
    }
    case MSG_ACTION: {
      if (len != (int)sizeof(ActionPacket)) return;
      ActionPacket pkt;
      memcpy(&pkt, data, sizeof(pkt));
      g_net.action = pkt.action;
      g_net.actionId = pkt.actionId;
      g_net.actionDur = pkt.durationMs;
      g_net.actionPending = true;
      break;
    }
    default:
      break;
  }
}

#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
static void onEspNowRecv(const esp_now_recv_info_t*, const uint8_t* data, int len) {
  handlePacket(data, len);
}
#else
static void onEspNowRecv(const uint8_t*, const uint8_t* data, int len) {
  handlePacket(data, len);
}
#endif

static void initEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(GAZE_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("[eye] esp_now_init failed");
    return;
  }
  esp_now_register_recv_cb(onEspNowRecv);
  Serial.printf("[eye] %s ready, channel %u, MAC %s\n", kEyeName,
                GAZE_WIFI_CHANNEL, WiFi.macAddress().c_str());
}

// ----------------------------------------------------------------------------
// Animation state (main loop only)
// ----------------------------------------------------------------------------
static float curX = 0, curY = 0;  // current pupil position in gaze units
static float tgtX = 0, tgtY = 0;  // gaze target in gaze units
static float lidOpen = 1.0f;      // 1 = open, 0 = closed
static int pupilScale100 = 100;   // pupil radius scale (%) for wide/squint
static uint32_t nextBlinkMs = 0;
static uint32_t nextIdleMoveMs = 0;
static bool blinking = false;
static uint32_t blinkStartMs = 0;

// Active action overlay
static uint8_t actType = ACT_NONE;
static uint16_t actLastId = 0;
static uint32_t actStartMs = 0;
static uint32_t actDurMs = 0;

// Tiny deterministic PRNG; seeded differently per role so the eyes don't drift
// in perfect lockstep when idle.
#if defined(EYE_LEFT)
static uint32_t rngState = 0xA5A5u;
#else
static uint32_t rngState = 0x5A5Au;
#endif
static uint32_t xrand() {
  rngState ^= rngState << 13;
  rngState ^= rngState >> 17;
  rngState ^= rngState << 5;
  return rngState;
}
static float randRange(float lo, float hi) {
  return lo + (hi - lo) * ((xrand() & 0xFFFF) / 65535.0f);
}

static void scheduleBlink(uint32_t now) { nextBlinkMs = now + (uint32_t)randRange(2500, 6000); }
static void scheduleIdleMove(uint32_t now) { nextIdleMoveMs = now + (uint32_t)randRange(900, 2600); }

// Default duration per action if the sender passes 0.
static uint32_t defaultDuration(uint8_t a) {
  switch (a) {
    case ACT_BLINK:
    case ACT_WINK_LEFT:
    case ACT_WINK_RIGHT: return 200;
    case ACT_ROLL: return 1200;
    case ACT_CROSS: return 1500;
    case ACT_WIDE: return 900;
    case ACT_SQUINT: return 1200;
    case ACT_LOOK_AROUND: return 1400;
    default: return 600;
  }
}

static void startAction(uint8_t a, uint16_t dur, uint32_t now) {
  actType = a;
  actStartMs = now;
  actDurMs = dur ? dur : defaultDuration(a);
}

// Apply the active action as an overlay. Modifies the pupil position (override
// in gaze units via ax/ay when actOverridesGaze is true), the lid, and pupil
// scale. Returns false when the action just finished.
static bool applyAction(uint32_t now, float& ax, float& ay, bool& overrideGaze) {
  if (actType == ACT_NONE) return false;
  float t = (now - actStartMs) / (float)actDurMs;  // 0..1 progress
  if (t >= 1.0f) {
    actType = ACT_NONE;
    pupilScale100 = 100;
    return false;
  }

  switch (actType) {
    case ACT_BLINK:
      lidOpen = fabsf(t - 0.5f) * 2.0f;  // close then open
      break;
    case ACT_WINK_LEFT:
      if (kIsLeft) lidOpen = fabsf(t - 0.5f) * 2.0f;  // only the left eye closes
      break;
    case ACT_WINK_RIGHT:
      if (!kIsLeft) lidOpen = fabsf(t - 0.5f) * 2.0f;  // only the right eye closes
      break;
    case ACT_ROLL: {
      float ang = t * 2.0f * PI - PI / 2.0f;  // start at top, go clockwise
      ax = cosf(ang) * 900.0f;
      ay = sinf(ang) * 900.0f;
      overrideGaze = true;
      break;
    }
    case ACT_CROSS: {
      // Cross-eyes: both pupils point inward toward the nose. The LEFT device's
      // pupil moves right (+X), the RIGHT device's pupil moves left (-X).
      // Assumes the left eye is physically mounted on the left. Ease in, hold,
      // ease out so it reads as a deliberate squint inward.
      float amt = (t < 0.3f) ? (t / 0.3f) : (t > 0.8f ? (1.0f - t) / 0.2f : 1.0f);
      float inward = (kIsLeft ? 1.0f : -1.0f) * amt * 850.0f;
      ax = inward;
      ay = amt * 250.0f;  // look slightly down, as people do when crossing eyes
      overrideGaze = true;
      break;
    }
    case ACT_WIDE:
      lidOpen = 1.0f;
      pupilScale100 = 70 + (int)(30 * sinf(t * PI));  // pupil briefly shrinks
      break;
    case ACT_SQUINT:
      lidOpen = 0.40f;
      break;
    case ACT_LOOK_AROUND: {
      // dart: left, right, center over the duration
      float phase = t * 3.0f;
      if (phase < 1.0f) ax = -800;
      else if (phase < 2.0f) ax = 800;
      else ax = 0;
      ay = -200;
      overrideGaze = true;
      break;
    }
    default:
      break;
  }
  return true;
}

// ----------------------------------------------------------------------------
// Rendering
// ----------------------------------------------------------------------------
static void drawEye() {
  canvas.fillScreen(COL_BG);

  float ox = (curX / 1000.0f) * MAX_PUPIL_OFFSET;
  float oy = (curY / 1000.0f) * MAX_PUPIL_OFFSET;
  float dist = sqrtf(ox * ox + oy * oy);
  if (dist > MAX_PUPIL_OFFSET) {
    ox = ox * MAX_PUPIL_OFFSET / dist;
    oy = oy * MAX_PUPIL_OFFSET / dist;
  }
  int px = CX + (int)ox;
  int py = CY + (int)oy;
  int pupilR = PUPIL_R * pupilScale100 / 100;

  // Sclera
  canvas.fillCircle(CX, CY, SCLERA_R, COL_SCLERA);
  // Iris
  canvas.fillCircle(px, py, IRIS_R, g_irisColor);
  canvas.drawCircle(px, py, IRIS_R, g_irisRing);
  canvas.drawCircle(px, py, IRIS_R - 1, g_irisRing);
  // Pupil
  canvas.fillCircle(px, py, pupilR, COL_PUPIL);
  // Catch-light highlight (upper-left of the pupil)
  canvas.fillCircle(px - 9, py - 9, 6, COL_HILITE);

  // Eyelids: black caps from top and bottom that close in for a blink/squint.
  int closed = (int)((1.0f - lidOpen) * (SCLERA_R + 4));
  if (closed > 0) {
    canvas.fillRect(0, 0, SCREEN, closed, COL_BG);
    canvas.fillRect(0, SCREEN - closed, SCREEN, closed, COL_BG);
  }

  // Keep the corners outside the round bezel black.
  canvas.drawCircle(CX, CY, SCLERA_R + 1, COL_BG);

  canvas.pushSprite(0, 0);
}

// ----------------------------------------------------------------------------
// Setup / loop
// ----------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(50);

  lcd.init();
  lcd.setRotation(0);

  // Turn the backlight on directly (bulletproof; no PWM/LEDC dependency).
  pinMode(PIN_LCD_BL, OUTPUT);
  digitalWrite(PIN_LCD_BL, HIGH);

  lcd.fillScreen(COL_BG);

  canvas.setColorDepth(16);
  if (!canvas.createSprite(SCREEN, SCREEN)) {
    Serial.println("[eye] sprite alloc failed — drawing directly");
  }

  setIrisColor(0x20, 0x60, 0xFF);  // default blue until first CONFIG arrives
  initEspNow();

  uint32_t now = millis();
  scheduleBlink(now);
  scheduleIdleMove(now);
}

void loop() {
  uint32_t now = millis();

  // ---- apply config from network ----
  if (g_net.configDirty) {
    g_net.configDirty = false;
    setIrisColor(g_net.cfgR, g_net.cfgG, g_net.cfgB);
  }

  // ---- accept a new action (dedupe by id) ----
  if (g_net.actionPending && g_net.actionId != actLastId) {
    actLastId = g_net.actionId;
    g_net.actionPending = false;
    startAction(g_net.action, g_net.actionDur, now);
  }

  // Signed compare: lastPacketMs is set in the ESP-NOW callback and may run a few
  // ms ahead of `now`; an unsigned subtraction would underflow and blink/idle would
  // flicker. The (int32_t) cast reads a small negative delta correctly as fresh.
  bool haveSignal = (int32_t)(now - g_net.lastPacketMs) < (int32_t)SIGNAL_TIMEOUT_MS;

  // ---- decide gaze target ----
  if (haveSignal && g_net.detected) {
    tgtX = g_net.gazeX;
    tgtY = g_net.gazeY;
  } else {
    if ((int32_t)(now - nextIdleMoveMs) >= 0) {
      tgtX = randRange(-650, 650);
      tgtY = randRange(-450, 450);
      scheduleIdleMove(now);
    }
  }

  // ---- reset per-frame modifiers, then let an action override them ----
  lidOpen = 1.0f;
  pupilScale100 = 100;
  float ax = 0, ay = 0;
  bool overrideGaze = false;
  bool actionActive = applyAction(now, ax, ay, overrideGaze);

  // ---- ease current pupil toward gaze (or action override) ----
  float dstX = overrideGaze ? ax : tgtX;
  float dstY = overrideGaze ? ay : tgtY;
  float ease;
  if (overrideGaze)
    ease = 0.35f;  // snappy for roll/cross/look
  else
    ease = (haveSignal && g_net.detected) ? 0.22f : 0.06f;
  curX += (dstX - curX) * ease;
  curY += (dstY - curY) * ease;

  // ---- autonomous blink: ONLY as a standalone fallback when no Core2 is heard.
  //      When a Core2 is present it conducts synchronized blinks via ACT_BLINK, so
  //      we suppress the local timer to keep both eyes in lockstep. ----
  if (!actionActive && !haveSignal) {
    if (!blinking && (int32_t)(now - nextBlinkMs) >= 0) {
      blinking = true;
      blinkStartMs = now;
    }
    if (blinking) {
      const uint32_t BLINK_MS = 180;
      float t = (now - blinkStartMs) / (float)BLINK_MS;
      if (t >= 1.0f) {
        blinking = false;
        lidOpen = 1.0f;
        scheduleBlink(now);
      } else {
        lidOpen = fabsf(t - 0.5f) * 2.0f;
      }
    }
  } else {
    blinking = false;  // action-driven, or Core2 conducts blinks
    if (haveSignal) scheduleBlink(now);  // keep deferring so it won't fire instantly on signal loss
  }

  drawEye();
  delay(16);  // ~60 fps cap
}
