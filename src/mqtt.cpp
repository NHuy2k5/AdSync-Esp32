#include "mqtt.h"
#include "config.h"
#include "state.h"
#include "util.h"
#include <ArduinoJson.h>
#include <map>
#ifdef QEMU_MODE
#include "qemu_net.h"
#else
#include <mqtt_client.h>
#endif

#ifndef QEMU_MODE
static esp_mqtt_client_handle_t s_client = nullptr;
#else
static bool s_qemuStarted = false;
#endif
static String s_base, s_commandsTopic, s_host, s_user, s_pass, s_clientId;
static volatile bool s_connected = false, s_subscribed = false;
static volatile bool s_heartbeatNow = false, s_flushAcks = false;
static QueueHandle_t s_queue = nullptr;
static SemaphoreHandle_t s_pendingLock = nullptr;
static std::map<String, String> s_pending;     // ACK chưa gửi được vì mất kết nối
static char* s_buf = nullptr;
static bool s_drop = false;
static uint32_t s_lastHeartbeat = 0;

void mqttInit() {
  s_queue = xQueueCreate(16, sizeof(String*));
  s_pendingLock = xSemaphoreCreateMutex();
}

#ifdef QEMU_MODE
static void onQemuMqttState(bool connected) {
  s_connected = connected;
  s_subscribed = connected;
  if (connected) {
    s_heartbeatNow = true;
    s_flushAcks = true;
    setStatus("Online");
  } else {
    setStatus("MQTT reconnecting");
  }
}

static void onQemuMqttCommand(const String& body) {
  if (body.length() > MAX_COMMAND_BYTES) return;
  String* msg = new String(body);
  if (xQueueSend(s_queue, &msg, 0) != pdTRUE) delete msg;
}

void mqttStart(const String& deviceId, const String& user, const String& pass) {
  if (s_qemuStarted) return;
  s_qemuStarted = true;
  s_base = "adsync/devices/" + deviceId;
  s_commandsTopic = s_base + "/commands";
  qemuMqttSetCallbacks(onQemuMqttState, onQemuMqttCommand);
  qemuMqttStart(MQTT_HOST, MQTT_PORT, deviceId, user, pass);
}

bool mqttReady() { return s_connected && s_subscribed; }

static bool publish(const char* suffix, const String& body) {
  if (!mqttReady()) return false;
  String topic = s_base + "/" + suffix;
  return qemuMqttPublish(topic, body);
}
#else
static void onData(esp_mqtt_event_handle_t ev) {
  if (ev->current_data_offset == 0) {
    free(s_buf);
    s_buf = nullptr;
    // Bỏ tin retained, sai topic hoặc lớn hơn 8192 byte (như Simulator).
    s_drop = ev->retain || ev->total_data_len > MAX_COMMAND_BYTES
             || ev->topic_len != (int)s_commandsTopic.length()
             || strncmp(ev->topic, s_commandsTopic.c_str(), ev->topic_len) != 0;
    if (!s_drop) {
      s_buf = (char*)malloc(ev->total_data_len + 1);
      if (!s_buf) s_drop = true;
    }
  }
  if (s_drop || !s_buf) return;
  memcpy(s_buf + ev->current_data_offset, ev->data, ev->data_len);
  if (ev->current_data_offset + ev->data_len >= ev->total_data_len) {
    s_buf[ev->total_data_len] = 0;
    String* msg = new String(s_buf);
    free(s_buf);
    s_buf = nullptr;
    if (xQueueSend(s_queue, &msg, 0) != pdTRUE) delete msg;
  }
}

static void onEvent(void*, esp_event_base_t, int32_t id, void* data) {
  auto* ev = (esp_mqtt_event_handle_t)data;
  switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
      s_connected = true;
      esp_mqtt_client_subscribe(s_client, s_commandsTopic.c_str(), 1);   // chỉ topic lệnh của chính mình
      break;
    case MQTT_EVENT_DISCONNECTED:
      s_connected = false;
      s_subscribed = false;
      setStatus("MQTT reconnecting");
      break;
    case MQTT_EVENT_SUBSCRIBED:
      // Simulator coi là lỗi nếu broker không cấp QoS 1.
      if (ev->data_len > 0 && (uint8_t)ev->data[0] != 1) {
        Serial.println("Broker did not grant QoS 1");
        setStatus("MQTT QoS error");
      } else {
        s_subscribed = true;
        s_heartbeatNow = true;
        s_flushAcks = true;
        setStatus("Online");
      }
      break;
    case MQTT_EVENT_DATA:
      onData(ev);
      break;
    default:
      break;
  }
}

void mqttStart(const String& deviceId, const String& user, const String& pass) {
  if (s_client) return;
  s_base = "adsync/devices/" + deviceId;
  s_commandsTopic = s_base + "/commands";
  s_host = MQTT_HOST; s_user = user; s_pass = pass; s_clientId = deviceId;
  esp_mqtt_client_config_t cfg = {};
  cfg.host = s_host.c_str();
  cfg.port = MQTT_PORT;
  cfg.transport = MQTT_TRANSPORT_OVER_TCP;
  cfg.client_id = s_clientId.c_str();
  cfg.username = s_user.c_str();
  cfg.password = s_pass.c_str();
  cfg.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
  cfg.keepalive = 15;
  cfg.disable_clean_session = 0;          // clean session như Simulator
  cfg.buffer_size = 4096;                 // lệnh lớn hơn được ghép lại từ nhiều đoạn (onData)
  s_client = esp_mqtt_client_init(&cfg);
  esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, onEvent, nullptr);
  esp_mqtt_client_start(s_client);
}

bool mqttReady() { return s_connected && s_subscribed; }

static bool publish(const char* suffix, const String& body) {
  if (!mqttReady()) return false;
  String topic = s_base + "/" + suffix;
  return esp_mqtt_client_publish(s_client, topic.c_str(), body.c_str(), body.length(), 1, 0) >= 0;
}
#endif

void mqttSendAck(const String& commandId, const String& ackJson) {
  if (publish("acknowledgements", ackJson)) {
    Serial.printf("ACK sent %s\n", commandId.c_str());
    return;
  }
  xSemaphoreTake(s_pendingLock, portMAX_DELAY);
  s_pending[commandId] = ackJson;
  xSemaphoreGive(s_pendingLock);
  Serial.println("ACK queued until reconnect");
}

void mqttTick() {
  if (!mqttReady()) return;
  if (s_flushAcks) {
    s_flushAcks = false;
    xSemaphoreTake(s_pendingLock, portMAX_DELAY);
    for (auto it = s_pending.begin(); it != s_pending.end();) {
      if (publish("acknowledgements", it->second)) it = s_pending.erase(it); else ++it;
    }
    xSemaphoreGive(s_pendingLock);
  }
  if (!timeValid()) return;              // Backend bỏ qua heartbeat sai giờ
  if (s_heartbeatNow || millis() - s_lastHeartbeat >= HEARTBEAT_MS) {
    s_heartbeatNow = false;
    s_lastHeartbeat = millis();
    JsonDocument d;
    d["deviceId"] = g_dev.deviceId;
    d["sentAt"] = isoFromMs(nowMs());
    d["softwareVersion"] = SOFTWARE_VERSION;
    String body;
    serializeJson(d, body);
    publish("heartbeat", body);
  }
}

String* mqttNextCommand(TickType_t wait) {
  String* msg = nullptr;
  if (xQueueReceive(s_queue, &msg, wait) == pdTRUE) return msg;
  return nullptr;
}
