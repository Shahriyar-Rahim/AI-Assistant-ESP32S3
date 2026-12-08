#!/usr/bin/env python3
"""Upload a directory to the ESP32-S3 SD card over its UART serial connection."""

import argparse
import hashlib
import re
import sys
import time
from collections import deque
from pathlib import Path

CHUNK_SIZE = 1024
MAX_FILE_SIZE = 32 * 1024 * 1024
SAFE_PATH = re.compile(r"[A-Za-z0-9._/-]+\Z")


def relative_upload_path(path: Path, source: Path) -> str:
    relative = path.relative_to(source).as_posix()
    parts = relative.split("/")
    if (
        not SAFE_PATH.fullmatch(relative)
        or any(part in ("", ".", "..") for part in parts)
        or not (
            relative.startswith(("models/", "audio/", "kb/"))
            or relative == "kb_index.csv"
        )
    ):
        raise ValueError(f"Unsupported SD destination path: {relative}")
    return relative


def file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source_file:
        for block in iter(lambda: source_file.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def wait_for_reply(port, expected: str, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    recent_lines: deque[str] = deque(maxlen=12)
    while time.monotonic() < deadline:
        line = port.readline().decode("ascii", errors="replace").strip()
        if line:
            recent_lines.append(line)
        if line == expected or (
            expected == "UPLOAD_READY" and line.endswith("device_upload: UPLOAD_READY")
        ):
            return
        if line.startswith("ERR "):
            raise RuntimeError(f"ESP32 rejected upload: {line[4:]}")
    detail = f"; recent device output: {' | '.join(recent_lines)}" if recent_lines else ""
    raise TimeoutError(f"Timed out waiting for ESP32 {expected} response{detail}")


def upload_file(port, path: Path, relative_path: str) -> None:
    size = path.stat().st_size
    if size > MAX_FILE_SIZE:
        raise ValueError(f"File exceeds 32 MiB ESP32 upload limit: {path}")
    digest = file_sha256(path)
    header = f"SDUP {relative_path} {size} {digest}\n".encode("ascii")
    port.write(header)
    port.flush()
    wait_for_reply(port, "READY", 20)

    with path.open("rb") as source_file:
        while block := source_file.read(CHUNK_SIZE):
            port.write(block)
            port.flush()
            wait_for_reply(port, "ACK", 20)
    wait_for_reply(port, "DONE", 20)
    print(f"Uploaded {relative_path} ({size:,} bytes)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Serial port, e.g. /dev/ttyUSB0 or COM5")
    parser.add_argument("--source", required=True, type=Path, help="Directory containing SD files")
    parser.add_argument("--baud", type=int, default=115200)
    args = parser.parse_args()
    source = args.source.resolve()
    if not source.is_dir():
        parser.error(f"Source directory does not exist: {source}")
    if args.baud <= 0:
        parser.error("--baud must be positive")

    files = sorted(path for path in source.rglob("*") if path.is_file() and not path.is_symlink())
    if not files:
        parser.error(f"No files found under: {source}")

    try:
        for path in files:
            relative_upload_path(path, source)
        import serial
    except ValueError as error:
        parser.error(str(error))
    except ImportError:
        print("Missing pyserial. Install it with: python -m pip install pyserial", file=sys.stderr)
        return 2

    try:
        with serial.Serial(args.port, args.baud, timeout=1, write_timeout=15) as port:
            wait_for_reply(port, "UPLOAD_READY", 60)
            for path in files:
                relative_path = relative_upload_path(path, source)
                upload_file(port, path, relative_path)
    except (OSError, RuntimeError, TimeoutError, ValueError) as error:
        print(f"Upload failed: {error}", file=sys.stderr)
        return 1
    print(f"Uploaded {len(files)} file(s) to the ESP32 SD card.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
