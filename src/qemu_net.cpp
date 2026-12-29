#ifdef QEMU_MODE

#include "qemu_net.h"
#include "config.h"
#include "storage.h"
#include <ArduinoJson.h>
#include <sys/time.h>

namespace {
// Giao thức gói mạng QEMU <-> tools/qemu_viewer.py trên UART0:
//   [0..3]  Magic: 0xAA 0x55 0x4E 0x54 ("NT")
//   [4]     Type (uint8)
//   [5..8]  Payload length (uint32 LE)
//   [9..]   Payload bytes
static const uint8_t kNetMagic[4] = {0xAA, 0x55, 0x4E, 0x54};

enum MsgType : uint8_t {
  MSG_TIME_REQ      = 0x01,
  MSG_HTTP_REQ      = 0x10,
  MSG_HTTP_DL       = 0x11,
  MSG_MQTT_START    = 0x20,
  MSG_MQTT_PUB      = 0x21,

  MSG_TIME_RESP     = 0x81,
  MSG_HTTP_RESP     = 0x90,
  MSG_HTTP_DL_META  = 0x91,
  MSG_HTTP_DL_CHUNK = 0x92,
  MSG_MQTT_STATE    = 0xA0,
  MSG_MQTT_CMD      = 0xA1,
};

static SemaphoreHandle_t s_txLock = nullptr;
static SemaphoreHandle_t s_httpLock = nullptr;
static SemaphoreHandle_t s_httpDone = nullptr;
static SemaphoreHandle_t s_dlDone = nullptr;
static volatile bool s_online = false;

static uint32_t s_nextReqId = 1;
static uint32_t s_waitHttpId = 0;
static int s_httpStatus = 0;
static String s_httpBody;

static uint32_t s_waitDlId = 0;
static File s_dlFile;
static int s_dlStatus = 0;
static int64_t s_dlExpected = -1;
static size_t s_dlWritten = 0;
static HttpDl s_dlResult = HttpDl::Failed;

static void (*s_onMqttState)(bool) = nullptr;
static void (*s_onMqttCmd)(const String&) = nullptr;

void writeU32LE(uint32_t v) {
  uint8_t b[4] = {
      (uint8_t)(v & 0xFF),
      (uint8_t)((v >> 8) & 0xFF),
      (uint8_t)((v >> 16) & 0xFF),
      (uint8_t)((v >> 24) & 0xFF),
  };
  Serial.write(b, 4);
}

uint32_t readU32LE(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void sendPacket(uint8_t type, const uint8_t* payload, uint32_t len) {
  qemuTxLock();
  Serial.write(kNetMagic, sizeof(kNetMagic));
  Serial.write(&type, 1);
  writeU32LE(len);
  const size_t chunk = 1024;
  size_t sent = 0;
  while (sent < len && payload) {
    size_t n = min(chunk, (size_t)(len - sent));
    Serial.write(payload + sent, n);
    sent += n;
  }
  qemuTxUnlock();
}

void sendJson(uint8_t type, const String& json) {
  sendPacket(type, (const uint8_t*)json.c_str(), json.length());
}

bool readExact(uint8_t* dst, size_t n) {
  size_t got = 0;
  while (got < n) {
    int avail = Serial.available();
    if (avail > 0) {
      int r = Serial.readBytes(dst + got, min((size_t)avail, n - got));
      if (r > 0) got += (size_t)r;
    } else {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
  return true;
}

void handlePacket(uint8_t type, uint8_t* payload, uint32_t len) {
  s_online = true;
  if (type == MSG_TIME_RESP) {
    JsonDocument doc;
    if (!deserializeJson(doc, payload, len)) {
      int64_t ms = doc["nowMs"].as<int64_t>();
      if (ms > 1700000000000LL) {
        struct timeval tv;
        tv.tv_sec = (time_t)(ms / 1000);
        tv.tv_usec = (suseconds_t)((ms % 1000) * 1000);
        settimeofday(&tv, nullptr);
      }
    }
    return;
  }
  if (type == MSG_HTTP_RESP) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, payload, len);
    if (err) {
      Serial.printf("[qemu_net] HTTP_RESP json error: %s (len=%u)\n", err.c_str(), (unsigned)len);
    } else {
      uint32_t id = doc["id"] | 0u;
      if (id != 0 && id == s_waitHttpId) {
        s_httpStatus = doc["status"] | 0;
        s_httpBody = doc["body"] | "";
        xSemaphoreGive(s_httpDone);
      }
    }
    return;
  }
  if (type == MSG_HTTP_DL_META) {
    JsonDocument doc;
    if (!deserializeJson(doc, payload, len)) {
      uint32_t id = doc["id"] | 0u;
      if (id != 0 && id == s_waitDlId) {
        s_dlStatus = doc["status"] | 0;
        s_dlExpected = doc["len"].is<int64_t>() ? doc["len"].as<int64_t>() : -1;
        if (s_dlStatus != 200) {
          s_dlResult = HttpDl::Failed;
          xSemaphoreGive(s_dlDone);
        } else if (s_dlExpected > (int64_t)MAX_MEDIA_BYTES) {
          s_dlResult = HttpDl::TooLarge;
          xSemaphoreGive(s_dlDone);
        } else if (s_dlExpected > 0 && (uint64_t)s_dlExpected + STORAGE_CLEAN_MARGIN_BYTES > storageFree()) {
          s_dlResult = HttpDl::NoSpace;
          xSemaphoreGive(s_dlDone);
        }
      }
    }
    return;
  }
  if (type == MSG_HTTP_DL_CHUNK) {
    if (len < 8) return;
    uint32_t id = readU32LE(payload);
    uint32_t dataLen = readU32LE(payload + 4);
    if (id != s_waitDlId) return;
    if (dataLen == 0) {
      if (s_dlStatus == 200) {
        if (s_dlExpected > 0 && (int64_t)s_dlWritten != s_dlExpected) s_dlResult = HttpDl::Failed;
        else if (s_dlWritten == 0) s_dlResult = HttpDl::Failed;
        else if (s_dlWritten > (size_t)MAX_MEDIA_BYTES) s_dlResult = HttpDl::TooLarge;
        else s_dlResult = HttpDl::Ok;
      }
      xSemaphoreGive(s_dlDone);
      return;
    }
    if (8 + dataLen > len || !s_dlFile) {
      s_dlResult = HttpDl::WriteError;
      return;
    }
    if (s_dlWritten + dataLen > (size_t)MAX_MEDIA_BYTES) {
      s_dlResult = HttpDl::TooLarge;
      return;
    }
    size_t w = s_dlFile.write(payload + 8, dataLen);
    if (w != dataLen) {
      s_dlResult = HttpDl::WriteError;
    } else {
      s_dlWritten += w;
    }
    return;
  }
  if (type == MSG_MQTT_STATE) {
    JsonDocument doc;
    if (!deserializeJson(doc, payload, len) && s_onMqttState) {
      s_onMqttState(doc["connected"] | false);
    }
    return;
  }
  if (type == MSG_MQTT_CMD && s_onMqttCmd) {
    String body;
    body.concat((const char*)payload, len);
    s_onMqttCmd(body);
    return;
  }
}

void rxTask(void*) {
  uint8_t match = 0;
  for (;;) {
    int c = Serial.read();
    if (c < 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }
    if ((uint8_t)c == kNetMagic[match]) {
      match++;
      if (match < sizeof(kNetMagic)) continue;
      match = 0;
      uint8_t hdr[5];
      readExact(hdr, sizeof(hdr));
      uint8_t type = hdr[0];
      uint32_t len = readU32LE(hdr + 1);
      if (len > 256 * 1024) continue;   // bỏ qua gói bất thường
      uint8_t* buf = len > 0 ? (uint8_t*)malloc(len) : nullptr;
      if (len > 0 && !buf) {
        // Bỏ qua payload khi thiếu RAM
        uint8_t sink[64];
        uint32_t rem = len;
        while (rem > 0) {
          size_t n = min<size_t>(sizeof(sink), rem);
          readExact(sink, n);
          rem -= (uint32_t)n;
        }
        continue;
      }
      if (len > 0) readExact(buf, len);
      handlePacket(type, buf, len);
      free(buf);
    } else {
      match = ((uint8_t)c == kNetMagic[0]) ? 1 : 0;
    }
  }
}
}  // namespace

void qemuTxLock() {
  if (s_txLock) xSemaphoreTake(s_txLock, portMAX_DELAY);
}

void qemuTxUnlock() {
  if (s_txLock) xSemaphoreGive(s_txLock);
}

void qemuNetInit() {
  if (!s_txLock) s_txLock = xSemaphoreCreateMutex();
  if (!s_httpLock) s_httpLock = xSemaphoreCreateMutex();
  if (!s_httpDone) s_httpDone = xSemaphoreCreateBinary();
  if (!s_dlDone) s_dlDone = xSemaphoreCreateBinary();
  xTaskCreatePinnedToCore(rxTask, "qemu_rx", 8192, nullptr, 3, nullptr, 0);
}

bool qemuNetOnline() { return s_online; }

void qemuNetRequestTime() {
  sendPacket(MSG_TIME_REQ, nullptr, 0);
}

bool qemuHttpRequest(const String& method, const String& url, bool auth,
                     const String& contentType, const String& body,
                     int& outStatus, String& outBody, uint32_t timeoutMs) {
  xSemaphoreTake(s_httpLock, portMAX_DELAY);
  xSemaphoreTake(s_httpDone, 0);
  uint32_t id = s_nextReqId++;
  s_waitHttpId = id;
  s_httpStatus = 0;
  s_httpBody = "";

  JsonDocument req;
  req["id"] = id;
  req["method"] = method;
  req["url"] = url;
  if (auth) req["token"] = DEVICE_TOKEN;
  if (!contentType.isEmpty()) req["contentType"] = contentType;
  if (!body.isEmpty()) req["body"] = body;
  String json;
  serializeJson(req, json);
  sendJson(MSG_HTTP_REQ, json);

  bool ok = xSemaphoreTake(s_httpDone, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
  if (ok) {
    outStatus = s_httpStatus;
    outBody = s_httpBody;
  }
  s_waitHttpId = 0;
  xSemaphoreGive(s_httpLock);
  return ok;
}

HttpDl qemuHttpDownload(const String& url, const String& path, uint32_t timeoutMs) {
  xSemaphoreTake(s_httpLock, portMAX_DELAY);
  xSemaphoreTake(s_dlDone, 0);
  s_dlFile = storage().open(path, "w");
  if (!s_dlFile) {
    xSemaphoreGive(s_httpLock);
    return HttpDl::WriteError;
  }
  uint32_t id = s_nextReqId++;
  s_waitDlId = id;
  s_dlStatus = 0;
  s_dlExpected = -1;
  s_dlWritten = 0;
  s_dlResult = HttpDl::Failed;

  JsonDocument req;
  req["id"] = id;
  req["url"] = url;
  String json;
  serializeJson(req, json);
  sendJson(MSG_HTTP_DL, json);

  bool ok = xSemaphoreTake(s_dlDone, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
  s_dlFile.close();
  s_waitDlId = 0;
  HttpDl res = ok ? s_dlResult : HttpDl::Failed;
  if (res != HttpDl::Ok) storage().remove(path);
  xSemaphoreGive(s_httpLock);
  return res;
}

void qemuMqttSetCallbacks(void (*onState)(bool connected), void (*onCommand)(const String& body)) {
  s_onMqttState = onState;
  s_onMqttCmd = onCommand;
}

bool qemuMqttStart(const String& host, int port, const String& deviceId,
                   const String& user, const String& pass) {
  JsonDocument doc;
  doc["host"] = host;
  doc["port"] = port;
  doc["deviceId"] = deviceId;
  doc["username"] = user;
  doc["password"] = pass;
  String json;
  serializeJson(doc, json);
  sendJson(MSG_MQTT_START, json);
  return true;
}

bool qemuMqttPublish(const String& topic, const String& body) {
  JsonDocument doc;
  doc["topic"] = topic;
  doc["body"] = body;
  String json;
  serializeJson(doc, json);
  sendJson(MSG_MQTT_PUB, json);
  return true;
}

#endif
