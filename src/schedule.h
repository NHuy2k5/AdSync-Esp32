#pragma once
#include <Arduino.h>

void   scheduleRestore();                                   // nạp lịch đã lưu của lần gán hiện tại
String handleCommand(const String& body, String& commandId);  // trả ACK JSON, rỗng nếu không cần ACK
