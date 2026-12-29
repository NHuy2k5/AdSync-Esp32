#include "player.h"
#include "display.h"
#include "outbox.h"
#include "state.h"
#include "storage.h"
#include "util.h"
#include <esp_heap_caps.h>
#include <functional>

static String slotPath(const Slot& slot) {
  if (!slot.filePath.isEmpty()) return slot.filePath;
  return "/media/" + slot.checksum.substring(0, 24);
}

static uint8_t* allocBuf(size_t size) {
  uint8_t* buf = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
  if (!buf) buf = (uint8_t*)malloc(size);
  return buf;
}

// Đọc JPEG tĩnh đã xác minh từ bộ nhớ và hiển thị lên màn hình (ST7735 hoặc QEMU viewer).
static bool drawJpeg(const Slot& slot) {
#ifdef QEMU_MODE
  // Trên QEMU (không có PSRAM), stream thẳng tệp ảnh ra viewer để hỗ trợ ảnh > 320 KB.
  return displayDrawJpegFile(slotPath(slot), true);
#else
  File f = storage().open(slotPath(slot), "r");
  if (!f) return false;
  size_t n = f.size();
  if (n == 0 || n > MAX_MEDIA_BYTES) { f.close(); return false; }
  uint8_t* buf = allocBuf(n);
  if (!buf) { f.close(); return false; }
  size_t got = f.read(buf, n);
  f.close();
  bool ok = (got == n) && displayDrawJpegFrame(buf, n, true);
  free(buf);
  return ok;
#endif
}

// Bộ đọc streaming từng frame JPEG (SOI 0xFFD8 -> EOI 0xFFD9) từ tệp MJPEG.
// Không nạp toàn bộ video vào RAM, chỉ giữ 1 bộ đệm đọc 4KB + 1 bộ đệm frame.
struct MjpegReader {
  File file;
  uint8_t* ioBuf = nullptr;
  size_t ioLen = 0;
  size_t ioPos = 0;

  bool open(const String& path) {
    file = storage().open(path, "r");
    if (!file) return false;
    ioBuf = allocBuf(MJPEG_READ_BUF_SIZE);
    if (!ioBuf) { file.close(); return false; }
    ioLen = ioPos = 0;
    return true;
  }

  void close() {
    if (file) file.close();
    free(ioBuf);
    ioBuf = nullptr;
    ioLen = ioPos = 0;
  }

  int readByte() {
    if (ioPos >= ioLen) {
      if (!file.available()) return -1;
      int n = file.read(ioBuf, MJPEG_READ_BUF_SIZE);
      if (n <= 0) return -1;
      ioLen = (size_t)n;
      ioPos = 0;
    }
    return ioBuf[ioPos++];
  }

  // Tìm frame kế tiếp và ghi vào out (tối đa maxOut byte).
  // Trả về: >0 = kích thước frame, 0 = EOF, -1 = lỗi frame quá lớn hoặc hỏng.
  int nextFrame(uint8_t* out, size_t maxOut) {
    int prev = -1, cur = -1;
    // Tìm SOI: 0xFF 0xD8
    while ((cur = readByte()) >= 0) {
      if (prev == 0xFF && cur == 0xD8) break;
      prev = cur;
    }
    if (cur < 0) return 0;   // EOF

    size_t len = 0;
    if (maxOut < 2) return -1;
    out[len++] = 0xFF;
    out[len++] = 0xD8;
    prev = 0xD8;

    // Đọc đến EOI: 0xFF 0xD9
    while ((cur = readByte()) >= 0) {
      if (len >= maxOut) return -1;
      out[len++] = (uint8_t)cur;
      if (prev == 0xFF && cur == 0xD9) {
        return (int)len;
      }
      prev = cur;
    }
    return 0;  // EOF giữa chừng frame cuối
  }
};

enum class VideoResult { Completed, Interrupted, Failed };

static VideoResult playMjpeg(const Slot& slot, int skipFrames, std::function<bool()> shouldStop, bool clearFirst = true) {
  MjpegReader reader;
  if (!reader.open(slotPath(slot))) return VideoResult::Failed;

  uint8_t* frameBuf = allocBuf(MAX_FRAME_BYTES);
  if (!frameBuf) { reader.close(); return VideoResult::Failed; }

  const uint32_t frameIntervalMs = max<uint32_t>(1, 1000 / VIDEO_DEFAULT_FPS);
  int framesShown = 0;
  int skipped = 0;
  bool firstFrame = clearFirst;
  VideoResult res = VideoResult::Completed;

  Serial.printf("[video] Start MJPEG %s (skip=%d, fps=%d)\n",
                slotPath(slot).c_str(), skipFrames, VIDEO_DEFAULT_FPS);

  while (true) {
    if (shouldStop()) {
      res = VideoResult::Interrupted;
      break;
    }

    uint32_t frameStart = millis();
    int len = reader.nextFrame(frameBuf, MAX_FRAME_BYTES);
    if (len == 0) {
      // Hết tệp video: lặp lại từ đầu nếu slot.loop = true (chế độ demo QEMU).
      if (slot.loop && framesShown > 0) {
        Serial.printf("[video] Loop MJPEG (shown=%d)\n", framesShown);
        reader.file.seek(0);
        reader.ioLen = 0;
        reader.ioPos = 0;
        skipped = 0;
        skipFrames = 0;
        firstFrame = true;
        continue;
      }
      if (framesShown == 0 && skipped == 0) res = VideoResult::Failed;
      else res = VideoResult::Completed;
      break;
    }
    if (len < 0) {
      Serial.println("[video] Invalid or oversized MJPEG frame");
      res = VideoResult::Failed;
      break;
    }

    if (skipped < skipFrames) {
      skipped++;
      // Nhường CPU định kỳ khi tua nhanh qua nhiều frame.
      if ((skipped & 7) == 0) vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }

    if (!displayDrawJpegFrame(frameBuf, (size_t)len, firstFrame)) {
      Serial.println("[video] Failed to decode JPEG frame");
      res = VideoResult::Failed;
      break;
    }
    firstFrame = false;
    framesShown++;

    // Canh tốc độ phát theo VIDEO_DEFAULT_FPS
    uint32_t elapsed = millis() - frameStart;
    if (elapsed < frameIntervalMs) {
      uint32_t waitMs = frameIntervalMs - elapsed;
      while (waitMs > 0) {
        if (shouldStop()) {
          res = VideoResult::Interrupted;
          break;
        }
        uint32_t step = min<uint32_t>(waitMs, 20);
        vTaskDelay(pdMS_TO_TICKS(step));
        waitMs -= step;
      }
      if (res == VideoResult::Interrupted) break;
    } else {
      vTaskDelay(pdMS_TO_TICKS(1));
    }
  }

  Serial.printf("[video] End MJPEG: shown=%d, skipped=%d, result=%d\n",
                framesShown, skipped, (int)res);
  free(frameBuf);
  reader.close();
  return res;
}

void playerTask(void*) {
  std::vector<Slot> slots;
  uint32_t seenGeneration = ~0u;
  bool playing = false;
  Slot current;
  PlayEvent event;
  String failedEntry;                         // mục lịch đã lỗi: không thử lại liên tục trong cùng khung giờ
  const char* idleText = nullptr;
  size_t demoIdx = 0;
  bool demoStarted = false;

  auto finish = [&](const char* result) {
    outboxFinish(event, nowMs(), result);
    g_playingEvent[0] = 0;
    playing = false;
    idleText = nullptr;                       // buộc vẽ lại màn hình chờ
  };
  auto setIdle = [&](const char* text) {
    if (idleText != text) { idleText = text; displayDrawIdle(text); }
  };

  auto interruptReason = [&](int64_t now) -> const char* {
    if (current.isManual) {
      return current.mediaType == "IMAGE" ? "COMPLETED" : "INTERRUPTED";
    }
    return now < current.endAt ? "INTERRUPTED" : "COMPLETED";
  };

  for (;;) {
    // Phát liền mạch danh sách demo offline (video1 -> video2 -> ...) không chèn delay hay xóa màn hình giữa 2 tệp.
    if (!g_manualPending && g_active.empty() && !g_demoPlaylist.empty() && g_dev.assigned) {
      Slot nextDemo;
      size_t curIdx = 0;
      size_t totalDemo = 0;
      xSemaphoreTake(g_lock, portMAX_DELAY);
      totalDemo = g_demoPlaylist.size();
      if (totalDemo > 0) {
        curIdx = demoIdx % totalDemo;
        nextDemo = g_demoPlaylist[curIdx];
        demoIdx = (curIdx + 1) % totalDemo;
      }
      xSemaphoreGive(g_lock);

      if (totalDemo > 0) {
        int64_t now = timeValid() ? nowMs() : (int64_t)millis();
        current = nextDemo;
        event = PlayEvent{uuidV4(), current.mediaId, current.campaignId, current.entryId, g_dev.assignmentVersion, now};
        strlcpy(g_playingEvent, event.eventId.c_str(), sizeof g_playingEvent);
        outboxStart(event);
        playing = true;
        idleText = nullptr;

        Serial.printf("[playlist] Seamless switch -> [%d/%d] %s\n",
                      (int)(curIdx + 1), (int)totalDemo, current.filePath.c_str());

        const uint32_t startGen = g_generation;
        auto shouldStop = [&]() -> bool {
          if (!g_dev.assigned) return true;
          if (startGen != g_generation) return true;
          bool newManual = false;
          xSemaphoreTake(g_lock, portMAX_DELAY);
          newManual = g_manualPending;
          xSemaphoreGive(g_lock);
          return newManual;
        };
        VideoResult vr = playMjpeg(current, 0, shouldStop, !demoStarted);
        demoStarted = true;
        if (vr == VideoResult::Completed) finish("COMPLETED");
        else if (vr == VideoResult::Failed) finish("FAILED");
        else finish("INTERRUPTED");
        continue;   // chuyển ngay sang video kế tiếp, không chờ 100ms
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
    if (!g_dev.assigned) {
      if (playing) finish("INTERRUPTED");
      setIdle("Waiting assignment");
      continue;
    }

    // Kiểm tra lệnh PLAY thủ công (ưu tiên chạy ngay như Simulator)
    bool hasManual = false;
    Slot manualSlot;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    if (g_manualPending) {
      manualSlot = g_manualSlot;
      g_manualPending = false;
      hasManual = true;
    }
    xSemaphoreGive(g_lock);

    if (hasManual) {
      int64_t now = timeValid() ? nowMs() : (int64_t)millis();
      if (playing) finish(interruptReason(now));
      current = manualSlot;
      event = PlayEvent{uuidV4(), current.mediaId, current.campaignId, current.entryId, g_dev.assignmentVersion, now};
      strlcpy(g_playingEvent, event.eventId.c_str(), sizeof g_playingEvent);
      outboxStart(event);
      playing = true;
      idleText = nullptr;

      if (current.mediaType == "VIDEO") {
        // Ghi lại thế hệ lịch hiện tại để chỉ ngắt khi có lịch MỚI thực sự đến trong lúc phát.
        const uint32_t startGen = g_generation;
        auto shouldStop = [&]() -> bool {
          if (!g_dev.assigned) return true;
          if (startGen != g_generation) return true;
          bool newManual = false;
          xSemaphoreTake(g_lock, portMAX_DELAY);
          newManual = g_manualPending;
          xSemaphoreGive(g_lock);
          return newManual;
        };
        VideoResult vr = playMjpeg(current, 0, shouldStop);
        if (vr == VideoResult::Completed) finish("COMPLETED");
        else if (vr == VideoResult::Failed) finish("FAILED");
        else finish("INTERRUPTED");
      } else {
        if (!drawJpeg(current)) {
          Serial.println("Cannot display manual media");
          finish("FAILED");
        }
      }
      continue;
    }

    // Phát theo lịch cần đồng hồ hợp lệ
    if (!timeValid()) {
      if (!playing) setIdle("Waiting clock");
      continue;
    }
    int64_t now = nowMs();

    if (seenGeneration != g_generation) {     // lịch mới: dừng lượt đang phát như Simulator
      xSemaphoreTake(g_lock, portMAX_DELAY);
      slots = g_active;
      seenGeneration = g_generation;
      xSemaphoreGive(g_lock);
      if (playing) finish(interruptReason(now));
      failedEntry = "";
    }

    if (playing && !current.isManual && now >= current.endAt) finish("COMPLETED");

    // Nếu đang phát ảnh thủ công, vẫn nhường chỗ khi đến khung giờ lịch mới (giống Simulator)
    if (playing && current.isManual) {
      const Slot* dueManualCheck = nullptr;
      for (const Slot& s : slots) if (s.endAt > now) { if (s.startAt <= now) dueManualCheck = &s; break; }
      if (dueManualCheck && dueManualCheck->entryId != failedEntry) {
        finish(interruptReason(now));
      } else {
        continue;
      }
    } else if (playing) {
      continue;
    }

    const Slot* due = nullptr;                // khung giờ: bắt đầu tính, kết thúc không tính
    for (const Slot& s : slots) if (s.endAt > now) { if (s.startAt <= now) due = &s; break; }
    if (!due) { setIdle("Waiting schedule"); continue; }
    if (due->entryId == failedEntry) continue;

    current = *due;
    current.isManual = false;
    event = PlayEvent{uuidV4(), current.mediaId, current.campaignId, current.entryId, g_dev.assignmentVersion, now};
    strlcpy(g_playingEvent, event.eventId.c_str(), sizeof g_playingEvent);
    outboxStart(event);                       // ghi trước khi phát để còn dấu vết nếu mất điện
    playing = true;
    idleText = nullptr;

    if (current.mediaType == "VIDEO") {
      // Tua tới vị trí hiện tại trong khung giờ, giống Simulator: currentTime = max(0, (now - startAt) / 1000)
      int64_t elapsedMs = max<int64_t>(0, now - current.startAt);
      int skipFrames = (int)((elapsedMs * VIDEO_DEFAULT_FPS) / 1000);
      auto shouldStop = [&]() -> bool {
        if (!g_dev.assigned) return true;
        if (seenGeneration != g_generation) return true;
        if (timeValid() && nowMs() >= current.endAt) return true;
        bool newManual = false;
        xSemaphoreTake(g_lock, portMAX_DELAY);
        newManual = g_manualPending;
        xSemaphoreGive(g_lock);
        return newManual;
      };
      VideoResult vr = playMjpeg(current, skipFrames, shouldStop);
      if (vr == VideoResult::Completed) {
        failedEntry = current.entryId;        // đã phát hết video trong khung giờ này, không phát lặp lại
        finish("COMPLETED");
      } else if (vr == VideoResult::Failed) {
        Serial.println("Cannot play cached video");
        failedEntry = current.entryId;
        finish("FAILED");
      } else {
        int64_t t = nowMs();
        finish(t < current.endAt ? "INTERRUPTED" : "COMPLETED");
      }
    } else {
      if (!drawJpeg(current)) {
        Serial.println("Cannot display cached media");
        failedEntry = current.entryId;
        finish("FAILED");
      }
    }
  }
}
