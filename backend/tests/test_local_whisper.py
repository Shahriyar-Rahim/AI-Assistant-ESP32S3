from types import SimpleNamespace

import numpy as np

from app.services.stt import local_whisper


def test_local_whisper_boosts_quiet_pcm_before_inference(monkeypatch) -> None:
    observed_peak = 0.0

    class FakeModel:
        def transcribe(self, waveform, **_kwargs):
            nonlocal observed_peak
            observed_peak = float(np.max(np.abs(waveform)))
            segment = SimpleNamespace(text=" hello ", no_speech_prob=0.1, avg_logprob=-0.2)
            return [segment], SimpleNamespace(language="en")

    monkeypatch.setattr(local_whisper, "_load_model", lambda *_args: FakeModel())
    pcm = np.full(16_000, 500, dtype="<i2").tobytes()

    transcript, metadata = local_whisper.transcribe_pcm_sync(pcm, language="en")

    assert transcript == "hello"
    assert observed_peak > 0.1
    assert metadata["provider"] == "faster-whisper"


def test_local_whisper_keeps_quiet_low_confidence_speech(monkeypatch) -> None:
    class FakeModel:
        def transcribe(self, _waveform, **kwargs):
            assert kwargs["beam_size"] == 3
            assert kwargs["no_speech_threshold"] == 0.8
            assert kwargs["log_prob_threshold"] == -1.5
            segment = SimpleNamespace(text=" turn on the light ", no_speech_prob=0.7, avg_logprob=-1.3)
            return [segment], SimpleNamespace(language="en")

    monkeypatch.setattr(local_whisper, "_load_model", lambda *_args: FakeModel())
    pcm = np.full(16_000, 500, dtype="<i2").tobytes()

    transcript, _ = local_whisper.transcribe_pcm_sync(pcm, language="en")

    assert transcript == "turn on the light"
