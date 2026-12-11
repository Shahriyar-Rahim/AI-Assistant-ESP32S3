import pytest

from app.services.wake_word.transcript import matches_wake_phrase


@pytest.mark.parametrize("text", [
    "Hey Buddy", "hey, buddy.", "Hey buddy what time is it", "hi buddy", "Hey Body", "heybuddy", "Buddy", "a buddy",
])
def test_wake_phrase_variants_match(text):
    assert matches_wake_phrase(text)


@pytest.mark.parametrize("text", ["", "what time is it", "hello there everyone", "the weather is nice today", "my friend is a bad guy"])
def test_unrelated_speech_does_not_match(text):
    assert not matches_wake_phrase(text)


def test_wake_transcription_keeps_quiet_low_confidence_phrase(monkeypatch) -> None:
    from types import SimpleNamespace

    import numpy as np

    from app.services.wake_word import transcript as wake_transcript

    class FakeModel:
        def transcribe(self, _waveform, **kwargs):
            assert kwargs["beam_size"] == 3
            assert kwargs["no_speech_threshold"] == 0.8
            assert kwargs["log_prob_threshold"] == -1.5
            return [
                SimpleNamespace(text=" hey buddy ", no_speech_prob=0.7, avg_logprob=-1.3),
            ], SimpleNamespace(language="en")

    monkeypatch.setattr(wake_transcript, "_load_model", lambda *_args: FakeModel())
    pcm = np.full(16_000, 500, dtype="<i2").tobytes()

    transcript = wake_transcript.transcribe_wake_segment_sync(pcm, "hey buddy")

    assert transcript == "hey buddy"


def test_adaptive_vad_detects_speech_over_loud_room_noise() -> None:
    from app.services.audio.vad import VadGate

    fixed = VadGate(450, 900)
    adaptive = VadGate(450, 900, adaptive=True)
    events = {"fixed": [], "adaptive": []}
    levels = [900] * 400 + [4500] * 30 + [900] * 80  # 20 ms frames: noise, speech, noise
    for level in levels:
        for name, gate in (("fixed", fixed), ("adaptive", adaptive)):
            transition = gate.update(level, 20)
            if transition:
                events[name].append(transition)
    assert events["fixed"] == ["speech_started"]  # stuck active: never sees the speech start or end
    assert events["adaptive"] == ["speech_started", "speech_ended"] or events["adaptive"][-2:] == ["speech_started", "speech_ended"]


def test_adaptive_vad_detects_moderate_speech_over_quiet_room_noise() -> None:
    from app.services.audio.vad import VadGate

    vad = VadGate(300, 600, adaptive=True)
    for _ in range(100):
        assert vad.update(200, 20) is None

    assert vad.update(400, 20) == "speech_started"
    transition = None
    for _ in range(30):
        transition = vad.update(200, 20)
    assert transition == "speech_ended"


def test_vad_reset_clears_stuck_state() -> None:
    from app.services.audio.vad import VadGate

    gate = VadGate(450, 900)
    gate.update(1000, 20)
    gate.reset()
    assert gate.update(1000, 20) == "speech_started"
