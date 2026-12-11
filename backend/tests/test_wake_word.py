import struct

from app.services.wake_word.detector import WakeWordDetector


def test_detector_normalizes_quiet_windows_before_inference() -> None:
    received: list[bytes] = []
    detector = WakeWordDetector(
        "unused",
        0.2,
        inference=lambda pcm: received.append(pcm) or {"heybuddy": 0.0},
    )

    detector.process(struct.pack("<1280h", *([1000] * 1280)))

    assert len(received) == 1
    assert struct.unpack("<h", received[0][:2])[0] == 3000


def test_detector_does_not_amplify_near_silence_or_loud_audio() -> None:
    windows = [
        struct.pack("<1280h", *([100] * 1280)),
        struct.pack("<1280h", *([4000] * 1280)),
    ]
    received: list[bytes] = []
    detector = WakeWordDetector(
        "unused",
        0.2,
        inference=lambda pcm: received.append(pcm) or {"heybuddy": 0.0},
    )

    for window in windows:
        detector.process(window)

    assert received == windows
