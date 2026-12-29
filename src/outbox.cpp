#include "outbox.h"
#include "api.h"
#include "state.h"
#include "storage.h"
#include "util.h"
#include <ArduinoJson.h>
#ifdef QEMU_MODE
#include "openeth_mac.h"
#else
#include <WiFi.h>
#endif

static bool s_authBlocked = false;
static uint32_t s_nextAt = 0, s_delay = SYNC_RETRY_FIRST_MS;

void outboxUnblock() { s_authBlocked = false; }

// Rút gọn UUID thành 20 ký tự hex (bỏ dấu '-') để tên tệp "<key>.json.tmp" dài <= 29 ký tự,
// tương thích giới hạn LFS_NAME_MAX=31 của LittleFS trên ESP-IDF 4.4 (eventId đầy đủ vẫn nằm trong JSON).
static String eventPath(const String& id) {
  String key;
  key.reserve(20);
  for (size_t i = 0; i < id.length() && key.length() < 20; i++) {
    char c = id[i];
    if (c != '-') key += c;
  }
  return "/events/" + key + ".json";
}

static String serialize(const PlayEvent& e, int64_t endedAt, const char* result) {
  JsonDocument d;
  d["eventId"] = e.eventId;
  d["mediaId"] = e.mediaId;
  if (!e.campaignId.isEmpty()) d["campaignId"] = e.campaignId;
  if (!e.entryId.isEmpty()) d["scheduleEntryId"] = e.entryId;
  d["assignmentVersion"] = e.assignmentVersion;      // giữ nguyên khi gửi lại
  d["startedAt"] = isoFromMs(e.startedAt);
  if (result) {
    d["endedAt"] = isoFromMs(max(e.startedAt, endedAt));
    d["result"] = result;
  }
  String out;
  serializeJson(d, out);
  return out;
}

void outboxStart(const PlayEvent& e) {
  if (!atomicWrite(eventPath(e.eventId), serialize(e, 0, nullptr))) Serial.println("Cannot write event start");
}

void outboxFinish(const PlayEvent& e, int64_t endedAtMs, const char* result) {
  String data = serialize(e, endedAtMs, result);
  for (int i = 0; i < 3; i++) {
    if (atomicWrite(eventPath(e.eventId), data)) return;
    delay(200);
  }
  Serial.println("Cannot save playback result");
}

void outboxSyncTick() {
  if (s_authBlocked || millis() < s_nextAt) return;
#ifdef QEMU_MODE
  if (!qemuOpenEthConnected() || g_dev.deviceId.isEmpty() || !timeValid()) return;
#else
  if (WiFi.status() != WL_CONNECTED || g_dev.deviceId.isEmpty() || !timeValid()) return;
#endif

  for (;;) {
    std::vector<String> paths;
    JsonDocument body;
    JsonArray events = body["events"].to<JsonArray>();

    File dir = storage().open("/events");
    for (File f = dir.openNextFile(); f && (int)paths.size() < EVENT_BATCH; f = dir.openNextFile()) {
      String name = f.name();
      String path = f.path();
      if (!name.endsWith(".json")) continue;
      String text = f.readString();
      JsonDocument ev;
      if (text.isEmpty() || deserializeJson(ev, text)) continue;
      String evId = ev["eventId"] | "";
      if (!isUuid(evId) || evId == g_playingEvent) continue;        // lượt đang phát chưa kết thúc
      if (!ev["result"].is<const char*>()) {                        // bị cắt giữa chừng (mất điện): INTERRUPTED
        ev["endedAt"] = ev["startedAt"];
        ev["result"] = "INTERRUPTED";
      }
      events.add(ev);
      paths.push_back(path);
    }
    dir.close();

    if (paths.empty()) { s_delay = SYNC_RETRY_FIRST_MS; s_nextAt = millis() + 5000; return; }

    String payload;
    serializeJson(body, payload);
    PostResult r = postPlaybackEvents(g_dev.deviceId, payload);
    if (r.status == 200 && r.inserted >= 0 && r.duplicates >= 0 && r.inserted + r.duplicates == (int)paths.size()) {
      for (auto& p : paths) storage().remove(p);                  // chỉ xóa khi Backend xác nhận đủ cả lô
      Serial.printf("Synced %d playback events (dup %d)\n", (int)paths.size(), r.duplicates);
      continue;
    }
    if (r.status == 401 || r.status == 403) {
      s_authBlocked = true;                                       // giữ dữ liệu, chờ token hợp lệ
      Serial.println("Playback sync blocked: device token rejected");
      return;
    }
    s_nextAt = millis() + s_delay;
    s_delay = min<uint32_t>(s_delay * 2, SYNC_RETRY_MAX_MS);
    return;
  }
}
