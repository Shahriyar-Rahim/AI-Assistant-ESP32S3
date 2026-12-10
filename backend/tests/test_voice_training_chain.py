from __future__ import annotations

import struct
import sys
from datetime import datetime, timedelta, timezone
from types import SimpleNamespace

import numpy as np
import pytest
from cryptography.fernet import Fernet

from app.services.biometric import speaker


def _vector(first: float, second: float = 0.0) -> bytes:
    return struct.pack("<256f", first, second, *([0.0] * 254))


def test_training_appends_daily_patterns_and_activation_keeps_the_chain(monkeypatch) -> None:
    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", Fernet.generate_key().decode())
    base = datetime(2026, 1, 1, tzinfo=timezone.utc)
    day_offset = [0]

    class Clock:
        @classmethod
        def now(cls, tz=None):
            current = base + timedelta(days=day_offset[0])
            return current if tz else current.replace(tzinfo=None)

    monkeypatch.setattr(speaker, "datetime", Clock)
    vector_a = _vector(1.0)
    vector_b = _vector(0.8, 0.6)
    monkeypatch.setattr(
        speaker,
        "_embedding",
        lambda _audio: vector_a if day_offset[0] == 0 else vector_b,
    )

    profile = speaker.create_training_profile()
    assert speaker.voice_profile_status(profile)["training_days"] == 0
    for day in range(7):
        day_offset[0] = day
        updated = speaker.append_enrollment_sample(b"wav", profile)
        assert updated is not None
        profile = updated

    original_samples = speaker._decode_profile(profile)[2]
    assert len(original_samples) == 7
    assert original_samples[0][1] == vector_a
    assert speaker.append_enrollment_sample(b"wav", profile) is None

    activated = speaker.set_voice_recognition_active(profile, True)
    status = speaker.voice_profile_status(activated)
    assert status["active"] is True
    assert status["training"] is False
    assert status["sample_count"] == 7
    assert speaker._decode_profile(activated)[2] == original_samples

    class Encoder:
        def embed_utterance(self, _waveform):
            return np.frombuffer(vector_b, dtype="<f4")

    monkeypatch.setattr(speaker, "_audio_array", lambda *_args, **_kwargs: (np.zeros(16000), 16000))
    monkeypatch.setattr(speaker, "_encoder", lambda: Encoder())
    monkeypatch.setitem(
        sys.modules,
        "resemblyzer",
        SimpleNamespace(preprocess_wav=lambda waveform, source_sr: waveform),
    )
    assert speaker.compare_voice(b"wav", activated) == pytest.approx(1.0)


def test_legacy_enrollment_is_readable_but_voice_recognition_starts_off(monkeypatch) -> None:
    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", Fernet.generate_key().decode())
    legacy = Fernet(speaker.os.getenv("VOICE_ENCRYPTION_KEY").encode()).encrypt(_vector(1.0)).decode()

    status = speaker.voice_profile_status(legacy)

    assert status["active"] is False
    assert status["training"] is False
    assert status["sample_count"] == 1
    assert status["training_days"] == 0


def test_recognition_cannot_activate_before_seven_training_days(monkeypatch) -> None:
    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", Fernet.generate_key().decode())
    profile = speaker.create_training_profile()

    with pytest.raises(ValueError, match="seven distinct training days"):
        speaker.set_voice_recognition_active(profile, True)
