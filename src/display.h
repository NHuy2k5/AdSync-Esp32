#pragma once
#include <Arduino.h>

void displayInit();
int displayWidth();
int displayHeight();
void displayFillBlack();
void displayDrawIdle(const char* line);

// Hiển thị một frame JPEG baseline (dùng cho cả ảnh tĩnh và từng frame của video MJPEG).
// Trên ST7735: giải mã bằng TJpg_Decoder và vẽ căn giữa.
// Trên QEMU: gửi thẳng frame JPEG đóng khung qua UART0 để qemu_viewer.py hiển thị mượt mà.
bool displayDrawJpegFrame(const uint8_t* data, size_t len, bool clearBg);

#ifdef QEMU_MODE
// Gửi ảnh JPEG trực tiếp theo luồng từ File (không nạp cả ảnh vào RAM — tránh tràn RAM nội 320 KB trên QEMU).
bool displayDrawJpegFile(const String& path, bool clearBg);
#endif
