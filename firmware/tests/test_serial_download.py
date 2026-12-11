import importlib.util
import zlib
from pathlib import Path

import pytest


SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "download_sd_card.py"
SPEC = importlib.util.spec_from_file_location("download_sd_card", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
download_sd_card = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(download_sd_card)


def test_serial_download_decodes_a_valid_crc_checked_chunk() -> None:
    data = b"ESP32 SD read-back"
    line = f"DATA 384 {len(data)} {zlib.crc32(data):08x} {data.hex()}"
    assert download_sd_card.parse_data_line(line, 384, len(data)) == data


@pytest.mark.parametrize(
    "line",
    [
        "DATA 0 3 00000000 616263",
        "DATA 1 3 352441c2 616263",
        "DATA 0 2 352441c2 616263",
        "DATA 0 3 352441c2 61626",
    ],
)
def test_serial_download_rejects_bad_chunk_data(line: str) -> None:
    with pytest.raises(ValueError):
        download_sd_card.parse_data_line(line, 0, 3)


@pytest.mark.parametrize("name", ["..", ".", "../notes", "has space", "slash/name"])
def test_serial_download_rejects_unsafe_entry_names(name: str) -> None:
    assert not download_sd_card.safe_name(name)


def test_serial_download_accepts_sd_model_names() -> None:
    assert download_sd_card.safe_name("_MODEL_INFO_")
    assert download_sd_card.safe_name("wn10_data")
