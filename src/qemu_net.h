#pragma once
#include <Arduino.h>
#include "api.h"

#ifdef QEMU_MODE

// Khóa TX UART0 dùng chung giữa display.cpp (gói frame video) và qemu_net.cpp (gói mạng).
void qemuTxLock();
void qemuTxUnlock();

void qemuNetInit();
bool qemuNetOnline();                         // true khi bridge phía host đã phản hồi ít nhất 1 lần
void qemuNetRequestTime();                    // gửi TIME_REQ để đồng bộ giờ UTC từ máy host

// HTTP API qua host bridge (thay cho WiFi + HTTPClient khi chạy trên QEMU).
bool qemuHttpRequest(const String& method, const String& url, bool auth,
                     const String& contentType, const String& body,
                     int& outStatus, String& outBody, uint32_t timeoutMs = 10000);
HttpDl qemuHttpDownload(const String& url, const String& path, uint32_t timeoutMs = 30000);

// MQTT qua host bridge (thay cho esp-mqtt TCP khi chạy trên QEMU).
void qemuMqttSetCallbacks(void (*onState)(bool connected), void (*onCommand)(const String& body));
bool qemuMqttStart(const String& host, int port, const String& deviceId,
                   const String& user, const String& pass);
bool qemuMqttPublish(const String& topic, const String& body);

#endif
