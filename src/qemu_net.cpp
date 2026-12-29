#ifdef QEMU_MODE

#include "qemu_net.h"
#include <ArduinoJson.h>
#include <sys/time.h>

namespace {
// Giao thức gói đồng bộ giờ QEMU <-> tools/qemu_viewer.py trên UART0:
//   [0..3]  Magic: 0xAA 0x55 0x4E 0x54 ("NT")
//   [4]     Type (uint8)
//   [5..8]  Payload length (uint32 LE)
//   [9..]   Payload bytes
static const uint8_t kNetMagic[4] = {0xAA, 0x55, 0x4E, 0x54};

enum MsgType : uint8_t {
  MSG_TIME_REQ  = 0x01,
  MSG_TIME_RESP = 0x81,
};

static SemaphoreHandle_t s_txLock = nullptr;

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
  if (len > 0 && payload) Serial.write(payload, len);
  qemuTxUnlock();
}

void readExact(uint8_t* dst, size_t n) {
  size_t got = 0;
  while (got < n) {
    int avail = Serial.available();
    if (avail > 0) {
      int r = Serial.readBytes(dst + got, min((size_t)avail, n - got));
      if (r > 0) got += (size_t)r;
    } else {
      vTaskDelay(pdMS_TO_TICKS(1));
    }
  }
}

void handlePacket(uint8_t type, uint8_t* payload, uint32_t len) {
  if (type != MSG_TIME_RESP) return;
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
}

void rxTask(void*) {
  uint8_t match = 0;
  for (;;) {
    int c = Serial.read();
    if (c < 0) {
      vTaskDelay(pdMS_TO_TICKS(2));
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
      if (len > 1024) continue;
      uint8_t* buf = len > 0 ? (uint8_t*)malloc(len) : nullptr;
      if (len > 0 && !buf) continue;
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
  xTaskCreatePinnedToCore(rxTask, "qemu_time", 4096, nullptr, 2, nullptr, 0);
}

void qemuNetRequestTime() {
  sendPacket(MSG_TIME_REQ, nullptr, 0);
}

#endif
