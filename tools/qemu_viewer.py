#!/usr/bin/env python3
"""
Trình hiển thị video + cầu nối mạng (Wi-Fi/HTTP/MQTT Bridge) cho AdSync ESP32 chạy trên QEMU.

Đọc/ghi luồng UART0 của QEMU, tự tách hai loại gói:
  1) Frame hiển thị: [0..3] Magic 0xAA 0x55 0x46 0x52 ("FR")
     [4..5] Width (u16 LE), [6..7] Height (u16 LE), [8] Format (2=JPEG, 3=IDLE), [9..12] Len (u32 LE)
  2) Cầu nối mạng:   [0..3] Magic 0xAA 0x55 0x4E 0x54 ("NT")
     [4] Type (u8), [5..8] Len (u32 LE), [9..] Payload

Tất cả dữ liệu văn bản không thuộc 2 gói trên được in thẳng ra terminal như Serial Monitor.

Cách dùng:
  1) Chạy trực tiếp kèm lệnh QEMU (hỗ trợ cả video lẫn kết nối Backend/MQTT nếu có include/secrets.h):
     python tools/qemu_viewer.py -- qemu-system-xtensa -nographic -machine esp32s3 -drive file=flash.bin,if=mtd,format=raw
  2) Kết nối tới QEMU serial TCP socket:
     python tools/qemu_viewer.py --tcp 127.0.0.1:5555
"""
import argparse
import io
import json
import queue
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import tkinter as tk
import urllib.error
import urllib.request

try:
    from PIL import Image, ImageTk
except ImportError:
    print("Cần cài đặt Pillow: pip install pillow", file=sys.stderr)
    raise

FRAME_MAGIC = b"\xaa\x55\x46\x52"   # "FR"
FRAME_HEADER_SIZE = 13

NET_MAGIC = b"\xaa\x55\x4e\x54"     # "NT"
NET_HEADER_SIZE = 9

MSG_TIME_REQ      = 0x01
MSG_HTTP_REQ      = 0x10
MSG_HTTP_DL       = 0x11
MSG_MQTT_START    = 0x20
MSG_MQTT_PUB      = 0x21

MSG_TIME_RESP     = 0x81
MSG_HTTP_RESP     = 0x90
MSG_HTTP_DL_META  = 0x91
MSG_HTTP_DL_CHUNK = 0x92
MSG_MQTT_STATE    = 0xA0
MSG_MQTT_CMD      = 0xA1


class NetBridge:
    """Chuyển tiếp HTTP, NTP và MQTT từ QEMU ra mạng thật của máy host."""

    def __init__(self, write_fn):
        self.write_fn = write_fn
        self.write_lock = threading.Lock()
        self.mqtt_client = None
        self.ssl_ctx = ssl._create_unverified_context()  # demo: tương đương setInsecure() trên ESP32

    def send_packet(self, msg_type: int, payload: bytes):
        pkt = NET_MAGIC + struct.pack("<BI", msg_type, len(payload)) + payload
        with self.write_lock:
            try:
                self.write_fn(pkt)
            except Exception as exc:
                print(f"\n[bridge] Write error: {exc}", file=sys.stderr, flush=True)

    def send_json(self, msg_type: int, obj: dict):
        self.send_packet(msg_type, json.dumps(obj, separators=(",", ":")).encode("utf-8"))

    def handle(self, msg_type: int, payload: bytes):
        if msg_type == MSG_TIME_REQ:
            self.send_json(MSG_TIME_RESP, {"nowMs": int(time.time() * 1000)})
            return
        try:
            data = json.loads(payload.decode("utf-8"))
        except Exception as exc:
            print(f"\n[bridge] Invalid JSON for type {msg_type:#x}: {exc}", file=sys.stderr, flush=True)
            return

        if msg_type == MSG_HTTP_REQ:
            threading.Thread(target=self._do_http_req, args=(data,), daemon=True).start()
        elif msg_type == MSG_HTTP_DL:
            threading.Thread(target=self._do_http_dl, args=(data,), daemon=True).start()
        elif msg_type == MSG_MQTT_START:
            threading.Thread(target=self._do_mqtt_start, args=(data,), daemon=True).start()
        elif msg_type == MSG_MQTT_PUB:
            self._do_mqtt_pub(data)

    def _do_http_req(self, data: dict):
        req_id = data.get("id", 0)
        method = data.get("method", "GET")
        url = data.get("url", "")
        token = data.get("token", "")
        content_type = data.get("contentType", "")
        body = data.get("body", "")

        headers = {"Cache-Control": "no-store"}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        if content_type:
            headers["Content-Type"] = content_type
        raw_body = body.encode("utf-8") if body else None
        req = urllib.request.Request(url, data=raw_body, headers=headers, method=method)

        status = 0
        resp_text = ""
        try:
            with urllib.request.urlopen(req, timeout=12, context=self.ssl_ctx) as resp:
                status = resp.getcode()
                resp_text = resp.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as e:
            status = e.code
            resp_text = e.read().decode("utf-8", errors="replace") if e.fp else ""
        except Exception as exc:
            print(f"\n[bridge] HTTP {method} {url} error: {exc}", file=sys.stderr, flush=True)

        self.send_json(MSG_HTTP_RESP, {"id": req_id, "status": status, "body": resp_text})

    def _do_http_dl(self, data: dict):
        req_id = data.get("id", 0)
        url = data.get("url", "")
        try:
            req = urllib.request.Request(url, method="GET")
            with urllib.request.urlopen(req, timeout=30, context=self.ssl_ctx) as resp:
                status = resp.getcode()
                cl = resp.headers.get("Content-Length")
                total = int(cl) if cl and cl.isdigit() else -1
                self.send_json(MSG_HTTP_DL_META, {"id": req_id, "status": status, "len": total})
                if status != 200:
                    return
                while True:
                    chunk = resp.read(4096)
                    if not chunk:
                        break
                    hdr = struct.pack("<II", req_id, len(chunk))
                    self.send_packet(MSG_HTTP_DL_CHUNK, hdr + chunk)
                # Chunk rỗng đánh dấu EOF
                self.send_packet(MSG_HTTP_DL_CHUNK, struct.pack("<II", req_id, 0))
        except urllib.error.HTTPError as e:
            self.send_json(MSG_HTTP_DL_META, {"id": req_id, "status": e.code, "len": -1})
        except Exception as exc:
            print(f"\n[bridge] DL {url} error: {exc}", file=sys.stderr, flush=True)
            self.send_json(MSG_HTTP_DL_META, {"id": req_id, "status": 0, "len": -1})

    def _do_mqtt_start(self, data: dict):
        try:
            import paho.mqtt.client as mqtt
        except ImportError:
            print("\n[bridge] Cần cài paho-mqtt để dùng MQTT trên QEMU: pip install paho-mqtt",
                  file=sys.stderr, flush=True)
            self.send_json(MSG_MQTT_STATE, {"connected": False})
            return

        if self.mqtt_client is not None:
            try:
                self.mqtt_client.loop_stop()
                self.mqtt_client.disconnect()
            except Exception:
                pass

        device_id = data["deviceId"]
        cmd_topic = f"adsync/devices/{device_id}/commands"

        # Hỗ trợ cả paho-mqtt 1.x và 2.x
        try:
            client = mqtt.Client(
                callback_api_version=mqtt.CallbackAPIVersion.VERSION1,
                client_id=device_id,
                clean_session=True,
                protocol=mqtt.MQTTv311,
            )
        except AttributeError:
            client = mqtt.Client(client_id=device_id, clean_session=True, protocol=mqtt.MQTTv311)

        client.username_pw_set(data["username"], data["password"])

        def on_connect(c, userdata, flags, rc):
            if rc == 0:
                c.subscribe(cmd_topic, qos=1)
                print(f"\n[bridge] MQTT connected, subscribed {cmd_topic}", flush=True)
                self.send_json(MSG_MQTT_STATE, {"connected": True})
            else:
                print(f"\n[bridge] MQTT connect failed rc={rc}", file=sys.stderr, flush=True)
                self.send_json(MSG_MQTT_STATE, {"connected": False})

        def on_disconnect(c, userdata, rc):
            self.send_json(MSG_MQTT_STATE, {"connected": False})

        def on_message(c, userdata, msg):
            if msg.retain or msg.topic != cmd_topic or len(msg.payload) > 8192:
                return
            self.send_packet(MSG_MQTT_CMD, msg.payload)

        client.on_connect = on_connect
        client.on_disconnect = on_disconnect
        client.on_message = on_message
        self.mqtt_client = client
        try:
            client.connect(data["host"], int(data.get("port", 1883)), keepalive=15)
            client.loop_start()
        except Exception as exc:
            print(f"\n[bridge] MQTT error: {exc}", file=sys.stderr, flush=True)
            self.send_json(MSG_MQTT_STATE, {"connected": False})

    def _do_mqtt_pub(self, data: dict):
        if self.mqtt_client is None:
            return
        topic = data.get("topic", "")
        body = data.get("body", "")
        try:
            self.mqtt_client.publish(topic, body, qos=1, retain=False)
        except Exception as exc:
            print(f"\n[bridge] MQTT publish error: {exc}", file=sys.stderr, flush=True)

    def stop(self):
        if self.mqtt_client is not None:
            try:
                self.mqtt_client.loop_stop()
                self.mqtt_client.disconnect()
            except Exception:
                pass


class StreamParser:
    def __init__(self, read_fn, on_frame, on_net, on_log):
        self.read_fn = read_fn
        self.on_frame = on_frame
        self.on_net = on_net
        self.on_log = on_log
        self.buf = bytearray()
        self.running = True

    def run(self):
        while self.running:
            chunk = self.read_fn(4096)
            if not chunk:
                break
            self.buf.extend(chunk)
            self._drain()

    def _drain(self):
        while True:
            i_fr = self.buf.find(FRAME_MAGIC)
            i_nt = self.buf.find(NET_MAGIC)
            if i_fr < 0 and i_nt < 0:
                safe = max(0, len(self.buf) - 3)
                if safe > 0:
                    self.on_log(bytes(self.buf[:safe]))
                    del self.buf[:safe]
                return

            if i_fr >= 0 and (i_nt < 0 or i_fr < i_nt):
                if i_fr > 0:
                    self.on_log(bytes(self.buf[:i_fr]))
                    del self.buf[:i_fr]
                if len(self.buf) < FRAME_HEADER_SIZE:
                    return
                width, height, fmt, length = struct.unpack_from("<HHBI", self.buf, 4)
                total = FRAME_HEADER_SIZE + length
                if length > 2 * 1024 * 1024:
                    self.on_log(bytes(self.buf[:4]))
                    del self.buf[:4]
                    continue
                if len(self.buf) < total:
                    return
                payload = bytes(self.buf[FRAME_HEADER_SIZE:total])
                del self.buf[:total]
                self.on_frame(width, height, fmt, payload)
            else:
                if i_nt > 0:
                    self.on_log(bytes(self.buf[:i_nt]))
                    del self.buf[:i_nt]
                if len(self.buf) < NET_HEADER_SIZE:
                    return
                msg_type, length = struct.unpack_from("<BI", self.buf, 4)
                total = NET_HEADER_SIZE + length
                if length > 512 * 1024:
                    self.on_log(bytes(self.buf[:4]))
                    del self.buf[:4]
                    continue
                if len(self.buf) < total:
                    return
                payload = bytes(self.buf[NET_HEADER_SIZE:total])
                del self.buf[:total]
                if self.on_net:
                    self.on_net(msg_type, payload)


class ViewerApp:
    def __init__(self, width=160, height=128, scale=3):
        self.width = width
        self.height = height
        self.scale = scale
        self.events = queue.Queue(maxsize=8)
        self.frame_times = []

        self.root = tk.Tk()
        self.root.title("AdSync ESP32 QEMU Display")
        self.root.configure(bg="black")

        self.canvas = tk.Canvas(
            self.root,
            width=width * scale,
            height=height * scale,
            bg="black",
            highlightthickness=0,
        )
        self.canvas.pack()

        self.status_var = tk.StringVar(value="Waiting for QEMU frames...")
        self.status_label = tk.Label(
            self.root,
            textvariable=self.status_var,
            bg="#111111",
            fg="#cccccc",
            font=("Consolas", 10),
            anchor="w",
            padx=8,
            pady=4,
        )
        self.status_label.pack(fill="x")

        self.photo = None
        self.draw_idle("Waiting QEMU...")

    def enqueue(self, width, height, fmt, payload):
        item = (width, height, fmt, payload)
        try:
            self.events.put_nowait(item)
        except queue.Full:
            try:
                self.events.get_nowait()
            except queue.Empty:
                pass
            try:
                self.events.put_nowait(item)
            except queue.Full:
                pass

    def draw_idle(self, text):
        cw = self.width * self.scale
        ch = self.height * self.scale
        self.canvas.delete("all")
        self.canvas.create_text(cw // 2, ch // 2 - 18, text="AdSync", fill="white", font=("Segoe UI", 16, "bold"))
        self.canvas.create_text(cw // 2, ch // 2 + 14, text=text, fill="#d0d0d0", font=("Segoe UI", 12))
        self.status_var.set(f"IDLE | {text}")

    def draw_jpeg(self, payload):
        img = Image.open(io.BytesIO(payload)).convert("RGB")
        cw = self.width * self.scale
        ch = self.height * self.scale
        img.thumbnail((cw, ch), Image.Resampling.NEAREST)
        self.photo = ImageTk.PhotoImage(img)
        self.canvas.delete("all")
        self.canvas.create_image(cw // 2, ch // 2, image=self.photo, anchor="center")

        now = time.monotonic()
        self.frame_times.append(now)
        self.frame_times = [t for t in self.frame_times if now - t <= 2.0]
        fps = len(self.frame_times) / 2.0 if len(self.frame_times) > 1 else 0.0
        self.status_var.set(f"VIDEO | {img.width}x{img.height} | {fps:.1f} FPS | {len(payload)} B/frame")

    def poll(self):
        while True:
            try:
                width, height, fmt, payload = self.events.get_nowait()
            except queue.Empty:
                break
            if width > 0 and height > 0 and (width != self.width or height != self.height):
                self.width, self.height = width, height
                self.canvas.config(width=width * self.scale, height=height * self.scale)
            if fmt == 2:
                try:
                    self.draw_jpeg(payload)
                except Exception as exc:
                    self.status_var.set(f"Frame decode error: {exc}")
            elif fmt == 3:
                self.draw_idle(payload.decode("utf-8", errors="replace"))
        self.root.after(15, self.poll)

    def run(self):
        self.root.after(15, self.poll)
        self.root.mainloop()


def log_bytes(data: bytes):
    text = data.decode("utf-8", errors="replace")
    sys.stdout.write(text)
    sys.stdout.flush()


def main() -> int:
    parser = argparse.ArgumentParser(description="Hiển thị màn hình video + cầu nối mạng QEMU cho AdSync ESP32")
    parser.add_argument("--tcp", help="Kết nối tới serial TCP host:port của QEMU (ví dụ 127.0.0.1:5555)")
    parser.add_argument("--scale", type=int, default=3, help="Hệ số phóng to cửa sổ (mặc định: 3 -> 480x384)")
    parser.add_argument("cmd", nargs=argparse.REMAINDER, help="Lệnh QEMU chạy sau dấu --")
    args = parser.parse_args()

    cmd = args.cmd
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]

    app = ViewerApp(width=160, height=128, scale=args.scale)
    proc = None
    sock = None
    write_fn = None

    if cmd:
        proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        read_fn = proc.stdout.read1 if hasattr(proc.stdout, "read1") else proc.stdout.read
        def _write(b: bytes):
            proc.stdin.write(b)
            proc.stdin.flush()
        write_fn = _write
    elif args.tcp:
        host, port_s = args.tcp.rsplit(":", 1)
        sock = socket.create_connection((host, int(port_s)))
        read_fn = sock.recv
        write_fn = sock.sendall
    else:
        stream = sys.stdin.buffer
        read_fn = stream.read1 if hasattr(stream, "read1") else stream.read

    bridge = NetBridge(write_fn) if write_fn else None
    parser_obj = StreamParser(read_fn, app.enqueue, bridge.handle if bridge else None, log_bytes)
    t = threading.Thread(target=parser_obj.run, daemon=True)
    t.start()

    try:
        app.run()
    finally:
        parser_obj.running = False
        if bridge:
            bridge.stop()
        if proc and proc.poll() is None:
            proc.terminate()
        if sock:
            sock.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
