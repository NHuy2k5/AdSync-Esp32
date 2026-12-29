#include "storage.h"
#include "config.h"
#include <algorithm>
#include <set>
#include <vector>
#if defined(USE_SD_MMC)
#include <SD_MMC.h>
#elif defined(USE_SD_CARD)
#include <SD.h>
#include <SPI.h>
static SPIClass sdSpi(HSPI);
#else
#include <LittleFS.h>
#endif

fs::FS& storage() {
#if defined(USE_SD_MMC)
  return SD_MMC;
#elif defined(USE_SD_CARD)
  return SD;
#else
  return LittleFS;
#endif
}

bool storageBegin() {
#if defined(USE_SD_MMC)
  // Trên ESP32-S3 (kể cả QEMU), Arduino SD_MMC yêu cầu setPins(CLK, CMD, D0) trước begin().
  SD_MMC.setPins(39, 38, 40);
  // Dùng chế độ 1-bit để tương thích rộng với cả QEMU (-drive if=sd) và ESP32-S3.
  if (!SD_MMC.begin("/sdcard", true)) {
    Serial.println("[storage] SD_MMC mount failed");
    return false;
  }
  Serial.printf("[storage] SD_MMC mounted: total=%llu MB, free=%llu MB\n",
                (unsigned long long)(SD_MMC.cardSize() / (1024 * 1024)),
                (unsigned long long)(storageFree() / (1024 * 1024)));
#elif defined(USE_SD_CARD)
  sdSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, sdSpi)) {
    Serial.printf("[storage] SD SPI mount failed (SCK=%d MISO=%d MOSI=%d CS=%d)\n",
                  SD_SCK, SD_MISO, SD_MOSI, SD_CS);
    return false;
  }
  Serial.printf("[storage] SD SPI mounted: total=%llu MB, free=%llu MB\n",
                (unsigned long long)(SD.cardSize() / (1024 * 1024)),
                (unsigned long long)(storageFree() / (1024 * 1024)));
#else
  if (!LittleFS.begin(true)) {
    Serial.println("[storage] LittleFS mount failed");
    return false;
  }
  Serial.printf("[storage] LittleFS mounted: total=%llu KB, free=%llu KB\n",
                (unsigned long long)(LittleFS.totalBytes() / 1024),
                (unsigned long long)(storageFree() / 1024));
#endif
  for (const char* dir : {"/media", "/tmp", "/events"}) if (!storage().exists(dir)) storage().mkdir(dir);
  // Tệp tải dở không được tin cậy sau khi khởi động lại: xóa và tải lại.
  std::vector<String> stale;
  File root = storage().open("/tmp");
  if (root) {
    for (File f = root.openNextFile(); f; f = root.openNextFile()) stale.push_back(String(f.path()));
    root.close();
  }
  for (auto& p : stale) storage().remove(p);
  return true;
}

uint64_t storageFree() {
#if defined(USE_SD_MMC)
  uint64_t total = SD_MMC.cardSize();
  uint64_t used = SD_MMC.usedBytes();
  return total > used ? (total - used) : 0;
#elif defined(USE_SD_CARD)
  uint64_t total = SD.cardSize();
  uint64_t used = SD.usedBytes();
  return total > used ? (total - used) : 0;
#else
  return LittleFS.totalBytes() - LittleFS.usedBytes();
#endif
}

static String baseNameOf(const String& path) {
  int slash = path.lastIndexOf('/');
  return slash >= 0 ? path.substring(slash + 1) : path;
}

bool storageEnsureSpace(uint64_t requiredBytes, const std::vector<String>& keepNames) {
  uint64_t freeNow = storageFree();
  if (freeNow >= requiredBytes) return true;

  Serial.printf("[storage] Low space: free=%llu B, need=%llu B -> cleaning...\n",
                (unsigned long long)freeNow, (unsigned long long)requiredBytes);

  // Bước 1: dọn các tệp tạm .part trong /tmp (giữ lại manual.bin nếu đang phát thủ công).
  std::vector<String> tmpDelete;
  File tmpDir = storage().open("/tmp");
  if (tmpDir) {
    for (File f = tmpDir.openNextFile(); f; f = tmpDir.openNextFile()) {
      String p = f.path();
      if (p != MANUAL_MEDIA_PATH) tmpDelete.push_back(p);
    }
    tmpDir.close();
  }
  uint64_t freed = 0;
  for (const String& p : tmpDelete) {
    if (storage().remove(p)) {
      Serial.printf("[storage] Removed temp: %s\n", p.c_str());
    }
  }
  freeNow = storageFree();
  if (freeNow >= requiredBytes) return true;

  // Bước 2: thu thập các tệp media không còn được tham chiếu trong /media.
  std::set<String> keep;
  keep.insert("demo.mjpeg");   // giữ lại video demo QEMU nếu có
  keep.insert("video1.mjpeg");
  keep.insert("video2.mjpeg");
  for (const String& name : keepNames) {
    if (!name.isEmpty()) keep.insert(baseNameOf(name));
  }

  struct Candidate {
    String path;
    size_t size;
    time_t lastWrite;
  };
  std::vector<Candidate> candidates;

  File mediaDir = storage().open("/media");
  if (mediaDir) {
    for (File f = mediaDir.openNextFile(); f; f = mediaDir.openNextFile()) {
      if (f.isDirectory()) continue;
      String p = f.path();
      String name = baseNameOf(p);
      if (keep.count(name)) continue;
      candidates.push_back({p, f.size(), f.getLastWrite()});
    }
    mediaDir.close();
  }

  // Ưu tiên xóa tệp cũ nhất trước (lastWrite tăng dần).
  std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
    if (a.lastWrite != b.lastWrite) return a.lastWrite < b.lastWrite;
    return a.size > b.size;
  });

  for (const Candidate& c : candidates) {
    if (storage().remove(c.path)) {
      freed += c.size;
      Serial.printf("[storage] Evicted media: %s (%u B)\n", c.path.c_str(), (unsigned)c.size);
      freeNow = storageFree();
      if (freeNow >= requiredBytes) break;
    }
  }

  Serial.printf("[storage] Cleanup done: freed~%llu B, free=%llu B\n",
                (unsigned long long)freed, (unsigned long long)freeNow);
  return freeNow >= requiredBytes;
}

bool atomicWrite(const String& path, const String& data) {
  String tmp = path + ".tmp";
  File f = storage().open(tmp, "w");
  if (!f) return false;
  size_t w = f.print(data);
  f.close();
  if (w != data.length()) { storage().remove(tmp); return false; }
  if (storage().rename(tmp, path)) return true;          // LittleFS thay thế nguyên tử
  storage().remove(path);                                  // FAT: không ghi đè được
  return storage().rename(tmp, path);
}
