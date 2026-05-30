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
static LGFX_Sprite canvas(&lcd);    // off-screen buffer for flicker-free drawing
static LGFX_Sprite irisSpr(&lcd);   // precomputed iris texture (rebuilt on color change)
static LGFX_Sprite scleraSpr(&lcd); // baked spherical sclera (built once, in PSRAM)

static const int SCREEN = 240;
static const int CX = SCREEN / 2;  // 120
static const int CY = SCREEN / 2;

// Eye geometry (pixels)
static const int SCLERA_R = 116;
static const int IRIS_R = 54;
static const int PUPIL_R = 26;
static const int MAX_PUPIL_OFFSET = 46;  // how far the pupil can travel from center

// Colors
static const uint16_t COL_BG = 0x0000;  // black

// Sclera base tone — warm off-white (not pure white). Shaded as a lit sphere in
// buildSclera(); these are just the bright base the shading scales.
static const int SCLERA_CR = 250, SCLERA_CG = 249, SCLERA_CB = 244;

// Iris base color (configurable via CONFIG messages). Defaults to blue.
static uint8_t g_irisR = 0x20, g_irisG = 0x60, g_irisB = 0xFF;

static inline uint16_t rgb565(int r, int g, int b) {
  if (r < 0) r = 0; else if (r > 255) r = 255;
  if (g < 0) g = 0; else if (g > 255) g = 255;
  if (b < 0) b = 0; else if (b > 255) b = 255;
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
// Iris base color scaled by a brightness factor (1.0 = base color).
static inline uint16_t irisShade(float f) {
  return rgb565((int)(g_irisR * f), (int)(g_irisG * f), (int)(g_irisB * f));
}
// Linear blend between two RGB triples by t in [0,1].
static inline uint16_t mix565(int r1, int g1, int b1, int r2, int g2, int b2, float t) {
  return rgb565((int)(r1 + (r2 - r1) * t), (int)(g1 + (g2 - g1) * t),
                (int)(b1 + (b2 - b1) * t));
}
static void setIrisColor(uint8_t r, uint8_t g, uint8_t b) {
  g_irisR = r;
  g_irisG = g;
  g_irisB = b;
}

// --- Stage 2: precomputed photo-style iris texture --------------------------
// Rendered once per color change into a small sprite, then blitted (with a
// transparent key) each frame. Pixels outside the iris radius are the key color.
static const int IRIS_TEX = 2 * IRIS_R + 4;  // 112
static const int IRIS_TC = IRIS_TEX / 2;     // texture center
static const uint16_t IRIS_KEY = 0xF81F;     // magenta transparent key (never produced by iris)
static bool g_irisDirty = true;

static uint32_t hash2(int x, int y) {
  uint32_t h = (uint32_t)(x * 374761393 + y * 668265263);
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

// Build the iris texture from the current base color. ~one-time cost on change.
static void buildIrisTexture() {
  if (irisSpr.width() == 0) {
    irisSpr.setColorDepth(16);
    if (!irisSpr.createSprite(IRIS_TEX, IRIS_TEX)) {
      Serial.println("[eye] iris texture alloc failed");
      return;
    }
  }
  irisSpr.fillSprite(IRIS_KEY);
  irisSpr.startWrite();
  for (int y = 0; y < IRIS_TEX; y++) {
    int dy = y - IRIS_TC;
    for (int x = 0; x < IRIS_TEX; x++) {
      int dx = x - IRIS_TC;
      float rr = sqrtf((float)(dx * dx + dy * dy));
      if (rr > IRIS_R) continue;                  // transparent outside the iris
      float rn = rr / IRIS_R;                      // 0 center .. 1 limbus
      float ang = atan2f((float)dy, (float)dx);    // -pi..pi

      float f = 0.58f + (1.0f - rn) * 0.55f;       // base: darker outer, lighter inner
      // collarette: a brighter ring partway out
      f += expf(-powf((rn - 0.42f) * 6.0f, 2.0f)) * 0.32f;
      // limbal ring: strong darkening at the outer edge
      if (rn > 0.88f) f *= 0.40f;
      else if (rn > 0.78f) f *= 0.72f;
      // radial fibers: layered angular striations, stronger toward the edge
      float fib = sinf(ang * 50.0f) * 0.5f + sinf(ang * 27.0f + 1.7f) * 0.35f +
                  sinf(ang * 13.0f + 0.6f) * 0.20f;
      f += fib * (0.16f * rn);
      // crypts: irregular blotches concentrated near the collarette
      uint32_t hn = hash2((int)(ang * 22.0f), (int)(rn * 18.0f));
      f += (((hn & 0xFF) / 255.0f) - 0.5f) * 0.14f * (1.0f - fabsf(rn - 0.5f) * 1.6f);

      if (f < 0.12f) f = 0.12f;
      else if (f > 1.40f) f = 1.40f;
      // slight desaturation toward the limbus (mix base color toward gray)
      float desat = rn * 0.18f;
      int base = (int)((g_irisR + g_irisG + g_irisB) / 3);
      int rC = (int)((g_irisR * (1 - desat) + base * desat) * f);
      int gC = (int)((g_irisG * (1 - desat) + base * desat) * f);
      int bC = (int)((g_irisB * (1 - desat) + base * desat) * f);
      uint16_t col = rgb565(rC, gC, bC);
      if (col == IRIS_KEY) col = rgb565(rC, gC, bC - 8);  // never collide with the key
      irisSpr.writePixel(x, y, col);
    }
  }
  irisSpr.endWrite();
  g_irisDirty = false;
}

// The eyeball is a rigid sphere: iris AND sclera (with veins) rotate together.
// We bake an eyeball texture LARGER than the visible aperture and shift it by the
// same offset as the iris each frame, so the white + veins move with the gaze
// without a gap appearing at the trailing edge.
static const int R_EYE = SCLERA_R + MAX_PUPIL_OFFSET + 4;  // 166: eyeball texture radius
static const int EYE_TEX = 2 * R_EYE;                      // 332
static const int ETC = R_EYE;                              // texture center

// Faint vascular veins on the eyeball surface, baked once (they move with it).
static void drawVeins() {
  static const float ang0[6] = {2.7f, 3.5f, -0.35f, 0.5f, 2.1f, -1.0f};
  for (int v = 0; v < 6; v++) {
    float a = ang0[v];
    float ca = cosf(a), sa = sinf(a);
    float r0 = 112, r1 = 62;  // from near the visible rim inward
    uint16_t col = rgb565(198, 150, 150);  // faint desaturated red
    float px2 = ETC + ca * r0, py2 = ETC + sa * r0;
    for (int s = 1; s <= 5; s++) {
      float t = s / 5.0f;
      float r = r0 + (r1 - r0) * t;
      float wob = sinf(t * 6.0f + v) * 5.0f;
      float nx = ETC + ca * r - sa * wob;
      float ny = ETC + sa * r + ca * wob;
      scleraSpr.drawLine((int)px2, (int)py2, (int)nx, (int)ny, col);
      if (s == 3)  // a small side branch
        scleraSpr.drawLine((int)nx, (int)ny, (int)(nx + (v % 2 ? 13 : -13)),
                           (int)(ny + (v % 2 ? 9 : -7)), col);
      px2 = nx;
      py2 = ny;
    }
  }
}

// Build the spherical eyeball texture once (warm off-white, quadratic spherical
// falloff so the corneal centre is brightest, soft anti-aliased rim, veins).
// Lives in PSRAM. Moves with the gaze in drawEye().
static void buildSclera() {
  scleraSpr.setColorDepth(16);
  scleraSpr.setPsram(true);
  if (!scleraSpr.createSprite(EYE_TEX, EYE_TEX)) {
    Serial.println("[eye] sclera sprite alloc failed — using procedural fallback");
    return;
  }
  scleraSpr.fillScreen(COL_BG);
  scleraSpr.startWrite();
  for (int y = 0; y < EYE_TEX; y++) {
    int dy = y - ETC;
    for (int x = 0; x < EYE_TEX; x++) {
      int dx = x - ETC;
      float rr = sqrtf((float)(dx * dx + dy * dy));
      if (rr > R_EYE) continue;  // black outside the eyeball

      float rn = rr / (float)R_EYE;          // 0 centre .. 1 edge
      float sh = 1.03f - rn * rn * 0.55f;    // quadratic spherical falloff (bright centre)
      if (rn > 0.92f) sh *= 1.0f - (rn - 0.92f) / 0.08f * 0.9f;  // soft anti-aliased rim
      if (sh < 0.14f) sh = 0.14f;

      float pink = dy > 0 ? (dy / (float)R_EYE) * 0.10f : 0.0f;  // faint warm tint low
      int R = (int)(SCLERA_CR * sh + pink * 22);
      int G = (int)(SCLERA_CG * sh - pink * 6);
      int B = (int)(SCLERA_CB * sh - pink * 12);
      scleraSpr.writePixel(x, y, rgb565(R, G, B));
    }
  }
  scleraSpr.endWrite();
  drawVeins();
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

static void scheduleBlink(uint32_t now) { nextBlinkMs = now + (uint32_t)randRange(5000, 12000); }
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

  // ---- sclera: blit the baked eyeball, shifted by the SAME offset as the iris
  //      so white + veins rotate with the gaze (rigid eyeball) ----
  if (scleraSpr.width() > 0) {
    scleraSpr.pushSprite(&canvas, px - ETC, py - ETC);  // eyeball centre -> (px,py)
  } else {
    canvas.fillCircle(px, py, SCLERA_R, rgb565(SCLERA_CR, SCLERA_CG, SCLERA_CB));
    for (int i = 0; i < 22; i++)
      canvas.drawCircle(px, py, SCLERA_R - i,
                        mix565(150, 158, 170, SCLERA_CR, SCLERA_CG, SCLERA_CB, i / 21.0f));
  }

  // ---- iris: blit the precomputed photo texture (transparent outside) ----
  if (irisSpr.width() > 0) {
    irisSpr.pushSprite(&canvas, px - IRIS_TC, py - IRIS_TC, IRIS_KEY);
  } else {
    canvas.fillCircle(px, py, IRIS_R, irisShade(0.9f));  // fallback if alloc failed
  }

  // ---- pupil ----
  canvas.fillCircle(px, py, pupilR, COL_BG);
  canvas.drawCircle(px, py, pupilR + 1, irisShade(0.22f));  // subtle dark rim

  // ---- corneal dome highlights (glassy, 3D) ----
  canvas.fillCircle(px - 15, py - 19, 8, rgb565(235, 238, 245));  // soft main catch-light
  canvas.fillCircle(px - 13, py - 17, 4, rgb565(255, 255, 255));  // sharp core
  canvas.fillCircle(CX + 26, CY + 30, 5, rgb565(208, 214, 226));  // faint wet sclera reflection

  // ---- eyelids: curved upper/lower lids for blink/squint ----
  if (lidOpen < 0.995f) {
    const uint16_t LID = rgb565(38, 30, 34);  // dark warm lid
    const int RLID = 240;                      // big radius -> gentle curve
    float c = 1.0f - lidOpen;                  // 0 open .. 1 closed
    int topEdge = (int)((CY - SCLERA_R - 8) + c * (SCLERA_R + 8));
    int botEdge = (int)((CY + SCLERA_R + 8) - c * (SCLERA_R + 8));
    canvas.fillCircle(CX, topEdge - RLID, RLID, LID);  // upper lid (curves down)
    canvas.fillCircle(CX, botEdge + RLID, RLID, LID);  // lower lid (curves up)
  }

  // ---- round bezel mask: clean black rim outside the eyeball ----
  for (int i = 1; i <= 6; i++) canvas.drawCircle(CX, CY, SCLERA_R + i, COL_BG);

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
  buildSclera();                   // bake the spherical eyeball once (PSRAM)
  buildIrisTexture();              // render the initial iris texture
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
    g_irisDirty = true;
  }
  if (g_irisDirty) buildIrisTexture();  // regenerate the iris texture on color change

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
  delay(8);  // frame pacing; the SPI push is the real fps limit
}
