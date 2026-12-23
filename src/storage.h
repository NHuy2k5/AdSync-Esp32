#pragma once
#include <Arduino.h>
#include <FS.h>
#include <vector>

bool      storageBegin();                       // mount, tạo /media /tmp /events, dọn /tmp
fs::FS&   storage();
uint64_t  storageFree();
// Dọn tệp tạm (/tmp) và media không còn tham chiếu (/media) cho đến khi còn đủ requiredBytes.
// keepNames: danh sách tên tệp trong /media cần giữ lại (không bao gồm tiền tố "/media/").
// Không bao giờ xóa /events/*, /schedule*.json, /state.json hay demo.mjpeg.
bool      storageEnsureSpace(uint64_t requiredBytes, const std::vector<String>& keepNames = {});
bool      atomicWrite(const String& path, const String& data);   // ghi .tmp rồi rename
