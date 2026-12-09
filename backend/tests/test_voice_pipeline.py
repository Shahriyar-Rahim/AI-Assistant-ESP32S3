from __future__ import annotations

import asyncio
import struct
from dataclasses import replace
from pathlib import Path
from typing import TypedDict

from fastapi.testclient import TestClient

from app.core.config import Settings
from app.main import create_app
from app.models import User, VoiceEnrollment
from app.services.audio.verification import VerificationResult
from app.services.assistant import orchestrator


class _VerificationKwargs(TypedDict):
    device_id: str
    threshold: float
    anti_spoof_model_path: str
    anti_spoof_threshold: float


def _settings(tmp_path: Path) -> Settings:
    return Settings(
        database_url=f"sqlite:///{tmp_path / 'voice-pipeline.db'}",
        device_token="device-test",
        simulator_token="sim-test",
        allowed_origins=(),
        max_audio_frame_bytes=4096,
        vad_rms_threshold=450,
        vad_end_silence_ms=900,
        auth_signing_secret="test-signing-secret-that-is-long-enough",
        bootstrap_admin_username="admin",
        bootstrap_admin_password="test-password-that-is-long",
    )


class RecordingWebSocket:
    def __init__(self) -> None:
        self.messages: list[dict] = []
        self.binary_messages: list[bytes] = []

    async def send_json(self, message: dict) -> None:
        self.messages.append(message)

    async def send_bytes(self, message: bytes) -> None:
        self.binary_messages.append(message)


def _allow_owner_voice(monkeypatch) -> None:
    monkeypatch.setattr(
        orchestrator,
        "verify_command_audio",
        lambda _factory, **kwargs: VerificationResult(
            True, "verified", 0.99, kwargs["owner_user_id"],
        ),
    )


def test_owner_matched_voice_command_reaches_action_and_synchronized_tts(tmp_path, monkeypatch) -> None:
    async def transcribe(*_args):
        return "What's on my calendar?", {
            "provider": "test",
            "model": "fixture",
            "language": "en",
        }

    async def synthesize(*_args):
        return bytes(640)

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "synthesize_pcm", synthesize)
    application = create_app(_settings(tmp_path))

    with TestClient(application):
        _allow_owner_voice(monkeypatch)
        websocket = RecordingWebSocket()
        asyncio.run(orchestrator.process_command_audio(
            application,
            websocket,
            "voice-device",
            struct.pack("<48000h", *([1000] * 48_000)),
        ))

    message_types = [message["type"] for message in websocket.messages]
    assert "biometric.result" not in message_types
    assert "audio.transcription" in message_types
    assert "display.state" in message_types
    assert "tts.start" in message_types
    assert "tts.end" in message_types
    assert websocket.binary_messages == [bytes(640)]


def test_missing_owner_profile_can_start_spoken_training(tmp_path: Path, monkeypatch) -> None:
    from cryptography.fernet import Fernet

    spoken: list[str] = []

    async def transcribe(*_args):
        return "Hey, let's train you to learn my voice", {
            "provider": "test",
            "model": "fixture",
            "language": "en",
        }

    async def speak(_application, _websocket, _device_id, text):
        spoken.append(text)

    def verification_must_not_run(*_args, **_kwargs):
        raise AssertionError("voice training must be reachable before activation")

    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", Fernet.generate_key().decode())
    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator, "verify_command_audio", verification_must_not_run)
    application = create_app(replace(_settings(tmp_path), biometric_mode="enforce"))
    websocket = RecordingWebSocket()
    pcm = struct.pack("<32000h", *([1000] * 32_000))

    with TestClient(application):
        asyncio.run(orchestrator.process_command_audio(
            application, websocket, f"voice-device-{tmp_path.name}", pcm,
        ))
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            enrollment = db.get(VoiceEnrollment, owner.id)
            assert enrollment is not None
            from app.services.biometric.speaker import voice_profile_status
            status = voice_profile_status(enrollment.encrypted_embedding)

    assert len(spoken) == 1
    assert "training is on" in spoken[0]
    assert status["training"] and not status["active"]
    assert status["sample_count"] == 0
    assert not any(message["type"] == "biometric.result" for message in websocket.messages)


def test_inactive_recognition_does_not_run_regular_voice_actions(tmp_path: Path, monkeypatch) -> None:
    spoken: list[str] = []

    async def transcribe(*_args):
        return "remember that my door code is 1234", {
            "provider": "test",
            "model": "fixture",
            "language": "en",
        }

    async def speak(_application, _websocket, _device_id, text):
        spoken.append(text)

    def action_must_not_run(*_args, **_kwargs):
        raise AssertionError("ordinary actions must wait until voice recognition is activated")

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator, "_resolve", action_must_not_run)
    application = create_app(_settings(tmp_path))
    websocket = RecordingWebSocket()
    pcm = struct.pack("<32000h", *([1000] * 32_000))

    with TestClient(application):
        asyncio.run(orchestrator.process_command_audio(
            application, websocket, "inactive-voice-device", pcm,
        ))

    assert len(spoken) == 1
    assert "recognition is off" in spoken[0]
    assert not any(message["type"] == "audio.transcription" for message in websocket.messages)


def test_owner_filter_compares_only_primary_admin_embedding(tmp_path: Path, monkeypatch) -> None:
    from app.services.audio.verification import ReplayGuard, verify_command_audio
    import app.services.audio.verification as verification

    application = create_app(_settings(tmp_path))
    pcm = struct.pack("<16000h", *([1500, -1500] * 8000))
    compared: list[str] = []
    with TestClient(application):
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            other = User(username="other", password_hash="test", role="admin")
            db.add(other)
            db.flush()
            owner_id, other_id = owner.id, other.id
            db.add_all([
                VoiceEnrollment(user_id=owner_id, encrypted_embedding="owner-embedding", model_name="test"),
                VoiceEnrollment(user_id=other_id, encrypted_embedding="other-embedding", model_name="test"),
            ])
            db.commit()

        owner_score = 0.90

        def compare(_audio: bytes, embedding: str) -> float:
            compared.append(embedding)
            return owner_score if embedding == "owner-embedding" else 0.99

        monkeypatch.setattr(verification, "compare_voice", compare)
        result = verify_command_audio(
            application.state.db_factory,
            device_id="owner-filter",
            pcm=pcm,
            threshold=0.75,
            replay_guard=ReplayGuard(),
            anti_spoof_model_path="",
            anti_spoof_threshold=0.8,
            require_enrollment=False,
            owner_user_id=owner_id,
        )
        owner_score = 0.60
        rejected = verify_command_audio(
            application.state.db_factory,
            device_id="owner-filter",
            pcm=struct.pack("<16000h", *([1600, -1600] * 8000)),
            threshold=0.75,
            replay_guard=ReplayGuard(),
            anti_spoof_model_path="",
            anti_spoof_threshold=0.8,
            require_enrollment=False,
            owner_user_id=owner_id,
        )

    assert result.accepted and result.user_id == owner_id
    assert not rejected.accepted and rejected.reason == "speaker_not_verified"
    assert compared == ["owner-embedding", "owner-embedding"]


def test_high_confidence_long_utterance_updates_encrypted_owner_embedding(tmp_path: Path, monkeypatch) -> None:
    application = create_app(_settings(tmp_path))
    with TestClient(application):
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            db.add(VoiceEnrollment(
                user_id=owner.id,
                encrypted_embedding="initial-embedding",
                model_name="test",
            ))
            db.commit()
            owner_id = owner.id

        monkeypatch.setattr(
            orchestrator,
            "adapt_enrollment",
            lambda audio, existing: "updated-embedding"
            if len(audio) > 0 and existing == "initial-embedding" else None,
        )
        pcm = struct.pack("<48000h", *([1000] * 48_000))
        assert orchestrator._adapt_owner_voice(application, owner_id, pcm)

        with application.state.db_factory() as db:
            enrollment = db.get(VoiceEnrollment, owner_id)
            assert enrollment is not None
            assert enrollment.encrypted_embedding == "updated-embedding"


def test_legacy_verification_helper_still_supports_enrollment_modes(tmp_path: Path, monkeypatch) -> None:
    from app.services.audio.verification import ReplayGuard, verify_command_audio
    import app.services.audio.verification as verification

    application = create_app(_settings(tmp_path))
    pcm = struct.pack("<16000h", *([1500, -1500] * 8000))
    kwargs: _VerificationKwargs = {
        "device_id": "d",
        "threshold": 0.75,
        "anti_spoof_model_path": "",
        "anti_spoof_threshold": 0.8,
    }
    with TestClient(application):
        strict = verify_command_audio(application.state.db_factory, pcm=pcm, replay_guard=ReplayGuard(), **kwargs)
        assert not strict.accepted

        monkeypatch.setattr(verification, "compare_voice", lambda *_args: 0.9)
        monkeypatch.setattr(
            verification, "bona_fide_score",
            lambda *_args: (_ for _ in ()).throw(AssertionError("soft mode must not run anti-spoofing")),
        )
        relaxed = verify_command_audio(
            application.state.db_factory, pcm=pcm, replay_guard=ReplayGuard(), require_enrollment=False, **kwargs
        )
        assert relaxed.accepted and relaxed.reason == "enrollment_not_required" and relaxed.user_id

        guard = ReplayGuard()
        assert verify_command_audio(application.state.db_factory, pcm=pcm, replay_guard=guard, require_enrollment=False, **kwargs).accepted
        assert verify_command_audio(application.state.db_factory, pcm=pcm, replay_guard=guard, require_enrollment=False, **kwargs).accepted

        from app.models import VoiceEnrollment
        with application.state.db_factory() as db:
            db.add(VoiceEnrollment(user_id=relaxed.user_id, encrypted_embedding="x", model_name="test"))
            db.commit()
        filtered = verify_command_audio(
            application.state.db_factory, pcm=pcm, replay_guard=ReplayGuard(), require_enrollment=False, **kwargs
        )
        assert filtered.accepted and filtered.reason == "verified"


def test_short_command_reaches_stt_after_owner_match(tmp_path: Path, monkeypatch) -> None:
    settings = replace(_settings(tmp_path), biometric_mode="enrolled_only")
    application = create_app(settings)
    spoken: list[str] = []

    async def transcribe(_application, _pcm):
        return "what time is it", {"provider": "test", "model": "test", "language": "en"}

    async def resolve(_application, _device_id, _user_id, transcript, _websocket):
        assert transcript == "what time is it"
        return "It is noon."

    async def speak(_application, _websocket, _device_id, text):
        spoken.append(text)

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_resolve", resolve)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    _allow_owner_voice(monkeypatch)

    websocket = RecordingWebSocket()
    pcm = struct.pack("<16000h", *([1500, -1500] * 8000))
    with TestClient(application):
        asyncio.run(orchestrator.process_command_audio(application, websocket, "short-command-device", pcm))

    assert any(message["type"] == "audio.transcription" for message in websocket.messages)
    assert not any(
        message["type"] == "biometric.result" and not message["payload"]["accepted"]
        for message in websocket.messages
    )
    assert spoken == ["It is noon."]


def test_game_letter_and_empty_transcript(tmp_path: Path, monkeypatch) -> None:
    application = create_app(_settings(tmp_path))
    transcripts = iter(["A", ""])
    resolved: list[str] = []
    spoken: list[str] = []

    async def transcribe(*_args):
        return next(transcripts), {"provider": "test", "model": "test", "language": "en"}

    async def resolve(_app, _device, _user, transcript, _socket):
        resolved.append(transcript)
        return "No, A is not in the word. Try another letter."

    async def speak(_app, _socket, _device, text):
        spoken.append(text)

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_resolve", resolve)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    websocket = RecordingWebSocket()
    with TestClient(application):
        _allow_owner_voice(monkeypatch)
        application.state.device_games["dev"] = True
        asyncio.run(orchestrator.process_command_audio(application, websocket, "dev", bytes(32000)))
        asyncio.run(orchestrator.process_command_audio(application, websocket, "dev", bytes(32000)))

    assert resolved == ["A"]
    assert "Try another letter" in spoken[0]
    assert "try your guess again" in spoken[1]
    assert application.state.device_games["dev"]


def test_unrecognized_game_speech_prompts_retry_without_ending_game(tmp_path: Path, monkeypatch) -> None:
    application = create_app(_settings(tmp_path))
    spoken: list[str] = []

    async def transcribe(*_args):
        raise ValueError("speech was not recognized")

    async def speak(_app, _socket, _device, text):
        spoken.append(text)

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    websocket = RecordingWebSocket()
    with TestClient(application):
        _allow_owner_voice(monkeypatch)
        with application.state.db_factory() as db:
            user_id = db.query(User).filter(User.username == "admin").one().id
        application.state.device_games["dev"] = True
        asyncio.run(orchestrator.process_command_audio(application, websocket, "dev", bytes(32000)))

    assert application.state.device_games["dev"]
    assert spoken == ["I didn't catch that. Please try your guess again."]
    assert not any(m["type"] == "animation.state" and m["payload"].get("state") == "idle"
                   for m in websocket.messages)


def test_private_memory_voice_command_no_longer_requires_speaker_verification(tmp_path: Path, monkeypatch) -> None:
    from cryptography.fernet import Fernet
    from app.models import LearnedResponse

    settings = replace(_settings(tmp_path), voice_encryption_key=Fernet.generate_key().decode())
    application = create_app(settings)
    spoken: list[str] = []
    transcript = "remember that my home is near the park"
    semantic_calls = []

    async def transcribe(*_args):
        return transcript, {"provider": "test", "model": "test", "language": "en"}

    async def speak(_app, _socket, _device, text):
        spoken.append(text)

    async def semantic(_factory, _settings, current_user, text):
        semantic_calls.append((current_user, text))
        return "semantic result"

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator.private_memory, "semantic_recall", semantic)
    with TestClient(application):
        _allow_owner_voice(monkeypatch)
        with application.state.db_factory() as db:
            user_id = db.query(User).filter(User.username == "admin").one().id
        websocket = RecordingWebSocket()
        asyncio.run(orchestrator.process_command_audio(application, websocket, "dev", bytes(32000)))
        assert "saved" in spoken[-1]
        with application.state.db_factory() as db:
            assert db.query(LearnedResponse).filter_by(kind="private_fact").count() == 1
        transcript = "What is my favorite fruit?"
        asyncio.run(orchestrator.process_command_audio(application, websocket, "dev", bytes(32000)))
        assert spoken[-1] == "semantic result"
        assert semantic_calls == [(user_id, transcript)]


def test_cloud_failure_uses_configured_local_ollama(tmp_path: Path, monkeypatch) -> None:
    from app.services.ai.providers import AIResult, ProviderRequestError

    calls = []

    class Cloud:
        async def complete(self, _messages, model):
            calls.append(("cloud", model))
            raise ProviderRequestError("HTTP 429")

    class Local:
        async def complete(self, messages, model):
            calls.append(("local", model))
            assert messages[-1]["content"] == "Explain gravity"
            return AIResult('{"kind":"reply","text":"Gravity pulls objects together."}', {}, model)

    settings = replace(_settings(tmp_path), default_ai_provider="gemini", ai_model="cloud-model",
                       ai_fallback_model="cloud-backup", ollama_fallback_model="local-model")
    application = create_app(settings)
    monkeypatch.setitem(orchestrator.PROVIDERS, "gemini", Cloud())
    monkeypatch.setitem(orchestrator.PROVIDERS, "ollama", Local())
    with TestClient(application):
        with application.state.db_factory() as db:
            user_id = db.query(User).filter(User.username == "admin").one().id
        reply, action = asyncio.run(orchestrator._ai_fallback(application, "Explain gravity", user_id))
    assert reply == "Gravity pulls objects together."
    assert action is None
    assert calls == [("cloud", "cloud-model"), ("cloud", "cloud-backup"), ("local", "local-model")]


def test_short_no_reaches_pending_list_followup(tmp_path: Path, monkeypatch) -> None:
    import time

    application = create_app(_settings(tmp_path))
    spoken = []

    async def transcribe(*_args):
        return "no", {"provider": "test", "model": "test", "language": "en"}

    async def speak(_app, _socket, _device, text):
        spoken.append(text)

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    with TestClient(application):
        with application.state.db_factory() as db:
            user_id = db.query(User).filter(User.username == "admin").one().id
        _allow_owner_voice(monkeypatch)
        application.state.pending_todo_lists["dev"] = (user_id, "list-id", "shopping", "confirm", time.monotonic() + 60)
        asyncio.run(orchestrator.process_command_audio(application, RecordingWebSocket(), "dev", bytes(32000)))
        assert "saved" in spoken[0]
        assert "dev" not in application.state.pending_todo_lists


def test_voice_volume_saves_and_rejects_non_admin(tmp_path: Path, monkeypatch) -> None:
    from app.models import Device

    application = create_app(_settings(tmp_path))
    with TestClient(application):
        with application.state.db_factory() as db:
            admin = db.query(User).filter(User.username == "admin").one()
            admin_id = admin.id
            db.add(User(username="viewer", password_hash="test", role="user"))
            db.add(Device(id="volume-device", name="Device", credential_hash="test", config={}))
            db.commit()
            viewer_id = db.query(User).filter(User.username == "viewer").one().id
        reply = asyncio.run(orchestrator._resolve_command(
            application, "volume-device", admin_id, "set volume to level fifty five"
        ))
        assert "55 percent" in reply and "reconnect" in reply
        with application.state.db_factory() as db:
            assert db.get(Device, "volume-device").config["volume"] == 55
        denied = asyncio.run(orchestrator._resolve_command(
            application, "volume-device", viewer_id, "set volume to 70"
        ))
        assert "administrator" in denied
        assert asyncio.run(orchestrator._resolve_command(
            application, "volume-device", admin_id, "set volume to 101"
        )).startswith("Volume must be")
