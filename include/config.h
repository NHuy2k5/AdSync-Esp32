#pragma once
#include <Arduino.h>
#if __has_include("secrets.h")
#include "secrets.h"
#define HAS_SECRETS_H 1
#elif defined(QEMU_MODE)
#define HAS_SECRETS_H 0
#define WIFI_SSID    "qemu-offline"
#define WIFI_PASS    ""
#define BACKEND_URL  "http://127.0.0.1:8083"
#define MQTT_HOST    "127.0.0.1"
#define MQTT_PORT    1883
#define DEVICE_TOKEN "qemu-dummy-token-00000000000000000000000000"
#else
#include "secrets.h"
#define HAS_SECRETS_H 1
#endif

#define SOFTWARE_VERSION "esp32s3-st7735/0.2.0"

// Mặc định lưu trên LittleFS (flash).
// - Bật USE_SD_CARD (hoặc build env esp32s3_sd) để dùng thẻ SD qua SPI trên phần cứng thật.
// - Bật USE_SD_MMC (hoặc build env esp32s3_qemu_sd) để dùng thẻ SD ảo SDMMC trên QEMU.
// #define USE_SD_CARD
// #define USE_SD_MMC
#ifndef SD_SCK
#define SD_SCK  36
#endif
#ifndef SD_MISO
#define SD_MISO 37
#endif
#ifndef SD_MOSI
#define SD_MOSI 35
#endif
#ifndef SD_CS
#define SD_CS   38
#endif

#define MAX_COMMAND_BYTES   8192            // khớp ADSYNC_MQTT_MAX_SCHEDULE_PAYLOAD_BYTES
#define HEARTBEAT_MS        10000
#define ASSIGNMENT_POLL_MS  5000
#define CONFIG_RETRY_MS     4000
#define EVENT_BATCH         100
#define MAX_MEDIA_BYTES     (8 * 1024 * 1024)
#define STORAGE_LOW_WATER_BYTES (2 * 1024 * 1024)  // ngưỡng cảnh báo gần đầy: dọn media không còn dùng
#define STORAGE_CLEAN_MARGIN_BYTES (512 * 1024)    // dung lượng dự phòng khi tải tệp mới
#define MAX_FRAME_BYTES     (128 * 1024)    // kích thước tối đa một frame JPEG trong video MJPEG
#ifndef VIDEO_DEFAULT_FPS
#define VIDEO_DEFAULT_FPS   10              // tốc độ phát mặc định cho luồng MJPEG thô
#endif
#define MJPEG_READ_BUF_SIZE 4096            // bộ đệm đọc streaming MJPEG từ flash/SD
#define MANUAL_MEDIA_PATH   "/tmp/manual.bin"
#define SYNC_RETRY_FIRST_MS 3000
#define SYNC_RETRY_MAX_MS   60000

#ifndef QEMU_SERIAL_BAUD
#define QEMU_SERIAL_BAUD    921600
#endif

#ifndef DISPLAY_WIDTH
#define DISPLAY_WIDTH       160
#endif
#ifndef DISPLAY_HEIGHT
#define DISPLAY_HEIGHT      128
#endif
