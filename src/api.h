#pragma once
#include <Arduino.h>

enum class ApiStatus { Ok, NotReady, Unauthorized, Error };
enum class HttpDl    { Ok, Failed, TooLarge, NoSpace, WriteError };

struct MqttConfig { String deviceId, username, password; };
struct PostResult { int status = 0; int inserted = 0; int duplicates = 0; };

ApiStatus  fetchMqttConfig(MqttConfig& out);                      // GET /api/v1/device/mqtt-config
ApiStatus  fetchAssignment(int& version, bool& assigned);          // GET /api/v1/device/assignment
PostResult postPlaybackEvents(const String& deviceId, const String& body);
HttpDl     httpDownload(const String& url, const String& path);    // ghi thẳng ra tệp
