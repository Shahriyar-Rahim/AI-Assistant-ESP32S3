#!/usr/bin/env python3
"""Copy the ESP32 microSD speech-model directory to a PC over USB serial."""

import argparse
import binascii
import re
import sys
import time
from pathlib import Path

CHUNK_SIZE = 384
MAX_FILE_SIZE = 32 * 1024 * 1024
MAX_FILES = 256
SAFE_NAME = re.compile(r"[A-Za-z0-9._-]+\Z")


def safe_name(name: str) -> bool:
    return bool(SAFE_NAME.fullmatch(name)) and name not in {".", ".."}


def parse_data_line(line: str, expected_offset: int, expected_length: int) -> bytes:
    fields = line.split(" ", 4)
    if len(fields) != 5 or fields[0] != "DATA":
        raise ValueError("Malformed SD data response")
    try:
        offset = int(fields[1])
        length = int(fields[2])
        checksum = int(fields[3], 16)
        data = bytes.fromhex(fields[4])
    except ValueError as error:
        raise ValueError("Malformed SD data response") from error
    if offset != expected_offset or length != expected_length or len(data) != expected_length:
        raise ValueError("SD data response has an unexpected offset or length")
    if binascii.crc32(data) & 0xFFFFFFFF != checksum:
        raise ValueError("SD data chunk checksum mismatch")
    return data


def read_response_line(port, deadline: float) -> str:
    while time.monotonic() < deadline:
        raw_line = port.readline()
        if not raw_line:
            continue
        line = raw_line.decode("ascii", errors="replace").strip()
        if line.startswith("ERR "):
            raise RuntimeError(f"ESP32 SD read failed: {line[4:]}")
        return line
    raise TimeoutError("Timed out waiting for an ESP32 serial response")


def wait_for_ready(port, timeout: float = 60) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = read_response_line(port, deadline)
        if line == "UPLOAD_READY" or line.endswith("device_upload: UPLOAD_READY"):
            return
    raise TimeoutError("Timed out waiting for the ESP32 serial transfer service")


def list_directory(port, relative_path: str) -> list[tuple[str, bool, int]]:
    port.write(f"SDLS {relative_path}\n".encode("ascii"))
    port.flush()
    deadline = time.monotonic() + 15
    entries: list[tuple[str, bool, int]] = []
    while True:
        line = read_response_line(port, deadline)
        if line == "LIST_END":
            return entries
        if line.startswith("DIR "):
            name = line[4:]
            if not safe_name(name):
                raise ValueError(f"ESP32 returned an unsafe directory name: {name!r}")
            entries.append((name, True, 0))
        elif line.startswith("FILE "):
            fields = line.split()
            if len(fields) != 3 or not safe_name(fields[1]):
                raise ValueError(f"ESP32 returned an invalid file entry: {line!r}")
            size = int(fields[2])
            if size < 0 or size > MAX_FILE_SIZE:
                raise ValueError(f"File size is outside the supported range: {fields[1]}")
            entries.append((fields[1], False, size))
        if len(entries) > MAX_FILES:
            raise ValueError("ESP32 directory contains too many entries")


def read_chunk(port, relative_path: str, offset: int, length: int) -> bytes:
    last_error: Exception | None = None
    for _ in range(3):
        port.write(f"SDREAD {relative_path} {offset} {length}\n".encode("ascii"))
        port.flush()
        deadline = time.monotonic() + 5
        try:
            while True:
                line = read_response_line(port, deadline)
                if line.startswith("DATA "):
                    return parse_data_line(line, offset, length)
        except (TimeoutError, ValueError) as error:
            last_error = error
    raise RuntimeError(f"Could not read {relative_path} at offset {offset}: {last_error}")


def collect_files(port, relative_path: str = "models") -> list[tuple[str, int]]:
    files: list[tuple[str, int]] = []
    pending = [relative_path]
    while pending:
        directory = pending.pop()
        for name, is_directory, size in list_directory(port, directory):
            child_path = f"{directory}/{name}"
            if is_directory:
                pending.append(child_path)
            else:
                files.append((child_path, size))
                if len(files) > MAX_FILES:
                    raise ValueError("ESP32 model directory contains too many files")
    return sorted(files)


def download_file(port, relative_path: str, size: int, destination: Path) -> None:
    target = destination.joinpath(*relative_path.split("/"))
    target.parent.mkdir(parents=True, exist_ok=True)
    temporary = target.with_name(target.name + ".part")
    try:
        with temporary.open("wb") as output:
            offset = 0
            while offset < size:
                length = min(CHUNK_SIZE, size - offset)
                output.write(read_chunk(port, relative_path, offset, length))
                offset += length
        temporary.replace(target)
    except Exception:
        temporary.unlink(missing_ok=True)
        raise
    print(f"Downloaded {relative_path} ({size:,} bytes)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Serial port, e.g. /dev/ttyACM0")
    parser.add_argument("--destination", required=True, type=Path, help="Directory to save the model files")
    parser.add_argument("--baud", type=int, default=115200)
    args = parser.parse_args()
    if args.baud <= 0:
        parser.error("--baud must be positive")

    try:
        import serial
    except ImportError:
        print("Missing pyserial. Install it with: python -m pip install pyserial", file=sys.stderr)
        return 2

    destination = args.destination.resolve()
    try:
        with serial.Serial(args.port, args.baud, timeout=1, write_timeout=10) as port:
            wait_for_ready(port)
            files = collect_files(port)
            if not files:
                raise RuntimeError("The ESP32 SD card has no files under /sd/models")
            print(f"ESP32 reports {len(files)} model file(s).")
            for relative_path, size in files:
                download_file(port, relative_path, size, destination)
    except (OSError, RuntimeError, TimeoutError, ValueError) as error:
        print(f"SD card download failed: {error}", file=sys.stderr)
        return 1
    print(f"Copied {len(files)} file(s) to {destination}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
