#pragma once
#include <Arduino.h>

struct PlayEvent {
  String eventId, mediaId, campaignId, entryId;
  int assignmentVersion = 0;
  int64_t startedAt = 0;
};

void outboxStart(const PlayEvent& e);                                   // ghi tệp ngay khi bắt đầu phát
void outboxFinish(const PlayEvent& e, int64_t endedAtMs, const char* result);
void outboxSyncTick();                                                  // gửi lô ≤ 100 sự kiện, thử lại có backoff
void outboxUnblock();                                                   // gọi khi kết nối lại bằng token hợp lệ
