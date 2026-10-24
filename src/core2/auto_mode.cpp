// auto_mode.cpp — see auto_mode.h.

#include "auto_mode.h"

#include <Arduino.h>
#include <Preferences.h>
#include <esp_random.h>

#include "audio.h"
#include "gaze_protocol.h"

namespace automode {

struct Range {
  uint32_t minMs, maxMs;
};

// Pause between events, per pace. Sounds get long gaps on purpose.
static const Range SOUND_GAP[PACE_COUNT] = {{20000, 60000}, {45000, 150000}, {120000, 300000}};
static const Range EYES_GAP[PACE_COUNT] = {{3000, 8000}, {5000, 15000}, {10000, 30000}};
static const Range COLOR_GAP[PACE_COUNT] = {{30000, 90000}, {90000, 240000}, {180000, 480000}};
static const char* PACE_NAMES[PACE_COUNT] = {"Short", "Medium", "Long"};

// Weighted expression pool. BLINK is left out: the regular blink keeps running.
struct Weighted {
  uint8_t action;
  uint8_t weight;
};
static const Weighted ACTION_POOL[] = {
    {ACT_LOOK_AROUND, 4}, {ACT_SQUINT, 3},     {ACT_ROLL, 2},  {ACT_WIDE, 2},
    {ACT_WINK_LEFT, 1},   {ACT_WINK_RIGHT, 1}, {ACT_CROSS, 1},
};

static Hooks g_hooks = {};
static Preferences g_prefs;
static bool g_enabled = false;
static bool g_sounds = true;
static bool g_eyes = true;
static bool g_colors = true;
static Pace g_pace = PACE_MEDIUM;
static bool g_colorShifted = false;

static uint32_t g_nextSoundMs = 0;
static uint32_t g_nextEyesMs = 0;
static uint32_t g_nextColorMs = 0;
static int g_lastSound = -1;
static uint8_t g_lastAction = ACT_NONE;

static uint32_t randBetween(uint32_t lo, uint32_t hi) { return lo + esp_random() % (hi - lo + 1); }
static uint32_t gap(const Range* table) { return randBetween(table[g_pace].minMs, table[g_pace].maxMs); }

static void schedule(uint32_t now, bool soon) {
  // after enabling, open with something quick so the mode visibly kicks in
  g_nextSoundMs = now + (soon ? randBetween(5000, 15000) : gap(SOUND_GAP));
  g_nextEyesMs = now + (soon ? randBetween(1500, 4000) : gap(EYES_GAP));
  g_nextColorMs = now + (soon ? randBetween(10000, 30000) : gap(COLOR_GAP));
}

static uint8_t pickAction() {
  int total = 0;
  for (const auto& w : ACTION_POOL) total += w.weight;
  for (int tries = 0; tries < 4; tries++) {
    int r = esp_random() % total;
    for (const auto& w : ACTION_POOL) {
      if (r < w.weight) {
        if (w.action != g_lastAction) return w.action;
        break;
      }
      r -= w.weight;
    }
  }
  return ACT_LOOK_AROUND;
}

static int pickSound() {
  int n = audio::soundCount();
  if (n <= 0) return -1;
  if (n == 1) return 0;
  int s;
  do {
    s = esp_random() % n;
  } while (s == g_lastSound);
  return s;
}

static void save() {
  g_prefs.putBool("on", g_enabled);
  g_prefs.putBool("snd", g_sounds);
  g_prefs.putBool("eyes", g_eyes);
  g_prefs.putBool("col", g_colors);
  g_prefs.putUChar("pace", g_pace);
}

void begin(const Hooks& hooks) {
  g_hooks = hooks;
  g_prefs.begin("we_auto", false);
  g_enabled = g_prefs.getBool("on", false);
  g_sounds = g_prefs.getBool("snd", true);
  g_eyes = g_prefs.getBool("eyes", true);
  g_colors = g_prefs.getBool("col", true);
  g_pace = (Pace)constrain(g_prefs.getUChar("pace", PACE_MEDIUM), 0, PACE_COUNT - 1);
  schedule(millis(), true);
}

void update(uint32_t now) {
  if (!g_enabled) return;

  if ((int32_t)(now - g_nextSoundMs) >= 0) {
    // never cut off a sound the user started (or a long one still playing)
    if (g_sounds && !audio::isPlaying()) {
      int s = pickSound();
      if (s >= 0) {
        audio::play(s);
        g_lastSound = s;
      }
    }
    g_nextSoundMs = now + gap(SOUND_GAP);
  }

  if ((int32_t)(now - g_nextEyesMs) >= 0) {
    if (g_eyes && g_hooks.sendAction) {
      g_lastAction = pickAction();
      g_hooks.sendAction(g_lastAction);
    }
    g_nextEyesMs = now + gap(EYES_GAP);
  }

  if ((int32_t)(now - g_nextColorMs) >= 0) {
    if (g_colors && g_hooks.randomColor) {
      g_hooks.randomColor();
      g_colorShifted = true;
    }
    g_nextColorMs = now + gap(COLOR_GAP);
  }
}

bool enabled() { return g_enabled; }

void setEnabled(bool on) {
  if (on == g_enabled) return;
  g_enabled = on;
  if (on) {
    schedule(millis(), true);
  } else if (g_colorShifted && g_hooks.restoreColor) {
    g_hooks.restoreColor();
    g_colorShifted = false;
  }
  save();
}

bool sounds() { return g_sounds; }
void setSounds(bool on) {
  g_sounds = on;
  save();
}

bool eyes() { return g_eyes; }
void setEyes(bool on) {
  g_eyes = on;
  save();
}

bool colors() { return g_colors; }
void setColors(bool on) {
  g_colors = on;
  if (!on && g_colorShifted && g_hooks.restoreColor) {
    g_hooks.restoreColor();
    g_colorShifted = false;
  }
  save();
}

Pace pace() { return g_pace; }
void setPace(Pace p) {
  g_pace = (Pace)constrain((int)p, 0, PACE_COUNT - 1);
  schedule(millis(), false);
  save();
}

const char* paceName(Pace p) { return PACE_NAMES[constrain((int)p, 0, PACE_COUNT - 1)]; }

}  // namespace automode
