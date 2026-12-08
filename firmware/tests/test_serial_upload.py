import importlib.util
from pathlib import Path

import pytest


SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "upload_sd_card.py"
SPEC = importlib.util.spec_from_file_location("upload_sd_card", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
upload_sd_card = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(upload_sd_card)


@pytest.mark.parametrize(
    "relative_path",
    [
        "models/wn10_en_heybuddy/wn10_data",
        "audio/sd_inserted.wav",
        "kb/commands.txt",
        "kb_index.csv",
    ],
)
def test_serial_upload_accepts_supported_sd_paths(tmp_path: Path, relative_path: str) -> None:
    source = tmp_path / "source"
    source.mkdir()
    path = source.joinpath(*relative_path.split("/"))
    assert upload_sd_card.relative_upload_path(path, source) == relative_path


@pytest.mark.parametrize(
    "relative_path",
    ["notes.txt", "models/../notes.txt", "models/hidden file.bin", "models"],
)
def test_serial_upload_rejects_unsupported_sd_paths(tmp_path: Path, relative_path: str) -> None:
    source = tmp_path / "source"
    source.mkdir()
    path = source.joinpath(*relative_path.split("/"))
    with pytest.raises(ValueError, match="Unsupported SD destination path"):
        upload_sd_card.relative_upload_path(path, source)


def test_serial_upload_accepts_ready_message_from_device_log() -> None:
    class SerialOutput:
        def __init__(self) -> None:
            self.lines = iter(
                [
                    b"I (6200) device_upload: UPLOAD_READY\n",
                    b"UPLOAD_READY\n",
                ]
            )

        def readline(self) -> bytes:
            return next(self.lines)

    upload_sd_card.wait_for_reply(SerialOutput(), "UPLOAD_READY", 1)
