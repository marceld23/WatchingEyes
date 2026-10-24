// auto_mode.h — "haunted" autopilot for the Core2.
//
// While enabled, three independent random timers fire:
//   SOUNDS — a random sound effect (never the same twice in a row), long pauses
//   EYES   — a random expression (roll, wink, squint, look-around, ...)
//   COLOR  — a temporary iris color change (not persisted; restored on disable)
// Gaze stays untouched, so the camera / touch pad keep driving where the eyes
// look, and the regular synchronized blink keeps running in core2_main.cpp.

#pragma once

#include <stdint.h>

namespace automode {

enum Pace : uint8_t { PACE_SHORT, PACE_MEDIUM, PACE_LONG, PACE_COUNT };

// Hooks into core2_main.cpp so this module doesn't own ESP-NOW or the palette.
struct Hooks {
  void (*sendAction)(uint8_t action);
  void (*randomColor)();   // switch to a random palette color, not persisted
  void (*restoreColor)();  // back to the saved color
};

void begin(const Hooks& hooks);  // loads settings from NVS
void update(uint32_t now);

bool enabled();
void setEnabled(bool on);
bool sounds();
void setSounds(bool on);
bool eyes();
void setEyes(bool on);
bool colors();
void setColors(bool on);
Pace pace();
void setPace(Pace p);
const char* paceName(Pace p);

}  // namespace automode
