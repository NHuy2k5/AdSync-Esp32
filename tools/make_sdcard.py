#!/usr/bin/env python3
"""
Tạo ảnh đĩa thẻ SD ảo định dạng FAT32 (sdcard.img) cho QEMU:
  qemu-system-xtensa ... -drive file=sdcard.img,if=sd,format=raw

Yêu cầu: dosfstools (mkfs.vfat) và mtools (mmd, mcopy).
Trên Ubuntu/WSL:
  sudo apt update && sudo apt install -y dosfstools mtools

Ví dụ:
  python tools/make_sdcard.py data/media/demo.mjpeg --out sdcard.img --size-mb 2048
  python tools/make_sdcard.py data/media/demo.mjpeg --out sdcard.img --dest /media/demo.mjpeg
"""
import argparse
import shutil
import subprocess
import sys
from pathlib import Path


def run(cmd: list[str]) -> None:
    print(">", " ".join(cmd))
    res = subprocess.run(cmd)
    if res.returncode != 0:
        raise SystemExit(res.returncode)


def main() -> int:
    parser = argparse.ArgumentParser(description="Tạo tệp ảnh SD card FAT32 cho QEMU ESP32")
    parser.add_argument("files", nargs="*", help="Các tệp media cần chép vào /media/ trên thẻ SD")
    parser.add_argument("--out", default="sdcard.img", help="Đường dẫn ảnh SD đầu ra (mặc định: sdcard.img)")
    parser.add_argument("--size-mb", type=int, default=2048, help="Dung lượng thẻ SD ảo tính theo MB (mặc định: 2048 = 2GB, tối thiểu 32)")
    parser.add_argument("--dest", default="/media", help="Thư mục đích trên thẻ SD (mặc định: /media)")
    args = parser.parse_args()

    if args.size_mb < 32:
        print("Lỗi: FAT32 cần dung lượng tối thiểu 32 MB.", file=sys.stderr)
        return 1

    mkfs = shutil.which("mkfs.vfat") or shutil.which("mkfs.fat")
    mmd = shutil.which("mmd")
    mcopy = shutil.which("mcopy")
    if not mkfs or not mmd or not mcopy:
        print(
            "Thiếu công cụ tạo FAT32 (mkfs.vfat / mmd / mcopy).\n"
            "Hãy chạy trong WSL/Linux sau khi cài:\n"
            "  sudo apt update && sudo apt install -y dosfstools mtools",
            file=sys.stderr,
        )
        return 1

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    total_bytes = args.size_mb * 1024 * 1024
    with out.open("wb") as f:
        f.truncate(total_bytes)

    run([mkfs, "-F", "32", "-n", "ADSYNC", str(out)])

    # Tạo sẵn cấu trúc thư mục mà storage.cpp sử dụng
    for d in ("/media", "/tmp", "/events"):
        run([mmd, "-i", str(out), f"::{d}"])

    dest_dir = args.dest if args.dest.startswith("/") else "/" + args.dest
    if dest_dir not in ("/media", "/tmp", "/events"):
        run([mmd, "-i", str(out), f"::{dest_dir}"])

    for fp in args.files:
        src = Path(fp)
        if not src.is_file():
            print(f"Lỗi: Không tìm thấy tệp {src}", file=sys.stderr)
            return 1
        target = f"::{dest_dir.rstrip('/')}/{src.name}"
        run([mcopy, "-i", str(out), "-o", str(src), target])

    print(f"Xong: {out} ({args.size_mb} MB, FAT32)")
    print(f"Chạy QEMU kèm thẻ SD ảo: -drive file={out},if=sd,format=raw")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
