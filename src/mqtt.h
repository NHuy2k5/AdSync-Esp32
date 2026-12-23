#pragma once
#include <Arduino.h>

void    mqttInit();                                                    // tạo hàng đợi lệnh (gọi trước khi tạo task)
void    mqttStart(const String& deviceId, const String& user, const String& pass);
bool    mqttReady();                                                   // đã subscribe QoS 1 xong
void    mqttSendAck(const String& commandId, const String& ackJson);  // QoS 1, retain=false; lưu lại nếu chưa gửi được
void    mqttTick();                                                    // heartbeat + gửi lại ACK còn tồn
String* mqttNextCommand(TickType_t wait);                              // lấy lệnh (người nhận phải delete)
