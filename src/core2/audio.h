// audio.h — sound effects for the Core2: Bluetooth A2DP speaker + built-in fallback.
//
// Sounds live on LittleFS as /sounds/<name>.pcm (raw int16 LE, mono, 44.1 kHz,
// made by tools/convert_sounds.py). A player task streams the selected file to
// the connected Bluetooth speaker, or to the Core2's own speaker when no
// Bluetooth device is connected.
//
// Bluetooth discovery is OFF unless the user asks for a scan: an inquiry hogs
// the shared radio and would make the ESP-NOW eye stream stutter. A remembered
// speaker is reconnected by paging it directly every few seconds instead.

#pragma once

#include <stdint.h>

namespace audio {

static const int MAX_SOUNDS = 24;
static const int MAX_BT_DEVICES = 12;

enum BtState : uint8_t {
  BT_IDLE,        // not connected, nothing in progress
  BT_SCANNING,    // inquiry running (user pressed SCAN)
  BT_CONNECTING,  // paging / A2DP connect in progress
  BT_CONNECTED,
};

enum Output : uint8_t { OUT_NONE, OUT_BLUETOOTH, OUT_SPEAKER };

struct BtDevice {
  char name[32];
  uint8_t addr[6];
  int rssi;
};

// Mount the filesystem, list the sounds, start Bluetooth and the player task.
// Call once after M5.begin().
void begin();
// Housekeeping from loop(): deferred connects, periodic reconnect.
void update();

// ---- sounds ----
int soundCount();
const char* soundName(int idx);  // file stem, e.g. "chuckle"
void play(int idx);              // stops whatever is playing first
void stop();
bool isPlaying();
int playingIndex();  // -1 when idle
Output output();     // where the current sound goes (OUT_NONE when idle)

static const int VOLUME_MAX = 10;
void setVolume(int step);  // 0..VOLUME_MAX, persisted
int volume();

// ---- bluetooth ----
BtState btState();
const char* btPeerName();  // remembered / connected device, "" if none
bool btHasPeer();          // a speaker is remembered (auto-reconnect target)
bool btIsPeer(const uint8_t* addr);
void btScan();             // ~13 s inquiry; results via btDevice()
int btDeviceCount();
bool btDevice(int idx, BtDevice& out);
uint32_t btListVersion();  // bumps whenever the scan list or state changes
void btConnect(int idx);   // connect to scan result idx and remember it
void btForget();           // disconnect and stop auto-reconnecting

}  // namespace audio
