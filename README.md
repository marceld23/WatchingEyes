# WatchingEyes

**A fun project: a pair of creepy, staring eyes you can either remote-control or
let an AI camera steer on its own — completely without soldering.**

Two round displays show googly eyes whose pupils follow you (or whatever the
camera detects). You drive them in one of two ways: **remote-control** them by
hand from a small touch controller, or hand control to **object detection** so
the eyes lock onto people and objects by themselves. Pick an eye color and fire
off expressions (blink, wink, eye-roll, cross-eyes, …) right from the controller.
Every part connects with plug-in cables and runs on USB-C / batteries — there is
**nothing to solder**.

---

Two round displays act as a pair of eyes whose pupils follow a gaze direction.
That gaze direction comes from one of **two sources**:

1. **With AI camera (optional):** An M5Stack UnitV2 detects people/objects, the
   Core2 computes a gaze direction from it and broadcasts it to both eyes.
2. **Without camera (standalone):** If no UnitV2 is connected, the Core2 drives
   the eyes through a small touch UI — you tap/drag the desired gaze direction
   directly on the Core2 display.

The camera is therefore **optional**. On startup the Core2 detects whether a
UnitV2 is connected and automatically picks the matching mode.

Beyond the gaze, the Core2 also acts as a **configurator** for the eyes:

- **Eye color** — pick the iris color from a palette on the Core2 touch screen;
  the choice is broadcast to both eyes and saved across reboots.
- **Expressions / actions** — trigger blink, wink, eye-roll, cross-eyes
  ("schielen"), wide-eyes, squint or a quick look-around from the Core2 UI.

Color and actions work **in both modes**: they sit on independent message layers,
so an action plays as a transient overlay on top of whatever is currently driving
the gaze — including a live UnitV2 camera stream.

```text
                 ┌────────────────────────────┐
                 │ M5Stack UnitV2  (OPTIONAL) │
                 │ SKU: U078-D                │
                 │ Camera + Object Detection  │
                 │ Output: JSON over UART     │
                 └─────────────┬──────────────┘
                               ┊  optional
                               ┊  1× M5Stack Grove / HY2.0-4P cable
                               ┊  UART 115200 8N1
                               ▼
                 ┌────────────────────────────┐
                 │ M5Stack Core2              │
                 │ ESP32, Wi-Fi, touch LCD    │
                 │ Controller + configurator  │
                 │                            │
                 │ Mode A: reads UnitV2 JSON  │
                 │ Mode B: manual touch UI    │
                 │ + color + action UI        │
                 │ → sends ESP-NOW            │
                 └─────────────┬──────────────┘
                               │
                  ESP-NOW radio│
             ┌─────────────────┴─────────────────┐
             ▼                                   ▼
┌────────────────────────────┐      ┌────────────────────────────┐
│ Waveshare ESP32-S3-LCD-1.28│      │ Waveshare ESP32-S3-LCD-1.28│
│ SKU: 26541                 │      │ SKU: 26541                 │
│ Left eye                   │      │ Right eye                  │
│ ESP-NOW receiver + display │      │ ESP-NOW receiver + display │
└────────────────────────────┘      └────────────────────────────┘
```

## Core idea

```text
UnitV2 is optional. If connected → Core2 is wired to the UnitV2.
Everything from the Core2 to the eyes is ESP-NOW.
The displays stay completely wireless in terms of data.
```

The Core2 is the central controller and radio hub. It determines the gaze
direction — either from the UnitV2 detection data or via its own touch UI — and
broadcasts it over ESP-NOW to both eyes. ESP-NOW is a connectionless Wi-Fi
protocol from Espressif for direct communication between ESP devices.

The UnitV2 is not an ESP32 but a Linux-based AI module, and therefore not a
native ESP-NOW sender. That is exactly why the Core2 sits in between — and it
can also run the eyes fully standalone without any camera.

### Operating modes

| Mode | Requirement              | Gaze direction comes from …                            |
| ---- | ------------------------ | ------------------------------------------------------ |
| **A** – Camera     | UnitV2 connected via Grove | UnitV2 object detection (automatic)                  |
| **B** – Standalone | no UnitV2                | manual input via the touch UI on the Core2 display     |

On startup the Core2 checks whether valid JSON data from the UnitV2 arrives over
UART. If none arrives, it automatically switches to Mode B (touch UI).

## ESP-NOW protocol — three layers

Everything the Core2 sends to the eyes is one of three message types, each
tagged with a leading `msgType` byte (see
[include/gaze_protocol.h](include/gaze_protocol.h)). Keeping them on separate
layers is what makes the camera, the color and the actions all coexist:

| Layer    | Message        | Rate        | Purpose                                            |
| -------- | -------------- | ----------- | -------------------------------------------------- |
| **GAZE**   | `GazePacket`   | ~30 Hz      | where to look — source is camera *or* touch        |
| **CONFIG** | `ConfigPacket` | on change + ~0.7 Hz | appearance (iris color); persisted on the Core2 |
| **ACTION** | `ActionPacket` | one-shot    | expression overlay (blink, wink, roll, cross, …)   |

The eye treats GAZE as the base layer, CONFIG as persistent appearance, and
ACTION as a timed overlay that runs and then **returns to following the gaze**.
That is why an action is safe to fire while the UnitV2 is actively driving the
eyes: it briefly takes over the pupils/lids and hands control straight back.

## Core2 configurator UI

The Core2 touch screen has five tabs:

```text
┌─── AIM ───┬── COLOR ──┬─── ACT ───┬── SOUND ──┬────── SETUP ───────┐
│ Touch pad │ 8 iris    │ 8 expres- │ 6 sound   │ AUTO | BLUETOOTH   │
│ to aim    │ swatches, │ sion      │ tiles,    │ auto mode switches │
│ (Mode B)  │ saved     │ buttons   │ play/stop,│ / speaker scan +   │
│           │ to NVS    │           │ volume    │ pairing            │
└───────────┴───────────┴───────────┴───────────┴────────────────────┘
status bar: mode | gaze x,y | detected | iris color | BT AUTO SND | battery
```

- **AIM** — in standalone mode, drag inside the pad to aim the eyes; a green dot
  shows the current target. In camera mode the pad is replaced by a status note
  (the UnitV2 is driving the gaze), while the other tabs stay fully usable.
- **COLOR** — eight iris swatches (blue, cyan, green, amber, red, violet, hazel,
  gray). The selection is broadcast immediately and stored in NVS, so it
  survives a reboot and is re-sent periodically for freshly powered-on eyes.
- **ACT** — eight one-shot expressions (see table below).
- **SOUND** — tap a tile to select a sound effect, **PLAY** / **STOP** to play
  it, **−** / **+** for volume (saved). Sound goes to the connected Bluetooth
  speaker, or to the Core2's built-in speaker when none is connected.
- **SETUP › BLUETOOTH** — **SCAN** runs a ~13 s search for A2DP speakers (put the
  speaker into pairing mode); tap one to connect. The speaker is remembered and
  reconnected automatically (paged every 20 s while it is off). **FORGET**
  disconnects and stops reconnecting.
- **SETUP › AUTO** — the autopilot. While **ON** it independently fires, at
  random:
  - **Sounds** — a random sound effect (never the same twice in a row), with
    long pauses;
  - **Eyes** — a random expression (look-around, squint, roll, wide, wink,
    cross);
  - **Colors** — a temporary iris color (not saved; the saved color returns when
    auto mode or the Colors switch is turned off).

  **Pause** (Short / Medium / Long) sets the pacing, e.g. sounds every
  20–60 s / 45–150 s / 2–5 min. Gaze stays untouched (camera or touch keep
  steering) and the regular synchronized blink keeps running. All settings are
  saved.

### Sound effects

Sounds are stored on the Core2's flash (LittleFS) as raw PCM — 44.1 kHz,
16-bit, mono (~88 KB/s). The source WAVs live in `assets/sounds_src/`;
`tools/convert_sounds.py` downmixes, resamples, trims silence and normalizes
them into `data/sounds/<name>.pcm`. The firmware lists `/sounds` at boot, so to
add a sound just drop in a WAV and re-flash the filesystem:

```bash
uv run tools/convert_sounds.py
pio run -e m5stack-core2 -t uploadfs
```

Bluetooth and ESP-NOW share the Core2's single radio. To keep the eye stream
smooth, the Core2 never searches for devices in the background — only when you
press SCAN.

### Available actions

| Action     | Effect                                                              |
| ---------- | ------------------------------------------------------------------- |
| Blink      | both eyes blink once                                                |
| Wink L     | only the **left** eye closes (role-aware)                           |
| Wink R     | only the **right** eye closes (role-aware)                          |
| Roll       | pupils roll a full circle, then resume the gaze                     |
| Cross      | "schielen" — both pupils point inward to the nose (role-aware)      |
| Wide       | wide-eyed / surprised, pupil briefly shrinks                        |
| Squint     | lids close halfway for the duration                                 |
| Look       | quick darting look-around (left, right, center)                     |

Wink and Cross are **role-aware**: each eye knows whether it is the left or right
one (compile-time `EYE_LEFT` / `EYE_RIGHT`) and reacts accordingly — e.g. for
cross-eyes the left eye's pupil moves right and the right eye's moves left.

## Hardware

| Role                  | Device                                     | Task                                                          |
| --------------------- | ------------------------------------------ | ------------------------------------------------------------- |
| Camera / AI *(optional)* | **M5Stack UnitV2, SKU U078-D**          | Detects objects, people, etc.                                 |
| Controller / radio hub | **M5Stack Core2**                         | Determines gaze direction (UnitV2 **or** touch UI) and sends it over ESP-NOW |
| Left eye              | **Waveshare ESP32-S3-LCD-1.28, SKU 26541** | Receives ESP-NOW and draws an eye                             |
| Right eye             | **Waveshare ESP32-S3-LCD-1.28, SKU 26541** | Receives ESP-NOW and draws an eye                             |
| Data cable *(optional)* | **M5Stack Grove Cable / HY2.0-4P**       | Connects only UnitV2 and Core2 (needed in Mode A only)        |
| Power                 | USB-C / battery                            | For Core2 and both displays (UnitV2 only in Mode A)           |

**Device specs**

- **M5Stack UnitV2** – Linux AI module with SigmaStar SSD202D, 1080p camera,
  2.4 GHz Wi-Fi, built-in recognition service, automatic JSON output of the
  detection data over UART.
- **M5Stack Core2** – ESP32, 2.4 GHz Wi-Fi, 16 MB flash, 8 MB PSRAM, capacitive
  touch LCD, Grove host interface (I2C, I/O, UART).
- **Waveshare ESP32-S3-LCD-1.28** – ESP32-S3R2, 2 MB PSRAM, 16 MB flash,
  2.4 GHz Wi-Fi/BLE, round 1.28-inch IPS display at 240×240 px, GC9A01A display
  controller, USB-C + LiPo connector with charging circuit.

## Wiring

There is only **one data cable connection**, and it is optional:

```text
UnitV2  ── Grove / HY2.0-4P cable ── Core2     (UART 115200 8N1, Mode A only)
```

The two Waveshare displays have **no data cable** — they only need power:

```text
Waveshare left  → USB-C or 3.7 V LiPo
Waveshare right → USB-C or 3.7 V LiPo
```

In Mode A the UnitV2 outputs its detection data as JSON over the lower
HY2.0-4P port (UART 115200 bps, 8N1).

## Data flow at runtime

**Mode A — with camera:**

```text
1. UnitV2 sees an object.
2. UnitV2 detects a bounding box: x, y, w, h.
3. UnitV2 sends JSON over Grove/UART to the Core2.
4. Core2 computes the center of the bounding box.
5. Core2 converts the position into gazeX/gazeY.
6. Core2 sends a GazePacket over ESP-NOW.
7. Both Waveshare displays receive the packet.
8. Both displays move their pupils in that direction.
```

**Mode B — standalone:**

```text
1. The user taps/drags a direction on the Core2 touch UI.
2. Core2 converts the touch position into gazeX/gazeY.
3. Core2 sends a GazePacket over ESP-NOW.
4. Both Waveshare displays move their pupils in that direction.
```

## Firmware components

### A) UnitV2 — stock firmware *(optional)*

Leave it as unchanged as possible:

```text
M5Stack UnitV2 stock firmware
Built-in recognition service
Object recognition active
UART JSON output
```

Example UART JSON output:

```json
{
  "num": 1,
  "obj": [
    {
      "prob": 0.93,
      "x": 179,
      "y": 186,
      "w": 330,
      "h": 273,
      "type": "person"
    }
  ],
  "running": "Object Recognition"
}
```

### B) Core2 — `src/core2`

The controller + configurator firmware. It handles both modes and the UI.

Tasks:

```text
1. On startup, restore the saved iris color (NVS) and broadcast it.
2. Continuously check the UART for valid UnitV2 JSON.
3a. Mode A (UnitV2 present): pick the best object, compute its center,
    convert x/y into a gaze direction.
3b. Mode B (no UnitV2): read the gaze direction from the AIM touch pad.
4. Run the tabbed UI (AIM / COLOR / ACTION) — color + actions in both modes.
5. Broadcast GAZE ~30 Hz, CONFIG on change + periodically, ACTION on tap.
```

Libraries: `M5Unified`, `ArduinoJson`, `Preferences` (NVS), plus `WiFi.h` /
`esp_now.h` from the Arduino-ESP32 core.

Target calculation and normalization (Mode A):

```cpp
centerX = x + w / 2;
centerY = y + h / 2;

gazeX = map(centerX, 0, imageWidth,  -1000, 1000);
gazeY = map(centerY, 0, imageHeight, -1000, 1000);
```

In Mode B the same gazeX/gazeY range is produced from the AIM touch pad, so the
eye firmware stays identical for both modes.

ESP-NOW messages (each starts with a `msgType` byte):

```cpp
struct GazePacket {       // msgType = MSG_GAZE
  uint8_t  msgType;
  uint16_t frameId;
  int16_t  gazeX;         // -1000 left to +1000 right
  int16_t  gazeY;         // -1000 up   to +1000 down
  uint8_t  confidence;    // 0..100
  uint8_t  detected;      // 0 or 1
  uint8_t  source;        // GazeSource (camera / touch / none)
};

struct ConfigPacket {     // msgType = MSG_CONFIG
  uint8_t  msgType;
  uint8_t  irisR, irisG, irisB;   // iris color
};

struct ActionPacket {     // msgType = MSG_ACTION
  uint8_t  msgType;
  uint8_t  action;        // EyeAction (blink/wink/roll/cross/wide/squint/look)
  uint16_t actionId;      // dedupe — eye acts once per new id
  uint16_t durationMs;    // 0 = eye picks a sensible default
};
```

### C) / D) Waveshare eyes — `src/eye` (`EYE_LEFT` / `EYE_RIGHT`)

Both displays run the same code, distinguished only by a compile-time role:

```text
Receive ESP-NOW (GAZE / CONFIG / ACTION)
GAZE   -> pupil follows the gaze, eased and smoothed
CONFIG -> set iris color
ACTION -> play a transient expression, then resume the gaze
Idle   -> gentle look-around + auto-blink when no gaze signal
```

Role selection via define (set per environment in `platformio.ini`):

```cpp
#define EYE_LEFT
// or
#define EYE_RIGHT
```

Libraries: `LovyanGFX` (GC9A01 driver, configured in
[src/eye/display_config.h](src/eye/display_config.h)), plus `WiFi.h` /
`esp_now.h` from the Arduino-ESP32 core. The eye renders into an off-screen
240×240 sprite for flicker-free animation.

## Power

```text
UnitV2 (optional): USB-C
Core2:             own battery or USB-C
Waveshare left:    USB-C or 3.7 V LiPo
Waveshare right:   USB-C or 3.7 V LiPo
```

## Wearable setup

Because the only data link is wireless (ESP-NOW), the parts can be worn far apart
on the body — no cables running between the controller and the eyes:

- **Controller on the arm** — the M5Stack Core2 can be worn on the wrist with a
  wristband and a battery add-on (e.g. the M5Stack wristband + battery bottom).
  You glance at it to remote-control the eyes or fire expressions, like a watch.
- **Eyes on a hat** — the two round Waveshare displays mount nicely on a hat or
  cap as a pair of eyes, each powered by a small power bank (or a 3.7 V LiPo).
- **Camera (optional)** — the UnitV2 needs its one Grove cable to the Core2, so
  the two must stay together. That gives two clean wearable builds:
  - **Wrist controller (no camera):** Core2 on the arm, eyes on the hat. Nothing
    is tethered between arm and hat — you control everything by hand.
  - **Head-mounted (with camera):** keep UnitV2 + Core2 together (e.g. both on
    the hat brim or on a belt) and the eyes on the hat. The only link between the
    camera unit and the eyes is wireless.

## Development order

```text
Phase 1: One Waveshare display shows an animated eye, no radio.
Phase 2: Both Waveshare displays show eyes.
Phase 3: Core2 sends test values over ESP-NOW (left, right, up, down, center).
Phase 4: Both displays receive ESP-NOW and follow the test values.
Phase 5: Core2 touch UI to set the gaze direction manually (standalone Mode B).
Phase 6: Configurator — iris color selection (CONFIG layer, persisted in NVS).
Phase 7: Expressions — blink/wink/roll/cross/... actions (ACTION layer overlay).
Phase 8: Connect UnitV2 to the Core2 via Grove; Core2 shows JSON data as debug.
Phase 9: Core2 computes the real gaze direction from UnitV2 objects (Mode A).
Phase 10: Full system — object detected → both eyes look at the object;
          no camera → manual control via touch UI; color + actions in both modes.
```

The firmware in this repo already implements the gaze stream, the standalone
touch pad, the color configurator and the action overlays. The UnitV2 UART path
is implemented and ready; it needs verification against real UnitV2 output
(coordinate space `IMG_W`/`IMG_H` and the Grove RX/TX pins in
[src/core2/core2_main.cpp](src/core2/core2_main.cpp)).

## Project structure (PlatformIO)

This repository is a PlatformIO project with **three build environments** that
share one source tree, split by `build_src_filter`
([platformio.ini](platformio.ini)):

| Environment     | Board                  | Source        | Build flag   |
| --------------- | ---------------------- | ------------- | ------------ |
| `m5stack-core2` | `m5stack-core2`        | `src/core2/`  | —            |
| `eye-left`      | `esp32-s3-devkitc-1`   | `src/eye/`    | `EYE_LEFT`   |
| `eye-right`     | `esp32-s3-devkitc-1`   | `src/eye/`    | `EYE_RIGHT`  |

```text
WatchingEyes/
├── platformio.ini            # 3 build environments
├── include/
│   └── gaze_protocol.h        # shared ESP-NOW message contract (all devices)
├── src/
│   ├── core2/
│   │   ├── core2_main.cpp      # controller + configurator UI (M5Unified)
│   │   ├── audio.h/.cpp        # BT A2DP speaker link, built-in speaker, player
│   │   └── auto_mode.h/.cpp    # random sounds / expressions / colors
│   └── eye/
│       ├── eye_main.cpp        # eye rendering + ESP-NOW receive (LovyanGFX)
│       └── display_config.h    # GC9A01 / Waveshare pin map
├── assets/sounds_src/         # original 48 kHz WAV sound effects
├── data/sounds/               # converted PCM -> Core2 LittleFS (uploadfs)
├── partitions_core2.csv       # Core2: 3 MB app + ~12.8 MB LittleFS
├── tools/
│   ├── convert_sounds.py      # WAV -> 44.1 kHz mono PCM for the Core2
│   └── unitv2_sim.py          # UnitV2 JSON simulator
├── lib/                       # project-local libraries
└── test/                      # tests
```

### Build & flash

```bash
# build everything
pio run -e m5stack-core2 -e eye-left -e eye-right

# flash each device (connect one at a time, adjust the port)
pio run -e m5stack-core2 -t uploadfs   # once: sound effects (LittleFS)
pio run -e m5stack-core2 -t upload
pio run -e eye-left  -t upload
pio run -e eye-right -t upload
```

## Bill of materials

```text
[1×]   M5Stack UnitV2, SKU U078-D            (optional — only for Mode A)
[1×]   M5Stack Core2
[2×]   Waveshare ESP32-S3-LCD-1.28, SKU 26541
[1×]   M5Stack Grove Cable / HY2.0-4P, 20 cm or 50 cm  (optional — Mode A only)
[3–4×] USB-C power supplies or batteries
[opt.] Enclosure / mount for camera + eyes
```

## References

- [M5Stack UnitV2](https://docs.m5stack.com/en/unit/unitv2)
- [M5Stack Core2](https://docs.m5stack.com/en/core/core2)
- [UnitV2 base functions (UART JSON output)](https://docs.m5stack.com/ja/guide/ai_camera/unitv2/base_functions)
- [Waveshare ESP32-S3-LCD-1.28](https://www.waveshare.com/wiki/ESP32-S3-LCD-1.28)
- [ESP-NOW — ESP-IDF Programming Guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/network/esp_now.html)

## License

This project is licensed under the MIT License — see [LICENSE.md](LICENSE.md).

It depends on the following third-party libraries, all under permissive,
MIT-compatible licenses. They are fetched at build time by PlatformIO (into the
git-ignored `.pio/` folder) and are **not** redistributed in this repository:

| Library | License |
| ------- | ------- |
| [ArduinoJson](https://arduinojson.org/) | MIT |
| [M5Unified](https://github.com/m5stack/M5Unified) / [M5GFX](https://github.com/m5stack/M5GFX) | MIT |
| [LovyanGFX](https://github.com/lovyan03/LovyanGFX) | MIT AND BSD-2-Clause |
| Arduino-ESP32 / ESP-IDF | Apache-2.0 |
| [pyserial](https://github.com/pyserial/pyserial) (`tools/` only) | BSD-3-Clause |

None are copyleft (no GPL), so distributing this project under MIT is fine.
