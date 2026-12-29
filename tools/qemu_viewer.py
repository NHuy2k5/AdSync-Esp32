#!/usr/bin/env python3
"""
Trình hiển thị video/ảnh + đồng bộ giờ UTC cho AdSync ESP32 chạy trên QEMU.

Mọi lưu lượng HTTP, MQTT và tải media đều chạy trực tiếp qua mạng ảo OpenCores Ethernet
(`-nic user,model=open_eth`), KHÔNG còn cầu nối mạng UART0.

Đọc/ghi luồng UART0 của QEMU, tự tách hai loại gói:
  1) Frame hiển thị: [0..3] Magic 0xAA 0x55 0x46 0x52 ("FR")
     [4..5] Width (u16 LE), [6..7] Height (u16 LE), [8] Format (2=JPEG, 3=IDLE), [9..12] Len (u32 LE)
  2) Đồng bộ giờ UTC: [0..3] Magic 0xAA 0x55 0x4E 0x54 ("NT")
     [4] Type (u8: 0x01=TIME_REQ, 0x81=TIME_RESP), [5..8] Len (u32 LE), [9..] Payload JSON

Tất cả dữ liệu văn bản không thuộc 2 gói trên được in thẳng ra terminal như Serial Monitor.

Cách dùng:
  python tools/qemu_viewer.py --scale 2 -- qemu-system-xtensa -display none -monitor none -serial stdio \
    -machine esp32s3 -m 8M -nic user,model=open_eth \
    -drive file=flash_sd_net.bin,if=mtd,format=raw -drive file=sdcard.img,if=sd,format=raw
"""
import argparse
import io
import json
import queue
import socket
import struct
import subprocess
import sys
import threading
import time
import tkinter as tk

try:
    from PIL import Image, ImageTk
except ImportError:
    print("Cần cài đặt Pillow: pip install pillow", file=sys.stderr)
    raise

FRAME_MAGIC = b"\xaa\x55\x46\x52"   # "FR"
FRAME_HEADER_SIZE = 13

NET_MAGIC = b"\xaa\x55\x4e\x54"     # "NT"
NET_HEADER_SIZE = 9

MSG_TIME_REQ = 0x01
MSG_TIME_RESP = 0x81


class TimeBridge:
    """Chỉ phản hồi gói đồng bộ giờ UTC từ máy host cho QEMU (không truyền HTTP/MQTT qua UART0)."""

    def __init__(self, write_fn):
        self.write_fn = write_fn
        self.write_lock = threading.Lock()

    def send_json(self, msg_type: int, obj: dict):
        payload = json.dumps(obj, separators=(",", ":")).encode("utf-8")
        pkt = NET_MAGIC + struct.pack("<BI", msg_type, len(payload)) + payload
        with self.write_lock:
            try:
                step = 16
                for i in range(0, len(pkt), step):
                    self.write_fn(pkt[i:i + step])
                    if i + step < len(pkt):
                        time.sleep(0.002)
            except Exception as exc:
                print(f"\n[time] Write error: {exc}", file=sys.stderr, flush=True)

    def handle(self, msg_type: int, payload: bytes):
        if msg_type == MSG_TIME_REQ:
            self.send_json(MSG_TIME_RESP, {"nowMs": int(time.time() * 1000)})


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
                if length > 4096:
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
        self.last_image = None
        self.last_idle_text = None
        self.last_payload_len = 0
        self._canvas_size = (width * scale, height * scale)

        self.root = tk.Tk()
        self.root.title("AdSync ESP32 QEMU Display")
        self.root.configure(bg="black")
        self.root.resizable(True, True)
        self.root.minsize(240, 180)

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
        self.status_label.pack(side="bottom", fill="x")

        self.canvas = tk.Canvas(
            self.root,
            width=width * scale,
            height=height * scale,
            bg="black",
            highlightthickness=0,
        )
        self.canvas.pack(side="top", fill="both", expand=True)
        self.canvas.bind("<Configure>", self._on_resize)

        self.photo = None
        self.draw_idle("Waiting QEMU...")

    def _current_canvas_size(self):
        cw = self.canvas.winfo_width()
        ch = self.canvas.winfo_height()
        if cw <= 1 or ch <= 1:
            return self._canvas_size
        self._canvas_size = (cw, ch)
        return (cw, ch)

    def _on_resize(self, event):
        if event.width <= 1 or event.height <= 1:
            return
        new_size = (event.width, event.height)
        if new_size == self._canvas_size:
            return
        self._canvas_size = new_size
        if self.last_image is not None:
            self._render_image(self.last_image, update_fps=False)
        elif self.last_idle_text is not None:
            self.draw_idle(self.last_idle_text)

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
        self.last_image = None
        self.last_idle_text = text
        cw, ch = self._current_canvas_size()
        self.canvas.delete("all")
        self.canvas.create_text(cw // 2, ch // 2 - 18, text="AdSync", fill="white", font=("Segoe UI", 16, "bold"))
        self.canvas.create_text(cw // 2, ch // 2 + 14, text=text, fill="#d0d0d0", font=("Segoe UI", 12))
        self.status_var.set(f"IDLE | {text}")

    def _render_image(self, img, update_fps=True):
        orig_w, orig_h = img.size
        cw, ch = self._current_canvas_size()
        # Scale giữ nguyên tỉ lệ gốc (letterbox / pillarbox), tuyệt đối không dãn hình.
        ratio = min(cw / orig_w, ch / orig_h)
        new_size = (max(1, int(round(orig_w * ratio))), max(1, int(round(orig_h * ratio))))
        if new_size != (orig_w, orig_h):
            rendered = img.resize(new_size, Image.Resampling.BILINEAR)
        else:
            rendered = img
        self.photo = ImageTk.PhotoImage(rendered)
        self.canvas.delete("all")
        self.canvas.create_image(cw // 2, ch // 2, image=self.photo, anchor="center")

        if update_fps:
            now = time.monotonic()
            self.frame_times.append(now)
            self.frame_times = [t for t in self.frame_times if now - t <= 2.0]
        fps = len(self.frame_times) / 2.0 if len(self.frame_times) > 1 else 0.0
        self.status_var.set(
            f"MEDIA | {orig_w}x{orig_h} -> {new_size[0]}x{new_size[1]} | {fps:.1f} FPS | {self.last_payload_len} B"
        )

    def draw_jpeg(self, payload):
        img = Image.open(io.BytesIO(payload)).convert("RGB")
        self.last_image = img
        self.last_idle_text = None
        self.last_payload_len = len(payload)
        self._render_image(img, update_fps=True)

    def poll(self):
        while True:
            try:
                width, height, fmt, payload = self.events.get_nowait()
            except queue.Empty:
                break
            if width > 0 and height > 0 and (width != self.width or height != self.height):
                self.width, self.height = width, height
            if fmt == 2:
                try:
                    self.draw_jpeg(payload)
                except Exception as exc:
                    self.status_var.set(f"Frame decode error: {exc}")
            elif fmt == 3:
                self.draw_idle(payload.decode("utf-8", errors="replace"))
        self.root.after(8, self.poll)

    def run(self):
        self.root.after(8, self.poll)
        self.root.mainloop()


def log_bytes(data: bytes):
    text = data.decode("utf-8", errors="replace")
    sys.stdout.write(text)
    sys.stdout.flush()


def main() -> int:
    parser = argparse.ArgumentParser(description="Hiển thị màn hình video QEMU cho AdSync ESP32")
    parser.add_argument("--tcp", help="Kết nối tới serial TCP host:port của QEMU (ví dụ 127.0.0.1:5555)")
    parser.add_argument("--scale", type=int, default=3, help="Hệ số phóng to cửa sổ ban đầu (mặc định: 3)")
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

    bridge = TimeBridge(write_fn) if write_fn else None
    parser_obj = StreamParser(read_fn, app.enqueue, bridge.handle if bridge else None, log_bytes)
    t = threading.Thread(target=parser_obj.run, daemon=True)
    t.start()

    try:
        app.run()
    finally:
        parser_obj.running = False
        if proc and proc.poll() is None:
            proc.terminate()
        if sock:
            sock.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
