#include <HTTPClient.h>
#include <LittleFS.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <atomic>
#include <cerrno>
#include <dirent.h>
#include <esp_partition.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "device_config.h"

namespace {
constexpr uint32_t sampleRate = 16000;
constexpr size_t blockSamples = 512;
constexpr size_t blockBytes = blockSamples * sizeof(int16_t);
constexpr size_t storageReserve = 32 * 1024;
constexpr char pendingPath[] = "/recordings/.pending";
constexpr char mountPath[] = "/recordings";
constexpr char partitionName[] = "recordings";

struct WavHeader {
  char riff[4] = {'R', 'I', 'F', 'F'};
  uint32_t riffBytes;
  char waveFormat[8] = {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
  uint32_t formatBytes = 16;
  uint16_t pcm = 1;
  uint16_t channels = 1;
  uint32_t rate = sampleRate;
  uint32_t bytesPerSecond = sampleRate * sizeof(int16_t);
  uint16_t frameBytes = sizeof(int16_t);
  uint16_t bits = 16;
  char data[4] = {'d', 'a', 't', 'a'};
  uint32_t dataBytes;
};
static_assert(sizeof(WavHeader) == 44);

struct AudioBlock {
  int16_t samples[blockSamples];
  std::atomic<bool> ready{false};
};

AudioBlock blocks[2];
AudioBlock idleBlock;
bool idleMicQueued;
size_t nextBlock = 0;
int recording = -1;
uint32_t startedAt;
uint32_t audioBytes;
size_t audioLimit;
unsigned clipNumber = 1;
bool storageReady;
bool micAvailable;
int shownLevel = 0;
M5Canvas timerCanvas(&M5.Display);
char clipPath[48];
char clipLabel[24];
String wifiStatus;
int wifiBars = 0;
int batteryLevel = -1;
TaskHandle_t uploadWorker = nullptr;

bool isRecordingFile(const char* name) {
  if (strncmp(name, "REC", 3) != 0) {
    return false;
  }
  const size_t digits = strspn(name + 3, "0123456789");
  return digits >= 5 && digits <= 10 && strcmp(name + 3 + digits, ".WAV") == 0;
}

bool findPendingClip(char (&name)[24]) {
  DIR* directory = opendir(mountPath);
  if (!directory) {
    return false;
  }
  name[0] = '\0';
  while (auto* entry = readdir(directory)) {
    if (isRecordingFile(entry->d_name)) {
      snprintf(name, sizeof(name), "%s", entry->d_name);
      break;
    }
  }
  closedir(directory);
  return name[0] != '\0';
}

bool beginUploadRequest(HTTPClient& http, WiFiClient& plain, WiFiClientSecure& secure,
                        const String& url) {
  if (uploadCaPem[0] == '\0') {
    return http.begin(plain, url);
  }
  // Certificate validity checks need a synchronized clock.
  if (time(nullptr) < 1700000000) {
    return false;
  }
  secure.setCACert(uploadCaPem);
  return http.begin(secure, url);
}

bool sendClip(const char* name) {
  File clip = LittleFS.open(String("/") + name, FILE_READ);
  if (!clip) {
    return false;
  }
  char deviceId[13];
  const auto mac = static_cast<unsigned long long>(ESP.getEfuseMac());
  snprintf(deviceId, sizeof(deviceId), "%012llx", mac);
  const String url = String(uploadServer) + "/recordings/" + deviceId + "-" + name;

  WiFiClient connection;
  WiFiClientSecure secure;
  HTTPClient http;
  if (!beginUploadRequest(http, connection, secure, url)) {
    return false;
  }
  http.setConnectTimeout(3500);
  http.setTimeout(uploadCaPem[0] ? 30000 : 6500);
  const char* savedHeader = "X-Recording-Saved";
  http.collectHeaders(&savedHeader, 1);
  http.addHeader("Content-Type", "audio/wav");
  http.addHeader("Authorization", String("Bearer ") + uploadToken);
  const int result = http.sendRequest("PUT", &clip, clip.size());
  const bool saved = (result == 200 || result == 201) && http.header(savedHeader) == "1";
  http.end();
  clip.close();

  if (!saved) {
    Serial.printf("Upload deferred for %s (HTTP %d)\n", name, result);
    return false;
  }
  if (!LittleFS.remove(String("/") + name)) {
    Serial.printf("Server saved %s, local cleanup will retry\n", name);
    return false;
  }
  Serial.printf("Uploaded and removed %s\n", name);
  return true;
}

void uploadPendingClips(void*) {
  bool serverChecked = false;
  bool clockSyncStarted = false;
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      if (uploadCaPem[0] && !clockSyncStarted) {
        configTime(0, 0, "pool.ntp.org", "time.google.com");
        clockSyncStarted = true;
      }
      if (!serverChecked) {
        WiFiClient connection;
        WiFiClientSecure secure;
        HTTPClient http;
        if (beginUploadRequest(http, connection, secure, String(uploadServer) + "/health")) {
          http.setConnectTimeout(3500);
          http.setTimeout(5000);
          const int result = http.GET();
          serverChecked = result == 200;
          Serial.printf("Upload server %s (HTTP %d)\n",
                        serverChecked ? "reachable" : "unreachable", result);
          http.end();
        }
      }
      char name[24];
      while (WiFi.status() == WL_CONNECTED && findPendingClip(name) && sendClip(name)) {
        delay(1);
      }
    } else {
      serverChecked = false;
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15000));
  }
}

void drawStatusBar() {
  auto& lcd = M5.Display;
  const int right = lcd.width() - 5;
  lcd.startWrite();
  lcd.fillRect(0, 0, lcd.width(), 19, TFT_BLACK);
  lcd.setFont(&fonts::Font2);
  lcd.setTextSize(1);
  lcd.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  lcd.setTextDatum(textdatum_t::top_left);
  char battery[8] = "--%";
  if (batteryLevel >= 0) {
    snprintf(battery, sizeof(battery), "%u%%", static_cast<unsigned>(batteryLevel));
  }
  lcd.drawString(battery, 5, 2);
  lcd.setTextDatum(textdatum_t::top_center);
  lcd.drawString(wifiStatus, lcd.width() / 2, 2);
  for (int i = 0; !wifiStatus.isEmpty() && i < 4; ++i) {
    const int height = 4 + i * 3;
    lcd.fillRect(right - 21 + i * 5, 16 - height, 4, height,
                 i < wifiBars ? 0x47E7 : 0x39E7);
  }
  lcd.endWrite();
}

void updateStatusBar() {
  static uint32_t lastCheck = 0;
  const uint32_t now = millis();
  if (now - lastCheck < 500) {
    return;
  }
  lastCheck = now;

  const int level = M5.Power.getBatteryLevel();
  const bool batteryChanged = level != batteryLevel;
  batteryLevel = level;
  if (wifiSsid[0] == '\0') {
    if (batteryChanged) {
      drawStatusBar();
    }
    return;
  }

  String status;
  int bars = 0;
  const auto state = WiFi.status();
  if (state == WL_CONNECTED) {
    status = WiFi.localIP().toString();
    const int rssi = WiFi.RSSI();
    bars = 1 + (rssi >= -80) + (rssi >= -70) + (rssi >= -58);
  } else if (state == WL_NO_SSID_AVAIL) {
    status = "Wi-Fi network unavailable";
  } else if (state == WL_CONNECT_FAILED) {
    status = "Wi-Fi connection failed";
  } else {
    status = "Wi-Fi connecting";
  }
  const bool statusChanged = status != wifiStatus;
  if (statusChanged) {
    wifiStatus = status;
    Serial.printf("Wi-Fi %s (status %d)\n", wifiStatus.c_str(), state);
  }
  if (statusChanged || bars != wifiBars || batteryChanged) {
    wifiBars = bars;
    drawStatusBar();
  }
}

void drawMeter(int level, bool redraw = false) {
  auto& lcd = M5.Display;
  constexpr int segments = 15;
  const int cellWidth = (lcd.width() - 20) / segments;
  const int left = (lcd.width() - cellWidth * segments) / 2;

  lcd.startWrite();
  for (int i = 0; i < segments; ++i) {
    if (!redraw && (i < level) == (i < shownLevel)) {
      continue;
    }
    const bool lit = i < level;
    const uint16_t color = i < 10 ? (lit ? 0x47E7 : 0x0922)
                           : i < 13 ? (lit ? 0xFDC0 : 0x3180)
                                    : (lit ? 0xF922 : 0x3800);
    const int x = left + i * cellWidth;
    const int y = lcd.height() - 55;
    lcd.fillRect(x, y, cellWidth - 3, 23, color);
    lcd.drawFastHLine(x + 1, y + 1, cellWidth - 5, lit ? TFT_WHITE : color);
  }
  lcd.endWrite();
  shownLevel = level;
}

void showMessage(const char* title, const char* detail) {
  auto& lcd = M5.Display;
  lcd.fillScreen(TFT_BLACK);
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setFont(&fonts::Font2);
  lcd.setTextSize(2);
  lcd.setTextColor(0xFCE0, TFT_BLACK);
  lcd.drawString(title, lcd.width() / 2, lcd.height() - 99);
  lcd.setTextSize(1);
  lcd.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  lcd.drawString(detail, lcd.width() / 2, lcd.height() - 74);
  drawMeter(shownLevel, true);
  drawStatusBar();
}

void drawTimer(uint32_t elapsed) {
  constexpr int top = 21;
  constexpr int height = 54;
  auto& lcd = M5.Display;
  const bool buffered = timerCanvas.getBuffer() != nullptr;
  lgfx::LGFXBase& target = buffered ? static_cast<lgfx::LGFXBase&>(timerCanvas) : lcd;
  const int y = (buffered ? 0 : top) + height / 2;
  const unsigned seconds = elapsed / 1000;
  char timer[16];
  const unsigned hundredths = (elapsed % 1000) / 10;
  snprintf(timer, sizeof(timer), "%02u:%02u.%02u", seconds / 60, seconds % 60, hundredths);

  target.startWrite();
  target.fillRect(0, buffered ? 0 : top, lcd.width(), height, TFT_BLACK);
  target.setTextColor(0xFD40, TFT_BLACK);
  target.setTextSize(1);
  target.setFont(&fonts::Font7);
  target.setTextDatum(textdatum_t::middle_center);
  target.drawString(timer, lcd.width() / 2, y);
  target.endWrite();
  if (buffered) {
    timerCanvas.pushSprite(0, top);
  }
}

void showRecording() {
  auto& lcd = M5.Display;
  lcd.fillScreen(TFT_BLACK);
  lcd.setFont(&fonts::Font2);
  lcd.setTextSize(1);
  const int footerY = lcd.height() - 15;
  lcd.setTextDatum(textdatum_t::middle_left);
  lcd.setTextColor(0xF922, TFT_BLACK);
  lcd.fillCircle(15, footerY, 4, 0xF922);
  lcd.drawString("REC", 25, footerY);
  lcd.setTextDatum(textdatum_t::middle_center);
  lcd.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  lcd.drawString("Release A to save", lcd.width() / 2, footerY);
  drawTimer(0);
  drawMeter(shownLevel, true);
  drawStatusBar();
}

bool writeHeader(int fd, uint32_t bytes) {
  WavHeader header;
  header.dataBytes = bytes;
  header.riffBytes = bytes + sizeof(header) - 8;
  return lseek(fd, 0, SEEK_SET) == 0 && write(fd, &header, sizeof(header)) == sizeof(header);
}

void finishRecording(const char* error = nullptr, bool full = false) {
  M5.Mic.end();
  const bool valid = !error && audioBytes && writeHeader(recording, audioBytes)
                     && fsync(recording) == 0;
  const int closed = close(recording);
  recording = -1;

  if (valid && closed == 0 && rename(pendingPath, clipPath) == 0) {
    Serial.printf("Saved %s (%lu PCM bytes)\n", clipLabel,
                  static_cast<unsigned long>(audioBytes));
    ++clipNumber;
    showMessage(full ? "Saved / Flash full" : "Saved", clipLabel);
    if (uploadWorker) {
      xTaskNotifyGive(uploadWorker);
    }
    return;
  }

  unlink(pendingPath);
  if (!error) {
    error = audioBytes ? "Could not save clip" : "Hold A a little longer";
  }
  Serial.println(error);
  showMessage("Recorder", error);
}

void audioReady(void*, void* data, size_t) {
  auto& block = data == idleBlock.samples ? idleBlock
                : data == blocks[0].samples ? blocks[0] : blocks[1];
  block.ready.store(true, std::memory_order_release);
}

void startRecording() {
  if (!storageReady || !micAvailable) {
    return;
  }
  const size_t total = LittleFS.totalBytes();
  const size_t used = LittleFS.usedBytes();
  if (total <= used + storageReserve + blockBytes) {
    showMessage("Flash full", "No room for another clip");
    return;
  }

  do {
    snprintf(clipLabel, sizeof(clipLabel), "REC%05u.WAV", clipNumber);
    snprintf(clipPath, sizeof(clipPath), "%s/%s", mountPath, clipLabel);
    struct stat info;
    if (stat(clipPath, &info) != 0) {
      if (errno != ENOENT) {
        showMessage("Storage error", "Could not check clip name");
        return;
      }
      break;
    }
    ++clipNumber;
  } while (true);

  recording = open(pendingPath, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (recording < 0) {
    showMessage("Storage error", "Could not open clip");
    return;
  }
  audioBytes = 0;
  audioLimit = total - used - storageReserve;
  if (!writeHeader(recording, 0)) {
    finishRecording("Could not write WAV header");
    return;
  }

  M5.Mic.end();
  idleMicQueued = false;
  nextBlock = 0;
  for (auto& block : blocks) {
    block.ready.store(false, std::memory_order_relaxed);
  }
  startedAt = millis();
  if (!M5.Mic.record(blocks[0].samples, blockSamples, sampleRate)
      || !M5.Mic.record(blocks[1].samples, blockSamples, sampleRate)) {
    finishRecording("Microphone unavailable");
    return;
  }
  showRecording();
}

int volumeLevel(const AudioBlock& block) {
  float sum = 0;
  float squares = 0;
  for (const float sample : block.samples) {
    sum += sample;
    squares += sample * sample;
  }
  const float mean = sum / blockSamples;
  const float variance = max(1.0f, squares / blockSamples - mean * mean);
  const float db = 10.0f * log10f(variance / (32768.0f * 32768.0f));
  return constrain(static_cast<int>((db + 57.0f) / 3.0f), 0, 15);
}

void updateIdleMeter() {
  if (!micAvailable) {
    return;
  }
  if (!idleMicQueued) {
    idleBlock.ready.store(false, std::memory_order_relaxed);
  } else if (!idleBlock.ready.exchange(false, std::memory_order_acquire)) {
    return;
  } else {
    drawMeter(max(volumeLevel(idleBlock), shownLevel - 1));
  }
  idleMicQueued = M5.Mic.record(idleBlock.samples, blockSamples, sampleRate);
}

void updateRecording() {
  auto& block = blocks[nextBlock];
  if (!block.ready.exchange(false, std::memory_order_acquire)) {
    return;
  }

  const int level = volumeLevel(block);
  if (write(recording, block.samples, blockBytes) != blockBytes) {
    finishRecording("Flash write failed");
    return;
  }
  audioBytes += blockBytes;
  if (audioBytes + blockBytes > audioLimit) {
    finishRecording(nullptr, true);
    return;
  }
  if (!M5.Mic.record(block.samples, blockSamples, sampleRate)) {
    finishRecording("Microphone stopped");
    return;
  }
  nextBlock ^= 1;
  drawTimer(millis() - startedAt);
  drawMeter(max(level, shownLevel - 1));
}

bool mountStorage() {
  if (LittleFS.begin(false, mountPath, 4, partitionName)) {
    return true;
  }
  // Format a blank partition on first boot. Preserve existing data on mount failure.
  const auto* partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, partitionName);
  if (!partition) {
    return false;
  }
  uint8_t bytes[256];
  for (size_t offset = 0; offset < 8192; offset += sizeof(bytes)) {
    if (esp_partition_read(partition, offset, bytes, sizeof(bytes)) != ESP_OK) {
      return false;
    }
    for (auto byte : bytes) {
      if (byte != 0xff) {
        return false;
      }
    }
  }
  return LittleFS.begin(true, mountPath, 4, partitionName);
}
}  // namespace

void setup() {
  auto config = M5.config();
  config.internal_spk = false;
  M5.begin(config);
  batteryLevel = M5.Power.getBatteryLevel();
  M5.Display.setRotation(1);
  timerCanvas.setColorDepth(16);
  timerCanvas.createSprite(M5.Display.width(), 54);
  Serial.begin(115200);

  storageReady = mountStorage();
  if (storageReady) {
    unlink(pendingPath);
  }
  micAvailable = M5.Mic.isEnabled() && M5.Mic.begin();
  M5.Mic.end();
  M5.Mic.setBufferReleaseCallback(nullptr, audioReady);

  if (storageReady && micAvailable) {
    showMessage("Voice recorder", "Hold A to record");
    Serial.printf("Recorder ready, %u bytes of flash storage\n",
                  static_cast<unsigned>(LittleFS.totalBytes()));
  } else {
    showMessage("Recorder error", storageReady ? "Microphone unavailable" : "Storage unavailable");
    Serial.printf("Recorder unavailable, flash=%d mic=%d\n", storageReady, micAvailable);
  }

  if (wifiSsid[0] != '\0') {
    wifiStatus = "Wi-Fi connecting";
    drawStatusBar();
    WiFi.persistent(false);
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
      const uint8_t reason = info.wifi_sta_disconnected.reason;
      Serial.printf("Wi-Fi disconnect reason %u (%s)\n", reason,
                    WiFi.STA.disconnectReasonName(static_cast<wifi_err_reason_t>(reason)));
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    Serial.printf("Wi-Fi joining %s\n", wifiSsid);
    const auto result = WiFi.begin(wifiSsid, wifiPassword);
    if (result == WL_CONNECT_FAILED) {
      Serial.println("Wi-Fi could not start the connection");
    }
    if (storageReady && uploadToken[0] != '\0') {
      if (xTaskCreate(uploadPendingClips, "clip-upload", 6144, nullptr, 1, &uploadWorker) != pdPASS) {
        Serial.println("Could not start clip uploader");
      }
    }
  }
}

void loop() {
  M5.update();
  if (recording >= 0) {
    if (M5.BtnA.isPressed()) {
      updateRecording();
    } else {
      finishRecording();
    }
  } else {
    if (M5.BtnA.wasPressed()) {
      startRecording();
    }
    if (recording < 0) {
      updateIdleMeter();
    }
  }
  updateStatusBar();
  delay(1);
}
