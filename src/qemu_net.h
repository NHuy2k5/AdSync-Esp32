#pragma once
#include <Arduino.h>

#ifdef QEMU_MODE

// Khóa TX UART0 dùng chung giữa display.cpp (gói frame video) và qemu_net.cpp (đồng bộ giờ UTC).
void qemuTxLock();
void qemuTxUnlock();

// Chỉ giữ lại đồng bộ giờ UTC từ host qua UART0 (HTTP/MQTT/tải media chạy trực tiếp qua open_eth).
void qemuNetInit();
void qemuNetRequestTime();

#endif
