import importlib.util
from pathlib import Path

import pytest


SCRIPT = Path(__file__).resolve().parents[1] / "upload_sd_card.py"
SPEC = importlib.util.spec_from_file_location("upload_sd_card", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
upload_sd_card = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(upload_sd_card)


class FakeSerial:
    def __init__(self, lines: list[str]) -> None:
        self.lines = iter(lines)

    def readline(self) -> bytes:
        return next(self.lines, "").encode("ascii")


def test_wait_for_reply_accepts_protocol_reply_after_log_prefix() -> None:
    port = FakeSerial(["I (16305) device_upload: ACK\n"])

    upload_sd_card.wait_for_reply(port, "ACK", timeout=1)


def test_wait_for_reply_reports_error_after_log_prefix() -> None:
    port = FakeSerial(["E (16305) device_upload: ERR WRITE\n"])

    with pytest.raises(RuntimeError, match="ESP32 rejected upload: WRITE"):
        upload_sd_card.wait_for_reply(port, "ACK", timeout=1)
