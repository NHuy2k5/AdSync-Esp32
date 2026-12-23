#!/usr/bin/env python3
"""
Chuyển video MP4 (H.264) hoặc định dạng bất kỳ sang MJPEG baseline
tương thích với ESP32 (TJpg_Decoder) và màn hình ST7735 160x128.

Ví dụ:
  python tools/convert_to_mjpeg.py input.mp4 data/media/demo.mjpeg
  python tools/convert_to_mjpeg.py input.mp4 out.mjpeg --width 160 --height 128 --fps 10 --quality 8
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description="Chuyển video sang MJPEG baseline cho AdSync ESP32")
    parser.add_argument("input", help="Đường dẫn tệp video nguồn (mp4, mov, webm, ...)")
    parser.add_argument("output", help="Đường dẫn tệp .mjpeg đầu ra")
    parser.add_argument("--width", type=int, default=160, help="Chiều rộng (mặc định: 160)")
    parser.add_argument("--height", type=int, default=128, help="Chiều cao (mặc định: 128)")
    parser.add_argument("--fps", type=int, default=10, help="Số khung hình/giây (mặc định: 10)")
    parser.add_argument("--quality", type=int, default=8, help="Chất lượng JPEG ffmpeg 2..31 (nhỏ=đẹp hơn, mặc định: 8)")
    parser.add_argument("--duration", type=float, default=None, help="Giới hạn độ dài (giây), tùy chọn")
    args = parser.parse_args()

    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        print("Lỗi: Không tìm thấy ffmpeg trong PATH.", file=sys.stderr)
        return 1

    inp = Path(args.input)
    if not inp.is_file():
        print(f"Lỗi: Không tìm thấy tệp đầu vào: {inp}", file=sys.stderr)
        return 1

    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)

    vf = (
        f"fps={args.fps},"
        f"scale={args.width}:{args.height}:force_original_aspect_ratio=decrease,"
        f"pad={args.width}:{args.height}:(ow-iw)/2:(oh-ih)/2:black,"
        f"format=yuvj420p"
    )
    cmd = [ffmpeg, "-y", "-i", str(inp)]
    if args.duration is not None:
        cmd += ["-t", str(args.duration)]
    cmd += [
        "-an",
        "-vf", vf,
        "-f", "mjpeg",
        "-c:v", "mjpeg",
        "-q:v", str(args.quality),
        "-huffman", "default",
        str(out),
    ]

    print("Đang chuyển đổi:", " ".join(cmd))
    res = subprocess.run(cmd)
    if res.returncode != 0:
        return res.returncode

    size = out.stat().st_size
    digest = sha256_file(out)
    print(f"Xong: {out}")
    print(f"Kích thước : {size:,} byte ({size / 1024:.1f} KB)")
    print(f"SHA-256    : {digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
