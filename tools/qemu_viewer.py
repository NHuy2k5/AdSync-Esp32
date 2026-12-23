#!/usr/bin/env python3
"""
Trình hiển thị video cho AdSync ESP32 chạy trên QEMU.

Đọc luồng UART0 của QEMU, tách các gói frame theo giao thức:
  [0..3]  Magic: 0xAA 0x55 0x46 0x52 ("FR")
  [4..5]  Width (uint16 LE)
  [6..7]  Height (uint16 LE)
  [8]     Format: 2 = JPEG bytes, 3 = IDLE text (UTF-8)
  [9..12] Payload length (uint32 LE)
  [13..]  Payload bytes

Tất cả dữ liệu văn bản không thuộc gói frame được in thẳng ra terminal như Serial Monitor.

Cách dùng:
  1) Chạy trực tiếp kèm lệnh QEMU:
     python tools/qemu_viewer.py -- qemu-system-xtensa -nographic -machine esp32s3 -drive file=flash.bin,if=mtd,format=raw
  2) Kết nối tới QEMU serial TCP socket:
     python tools/qemu_viewer.py --tcp 127.0.0.1:5555
  3) Đọc từ stdin (pipe từ QEMU):
     qemu-system-xtensa ... | python tools/qemu_viewer.py
"""
import argparse
import io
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

MAGIC = b"\xaa\x55\x46\x52"
HEADER_SIZE = 13  # 4 magic + 2 w + 2 h + 1 fmt + 4 len


class StreamParser:
    def __init__(self, read_fn, on_frame, on_log):
        self.read_fn = read_fn
        self.on_frame = on_frame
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
            idx = self.buf.find(MAGIC)
            if idx < 0:
                # Giữ lại tối đa 3 byte cuối phòng trường hợp magic bị cắt ngang giữa 2 chunk.
                safe = max(0, len(self.buf) - 3)
                if safe > 0:
                    self.on_log(bytes(self.buf[:safe]))
                    del self.buf[:safe]
                return
            if idx > 0:
                self.on_log(bytes(self.buf[:idx]))
                del self.buf[:idx]
            if len(self.buf) < HEADER_SIZE:
                return
            width, height, fmt, length = struct.unpack_from("<HHBI", self.buf, 4)
            total = HEADER_SIZE + length
            if length > 2 * 1024 * 1024:
                # Gói hỏng: bỏ 4 byte magic và tìm lại.
                self.on_log(bytes(self.buf[:4]))
                del self.buf[:4]
                continue
            if len(self.buf) < total:
                return
            payload = bytes(self.buf[HEADER_SIZE:total])
            del self.buf[:total]
            self.on_frame(width, height, fmt, payload)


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
        self.canvas.create_text(
            cw // 2,
            ch // 2 - 18,
            text="AdSync",
            fill="white",
            font=("Segoe UI", 16, "bold"),
        )
        self.canvas.create_text(
            cw // 2,
            ch // 2 + 14,
            text=text,
            fill="#d0d0d0",
            font=("Segoe UI", 12),
        )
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
    parser = argparse.ArgumentParser(description="Hiển thị màn hình video QEMU cho AdSync ESP32")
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

    if cmd:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        read_fn = proc.stdout.read1 if hasattr(proc.stdout, "read1") else proc.stdout.read
    elif args.tcp:
        host, port_s = args.tcp.rsplit(":", 1)
        sock = socket.create_connection((host, int(port_s)))
        read_fn = sock.recv
    else:
        stream = sys.stdin.buffer
        read_fn = stream.read1 if hasattr(stream, "read1") else stream.read

    parser_obj = StreamParser(read_fn, app.enqueue, log_bytes)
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
