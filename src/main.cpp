#include <Arduino.h>
#include <ArduinoJson.h>
#if defined(QEMU_MODE)
#include "openeth_mac.h"
#include "qemu_net.h"
#include <esp_sntp.h>
#else
#include <WiFi.h>
#include <esp_sntp.h>
#endif
#include "api.h"
#include "mqtt.h"
#include "outbox.h"
#include "player.h"
#include "schedule.h"
#include "state.h"
#include "storage.h"
#include "util.h"

DeviceState g_dev;
std::vector<Slot> g_active;
volatile uint32_t g_generation = 0;
bool g_manualPending = false;
Slot g_manualSlot;
std::vector<Slot> g_demoPlaylist;
SemaphoreHandle_t g_lock;
const char* volatile g_status = "Booting";
char g_playingEvent[40] = {0};

static bool g_started = false;       // đã lấy cấu hình MQTT và khởi động MQTT

void setStatus(const char* text) { g_status = text; Serial.printf("[status] %s\n", text); }

// ---- Trạng thái bền: deviceId + lần gán, để phát offline sau khi khởi động lại ----
static void loadState() {
  File f = storage().open("/state.json", "r");
  if (!f) return;
  JsonDocument d;
  if (!deserializeJson(d, f.readString())) {
    g_dev.deviceId = d["deviceId"] | "";
    g_dev.assignmentVersion = d["assignmentVersion"] | 0;
    g_dev.assigned = d["assigned"] | false;
    g_dev.known = true;
  }
  f.close();
}

void saveState() {
  JsonDocument d;
  d["deviceId"] = g_dev.deviceId;
  d["assignmentVersion"] = g_dev.assignmentVersion;
  d["assigned"] = g_dev.assigned;
  String out;
  serializeJson(d, out);
  atomicWrite("/state.json", out);
}

// Đổi lần gán = phiên mới: lưu trạng thái rồi khởi động lại (Simulator đóng phiên và kết nối lại).
bool refreshAssignment() {
#if defined(QEMU_OPENETH)
  if (!qemuOpenEthConnected()) return false;
#elif defined(QEMU_MODE)
  return false;
#else
  if (WiFi.status() != WL_CONNECTED) return false;
#endif
  int version; bool assigned;
  if (fetchAssignment(version, assigned) != ApiStatus::Ok) return false;
  if (!g_dev.known || version != g_dev.assignmentVersion || assigned != g_dev.assigned) {
    g_dev.assignmentVersion = version;
    g_dev.assigned = assigned;
    g_dev.known = true;
    saveState();
    Serial.println("Assignment changed -> restarting session");
    delay(300);
    ESP.restart();
  }
  return true;
}

// ---- Kết nối mạng và khởi tạo phiên ----
static void netTask(void*) {
#if defined(QEMU_OPENETH)
  setStatus("OpenEth starting");
  if (!qemuOpenEthStart()) {
    setStatus("OpenEth error");
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  bool sntpStarted = false;
  for (;;) {
    if (!qemuOpenEthConnected()) {
      setStatus("Ethernet DHCP");
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!sntpStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); sntpStarted = true; }
    if (!timeValid()) {
      qemuNetRequestTime();
      setStatus("Waiting NTP");
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!g_started) {
      MqttConfig cfg;
      ApiStatus st = fetchMqttConfig(cfg);
      if (st == ApiStatus::NotReady) { setStatus("Waiting MQTT account"); vTaskDelay(pdMS_TO_TICKS(CONFIG_RETRY_MS)); continue; }
      if (st == ApiStatus::Unauthorized) { setStatus("Invalid device token"); vTaskDelay(pdMS_TO_TICKS(30000)); continue; }
      if (st != ApiStatus::Ok) { setStatus("Config error"); vTaskDelay(pdMS_TO_TICKS(CONFIG_RETRY_MS)); continue; }
      if (g_dev.deviceId != cfg.deviceId) { g_dev.deviceId = cfg.deviceId; g_dev.known = false; saveState(); }
      if (!refreshAssignment()) { vTaskDelay(pdMS_TO_TICKS(CONFIG_RETRY_MS)); continue; }
      outboxUnblock();
      mqttStart(cfg.deviceId, cfg.username, cfg.password);
      g_started = true;
      setStatus("MQTT connecting");
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
#elif defined(QEMU_MODE)
  vTaskDelete(nullptr);
#else
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  bool sntpStarted = false;
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      setStatus("WiFi connecting");
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!sntpStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); sntpStarted = true; }
    if (!timeValid()) { setStatus("Waiting NTP"); vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
    if (!g_started) {
      MqttConfig cfg;
      ApiStatus st = fetchMqttConfig(cfg);
      if (st == ApiStatus::NotReady) { setStatus("Waiting MQTT account"); vTaskDelay(pdMS_TO_TICKS(CONFIG_RETRY_MS)); continue; }
      if (st == ApiStatus::Unauthorized) { setStatus("Invalid device token"); vTaskDelay(pdMS_TO_TICKS(30000)); continue; }
      if (st != ApiStatus::Ok) { setStatus("Config error"); vTaskDelay(pdMS_TO_TICKS(CONFIG_RETRY_MS)); continue; }
      if (g_dev.deviceId != cfg.deviceId) { g_dev.deviceId = cfg.deviceId; g_dev.known = false; saveState(); }
      if (!refreshAssignment()) { vTaskDelay(pdMS_TO_TICKS(CONFIG_RETRY_MS)); continue; }
      outboxUnblock();
      mqttStart(cfg.deviceId, cfg.username, cfg.password);
      g_started = true;
      setStatus("MQTT connecting");
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
#endif
}

// ---- Xử lý lệnh tuần tự (tải media có thể mất lâu, nên tách khỏi loop/heartbeat) ----
static void commandTask(void*) {
  for (;;) {
    String* body = mqttNextCommand(portMAX_DELAY);
    if (!body) continue;
    String commandId;
    String ack = handleCommand(*body, commandId);
    delete body;
    if (!ack.isEmpty()) mqttSendAck(commandId, ack);
  }
}

// ---- Kiểm tra lần gán mỗi 5 giây và đồng bộ nhật ký phát ----
static void syncTask(void*) {
  uint32_t lastAssign = 0;
  for (;;) {
    if (g_started && millis() - lastAssign >= ASSIGNMENT_POLL_MS) {
      lastAssign = millis();
      refreshAssignment();
    }
    outboxSyncTick();
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void setup() {
#ifdef QEMU_MODE
  // Tăng bộ đệm RX UART0 để nhận trọn gói HTTP/MQTT/download chunk từ QEMU Network Bridge.
  Serial.setRxBufferSize(16384);
  Serial.begin(QEMU_SERIAL_BAUD);
  delay(200);
  Serial.println("[boot] AdSync ESP32-S3 QEMU mode");
#ifdef BOARD_HAS_PSRAM
  if (psramFound()) {
    Serial.printf("[boot] PSRAM enabled: total=%u KB, free=%u KB\n",
                  (unsigned)(ESP.getPsramSize() / 1024),
                  (unsigned)(ESP.getFreePsram() / 1024));
  } else {
    Serial.println("[boot] PSRAM NOT detected (pass -m 8M to QEMU)");
  }
#endif
#else
  Serial.begin(115200);
#endif
  g_lock = xSemaphoreCreateMutex();
  displayInit();
  if (!storageBegin()) { setStatus("Storage error"); }
  loadState();
  if (g_dev.known && g_dev.assigned) scheduleRestore();   // phát offline từ lịch đã lưu

#ifdef QEMU_MODE
  qemuNetInit();
#if HAS_SECRETS_H
#if defined(QEMU_OPENETH)
  Serial.println("[qemu] Online mode enabled (QEMU open_eth virtual NIC)");
#else
  Serial.println("[qemu] Online mode enabled (using secrets.h via host bridge)");
#endif
  mqttInit();
  xTaskCreatePinnedToCore(playerTask, "player", 12288, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(netTask, "net", 10240, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(commandTask, "cmd", 16384, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(syncTask, "sync", 12288, nullptr, 1, nullptr, 0);
#else
  // Không có secrets.h: chạy chế độ demo offline.
  // Ưu tiên phát liền mạch danh sách /media/video1.mjpeg -> /media/video2.mjpeg (nếu có),
  // nếu không sẽ quay về /media/demo.mjpeg.
  std::vector<Slot> playlist;
  auto addDemo = [&](const char* path, const char* mediaId) {
    if (!storage().exists(path)) return;
    Slot s;
    s.mediaId = mediaId;
    s.mediaType = "VIDEO";
    s.filePath = path;
    s.isManual = true;
    s.loop = false;
    playlist.push_back(s);
  };
  addDemo("/media/video1.mjpeg", "00000000-0000-4000-8000-000000000001");
  addDemo("/media/video2.mjpeg", "00000000-0000-4000-8000-000000000002");
  if (playlist.empty()) {
    addDemo("/media/demo.mjpeg", "00000000-0000-4000-8000-000000000001");
  }
  if (!playlist.empty()) {
    if (!g_dev.known) {
      g_dev.assigned = true;
      g_dev.assignmentVersion = 0;
    }
    Serial.printf("[qemu] Loaded %d demo video(s) for seamless loop playback\n", (int)playlist.size());
    for (size_t i = 0; i < playlist.size(); i++) {
      Serial.printf("[qemu]   [%d] %s\n", (int)(i + 1), playlist[i].filePath.c_str());
    }
    xSemaphoreTake(g_lock, portMAX_DELAY);
    g_demoPlaylist = playlist;
    xSemaphoreGive(g_lock);
  }
  xTaskCreatePinnedToCore(playerTask, "player", 12288, nullptr, 2, nullptr, 1);
#endif
#else
  mqttInit();
  xTaskCreatePinnedToCore(playerTask, "player", 12288, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(netTask, "net", 10240, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(commandTask, "cmd", 16384, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(syncTask, "sync", 12288, nullptr, 1, nullptr, 0);
#endif
}

void loop() {
#if !defined(QEMU_MODE) || HAS_SECRETS_H
  mqttTick();            // heartbeat mỗi 10 giây, gửi lại ACK còn tồn
#endif
  delay(100);
}
