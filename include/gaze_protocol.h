// gaze_protocol.h — shared contract between the Core2 controller and the eyes.
//
// The Core2 broadcasts messages over ESP-NOW; both Waveshare eyes receive the
// very same bytes. Every message starts with a `msgType` byte so the eye can
// tell them apart (they are sent raw, not serialized). Keep these structs
// byte-for-byte identical on every device — only edit here and rebuild all envs.
//
// Three independent layers, by design, so they compose cleanly:
//   GAZE   (continuous, ~30 Hz) — where to look. Source: UnitV2 camera OR touch.
//   CONFIG (on change)          — appearance, e.g. iris color. Persistent.
//   ACTION (one-shot)           — transient expression overlaid on top of gaze
//                                 (blink, wink, roll, cross-eyes, ...). After it
//                                 finishes the eye returns to following the gaze,
//                                 so actions stay compatible with a live camera.

#pragma once

#include <stdint.h>

// All devices must agree on one ESP-NOW Wi-Fi channel. None of them join an AP,
// so channel 1 is a safe default for the whole system.
static const uint8_t GAZE_WIFI_CHANNEL = 1;

// The Core2 sends to the broadcast address so it never needs the eyes' MACs and
// both eyes receive each packet at once.
static const uint8_t GAZE_BROADCAST_ADDR[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// Gaze coordinates are normalized and screen-oriented, independent of camera
// resolution or touch panel size:
//   gazeX: -1000 = far left,  0 = center, +1000 = far right
//   gazeY: -1000 = far up,    0 = center, +1000 = far down
static const int16_t GAZE_MIN = -1000;
static const int16_t GAZE_MAX = 1000;

// First byte of every message: which layer it belongs to.
enum GazeMsgType : uint8_t {
  MSG_GAZE = 1,
  MSG_CONFIG = 2,
  MSG_ACTION = 3,
};

// Origin of the gaze data, for debugging / display on the eye if desired.
enum GazeSource : uint8_t {
  GAZE_SRC_NONE = 0,    // idle / no data
  GAZE_SRC_CAMERA = 1,  // UnitV2 object detection (Core2 Mode A)
  GAZE_SRC_TOUCH = 2,   // manual touch UI (Core2 Mode B)
};

// One-shot expressions. The eye plays these as a timed overlay and then resumes
// following the gaze stream. Wink/cross are role-aware (see eye firmware).
enum EyeAction : uint8_t {
  ACT_NONE = 0,
  ACT_BLINK = 1,       // both eyes blink once
  ACT_WINK_LEFT = 2,   // only the LEFT eye closes
  ACT_WINK_RIGHT = 3,  // only the RIGHT eye closes
  ACT_ROLL = 4,        // pupils roll in a full circle
  ACT_CROSS = 5,       // cross-eyes / "schielen": pupils point inward to the nose
  ACT_WIDE = 6,        // wide-eyed / surprised
  ACT_SQUINT = 7,      // squint (lids half closed)
  ACT_LOOK_AROUND = 8, // quick darting look around
};

// Packed so the layout is identical regardless of compiler/target padding.
#pragma pack(push, 1)

// ~30 Hz "where to look" stream.
struct GazePacket {
  uint8_t msgType;     // = MSG_GAZE
  uint16_t frameId;    // increments per send, lets the eye detect dropped frames
  int16_t gazeX;       // GAZE_MIN..GAZE_MAX, left -> right
  int16_t gazeY;       // GAZE_MIN..GAZE_MAX, up -> down
  uint8_t confidence;  // 0..100 (camera prob, or 100 for manual touch)
  uint8_t detected;    // 1 = look at target, 0 = no target -> idle behavior
  uint8_t source;      // GazeSource
};

// Appearance config (sent on change + periodically so fresh-booted eyes catch up).
struct ConfigPacket {
  uint8_t msgType;  // = MSG_CONFIG
  uint8_t irisR;    // iris color, 0..255
  uint8_t irisG;
  uint8_t irisB;
};

// One-shot expression trigger. The eye acts once per *new* actionId.
struct ActionPacket {
  uint8_t msgType;     // = MSG_ACTION
  uint8_t action;      // EyeAction
  uint16_t actionId;   // increments; dedupe so retransmits don't re-trigger
  uint16_t durationMs; // 0 = let the eye pick a sensible default
};

#pragma pack(pop)

static const uint8_t GAZE_PROTOCOL_VERSION = 2;
