#pragma once
#include <Arduino.h>

String  uuidV4();
bool    isUuid(const String& v);                       // chữ thường, như Simulator
bool    isHex64(const String& v);
bool    parseInstant(const char* s, int64_t& ms, String* order = nullptr);  // ISO UTC có hậu tố Z
String  isoFromMs(int64_t ms);
int64_t nowMs();
bool    timeValid();
String  hexLower(const uint8_t* data, size_t len);
