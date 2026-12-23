#include "api.h"
#include "config.h"
#include "storage.h"
#include "util.h"
#include <ArduinoJson.h>
#ifdef QEMU_MODE
#include "qemu_net.h"

ApiStatus fetchMqttConfig(MqttConfig& out) {
  int code = 0; String body;
  if (!qemuHttpRequest("GET", String(BACKEND_URL) + "/api/v1/device/mqtt-config", true, "", "", code, body, 8000)) {
    return ApiStatus::Error;
  }
  if (code == 401) return ApiStatus::Unauthorized;
  if (code == 409) return ApiStatus::NotReady;
  if (code != 200) return ApiStatus::Error;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return ApiStatus::Error;
  out.deviceId = doc["deviceId"] | "";
  out.username = doc["username"] | "";
  out.password = doc["password"] | "";
  if (!isUuid(out.deviceId) || out.username.isEmpty() || out.password.isEmpty()) return ApiStatus::Error;
  return ApiStatus::Ok;
}

ApiStatus fetchAssignment(int& version, bool& assigned) {
  int code = 0; String body;
  if (!qemuHttpRequest("GET", String(BACKEND_URL) + "/api/v1/device/assignment", true, "", "", code, body, 6000)) {
    return ApiStatus::Error;
  }
  if (code == 401) return ApiStatus::Unauthorized;
  if (code != 200) return ApiStatus::Error;
  JsonDocument doc;
  if (deserializeJson(doc, body) || !doc["assigned"].is<bool>() || !doc["assignmentVersion"].is<int>()) return ApiStatus::Error;
  version = doc["assignmentVersion"].as<int>();
  assigned = doc["assigned"].as<bool>();
  return version >= 0 ? ApiStatus::Ok : ApiStatus::Error;
}

PostResult postPlaybackEvents(const String& deviceId, const String& body) {
  PostResult r;
  String resp;
  if (!qemuHttpRequest("POST", String(BACKEND_URL) + "/api/v1/devices/" + deviceId + "/playback-events",
                       true, "application/json", body, r.status, resp, 12000)) {
    return r;
  }
  if (r.status == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, resp)) {
      r.inserted = doc["inserted"] | -1;
      r.duplicates = doc["duplicates"] | -1;
    } else { r.inserted = r.duplicates = -1; }
  }
  return r;
}

HttpDl httpDownload(const String& url, const String& path) {
  return qemuHttpDownload(url, path, 60000);
}

#else
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

namespace {
struct Conn { WiFiClient plain; WiFiClientSecure secure; };

bool openUrl(HTTPClient& http, Conn& c, const String& url, uint16_t timeoutMs) {
  if (url.startsWith("https://")) {
    c.secure.setInsecure();   // DEMO: không kiểm chứng chứng chỉ. Bản thật: setCACert(...)
    if (!http.begin(c.secure, url)) return false;
  } else if (!http.begin(c.plain, url)) {
    return false;
  }
  http.setTimeout(timeoutMs);
  http.setReuse(false);
  return true;
}

void authorize(HTTPClient& http) {
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  http.addHeader("Cache-Control", "no-store");
}
}  // namespace

ApiStatus fetchMqttConfig(MqttConfig& out) {
  HTTPClient http; Conn c;
  if (!openUrl(http, c, String(BACKEND_URL) + "/api/v1/device/mqtt-config", 5000)) return ApiStatus::Error;
  authorize(http);
  int code = http.GET();
  if (code == 401) { http.end(); return ApiStatus::Unauthorized; }
  if (code == 409) { http.end(); return ApiStatus::NotReady; }      // chưa cấp xong tài khoản MQTT
  if (code != 200) { http.end(); return ApiStatus::Error; }
  String body = http.getString();
  http.end();
  JsonDocument doc;
  if (deserializeJson(doc, body)) return ApiStatus::Error;
  out.deviceId = doc["deviceId"] | "";
  out.username = doc["username"] | "";
  out.password = doc["password"] | "";
  if (!isUuid(out.deviceId) || out.username.isEmpty() || out.password.isEmpty()) return ApiStatus::Error;
  return ApiStatus::Ok;
}

ApiStatus fetchAssignment(int& version, bool& assigned) {
  HTTPClient http; Conn c;
  if (!openUrl(http, c, String(BACKEND_URL) + "/api/v1/device/assignment", 4000)) return ApiStatus::Error;
  authorize(http);
  int code = http.GET();
  if (code == 401) { http.end(); return ApiStatus::Unauthorized; }
  if (code != 200) { http.end(); return ApiStatus::Error; }
  String body = http.getString();
  http.end();
  JsonDocument doc;
  if (deserializeJson(doc, body) || !doc["assigned"].is<bool>() || !doc["assignmentVersion"].is<int>()) return ApiStatus::Error;
  version = doc["assignmentVersion"].as<int>();
  assigned = doc["assigned"].as<bool>();
  return version >= 0 ? ApiStatus::Ok : ApiStatus::Error;
}

PostResult postPlaybackEvents(const String& deviceId, const String& body) {
  PostResult r;
  HTTPClient http; Conn c;
  if (!openUrl(http, c, String(BACKEND_URL) + "/api/v1/devices/" + deviceId + "/playback-events", 10000)) return r;
  authorize(http);
  http.addHeader("Content-Type", "application/json");
  r.status = http.POST(body);
  if (r.status == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      r.inserted = doc["inserted"] | -1;
      r.duplicates = doc["duplicates"] | -1;
    } else { r.inserted = r.duplicates = -1; }
  }
  http.end();
  return r;
}

HttpDl httpDownload(const String& url, const String& path) {
  HTTPClient http; Conn c;
  if (!openUrl(http, c, url, 15000)) return HttpDl::Failed;
  int code = http.GET();
  if (code != 200) { http.end(); return HttpDl::Failed; }
  int len = http.getSize();                                   // -1 nếu chunked
  if (len > (int)MAX_MEDIA_BYTES) { http.end(); return HttpDl::TooLarge; }
  if (len > 0 && (uint64_t)len + STORAGE_CLEAN_MARGIN_BYTES > storageFree()) { http.end(); return HttpDl::NoSpace; }
  File f = storage().open(path, "w");
  if (!f) { http.end(); return HttpDl::WriteError; }
  int written = http.writeToStream(&f);                       // truyền từng khối, không nạp cả tệp vào RAM
  f.close();
  http.end();
  if (written <= 0 || (len > 0 && written != len)) { storage().remove(path); return HttpDl::Failed; }
  if (written > (int)MAX_MEDIA_BYTES) { storage().remove(path); return HttpDl::TooLarge; }
  return HttpDl::Ok;
}
#endif
