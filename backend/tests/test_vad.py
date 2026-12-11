import pytest

from app.services.audio.vad import VadGate


def test_vad_detects_speech_then_end_after_configured_silence() -> None:
    vad = VadGate(threshold=400, end_silence_ms=500)
    assert vad.update(100, 20) is None
    assert vad.update(700, 20) == "speech_started"
    assert vad.update(0, 200) is None
    assert vad.update(0, 300) == "speech_ended"
    assert vad.active is False


def test_vad_rejects_invalid_duration() -> None:
    with pytest.raises(ValueError):
        VadGate(100, 500).update(200, 0)


def test_adaptive_vad_does_not_raise_noise_floor_during_sustained_speech() -> None:
    vad = VadGate(threshold=300, end_silence_ms=600, adaptive=True)
    for _ in range(50):
        vad.update(200, 40)

    assert vad.update(800, 40) == "speech_started"
    speech_levels = (800, 1050, 700, 1200, 850, 600, 1100, 750)
    for frame in range(124):
        assert vad.update(speech_levels[frame % len(speech_levels)], 40) is None

    assert vad.active
    assert vad.noise_floor < 250
    for _ in range(14):
        assert vad.update(200, 40) is None
    assert vad.update(200, 40) == "speech_ended"
