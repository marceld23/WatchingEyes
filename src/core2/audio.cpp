// audio.cpp — see audio.h.
//
// Data path:
//   LittleFS file --(player task)--> stream buffer --(A2DP callback)--> speaker
//   LittleFS file --(player task)--> 3 rotating buffers --> M5.Speaker (fallback)
//
// The A2DP callback runs in the Bluetooth task and must never block, so it only
// drains the stream buffer and pads with silence. All file I/O happens in the
// player task.

#include "audio.h"

#include <BluetoothA2DPSource.h>
#include <LittleFS.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <freertos/stream_buffer.h>

#include <algorithm>

namespace audio {

static const uint32_t SAMPLE_RATE = 44100;
static const char* SOUND_DIR = "/sounds";
static const char* BT_LOCAL_NAME = "WatchingEyes";
static const uint32_t RECONNECT_INTERVAL_MS = 15000;  // page the remembered speaker
static const uint8_t INQUIRY_LEN = 10;                // x 1.28 s ~= 13 s scan

static const size_t STREAM_BYTES = 32 * 1024;  // ~0.37 s of mono audio
static const size_t CHUNK_SAMPLES = 1024;      // file read granularity
static const int SPK_CHANNEL = 0;              // M5.Speaker virtual channel

// ----------------------------------------------------------------------------
// A2DP source with on-demand discovery.
// The library restarts an inquiry forever until something connects; holding its
// `is_end` flag stops that, and we trigger single scans / direct connects here.
// ----------------------------------------------------------------------------
class SpeakerLink : public BluetoothA2DPSource {
 public:
  void holdDiscovery() { is_end = true; }
  bool started() const { return s_a2d_state != APP_AV_STATE_IDLE; }
  bool scanning() const { return discovery_active; }
  // The library's state machine gives up on CONNECTING after two heartbeats while
  // the stack may still be paging; check both so attempts never overlap.
  bool connecting() {
    return s_a2d_state == APP_AV_STATE_CONNECTING || s_a2d_state == APP_AV_STATE_DISCOVERED ||
           get_connection_state() == ESP_A2D_CONNECTION_STATE_CONNECTING;
  }
  // The library only starts the media stream on its 10 s heartbeat; ask right
  // away after connecting so the first sound isn't delayed. (0 = media idle)
  void kickMedia() {
    if (s_a2d_state == APP_AV_STATE_CONNECTED && s_media_state == 0)
      esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
  }
  void scan() {
    if (!discovery_active) esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, INQUIRY_LEN, 0);
  }
  void stopScan() {
    if (discovery_active) esp_bt_gap_cancel_discovery();
  }
  void connectTo(const uint8_t* addr) {
    memcpy(peer_bd_addr, addr, ESP_BD_ADDR_LEN);
    esp_a2d_connect(peer_bd_addr);  // also moves the state machine to CONNECTING
  }
  void drop() { esp_a2d_disconnect(peer_bd_addr); }
  int mediaState() const { return s_media_state; }  // 0 idle, 1 starting, 2 started
};

static SpeakerLink g_link;
static Preferences g_prefs;

// ---- sounds ----
struct SoundName {
  char s[24];
};
static SoundName g_names[MAX_SOUNDS];
static int g_soundCount = 0;

// ---- player ----
static StreamBufferHandle_t g_stream = nullptr;
static QueueHandle_t g_cmdQueue = nullptr;
static volatile bool g_stopReq = false;
static volatile int g_playing = -1;
static volatile Output g_output = OUT_NONE;
static volatile int g_volume = 7;
static volatile int32_t g_gainQ8 = 0;  // BT software gain, 256 = unity
static int16_t* g_spkBuf[3] = {nullptr, nullptr, nullptr};

// ---- bluetooth ----
static portMUX_TYPE g_btMux = portMUX_INITIALIZER_UNLOCKED;
static BtDevice g_devices[MAX_BT_DEVICES];
static volatile int g_deviceCount = 0;
static volatile uint32_t g_listVersion = 0;
static bool g_hasPeer = false;
static uint8_t g_peerAddr[6];
static char g_peerName[32] = "";
static bool g_hasPending = false;
static uint8_t g_pendingAddr[6];
static bool g_dropSent = false;
static bool g_userScan = false;  // inquiry was started by the SCAN button

static void* allocBuf(size_t bytes) {
  void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(bytes);
}

// ----------------------------------------------------------------------------
// Volume
// ----------------------------------------------------------------------------
static void applyVolume() {
  int v = g_volume;
  g_gainQ8 = v * v * 256 / (VOLUME_MAX * VOLUME_MAX);           // ~perceptual curve
  M5.Speaker.setVolume((uint8_t)(v * v * 255 / (VOLUME_MAX * VOLUME_MAX)));
}

void setVolume(int step) {
  step = constrain(step, 0, VOLUME_MAX);
  if (step == g_volume) return;
  g_volume = step;
  applyVolume();
  g_prefs.putInt("volume", step);
}

int volume() { return g_volume; }

// ----------------------------------------------------------------------------
// A2DP data callback (Bluetooth task) — never blocks.
// ----------------------------------------------------------------------------
static int32_t onA2dpFrames(Frame* frames, int32_t count) {
  static int16_t mono[256];
  int32_t gain = g_gainQ8;
  int32_t done = 0;
  while (done < count) {
    int32_t want = std::min<int32_t>(count - done, 256);
    int32_t got = (int32_t)(xStreamBufferReceive(g_stream, mono, want * 2, 0) / 2);
    for (int32_t i = 0; i < got; i++) {
      int16_t s = (int16_t)((mono[i] * gain) >> 8);
      frames[done + i].channel1 = s;
      frames[done + i].channel2 = s;
    }
    done += got;
    if (got < want) break;
  }
  for (; done < count; done++) frames[done].channel1 = frames[done].channel2 = 0;
  return count;
}

// ----------------------------------------------------------------------------
// Player task
// ----------------------------------------------------------------------------
static void streamToBluetooth(File& f) {
  static int16_t buf[CHUNK_SAMPLES];
  xStreamBufferReset(g_stream);
  while (!g_stopReq) {
    size_t bytes = f.read((uint8_t*)buf, sizeof(buf)) & ~1u;
    if (bytes == 0) break;
    size_t sent = 0;
    while (sent < bytes && !g_stopReq) {
      sent += xStreamBufferSend(g_stream, (uint8_t*)buf + sent, bytes - sent, pdMS_TO_TICKS(100));
      if (!g_link.is_connected()) g_stopReq = true;  // speaker vanished mid-sound
    }
  }
  // let the tail drain unless we were stopped
  while (!g_stopReq && g_link.is_connected() && xStreamBufferBytesAvailable(g_stream) > 0) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  xStreamBufferReset(g_stream);
}

static void streamToSpeaker(File& f) {
  // M5.Speaker keeps a pointer to the data (one playing + one queued), so rotate
  // three buffers: the one we refill is never in use.
  int k = 0;
  while (!g_stopReq) {
    while (M5.Speaker.isPlaying(SPK_CHANNEL) >= 2 && !g_stopReq) vTaskDelay(pdMS_TO_TICKS(2));
    if (g_stopReq) break;
    size_t bytes = f.read((uint8_t*)g_spkBuf[k], CHUNK_SAMPLES * 2) & ~1u;
    if (bytes == 0) break;
    M5.Speaker.playRaw(g_spkBuf[k], bytes / 2, SAMPLE_RATE, false, 1, SPK_CHANNEL, false);
    k = (k + 1) % 3;
  }
  if (g_stopReq) {
    M5.Speaker.stop(SPK_CHANNEL);
  } else {
    while (M5.Speaker.isPlaying(SPK_CHANNEL) && !g_stopReq) vTaskDelay(pdMS_TO_TICKS(10));
    if (g_stopReq) M5.Speaker.stop(SPK_CHANNEL);
  }
}

static void playerTask(void*) {
  int idx;
  for (;;) {
    if (xQueueReceive(g_cmdQueue, &idx, portMAX_DELAY) != pdTRUE) continue;
    if (idx < 0 || idx >= g_soundCount) continue;
    g_stopReq = false;

    char path[48];
    snprintf(path, sizeof(path), "%s/%s.pcm", SOUND_DIR, g_names[idx].s);
    File f = LittleFS.open(path, "r");
    if (!f) {
      Serial.printf("[audio] cannot open %s\n", path);
      continue;
    }
    g_output = g_link.is_connected() ? OUT_BLUETOOTH : OUT_SPEAKER;
    g_playing = idx;
    Serial.printf("[audio] play %s -> %s\n", g_names[idx].s,
                  g_output == OUT_BLUETOOTH ? "bluetooth" : "speaker");
    if (g_output == OUT_BLUETOOTH)
      streamToBluetooth(f);
    else
      streamToSpeaker(f);
    f.close();
    g_playing = -1;
    g_output = OUT_NONE;
  }
}

void play(int idx) {
  if (idx < 0 || idx >= g_soundCount) return;
  g_stopReq = true;  // abort the current sound; the task clears it on pickup
  xQueueOverwrite(g_cmdQueue, &idx);
}

void stop() {
  g_stopReq = true;
  xQueueReset(g_cmdQueue);
}

bool isPlaying() { return g_playing >= 0 || uxQueueMessagesWaiting(g_cmdQueue) > 0; }
int playingIndex() { return g_playing; }
Output output() { return g_output; }
int soundCount() { return g_soundCount; }
const char* soundName(int idx) { return (idx >= 0 && idx < g_soundCount) ? g_names[idx].s : ""; }

// ----------------------------------------------------------------------------
// Sound bank: list /sounds/*.pcm, sorted by name.
// ----------------------------------------------------------------------------
static void loadSoundList() {
  g_soundCount = 0;
  if (!LittleFS.begin(false)) {
    Serial.println("[audio] LittleFS mount failed — run `pio run -t uploadfs`");
    return;
  }
  File dir = LittleFS.open(SOUND_DIR);
  if (!dir || !dir.isDirectory()) {
    Serial.println("[audio] no /sounds directory on LittleFS");
    return;
  }
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String name = f.name();  // base name on Arduino 3.x
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    if (!name.endsWith(".pcm")) continue;
    name.remove(name.length() - 4);
    if (g_soundCount >= MAX_SOUNDS) {
      Serial.println("[audio] too many sounds, ignoring the rest");
      break;
    }
    strlcpy(g_names[g_soundCount++].s, name.c_str(), sizeof(g_names[0].s));
  }
  std::sort(g_names, g_names + g_soundCount,
            [](const SoundName& a, const SoundName& b) { return strcmp(a.s, b.s) < 0; });
  Serial.printf("[audio] %d sounds on LittleFS\n", g_soundCount);
}

// ----------------------------------------------------------------------------
// Bluetooth
// ----------------------------------------------------------------------------
// Called from the Bluetooth task for every compatible device an inquiry finds.
// Returning true makes the library connect to it right away.
static bool onDeviceFound(const char* name, esp_bd_addr_t addr, int rssi) {
  portENTER_CRITICAL(&g_btMux);
  int i = 0;
  while (i < g_deviceCount && memcmp(g_devices[i].addr, addr, 6) != 0) i++;
  if (i == g_deviceCount && i < MAX_BT_DEVICES) g_deviceCount++;
  if (i < MAX_BT_DEVICES) {
    BtDevice& d = g_devices[i];
    memcpy(d.addr, addr, 6);
    if (name && name[0]) strlcpy(d.name, name, sizeof(d.name));
    else if (!d.name[0]) snprintf(d.name, sizeof(d.name), "%02X:%02X:%02X:%02X:%02X:%02X",
                                  addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    d.rssi = rssi;
  }
  g_listVersion++;
  portEXIT_CRITICAL(&g_btMux);

  // The remembered speaker showed up while disconnected -> reconnect.
  return g_hasPeer && !g_hasPending && memcmp(addr, g_peerAddr, 6) == 0 &&
         !g_link.is_connected() && !g_link.connecting();
}

static void rememberPeer(const uint8_t* addr, const char* name) {
  memcpy(g_peerAddr, addr, 6);
  strlcpy(g_peerName, name, sizeof(g_peerName));
  g_hasPeer = true;
  g_prefs.putBytes("btaddr", g_peerAddr, 6);
  g_prefs.putString("btname", g_peerName);
}

BtState btState() {
  if (g_link.is_connected()) return BT_CONNECTED;
  if (g_link.scanning()) return BT_SCANNING;
  if (g_hasPending || g_link.connecting()) return BT_CONNECTING;
  return BT_IDLE;
}

const char* btPeerName() { return g_hasPeer ? g_peerName : ""; }
bool btHasPeer() { return g_hasPeer; }
bool btIsPeer(const uint8_t* addr) { return g_hasPeer && memcmp(addr, g_peerAddr, 6) == 0; }
uint32_t btListVersion() { return g_listVersion; }
int btDeviceCount() { return g_deviceCount; }

bool btDevice(int idx, BtDevice& out) {
  bool ok = false;
  portENTER_CRITICAL(&g_btMux);
  if (idx >= 0 && idx < g_deviceCount) {
    out = g_devices[idx];
    ok = true;
  }
  portEXIT_CRITICAL(&g_btMux);
  return ok;
}

void btScan() {
  if (!g_link.started() || g_link.scanning()) return;
  portENTER_CRITICAL(&g_btMux);
  g_deviceCount = 0;
  memset(g_devices, 0, sizeof(g_devices));
  g_listVersion++;
  portEXIT_CRITICAL(&g_btMux);
  g_userScan = true;
  g_link.scan();
}

void btConnect(int idx) {
  BtDevice d;
  if (!btDevice(idx, d)) return;
  rememberPeer(d.addr, d.name);
  memcpy(g_pendingAddr, d.addr, 6);
  g_hasPending = true;  // update() connects once the scan stopped / old link dropped
  g_dropSent = false;
  g_link.stopScan();
  g_listVersion++;
}

void btForget() {
  g_hasPeer = false;
  g_hasPending = false;
  g_peerName[0] = 0;
  g_prefs.remove("btaddr");
  g_prefs.remove("btname");
  g_link.stopScan();
  if (g_link.is_connected() || g_link.connecting()) g_link.drop();
  g_listVersion++;
}

// ----------------------------------------------------------------------------
// Setup / update
// ----------------------------------------------------------------------------
void begin() {
  g_prefs.begin("we_audio", false);
  g_volume = constrain(g_prefs.getInt("volume", 7), 0, VOLUME_MAX);
  if (g_prefs.isKey("btaddr") && g_prefs.getBytes("btaddr", g_peerAddr, 6) == 6) {
    g_hasPeer = true;
    strlcpy(g_peerName, g_prefs.getString("btname", "").c_str(), sizeof(g_peerName));
  }

  M5.Speaker.begin();
  applyVolume();
  loadSoundList();

  // storage in PSRAM: the Bluetooth stack needs the internal heap
  static StaticStreamBuffer_t streamCtl;
  g_stream = xStreamBufferCreateStatic(STREAM_BYTES, 1, (uint8_t*)allocBuf(STREAM_BYTES + 1), &streamCtl);
  g_cmdQueue = xQueueCreate(1, sizeof(int));
  for (auto& b : g_spkBuf) b = (int16_t*)allocBuf(CHUNK_SAMPLES * 2);
  xTaskCreatePinnedToCore(playerTask, "player", 4096, nullptr, 3, nullptr, 1);

  Serial.printf("[audio] free internal heap before BT: %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  g_link.set_local_name(BT_LOCAL_NAME);
  g_link.set_auto_reconnect(false);  // we page the remembered speaker ourselves
  g_link.set_ssid_callback(onDeviceFound);
  g_link.set_data_callback_in_frames(onA2dpFrames);
  g_link.set_on_connection_state_changed([](esp_a2d_connection_state_t s, void*) {
    Serial.printf("[audio] a2dp connection: %s\n", g_link.to_str(s));
  });
  g_link.set_on_audio_state_changed([](esp_a2d_audio_state_t s, void*) {
    Serial.printf("[audio] a2dp audio: %s\n", g_link.to_str(s));
  });
  g_link.start();
  g_link.holdDiscovery();  // start() clears it; the boot inquiry then runs only once
  Serial.printf("[audio] bluetooth started, remembered speaker: %s\n",
                g_hasPeer ? g_peerName : "(none)");
}

void update() {
  uint32_t now = millis();

  // bump the list version on state changes so the UI redraws
  static BtState lastState = BT_IDLE;
  BtState st = btState();
  if (st != lastState) {
    lastState = st;
    g_listVersion++;
  }

  if (!g_link.started()) return;

  // The library always runs one inquiry at boot. With a remembered speaker that
  // only delays the reconnect by ~13 s, so cancel it and page the speaker instead.
  if (!g_link.scanning()) {
    g_userScan = false;
  } else if (g_hasPeer && !g_userScan && !g_hasPending) {
    g_link.stopScan();
    return;
  }

  // start the media stream as soon as the link is up
  static uint32_t lastKickMs = 0;
  if (st == BT_CONNECTED && now - lastKickMs > 1000) {
    g_link.kickMedia();
    lastKickMs = now;
  }
  static int lastMedia = -1;
  if (g_link.mediaState() != lastMedia) {
    lastMedia = g_link.mediaState();
    Serial.printf("[audio] a2dp media state: %d\n", lastMedia);
  }

  // deferred connect: wait for the inquiry to stop and the old link to drop
  if (g_hasPending && !g_link.scanning()) {
    if (g_link.is_connected()) {
      if (!g_dropSent) {
        g_link.drop();
        g_dropSent = true;
      }
    } else if (!g_link.connecting()) {
      g_link.connectTo(g_pendingAddr);
      g_hasPending = false;
    }
  }

  // periodic reconnect to the remembered speaker
  static uint32_t nextReconnectMs = 0;
  if (g_hasPeer && !g_hasPending && st == BT_IDLE && (int32_t)(now - nextReconnectMs) >= 0) {
    Serial.printf("[audio] reconnecting to %s\n", g_peerName);
    g_link.connectTo(g_peerAddr);
    nextReconnectMs = now + RECONNECT_INTERVAL_MS;
  }
}

}  // namespace audio
