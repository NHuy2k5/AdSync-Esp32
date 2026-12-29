# AdSync ESP32-S3 + ST7735 (Arduino / PlatformIO)

Thiết bị phát quảng cáo tương thích giao thức Backend AdSync và hành vi của Simulator:
`mqtt-config` → `assignment` → MQTT (heartbeat, `PUBLISH_SCHEDULE`, `PLAY`, ACK) → tải media qua HTTP → kiểm tra SHA-256 → phát ảnh **JPEG** & video **MJPEG** offline → tự dọn tệp cũ khi gần đầy → đồng bộ `playback-events`.

## 1. Các môi trường PlatformIO

| Môi trường (`-e`) | Đích chạy | Hiển thị | Lưu trữ |
|---|---|---|---|
| `esp32s3` | Phần cứng thật ESP32-S3 | ST7735 (`TFT_eSPI`, 160×128) | **LittleFS** (flash) |
| `esp32s3_sd` | Phần cứng thật ESP32-S3 | ST7735 (`TFT_eSPI`, 160×128) | **Thẻ SD qua SPI** (`USE_SD_CARD`) |
| `esp32s3_qemu` | Giả lập **QEMU** | Cửa sổ `tools/qemu_viewer.py` qua UART0 | **LittleFS** (flash ảo 16 MB) |
| `esp32s3_qemu_sd` | Giả lập **QEMU** | Cửa sổ `tools/qemu_viewer.py` qua UART0 | **Thẻ SD ảo SDMMC** (`USE_SD_MMC`, lũy thừa 2: `128 MB` / `2048 MB`) |
| `esp32s3_qemu_sd_net` | Giả lập **QEMU** (`-nic user,model=open_eth`, `-m 8M`) | Cửa sổ `tools/qemu_viewer.py` (resize giữ tỉ lệ) | **Thẻ SD ảo SDMMC** + **8 MB PSRAM (`qio_qspi`)** + **Ethernet ảo `open_eth`** |

## 2. Cấu trúc mã nguồn

| Tệp | Vai trò | Tương ứng Simulator |
|---|---|---|
| `src/main.cpp` | Khởi động, 4 task, trạng thái bền, tự phát `/media/demo.mjpeg` ở `QEMU_MODE` | `player.js` (phiên) |
| `src/api.cpp` | `mqtt-config`, `assignment`, `playback-events`, tải tệp HTTP | `mqtt-configuration.js` |
| `src/mqtt.cpp` | `esp-mqtt` TCP, QoS 1, heartbeat 10 s, ACK, hàng đợi lệnh | `DeviceClient` |
| `src/schedule.cpp` | Kiểm tra lệnh (`PUBLISH_SCHEDULE`, `PLAY`), tải + SHA-256, manifest, receipts chống trùng | `schedule-cache.js` |
| `src/outbox.cpp` | Mỗi sự kiện một tệp trong `/events`, lô ≤ 100, backoff 3→60 s | `playback-events.js` |
| `src/player.cpp` | Phát ảnh JPEG & video MJPEG streaming, tua theo `startAt`, lệnh `PLAY` thủ công | `schedule-playback.js` |
| `src/display.cpp` | Trừu tượng màn hình: ST7735 (`TFT_eSPI`) hoặc khung UART0 cho QEMU (hỗ trợ `displayDrawJpegFile()` streaming 2 KB) | — |
| `src/openeth_mac.c` | Driver OpenCores Ethernet (`open_eth`, MMIO `0x600CD000` / `0x600CD400`) cho `esp32s3_qemu_sd_net` | — |
| `src/qemu_net.cpp` | Chỉ giữ đồng bộ giờ UTC từ host (`MSG_TIME_REQ`/`RESP`) và khóa TX `qemuTxLock()` (đã bỏ cầu nối mạng UART0) | — |
| `src/storage.cpp` | Trừu tượng lưu trữ (`LittleFS` / `SD` SPI / `SD_MMC` 1-bit `setPins(39, 38, 40)`), tự dọn tệp cũ khi gần đầy | — |
| `tools/convert_to_mjpeg.py` | Chuyển video MP4 (H.264) sang MJPEG baseline 160×128 bằng `ffmpeg` | — |
| `tools/make_sdcard.py` | Tạo ảnh đĩa thẻ SD ảo FAT32 (`sdcard.img`, kích thước phải là lũy thừa của 2) cho QEMU | — |
| `tools/qemu_viewer.py` | Hiển thị ảnh/video trực tiếp từ UART0 (resize/phóng to giữ tỉ lệ không dãn), FPS & log + `NetBridge` | — |

## 3. Hỗ trợ video, lệnh & tự dọn bộ nhớ

- Hỗ trợ **ảnh JPEG baseline** (`IMAGE`) và **video MJPEG** (`VIDEO`, luồng frame JPEG `FF D8 ... FF D9`).
- Hỗ trợ cả **`PUBLISH_SCHEDULE`** (phát theo khung giờ từ cache, tự tua frame tới `max(0, (now - startAt) / 1000)`) và **`PLAY`** (phát thủ công ngay, ngắt nội dung hiện tại và tự nhường lại khi đến khung giờ lịch kế tiếp).
- Video hết tệp (EOF) hoặc hết khung giờ lịch sẽ ghi sự kiện `COMPLETED`; bị ngắt bởi lịch mới / `PLAY` mới / thu hồi thiết bị sẽ ghi `INTERRUPTED`; lỗi đọc/giải mã sẽ ghi `FAILED`.
- Âm thanh (`AUDIO`) bị từ chối (`INVALID_MEDIA` với `PLAY`, `UNSUPPORTED_MEDIA` với `PUBLISH_SCHEDULE`), tương tự Simulator.
- **Tự dọn dung lượng (`storageEnsureSpace`)**: khi dung lượng trống xuống dưới `STORAGE_LOW_WATER_BYTES` (`2 MB`), thiết bị tự xóa tệp tạm trong `/tmp` (trừ `MANUAL_MEDIA_PATH`) và xóa dần tệp cũ nhất trong `/media` **không còn được tham chiếu** (dựa vào `getLastWrite()`). Không bao giờ xóa tệp thuộc lịch hiện tại/lịch mới, `demo.mjpeg`, `/events/*`, `/schedule*.json` hay `/state.json`.

### Chuyển đổi video MP4 sang MJPEG
ESP32-S3 không giải mã H.264 mượt bằng phần mềm nên cần chuyển sang MJPEG trước khi nạp/tải lên:
```bash
python tools/convert_to_mjpeg.py input.mp4 data/media/demo.mjpeg --width 160 --height 128 --fps 10 --quality 8
```
Script sẽ in kích thước tệp và mã **SHA-256** để dùng khi tạo media trên Backend hoặc chép vào thẻ SD / LittleFS.

---

## 4. Hướng dẫn cho PHẦN CỨNG THẬT (ESP32-S3 + ST7735)

### 4.1. Chuẩn bị Backend
1. ADMIN tạo thiết bị, gán cho một USER, đợi `mqttProvisioningStatus = PROVISIONED`.
2. ADMIN gọi `POST /api/v1/devices/{deviceId}/api-token`, chép `token` (chỉ hiện một lần).
3. Broker mặc định chỉ nghe `127.0.0.1`. Đặt `MQTT_BIND_ADDRESS` thành IP LAN của máy chủ (cổng **TCP 1883**, không dùng WebSocket 9002) và mở tường lửa. Broker là plaintext: chỉ dùng trong mạng tin cậy.
4. URL tải (presigned) do Backend ký phải trỏ tới IP/host mà ESP32 truy cập được, không phải `localhost`.
5. Mỗi ESP32 phải là một thiết bị riêng (UUID, token, tài khoản MQTT riêng), không dùng chung với tab Simulator.

### 4.2. Đấu nối chân mặc định

**Màn hình ST7735 (128×160, đặt ngang 160×128):**

| ST7735 | GPIO ESP32-S3 | Macro trong `platformio.ini` |
|---|---|---|
| MOSI / SDA | GPIO 11 | `-DTFT_MOSI=11` |
| SCLK / SCK | GPIO 12 | `-DTFT_SCLK=12` |
| CS | GPIO 10 | `-DTFT_CS=10` |
| DC / RS | GPIO 9 | `-DTFT_DC=9` |
| RST | GPIO 8 | `-DTFT_RST=8` |

**Module thẻ SD SPI (chỉ dùng với `-e esp32s3_sd`):**

| Thẻ SD (SPI) | GPIO ESP32-S3 | Macro trong `platformio.ini` |
|---|---|---|
| SCK | GPIO 36 | `-DSD_SCK=36` |
| MISO | GPIO 37 | `-DSD_MISO=37` |
| MOSI | GPIO 35 | `-DSD_MOSI=35` |
| CS | GPIO 38 | `-DSD_CS=38` |

> Nếu mạch thật dùng chân khác, chỉ cần sửa trực tiếp các `-D...` trong [platformio.ini](file:///e:/STUDY/KMA_PROGRAM/KI_7/THIET_KE_HE_THONG_NHUNG/Smart%20Ads%20System/adsync-esp32/platformio.ini).
> Board mặc định **N16R8** (`qio_opi`, flash `16MB`). Với **N8R2 / N16R2**, đổi `board_build.arduino.memory_type = qio_qspi` và chỉnh `board_upload.flash_size`.
> Định dạng thẻ SD thật sang **FAT32** trước khi cắm (có thể tạo sẵn thư mục `/media`, `/tmp`, `/events` hoặc để firmware tự tạo).

### 4.3. Cấu hình `include/secrets.h` & nạp firmware

1. **Tạo tệp `include/secrets.h` từ `include/secrets.example.h`** (không commit `secrets.h` lên Git):
   - **Windows (PowerShell):**
     ```powershell
     Copy-Item include/secrets.example.h include/secrets.h
     ```
   - **Linux / macOS / WSL:**
     ```bash
     cp include/secrets.example.h include/secrets.h
     ```

2. **Mở `include/secrets.h` và sửa các giá trị sau:**

   | Biến cấu hình | Ý nghĩa | Ví dụ |
   |---|---|---|
   | `WIFI_SSID` | Tên mạng Wi-Fi mà ESP32 sẽ kết nối | `"MyWiFi"` |
   | `WIFI_PASS` | Mật khẩu Wi-Fi | `"12345678"` |
   | `BACKEND_URL` | Địa chỉ máy chủ Backend (không có `/` ở cuối, không dùng `localhost`) | `"http://192.168.1.10:8083"` |
   | `MQTT_HOST` | IP hoặc tên miền của MQTT Broker (chỉ host, không kèm `http://` hay `ws://`) | `"192.168.1.10"` |
   | `MQTT_PORT` | Cổng **TCP** của MQTT Broker (**không** dùng cổng WebSocket `9002`) | `1883` |
   | `DEVICE_TOKEN` | Token thiết bị do ADMIN cấp một lần (43 ký tự Base64URL) | `"AbC123..."` |

   Ví dụ nội dung hoàn chỉnh:
   ```cpp
   #pragma once
   #define WIFI_SSID      "MyWiFi"
   #define WIFI_PASS      "12345678"
   #define BACKEND_URL    "http://192.168.1.10:8083"
   #define MQTT_HOST      "192.168.1.10"
   #define MQTT_PORT      1883
   #define DEVICE_TOKEN   "dan-token-43-ky-tu-vao-day"
   ```

   > Khi chạy giả lập **`esp32s3_qemu` / `esp32s3_qemu_sd` / `esp32s3_qemu_sd_net`**:
   > - **Không có `secrets.h`**: chạy chế độ demo offline (tự phát `/media/video1.mjpeg` → `/media/video2.mjpeg` hoặc `/media/demo.mjpeg`).
   > - **Có `secrets.h`** (mọi môi trường QEMU `esp32s3_qemu` / `esp32s3_qemu_sd` / `esp32s3_qemu_sd_net`): đều chạy trực tiếp qua **mạng ảo `open_eth`** (`-nic user,model=open_eth`), trỏ `BACKEND_URL` và `MQTT_HOST` về **`10.0.2.2`** (gateway trỏ về `127.0.0.1` của máy host), tải media trực tiếp **~1 MB/s**. **Đã bỏ hẳn cầu nối mạng UART0.**

3. **Build và nạp firmware:**

- **Dùng LittleFS (mặc định):**
  ```bash
  pio run -e esp32s3 -t upload && pio device monitor -b 115200
  ```
- **Dùng thẻ SD SPI:**
  ```bash
  pio run -e esp32s3_sd -t upload && pio device monitor -b 115200
  ```
  *(Kiểm tra Serial Monitor thấy `[storage] SD SPI mounted: total=... MB, free=... MB`.)*

### 4.4. Thứ tự kiểm thử trên phần cứng thật
1. Monitor hiện `Online`, dashboard thấy thiết bị trực tuyến.
2. Xuất bản lịch một ảnh JPEG hoặc video MJPEG nhỏ: thấy ACK `SUCCEEDED`, nội dung hiện đúng khung giờ.
3. Gửi lệnh `PLAY` thủ công: video/ảnh phát ngay, sau đó nhường chỗ khi đến khung giờ lịch kế tiếp.
4. Gửi lại cùng lệnh: nhận lại ACK cũ, không tải lại.
5. Ngắt Wi-Fi: nội dung vẫn phát offline; bật lại: nhật ký đồng bộ, `duplicates = 0` ở lần đầu.
6. Thu hồi thiết bị: màn hình về `Waiting assignment`.

---

## 5. Hướng dẫn cho GIẢ LẬP (QEMU)

Cần bản **QEMU của Espressif** (`qemu-system-xtensa` có hỗ trợ máy `esp32s3`, không dùng bản QEMU thường).

### 5.1. Cài đặt QEMU

#### Windows
**Cách 1 — Khuyên dùng (WSL Ubuntu, tránh lỗi giới hạn độ dài đường dẫn Windows và có sẵn `dosfstools`/`mtools`):**
```powershell
wsl --install -d Ubuntu
```
Sau đó mở terminal **Ubuntu (WSL)** và làm theo mục **Linux (Ubuntu / Debian)** bên dưới.

**Cách 2 — Cài trực tiếp trên Windows:**
1. Tải `qemu-xtensa-softmmu-*-x86_64-w64-mingw32.tar.xz` từ <https://github.com/espressif/qemu/releases>.
2. Giải nén vào thư mục ngắn (ví dụ `C:\qemu`), thêm `C:\qemu\bin` vào biến môi trường **PATH**.
3. Hoặc nếu đã cài ESP-IDF:
   ```powershell
   python %IDF_PATH%\tools\idf_tools.py install qemu-xtensa
   ```
4. Cài Pillow cho viewer:
   ```powershell
   pip install pillow
   ```

> **Lưu ý trên Windows:** nếu `pio run` báo `xtensa-esp32s3-elf-g++: error: CreateProcess: No such file or directory` do đường dẫn `%USERPROFILE%\.platformio` quá dài, hãy đặt biến môi trường `PLATFORMIO_CORE_DIR=C:\pio` rồi build lại.

#### Linux (Ubuntu / Debian)
```bash
sudo apt update
sudo apt install -y libgcrypt20 libglib2.0-0 libpixman-1-0 libsdl2-2.0-0 \
  libslirp0 dosfstools mtools python3-tk python3-pip
pip3 install pillow

mkdir -p ~/.local/qemu-esp32
tar -xJf qemu-xtensa-softmmu-*.tar.xz -C ~/.local/qemu-esp32 --strip-components=1
echo 'export PATH="$HOME/.local/qemu-esp32/bin:$PATH"' >> ~/.bashrc
source ~/.bashrc
```
*(Hoặc nếu dùng ESP-IDF: `python3 $IDF_PATH/tools/idf_tools.py install qemu-xtensa`.)*

#### macOS (Intel & Apple Silicon)
```bash
brew install libgcrypt glib pixman sdl2 libslirp dosfstools mtools
pip3 install pillow

# Tải bản arm64-apple-darwin (Apple Silicon) hoặc x86_64-apple-darwin (Intel) từ github.com/espressif/qemu/releases
mkdir -p ~/.local/qemu-esp32
tar -xJf qemu-xtensa-softmmu-*.tar.xz -C ~/.local/qemu-esp32 --strip-components=1
echo 'export PATH="$HOME/.local/qemu-esp32/bin:$PATH"' >> ~/.zshrc
source ~/.zshrc
# Nếu macOS chặn chạy binary:
xattr -dr com.apple.quarantine ~/.local/qemu-esp32
```

#### Kiểm tra cài đặt
```bash
qemu-system-xtensa --version
qemu-system-xtensa -machine help | grep esp32s3
```

### 5.2. Chạy video trên QEMU (Offline Demo & Online kết nối Backend)
QEMU của Espressif không giả lập chip Wi-Fi vật lý hay màn hình ST7735 SPI, nên dự án sử dụng cơ chế đóng khung song công trên UART0 với `tools/qemu_viewer.py`:
- Gói `0xAA 0x55 0x46 0x52` (`FR`): xuất từng frame JPEG và màn hình chờ (`IDLE`).
- Gói `0xAA 0x55 0x4E 0x54` (`NT`): **QEMU Network Bridge** chuyển tiếp NTP, HTTP (`mqtt-config`, `assignment`, `playback-events`, tải media) và MQTT (`commands`, `acknowledgements`, `heartbeat`) từ máy tính vào QEMU!

Cài thêm thư viện Python cho chế độ online trên QEMU:
```bash
pip install pillow paho-mqtt
```

- **Chế độ Online (kết nối Backend & MQTT thật):** chỉ cần tạo `include/secrets.h` (mục 4.3), build `esp32s3_qemu` hoặc `esp32s3_qemu_sd` rồi chạy bằng `python tools/qemu_viewer.py -- qemu-system-xtensa ...`.
- **Chế độ Offline Demo (không có `secrets.h`):** firmware tự phát `/media/demo.mjpeg` nếu tệp này tồn tại trong LittleFS hoặc thẻ SD ảo.

**Cách A — Dùng LittleFS (`esp32s3_qemu`):**
```bash
# 1. Chuyển video demo sang MJPEG
python tools/convert_to_mjpeg.py input.mp4 data/media/demo.mjpeg

# 2. Build firmware và LittleFS
pio run -e esp32s3_qemu
pio run -e esp32s3_qemu -t buildfs

# 3. Ghép thành ảnh flash 16MB (bootloader + partition table + firmware + littlefs) rồi chạy QEMU kèm viewer
python tools/qemu_viewer.py -- qemu-system-xtensa -nographic -machine esp32s3 \
  -drive file=flash.bin,if=mtd,format=raw
```

**Cách B — Dùng thẻ SD ảo 2 GB (`esp32s3_qemu_sd`, `SD_MMC`):**
```bash
# 1. Chuyển video demo sang MJPEG
python tools/convert_to_mjpeg.py input.mp4 data/media/demo.mjpeg

# 2. Tạo ảnh thẻ SD ảo FAT32 mặc định 2 GB chứa /media/demo.mjpeg (cần dosfstools & mtools)
python tools/make_sdcard.py data/media/demo.mjpeg --out sdcard.img --size-mb 2048

# 3. Build firmware có bật SD_MMC
pio run -e esp32s3_qemu_sd

# 4. Chạy QEMU gắn thêm thẻ SD ảo (-drive file=sdcard.img,if=sd,format=raw)
python tools/qemu_viewer.py -- qemu-system-xtensa -nographic -machine esp32s3 \
  -drive file=flash.bin,if=mtd,format=raw \
  -drive file=sdcard.img,if=sd,format=raw
```

---

**Cách C — Khuyên dùng cho chế độ Online: Thẻ SD ảo + Mạng ảo `open_eth` + 8 MB PSRAM (`esp32s3_qemu_sd_net`):**
```bash
# 1. Tạo ảnh thẻ SD ảo FAT32 (QEMU bắt buộc kích thước là lũy thừa của 2, vd 128 MB hoặc 2048 MB)
python3 tools/make_sdcard.py data/media/video1.mjpeg data/media/video2.mjpeg --out sdcard.img --size-mb 128

# 2. Build firmware (giữ nguyên espressif32@6.9.0, bật Quad PSRAM qio_qspi + driver open_eth)
pio run -e esp32s3_qemu_sd_net

# 3. Ghép flash_sd_net.bin (bootloader @ 0x0, partitions @ 0x8000, boot_app0 @ 0xe000, firmware @ 0x10000)

# 4. Chạy QEMU kèm -m 8M, -nic user,model=open_eth và KHÔNG dùng -nographic (tránh Ctrl-A c vào monitor)
python tools/qemu_viewer.py --scale 2 -- qemu-system-xtensa \
  -display none -monitor none -serial stdio \
  -machine esp32s3 -m 8M -nic user,model=open_eth \
  -drive file=flash_sd_net.bin,if=mtd,format=raw \
  -drive file=sdcard.img,if=sd,format=raw
```
> **Lưu ý khi dùng `QEMU`:**
> - **Không dùng `-nographic`** khi truyền ảnh/video/file nhị phân qua UART0 vì chuỗi byte `0x01 0x63` (`Ctrl-A c`) sẽ làm QEMU chuyển sang `(qemu)` monitor và rớt dữ liệu. Luôn dùng **`-display none -monitor none -serial stdio`**.
> - **Kích thước thẻ SD ảo** phải là lũy thừa của 2 (`32`, `64`, `128`, `256`, `512`, `1024`, `2048` MB).
> - **PSRAM ảo trên QEMU 9.2.2 `esp32s3`** dùng chế độ **Quad (`qio_qspi`)** kèm `-m 8M` (hiển thị `[boot] PSRAM enabled: total=8189 KB`), không dùng `qio_opi`.
> - **Giới hạn lệnh lịch MQTT (`PUBLISH_SCHEDULE`)**: mặc định `8192 byte` (`ADSYNC_MQTT_MAX_SCHEDULE_PAYLOAD_BYTES` / `MAX_COMMAND_BYTES`), an toàn cho ~**10 entry** kèm presigned URL MinIO. Gửi quá nhiều entry (vd 25) sẽ báo `COMMAND_PAYLOAD_TOO_LARGE`.
> - **Cửa sổ `tools/qemu_viewer.py`**: hỗ trợ kéo resize và phóng to toàn màn hình, ảnh & video tự scale theo tỉ lệ gốc (letterbox/pillarbox, không dãn hình).
> - **Ảnh JPEG lớn trên phần cứng thật**: với ESP32-S3 có PSRAM (`esp32s3` / `esp32s3_sd`), `allocBuf()` cấp phát vào PSRAM bình thường; tuy nhiên `TJpg_Decoder` chỉ hỗ trợ **JPEG baseline** và thu nhỏ tối đa `1/8` (`scale <= 8`), nên vẫn nên resize ảnh về `160×128` hoặc `320×200`.

## 6. Giới hạn hiện tại & điểm dễ lỗi khi build lần đầu
- **Chưa hỗ trợ âm thanh** (cần thêm DAC/I2S ngoài và bộ giải mã audio).
- **Chưa xin URL tải mới khi URL hết hạn** (Simulator cũng chưa có).
- **HTTPS dùng `setInsecure()`** (demo). Bản thật cần nạp CA (`setCACert(...)`).
- **Cần giờ UTC**: mất điện thì RTC nội bộ mất giờ, cần Wi-Fi + SNTP một lần mới phát theo lịch (hoặc thêm DS3231).
- `esp_mqtt_client_config_t`: mã viết cho ESP-IDF 4.4 (ghim `espressif32@6.9.0`). Đổi sang Arduino core 3.x sẽ cần cập nhật struct cấu hình MQTT.
- Màn hình ST7735 đen trên ESP32-S3: thêm `-DUSE_HSPI_PORT=1`. Sai màu/lệch: đổi `ST7735_GREENTAB2` sang `BLACKTAB`/`REDTAB`/`GREENTAB`.
- Không cấp phát được PSRAM: kiểm tra `memory_type` đúng với module (`qio_opi` cho N16R8, `qio_qspi` cho N8R2/N16R2).
- `SUBACK`: nếu thiết bị báo `QoS error` dù broker ổn, bỏ kiểm tra `ev->data[0] != 1` trong `src/mqtt.cpp`.
