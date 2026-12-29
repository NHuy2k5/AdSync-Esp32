#pragma once
#include <Arduino.h>
#include <vector>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "config.h"

struct Slot {
  String entryId, mediaId, campaignId, mediaType, checksum, downloadUrl;
  String filePath;          // nếu rỗng thì dùng "/media/" + checksum.substring(0, 24)
  bool isManual = false;    // true nếu là lệnh PLAY thủ công (không phải từ lịch)
  bool loop = false;        // true để lặp vô hạn (dùng cho demo offline trên QEMU)
  int64_t startAt = 0, endAt = 0;
};

struct DeviceState {
  String deviceId;
  int assignmentVersion = 0;
  bool assigned = false;
  bool known = false;      // đã đọc assignment từ Backend ít nhất một lần
};

extern DeviceState g_dev;
extern std::vector<Slot> g_active;        // lịch đang hoạt động (không chứa downloadUrl)
extern volatile uint32_t g_generation;    // tăng mỗi khi thay lịch
extern bool g_manualPending;              // true khi có lệnh PLAY thủ công mới chờ playerTask nhận
extern Slot g_manualSlot;                 // media của lệnh PLAY thủ công
extern std::vector<Slot> g_demoPlaylist;  // danh sách phát lặp liền mạch cho demo offline (QEMU)
extern SemaphoreHandle_t g_lock;          // bảo vệ g_active, g_manual* và g_demoPlaylist
extern const char* volatile g_status;
extern char g_playingEvent[40];           // eventId đang phát, outbox bỏ qua tệp này

void setStatus(const char* text);
void saveState();
bool refreshAssignment();                 // false nếu offline; tự khởi động lại nếu việc gán đổi
