#pragma once
// Sao chép thành include/secrets.h và điền giá trị. KHÔNG commit secrets.h.
#define WIFI_SSID      "ten-wifi"
#define WIFI_PASS      "mat-khau-wifi"
// Địa chỉ Backend (không có dấu / ở cuối), ví dụ máy chủ trong LAN.
#define BACKEND_URL    "http://192.168.1.10:8083"
// Địa chỉ broker MQTT (cổng TCP, KHÔNG phải WebSocket 9002).
#define MQTT_HOST      "192.168.1.10"
#define MQTT_PORT      1883
// Token thiết bị do ADMIN cấp một lần (43 ký tự Base64URL).
#define DEVICE_TOKEN   "dan-token-thiet-bi-vao-day"
