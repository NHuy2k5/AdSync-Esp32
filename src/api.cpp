#include "api.h"
#include "config.h"
#include "storage.h"
#include "util.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

namespace {
struct Conn { WiFiClient plain; WiFiClientSecure secure; };

#ifdef QEMU_OPENETH
// Trong QEMU user-mode networking (-nic user,model=open_eth), máy host nằm ở 10.0.2.2.
String rewriteLoopback(const String& url) {
  if (url.startsWith("http://127.0.0.1:")) return "http://10.0.2.2:" + url.substring(17);
  if (url.startsWith("http://localhost:")) return "http://10.0.2.2:" + url.substring(17);
  return url;
}
#endif

bool openUrl(HTTPClient& http, Conn& c, const String& rawUrl, uint16_t timeoutMs) {
#ifdef QEMU_OPENETH
  String url = rewriteLoopback(rawUrl);
#else
  const String& url = rawUrl;
#endif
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

#ifdef QEMU_OPENETH
// Tải HTTP trực tiếp qua TCP socket tới 10.0.2.2 để gửi đúng duy nhất header Host gốc
// (HTTPClient của Arduino tự thêm Host: 10.0.2.2 khiến MinIO SigV4 trả 403).
static HttpDl openEthDownload(const String& rawUrl, const String& path) {
  if (!rawUrl.startsWith("http://")) return HttpDl::Failed;
  int hostStart = 7;
  int slash = rawUrl.indexOf('/', hostStart);
  String origHostPort = slash > hostStart ? rawUrl.substring(hostStart, slash) : rawUrl.substring(hostStart);
  String reqPath = slash > hostStart ? rawUrl.substring(slash) : String("/");

  int colon = origHostPort.indexOf(':');
  String host = colon >= 0 ? origHostPort.substring(0, colon) : origHostPort;
  int port = colon >= 0 ? origHostPort.substring(colon + 1).toInt() : 80;
  String connectHost = (host == "127.0.0.1" || host == "localhost") ? String("10.0.2.2") : host;

  WiFiClient client;
  client.setTimeout(15000);
  if (!client.connect(connectHost.c_str(), port)) {
    Serial.printf("[dl] TCP connect failed %s:%d\n", connectHost.c_str(), port);
    return HttpDl::Failed;
  }
  client.print("GET " + reqPath + " HTTP/1.1\r\n");
  client.print("Host: " + origHostPort + "\r\n");
  client.print("Connection: close\r\n\r\n");

  String statusLine = client.readStringUntil('\n');
  statusLine.trim();
  int sp1 = statusLine.indexOf(' ');
  int code = sp1 >= 0 ? statusLine.substring(sp1 + 1).toInt() : 0;

  int64_t contentLen = -1;
  while (client.connected() || client.available()) {
    String line = client.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) break;
    String lower = line;
    lower.toLowerCase();
    if (lower.startsWith("content-length:")) {
      contentLen = line.substring(15).toInt();
    }
  }
  Serial.printf("[dl] HTTP %d len=%lld -> %s\n", code, (long long)contentLen, path.c_str());
  if (code != 200) { client.stop(); return HttpDl::Failed; }
  if (contentLen > (int64_t)MAX_MEDIA_BYTES) { client.stop(); return HttpDl::TooLarge; }
  if (contentLen > 0 && (uint64_t)contentLen + STORAGE_CLEAN_MARGIN_BYTES > storageFree()) {
    client.stop();
    return HttpDl::NoSpace;
  }

  File f = storage().open(path, "w");
  if (!f) { client.stop(); return HttpDl::WriteError; }
  uint8_t buf[2048];
  size_t written = 0;
  uint32_t lastData = millis();
  uint32_t t0 = millis();
  while (millis() - lastData < 15000) {
    int avail = client.available();
    if (avail > 0) {
      int n = client.read(buf, min((size_t)avail, sizeof(buf)));
      if (n > 0) {
        if (written + n > (size_t)MAX_MEDIA_BYTES) {
          f.close(); storage().remove(path); client.stop(); return HttpDl::TooLarge;
        }
        if (f.write(buf, n) != (size_t)n) {
          f.close(); storage().remove(path); client.stop(); return HttpDl::WriteError;
        }
        written += n;
        lastData = millis();
      }
    } else if (!client.connected()) {
      break;
    } else {
      delay(1);
    }
  }
  f.close();
  client.stop();
  Serial.printf("[dl] Done %u bytes in %lu ms\n", (unsigned)written, (unsigned long)(millis() - t0));
  if (written == 0 || (contentLen > 0 && (int64_t)written != contentLen)) {
    storage().remove(path);
    return HttpDl::Failed;
  }
  return HttpDl::Ok;
}
#endif

HttpDl httpDownload(const String& url, const String& path) {
#ifdef QEMU_OPENETH
  return openEthDownload(url, path);
#else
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
#endif
}
