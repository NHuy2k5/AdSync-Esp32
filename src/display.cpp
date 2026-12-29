#include "display.h"
#include "config.h"
#include <TJpg_Decoder.h>

#ifndef QEMU_MODE
#include <TFT_eSPI.h>

static TFT_eSPI s_tft;

static bool tftOutput(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (y >= s_tft.height()) return false;
  s_tft.pushImage(x, y, w, h, bitmap);
  return true;
}

void displayInit() {
  s_tft.init();
  s_tft.setRotation(1);                       // 160x128 ngang
  s_tft.fillScreen(TFT_BLACK);
  TJpgDec.setSwapBytes(true);
  TJpgDec.setCallback(tftOutput);
}

int displayWidth() { return s_tft.width(); }
int displayHeight() { return s_tft.height(); }

void displayFillBlack() {
  s_tft.fillScreen(TFT_BLACK);
}

void displayDrawIdle(const char* line) {
  s_tft.fillScreen(TFT_BLACK);
  s_tft.setTextColor(TFT_WHITE, TFT_BLACK);
  s_tft.setTextDatum(MC_DATUM);
  s_tft.drawString("AdSync", s_tft.width() / 2, s_tft.height() / 2 - 12, 2);
  s_tft.drawString(line, s_tft.width() / 2, s_tft.height() / 2 + 8, 2);
}

bool displayDrawJpegFrame(const uint8_t* data, size_t len, bool clearBg) {
  if (!data || len == 0) return false;
  uint16_t w = 0, h = 0;
  if (TJpgDec.getJpgSize(&w, &h, data, len) != JDR_OK || w == 0 || h == 0) {
    return false;
  }
  uint8_t scale = 1;
  while (scale < 8 && (w / scale > s_tft.width() || h / scale > s_tft.height())) scale *= 2;
  TJpgDec.setJpgScale(scale);
  int x = max(0, (s_tft.width() - (int)(w / scale)) / 2);
  int y = max(0, (s_tft.height() - (int)(h / scale)) / 2);
  if (clearBg) s_tft.fillScreen(TFT_BLACK);
  return TJpgDec.drawJpg(x, y, data, len) == JDR_OK;
}

#else  // QEMU_MODE: xuất frame đóng khung qua UART0 cho tools/qemu_viewer.py
#include "qemu_net.h"
#include "storage.h"

// Giao thức frame:
//   [0..3]  Magic: 0xAA 0x55 0x46 0x52 ("FR")
//   [4..5]  Width (uint16 LE)
//   [6..7]  Height (uint16 LE)
//   [8]     Format: 2 = JPEG bytes, 3 = IDLE text (UTF-8)
//   [9..12] Payload length (uint32 LE)
//   [13..]  Payload bytes
static const uint8_t kFrameMagic[4] = {0xAA, 0x55, 0x46, 0x52};

static bool qemuNoopOutput(int16_t, int16_t, uint16_t, uint16_t, uint16_t*) {
  return true;
}

static void writeU16LE(uint16_t v) {
  uint8_t b[2] = {(uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF)};
  Serial.write(b, 2);
}

static void writeU32LE(uint32_t v) {
  uint8_t b[4] = {
      (uint8_t)(v & 0xFF),
      (uint8_t)((v >> 8) & 0xFF),
      (uint8_t)((v >> 16) & 0xFF),
      (uint8_t)((v >> 24) & 0xFF),
  };
  Serial.write(b, 4);
}

static void sendPacket(uint8_t format, const uint8_t* payload, uint32_t len) {
  qemuTxLock();
  Serial.write(kFrameMagic, sizeof(kFrameMagic));
  writeU16LE(DISPLAY_WIDTH);
  writeU16LE(DISPLAY_HEIGHT);
  Serial.write(&format, 1);
  writeU32LE(len);
  if (len > 0 && payload) {
    // Gửi theo từng khối để tránh nghẽn bộ đệm TX của UART.
    const size_t chunk = 2048;
    size_t sent = 0;
    while (sent < len) {
      size_t n = min(chunk, (size_t)(len - sent));
      Serial.write(payload + sent, n);
      sent += n;
    }
  }
  qemuTxUnlock();
}

void displayInit() {
  TJpgDec.setSwapBytes(true);
  TJpgDec.setCallback(qemuNoopOutput);
  Serial.printf("[display] QEMU virtual display %dx%d ready\n", DISPLAY_WIDTH, DISPLAY_HEIGHT);
}

int displayWidth() { return DISPLAY_WIDTH; }
int displayHeight() { return DISPLAY_HEIGHT; }

void displayFillBlack() {
  const char* msg = "";
  sendPacket(3, (const uint8_t*)msg, 0);
}

void displayDrawIdle(const char* line) {
  const char* s = line ? line : "";
  uint32_t len = (uint32_t)strlen(s);
  Serial.printf("[display] IDLE: %s\n", s);
  sendPacket(3, (const uint8_t*)s, len);
}

bool displayDrawJpegFrame(const uint8_t* data, size_t len, bool) {
  if (!data || len == 0) return false;
  uint16_t w = 0, h = 0;
  if (TJpgDec.getJpgSize(&w, &h, data, len) != JDR_OK || w == 0 || h == 0) {
    return false;
  }
  sendPacket(2, data, (uint32_t)len);
  return true;
}

bool displayDrawJpegFile(const String& path, bool) {
  File f = storage().open(path, "r");
  if (!f) return false;
  size_t total = f.size();
  if (total < 4 || total > MAX_MEDIA_BYTES) {
    f.close();
    return false;
  }
  uint8_t magic[3] = {0, 0, 0};
  if (f.read(magic, 3) != 3 || magic[0] != 0xFF || magic[1] != 0xD8 || magic[2] != 0xFF) {
    f.close();
    return false;
  }
  f.seek(0);

  // Stream từng khối 2 KB thẳng ra UART0, chỉ tốn bộ đệm tĩnh nhỏ trên stack (không cần PSRAM).
  uint8_t buf[2048];
  uint8_t format = 2;
  qemuTxLock();
  Serial.write(kFrameMagic, sizeof(kFrameMagic));
  writeU16LE(DISPLAY_WIDTH);
  writeU16LE(DISPLAY_HEIGHT);
  Serial.write(&format, 1);
  writeU32LE((uint32_t)total);
  size_t sent = 0;
  while (sent < total) {
    size_t toRead = min(sizeof(buf), total - sent);
    int n = f.read(buf, toRead);
    if (n <= 0) break;
    Serial.write(buf, (size_t)n);
    sent += (size_t)n;
  }
  qemuTxUnlock();
  f.close();
  Serial.printf("[display] Streamed JPEG %s (%u/%u B)\n", path.c_str(), (unsigned)sent, (unsigned)total);
  return sent == total;
}

#endif
