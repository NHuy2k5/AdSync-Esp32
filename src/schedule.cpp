#include "schedule.h"
#include "api.h"
#include "state.h"
#include "storage.h"
#include "util.h"
#include <ArduinoJson.h>
#include <algorithm>
#include <mbedtls/sha256.h>
#include <set>

namespace {
struct Receipt { String commandId; int64_t expiresAt = 0; String ack; };
struct Manifest {
  bool present = false;
  String commandId, scheduleVersionId, issuedAt;   // issuedAt: dạng sắp xếp được 9 chữ số lẻ
  std::vector<Slot> entries;
  std::vector<Receipt> receipts;
};
struct Parsed { String versionId, issuedOrder; std::vector<Slot> slots; };

// Tên tệp media = 24 ký tự đầu của SHA-256 (tránh giới hạn độ dài tên tệp của LittleFS).
// Toàn bộ 64 ký tự vẫn được kiểm tra khi tải.
String mediaPath(const Slot& s) { return "/media/" + s.checksum.substring(0, 24); }

String manifestPath() {
  return g_dev.assignmentVersion == 0 ? String("/schedule.json")
                                      : "/schedule-" + String(g_dev.assignmentVersion) + ".json";
}

String makeAck(const String& commandId, const char* status, const char* code = nullptr, const char* msg = nullptr) {
  JsonDocument d;
  d["commandId"] = commandId;
  d["deviceId"] = g_dev.deviceId;
  d["status"] = status;
  d["processedAt"] = isoFromMs(nowMs());
  if (code) { d["errorCode"] = code; d["message"] = msg ? msg : ""; }
  String out;
  serializeJson(d, out);
  return out;
}

bool loadManifest(Manifest& m) {
  File f = storage().open(manifestPath(), "r");
  if (!f) return false;
  String text = f.readString();
  f.close();
  JsonDocument d;
  if (text.isEmpty() || deserializeJson(d, text)) return false;
  m.present = true;
  m.commandId = d["commandId"] | "";
  m.scheduleVersionId = d["scheduleVersionId"] | "";
  m.issuedAt = d["issuedAt"] | "";
  for (JsonObjectConst e : d["entries"].as<JsonArrayConst>()) {
    Slot s;
    s.entryId = e["entryId"] | ""; s.mediaId = e["mediaId"] | ""; s.campaignId = e["campaignId"] | "";
    s.mediaType = e["mediaType"] | ""; s.checksum = e["checksumSha256"] | "";
    s.startAt = e["startAt"].as<int64_t>(); s.endAt = e["endAt"].as<int64_t>();
    m.entries.push_back(s);
  }
  for (JsonObjectConst r : d["receipts"].as<JsonArrayConst>()) {
    Receipt x;
    x.commandId = r["commandId"] | ""; x.expiresAt = r["expiresAt"].as<int64_t>(); x.ack = r["ack"] | "";
    m.receipts.push_back(x);
  }
  return true;
}

bool saveManifest(const Manifest& m) {
  JsonDocument d;
  d["commandId"] = m.commandId;
  d["scheduleVersionId"] = m.scheduleVersionId;
  d["issuedAt"] = m.issuedAt;
  JsonArray entries = d["entries"].to<JsonArray>();        // không lưu downloadUrl
  for (auto& s : m.entries) {
    JsonObject e = entries.add<JsonObject>();
    e["entryId"] = s.entryId; e["mediaId"] = s.mediaId; e["campaignId"] = s.campaignId;
    e["mediaType"] = s.mediaType; e["checksumSha256"] = s.checksum;
    e["startAt"] = s.startAt; e["endAt"] = s.endAt;
  }
  JsonArray receipts = d["receipts"].to<JsonArray>();
  for (auto& r : m.receipts) {
    JsonObject o = receipts.add<JsonObject>();
    o["commandId"] = r.commandId; o["expiresAt"] = r.expiresAt; o["ack"] = r.ack;
  }
  String out;
  serializeJson(d, out);
  return atomicWrite(manifestPath(), out);
}

void activate(const std::vector<Slot>& entries) {
  xSemaphoreTake(g_lock, portMAX_DELAY);
  g_active = entries;
  g_generation++;
  xSemaphoreGive(g_lock);
}

bool validUrl(const String& u) {
  int start = u.startsWith("https://") ? 8 : (u.startsWith("http://") ? 7 : -1);
  if (start < 0) return false;
  int slash = u.indexOf('/', start);
  String authority = u.substring(start, slash < 0 ? u.length() : slash);
  return authority.length() > 0 && authority.indexOf('@') < 0;     // không nhúng user:pass
}

bool parseSchedule(JsonObjectConst cmd, Parsed& out) {
  int64_t ms;
  if (!parseInstant(cmd["issuedAt"] | "", ms, &out.issuedOrder)) {
    Serial.printf("[schedule] invalid issuedAt: %s\n", cmd["issuedAt"] | "");
    return false;
  }
  JsonObjectConst payload = cmd["payload"].as<JsonObjectConst>();
  out.versionId = payload["scheduleVersionId"] | "";
  JsonArrayConst entries = payload["entries"].as<JsonArrayConst>();
  if (!isUuid(out.versionId) || entries.isNull()) {
    Serial.printf("[schedule] invalid versionId='%s' or null entries\n", out.versionId.c_str());
    return false;
  }
  std::set<String> ids;
  for (JsonObjectConst e : entries) {
    Slot s;
    s.entryId = e["entryId"] | ""; s.mediaId = e["mediaId"] | ""; s.campaignId = e["campaignId"] | "";
    s.mediaType = e["mediaType"] | ""; s.checksum = e["checksumSha256"] | ""; s.downloadUrl = e["downloadUrl"] | "";
    s.checksum.toLowerCase();
    if (!isUuid(s.entryId) || !isUuid(s.mediaId) || !isUuid(s.campaignId) || !isHex64(s.checksum)
        || !(s.mediaType == "IMAGE" || s.mediaType == "VIDEO" || s.mediaType == "AUDIO")
        || !validUrl(s.downloadUrl) || ids.count(s.entryId)) {
      Serial.printf("[schedule] invalid entry fields: id=%s media=%s camp=%s type=%s url=%s\n",
                    s.entryId.c_str(), s.mediaId.c_str(), s.campaignId.c_str(),
                    s.mediaType.c_str(), s.downloadUrl.c_str());
      return false;
    }
    if (!parseInstant(e["startAt"] | "", s.startAt) || !parseInstant(e["endAt"] | "", s.endAt) || s.endAt <= s.startAt) {
      Serial.printf("[schedule] invalid time: start=%s end=%s\n", e["startAt"] | "", e["endAt"] | "");
      return false;
    }
    ids.insert(s.entryId);
    out.slots.push_back(s);
  }
  std::sort(out.slots.begin(), out.slots.end(), [](const Slot& a, const Slot& b) { return a.startAt < b.startAt; });
  for (size_t i = 1; i < out.slots.size(); i++) if (out.slots[i].startAt < out.slots[i - 1].endAt) {
    Serial.println("[schedule] overlapping slots");
    return false;
  }
  return true;
}

bool sha256File(const String& path, String& hex, bool& isJpegOrMjpeg) {
  File f = storage().open(path, "r");
  if (!f) return false;
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts_ret(&ctx, 0);
  uint8_t buf[2048], magic[3] = {0, 0, 0};
  size_t total = 0;
  while (f.available()) {
    int n = f.read(buf, sizeof buf);
    if (n <= 0) break;
    if (total < 3) memcpy(magic, buf, std::min<size_t>(3, n));
    total += n;
    mbedtls_sha256_update_ret(&ctx, buf, n);
  }
  f.close();
  uint8_t out[32];
  mbedtls_sha256_finish_ret(&ctx, out);
  mbedtls_sha256_free(&ctx);
  hex = hexLower(out, 32);
  isJpegOrMjpeg = magic[0] == 0xFF && magic[1] == 0xD8 && magic[2] == 0xFF;
  return total > 0;
}

enum class Cache { Ok, Failed, Mismatch, Unsupported, Expired, Storage };

std::vector<String> collectActiveKeepNames(const std::vector<Slot>* extra = nullptr) {
  std::vector<String> keep;
  xSemaphoreTake(g_lock, portMAX_DELAY);
  for (const auto& s : g_active) {
    if (s.checksum.length() >= 24) keep.push_back(s.checksum.substring(0, 24));
  }
  xSemaphoreGive(g_lock);
  if (extra) {
    for (const auto& s : *extra) {
      if (s.checksum.length() >= 24) keep.push_back(s.checksum.substring(0, 24));
    }
  }
  return keep;
}

Cache cacheOne(const Slot& s, int64_t deadline, const std::vector<String>& keepNames) {
  if (s.mediaType != "IMAGE" && s.mediaType != "VIDEO") return Cache::Unsupported;
  String finalPath = mediaPath(s);
  File existing = storage().open(finalPath, "r");
  if (existing) { bool ok = existing.size() > 0; existing.close(); if (ok) return Cache::Ok; }
  if (nowMs() >= deadline) return Cache::Expired;
  // Khi bộ nhớ/SD gần đầy, tự động xóa tệp media cũ không còn dùng trước khi tải tệp mới.
  storageEnsureSpace(STORAGE_LOW_WATER_BYTES, keepNames);
  String part = "/tmp/" + s.checksum.substring(0, 24) + ".part";
  switch (httpDownload(s.downloadUrl, part)) {
    case HttpDl::Ok: break;
    case HttpDl::NoSpace:
      if (!storageEnsureSpace(STORAGE_LOW_WATER_BYTES + STORAGE_CLEAN_MARGIN_BYTES, keepNames)) {
        return Cache::Storage;
      }
      if (httpDownload(s.downloadUrl, part) != HttpDl::Ok) return Cache::Storage;
      break;
    case HttpDl::WriteError: case HttpDl::TooLarge: return Cache::Storage;
    default: return Cache::Failed;
  }
  String actual; bool jpeg = false;
  if (!sha256File(part, actual, jpeg)) { storage().remove(part); return Cache::Failed; }
  if (actual != s.checksum) { storage().remove(part); return Cache::Mismatch; }
  if (!jpeg) { storage().remove(part); return Cache::Unsupported; }
  if (!storage().rename(part, finalPath)) { storage().remove(part); return Cache::Storage; }   // chuyển nguyên tử cùng hệ thống tệp
  return Cache::Ok;
}

// Xử lý lệnh PLAY thủ công (tương tự Simulator PlaybackQueue).
String executePlay(JsonObjectConst cmd, const String& commandId, int64_t expiresAt) {
  JsonObjectConst payload = cmd["payload"].as<JsonObjectConst>();
  Slot s;
  s.mediaId = payload["mediaId"] | "";
  s.mediaType = payload["mediaType"] | "";
  s.checksum = payload["checksumSha256"] | "";
  s.downloadUrl = payload["downloadUrl"] | "";
  s.checksum.toLowerCase();
  s.isManual = true;

  if (!isUuid(s.mediaId) || !(s.mediaType == "IMAGE" || s.mediaType == "VIDEO")
      || !isHex64(s.checksum) || !validUrl(s.downloadUrl)) {
    return makeAck(commandId, "REJECTED", "INVALID_MEDIA", "Lệnh phát hoặc media không hợp lệ.");
  }

  // Nếu đã có sẵn trong cache (/media/<sha24>) thì phát ngay, không cần tải lại.
  String cached = mediaPath(s);
  File existing = storage().open(cached, "r");
  if (existing && existing.size() > 0) {
    existing.close();
    s.filePath = cached;
  } else {
    if (existing) existing.close();
    if (nowMs() >= expiresAt) return makeAck(commandId, "EXPIRED", "COMMAND_EXPIRED", "Lệnh đã hết hạn.");
    std::vector<String> keepNames = collectActiveKeepNames();
    keepNames.push_back(s.checksum.substring(0, 24));
    storageEnsureSpace(STORAGE_LOW_WATER_BYTES, keepNames);
    String part = "/tmp/manual.part";
    switch (httpDownload(s.downloadUrl, part)) {
      case HttpDl::Ok: break;
      case HttpDl::NoSpace:
        if (!storageEnsureSpace(STORAGE_LOW_WATER_BYTES + STORAGE_CLEAN_MARGIN_BYTES, keepNames)
            || httpDownload(s.downloadUrl, part) != HttpDl::Ok) {
          return makeAck(commandId, "FAILED", "PLAYBACK_FAILED", "Không đủ bộ nhớ lưu media.");
        }
        break;
      case HttpDl::WriteError: case HttpDl::TooLarge:
        return makeAck(commandId, "FAILED", "PLAYBACK_FAILED", "Không đủ bộ nhớ lưu media.");
      default:
        return makeAck(commandId, "FAILED", "DOWNLOAD_FAILED", "Không tải được media.");
    }
    String actual; bool jpeg = false;
    if (!sha256File(part, actual, jpeg)) {
      storage().remove(part);
      return makeAck(commandId, "FAILED", "DOWNLOAD_FAILED", "Không đọc được tệp đã tải.");
    }
    if (actual != s.checksum) {
      storage().remove(part);
      return makeAck(commandId, "FAILED", "CHECKSUM_MISMATCH", "SHA-256 của tệp tải về không khớp.");
    }
    if (!jpeg) {
      storage().remove(part);
      return makeAck(commandId, "FAILED", "UNSUPPORTED_MEDIA", "Thiết bị chỉ hỗ trợ ảnh JPEG và video MJPEG.");
    }
    storage().remove(MANUAL_MEDIA_PATH);
    if (!storage().rename(part, MANUAL_MEDIA_PATH)) {
      storage().remove(part);
      return makeAck(commandId, "FAILED", "PLAYBACK_FAILED", "Không lưu được media để phát.");
    }
    s.filePath = MANUAL_MEDIA_PATH;
  }

  if (nowMs() >= expiresAt) return makeAck(commandId, "EXPIRED", "COMMAND_EXPIRED", "Lệnh hết hạn trong khi tải.");

  xSemaphoreTake(g_lock, portMAX_DELAY);
  g_manualSlot = s;
  g_manualPending = true;
  xSemaphoreGive(g_lock);

  Serial.printf("Manual PLAY queued: %s (%s)\n", s.mediaId.c_str(), s.mediaType.c_str());
  return makeAck(commandId, "SUCCEEDED");
}

String execute(JsonObjectConst cmd, const String& commandId) {
  int64_t expiresAt;
  if (!parseInstant(cmd["expiresAt"] | "", expiresAt)) return makeAck(commandId, "REJECTED", "INVALID_COMMAND", "Lệnh thiếu hạn dùng hợp lệ.");
  if (expiresAt - nowMs() <= 0) return makeAck(commandId, "EXPIRED", "COMMAND_EXPIRED", "Lệnh đã hết hạn.");
  String type = cmd["type"] | "";
  if (type == "PLAY") return executePlay(cmd, commandId, expiresAt);
  if (type != "PUBLISH_SCHEDULE") return makeAck(commandId, "REJECTED", "UNSUPPORTED_COMMAND", "Thiết bị chỉ hỗ trợ PUBLISH_SCHEDULE và PLAY.");
  Parsed p;
  if (!parseSchedule(cmd, p)) return makeAck(commandId, "REJECTED", "INVALID_SCHEDULE", "Lệnh thiếu lịch phát hợp lệ cho thiết bị.");

  Manifest m;
  loadManifest(m);
  int64_t now = nowMs();
  std::vector<Receipt> receipts;
  for (auto& r : m.receipts) if (r.expiresAt > now) receipts.push_back(r);
  for (auto& r : receipts) if (r.commandId == commandId) return r.ack;                 // lệnh trùng: gửi lại ACK cũ
  if (m.present && (p.issuedOrder < m.issuedAt || (p.issuedOrder == m.issuedAt && commandId < m.commandId)))
    return makeAck(commandId, "REJECTED", "STALE_SCHEDULE", "Thiết bị đã áp dụng lịch mới hơn.");

  // Chỉ thay lịch sau khi MỌI tệp đã được tải, kiểm tra SHA-256 và chuyển vào bộ nhớ.
  std::vector<String> keepNames = collectActiveKeepNames(&p.slots);
  std::set<String> seen;
  for (auto& s : p.slots) {
    if (!seen.insert(s.checksum).second) continue;
    switch (cacheOne(s, expiresAt, keepNames)) {
      case Cache::Ok: break;
      case Cache::Mismatch:    return makeAck(commandId, "FAILED", "CHECKSUM_MISMATCH", "SHA-256 của tệp tải về không khớp.");
      case Cache::Unsupported: return makeAck(commandId, "FAILED", "UNSUPPORTED_MEDIA", "Thiết bị chỉ hỗ trợ ảnh JPEG và video MJPEG.");
      case Cache::Expired:     return makeAck(commandId, "EXPIRED", "COMMAND_EXPIRED", "Lệnh hết hạn trong khi tải.");
      case Cache::Storage:     return makeAck(commandId, "FAILED", "SCHEDULE_CACHE_FAILED", "Không lưu được media vào bộ nhớ.");
      default:                 return makeAck(commandId, "FAILED", "DOWNLOAD_FAILED", "Không tải được media.");
    }
  }
  if (nowMs() >= expiresAt) return makeAck(commandId, "EXPIRED", "COMMAND_EXPIRED", "Lệnh hết hạn trong khi tải.");

  String ack = makeAck(commandId, "SUCCEEDED");
  Manifest next;
  next.present = true;
  next.commandId = commandId; next.scheduleVersionId = p.versionId; next.issuedAt = p.issuedOrder;
  for (auto s : p.slots) { s.downloadUrl = ""; next.entries.push_back(s); }
  next.receipts = receipts;
  next.receipts.push_back({commandId, expiresAt, ack});
  if (!saveManifest(next)) return makeAck(commandId, "FAILED", "SCHEDULE_CACHE_FAILED", "Không lưu được lịch.");
  activate(next.entries);
  // Sau khi áp dụng lịch mới, nếu dung lượng vẫn thấp thì dọn media cũ không còn trong lịch mới.
  std::vector<String> newKeep;
  for (const auto& s : next.entries) {
    if (s.checksum.length() >= 24) newKeep.push_back(s.checksum.substring(0, 24));
  }
  storageEnsureSpace(STORAGE_LOW_WATER_BYTES, newKeep);
  Serial.printf("Schedule applied: %d entries\n", (int)next.entries.size());
  return ack;
}
}  // namespace

void scheduleRestore() {
  Manifest m;
  if (loadManifest(m)) {
    activate(m.entries);
    Serial.printf("Schedule restored: %d entries\n", (int)m.entries.size());
  }
}

String handleCommand(const String& body, String& commandId) {
  JsonDocument doc;
  if (deserializeJson(doc, body)) return "";
  String id = doc["commandId"] | "", dev = doc["deviceId"] | "";
  if (dev != g_dev.deviceId || !isUuid(id)) return "";                // không có commandId hợp lệ thì không thể ACK
  commandId = id;
  if (!refreshAssignment()) return "";                                // offline: bỏ qua như Simulator
  if (!g_dev.assigned || (int)(doc["assignmentVersion"] | 0) != g_dev.assignmentVersion) return "";
  return execute(doc.as<JsonObjectConst>(), id);
}
