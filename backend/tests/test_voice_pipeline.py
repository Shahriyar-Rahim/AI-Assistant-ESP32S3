from __future__ import annotations

import asyncio
import struct
from dataclasses import replace
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import TypedDict

import pytest
from fastapi.testclient import TestClient

from app.core.config import Settings
from app.main import create_app
from app.models import Device, User, VoiceEnrollment, VoiceInteraction, VoiceLearningProfile
from app.services.audio.verification import VerificationResult
from app.services.assistant import orchestrator
from app.services.biometric import speaker
from app.services.assistant.personalization import learned_instructions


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


def test_voice_switch_is_saved_per_device_and_selects_matching_tts(tmp_path, monkeypatch) -> None:
    synthesized: list[tuple[str, str]] = []

    async def synthesize(_text, _model, voice, instructions):
        synthesized.append((voice, instructions))
        return bytes(640)

    monkeypatch.setattr(orchestrator, "synthesize_pcm", synthesize)
    application = create_app(_settings(tmp_path))
    websocket = RecordingWebSocket()
    device_id = "voice-choice-device"

    with TestClient(application):
        with application.state.db_factory() as db:
            db.add(Device(id=device_id, name="Voice choice test", credential_hash="a" * 64))
            db.commit()
        response = asyncio.run(orchestrator._resolve(
            application, device_id, "test-user", "switch to male voice",
        ))
        asyncio.run(orchestrator._speak(application, websocket, device_id, response))

    assert "male voice" in response
    assert synthesized[0][0] == "onyx"
    assert "male" in synthesized[0][1].lower()
    with application.state.db_factory() as db:
        assert db.get(Device, device_id).config["assistant_voice_gender"] == "male"


def test_generic_voice_change_toggles_to_other_voice_and_selects_local_tts(tmp_path, monkeypatch) -> None:
    selected_genders: list[str] = []

    async def local_tts(_text, _language, gender):
        selected_genders.append(gender)
        return bytes(640)

    monkeypatch.setattr(orchestrator, "synthesize_local_pcm", local_tts)
    settings = replace(_settings(tmp_path), tts_provider="local")
    application = create_app(settings)
    websocket = RecordingWebSocket()
    device_id = "generic-voice-change-device"

    with TestClient(application):
        with application.state.db_factory() as db:
            db.add(Device(id=device_id, name="Voice toggle test", credential_hash="a" * 64))
            db.commit()
        response = asyncio.run(orchestrator._resolve(
            application, device_id, "test-user", "change your voice",
        ))
        asyncio.run(orchestrator._speak(application, websocket, device_id, response))

    assert "male voice" in response
    assert selected_genders == ["male"]
    with application.state.db_factory() as db:
        assert db.get(Device, device_id).config["assistant_voice_gender"] == "male"


def test_voice_preference_avoids_ai_and_unavailable_voice_learning(
    tmp_path, monkeypatch,
) -> None:
    selected_genders: list[str] = []

    async def transcribe(*_args):
        return "switch to male voice", {
            "provider": "test",
            "model": "fixture",
            "language": "en",
        }

    async def local_tts(_text, _language, gender):
        selected_genders.append(gender)
        return bytes(640)

    def must_not_run(*_args, **_kwargs):
        raise AssertionError("a direct voice-preference command must bypass fallbacks")

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "synthesize_local_pcm", local_tts)
    monkeypatch.setattr(orchestrator, "_schedule_owner_voice_learning", must_not_run)
    monkeypatch.setattr(orchestrator.private_memory, "route", must_not_run)
    monkeypatch.setattr(orchestrator.private_memory, "semantic_recall", must_not_run)
    monkeypatch.setattr(orchestrator, "_ai_fallback", must_not_run)
    application = create_app(replace(_settings(tmp_path), tts_provider="local"))
    device_id = "fast-voice-preference-device"

    with TestClient(application):
        with application.state.db_factory() as db:
            db.add(Device(id=device_id, name="Fast voice test", credential_hash="a" * 64))
            db.commit()
        websocket = RecordingWebSocket()
        asyncio.run(orchestrator.process_command_audio(
            application, websocket, device_id, struct.pack("<16000h", *([1000] * 16_000)),
        ))

    assert selected_genders == ["male"]
    assert any(
        message.get("payload", {}).get("text", "").startswith("Done. I'm using a warm male voice")
        for message in websocket.messages
    )


def test_gemini_tts_uses_gender_specific_voices(tmp_path) -> None:
    settings = replace(_settings(tmp_path), tts_provider="gemini")
    assert orchestrator._tts_voice_for_gender(settings, "female") == "Kore"
    assert orchestrator._tts_voice_for_gender(settings, "male") == "Charon"


def test_local_tts_fallback_preserves_saved_device_voice(tmp_path, monkeypatch) -> None:
    from app.services.tts.openai_api import TTSServiceError

    selected_genders: list[str] = []

    async def cloud_tts_fails(*_args):
        raise TTSServiceError("cloud unavailable")

    async def local_tts(_text, _language, gender):
        selected_genders.append(gender)
        return bytes(640)

    monkeypatch.setattr(orchestrator, "synthesize_pcm", cloud_tts_fails)
    monkeypatch.setattr(orchestrator, "synthesize_local_pcm", local_tts)
    application = create_app(_settings(tmp_path))
    device_id = "local-voice-fallback-device"

    with TestClient(application):
        with application.state.db_factory() as db:
            db.add(Device(
                id=device_id,
                name="Local voice fallback test",
                credential_hash="a" * 64,
                config={"assistant_voice_gender": "male"},
            ))
            db.commit()
        asyncio.run(orchestrator._speak(
            application, RecordingWebSocket(), device_id, "A short voice fallback test.",
        ))

    assert selected_genders == ["male"]


def test_voice_commands_record_personalization_only_after_opt_in(tmp_path, monkeypatch) -> None:
    from cryptography.fernet import Fernet

    key = Fernet.generate_key().decode()
    settings = replace(_settings(tmp_path), voice_encryption_key=key)
    application = create_app(settings)

    async def transcribe(*_args):
        return "please help me plan my day", {
            "provider": "test",
            "model": "fixture",
            "language": "en",
        }

    async def resolve(*_args):
        return "Sure, let's plan it."

    async def speak(*_args):
        return None

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_resolve", resolve)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator, "_schedule_owner_voice_learning", lambda *_args: None)
    pcm = struct.pack("<32000h", *([1000] * 32_000))

    with TestClient(application):
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            db.add(VoiceLearningProfile(user_id=owner.id, enabled=False))
            db.commit()
        asyncio.run(orchestrator.process_command_audio(
            application, RecordingWebSocket(), "personalization-device", pcm,
        ))
        with application.state.db_factory() as db:
            assert db.query(VoiceInteraction).count() == 0
            owner = db.query(User).filter(User.username == "admin").one()
            profile = db.get(VoiceLearningProfile, owner.id)
            profile.enabled = True
            db.commit()
        asyncio.run(orchestrator.process_command_audio(
            application, RecordingWebSocket(), "personalization-device", pcm,
        ))
        with application.state.db_factory() as db:
            interaction = db.query(VoiceInteraction).one()
            owner = db.query(User).filter(User.username == "admin").one()
            interaction.created_at = datetime.now(timezone.utc) - timedelta(days=1)
            db.commit()
        asyncio.run(orchestrator.process_command_audio(
            application, RecordingWebSocket(), "personalization-device", pcm,
        ))
        with application.state.db_factory() as db:
            assert db.query(VoiceInteraction).count() == 2
            owner = db.query(User).filter(User.username == "admin").one()
            instructions = learned_instructions(
                application.state.db_factory,
                user_id=owner.id,
            )

    assert "recurring days of use" in instructions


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

    encryption_key = Fernet.generate_key().decode()
    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", encryption_key)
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


def test_inactive_recognition_runs_commands_and_schedules_passive_learning(
    tmp_path: Path, monkeypatch,
) -> None:
    spoken: list[str] = []
    learned: list[tuple[str, bytes]] = []

    async def transcribe(*_args):
        return "what time is it", {
            "provider": "test",
            "model": "fixture",
            "language": "en",
        }

    async def resolve(_application, _device_id, _user_id, transcript, _websocket):
        assert transcript == "what time is it"
        return "It is noon."

    async def speak(_application, _websocket, _device_id, text):
        spoken.append(text)

    def schedule_learning(_application, user_id, _device_id, pcm):
        learned.append((user_id, pcm))

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator, "_resolve", resolve)
    monkeypatch.setattr(orchestrator, "_schedule_owner_voice_learning", schedule_learning)
    application = create_app(_settings(tmp_path))
    websocket = RecordingWebSocket()
    pcm = struct.pack("<32000h", *([1000] * 32_000))

    with TestClient(application):
        asyncio.run(orchestrator.process_command_audio(
            application, websocket, "inactive-voice-device", pcm,
        ))

    assert spoken == ["It is noon."]
    assert len(learned) == 1
    assert len(learned[0][0]) > 0
    assert learned[0][1] == pcm
    assert any(message["type"] == "audio.transcription" for message in websocket.messages)


def test_legacy_voice_profile_does_not_verify_commands_until_security_is_activated(
    tmp_path: Path, monkeypatch,
) -> None:
    from cryptography.fernet import Fernet

    encryption_key = Fernet.generate_key().decode()
    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", encryption_key)
    spoken: list[str] = []

    async def transcribe(*_args):
        return "what time is it", {"provider": "test", "model": "fixture", "language": "en"}

    async def resolve(_application, _device_id, _user_id, _transcript, _websocket):
        return "It is noon."

    async def speak(_application, _websocket, _device_id, text):
        spoken.append(text)

    def verification_must_not_run(*_args, **_kwargs):
        raise AssertionError("legacy enrollment must not enable speaker verification")

    application = create_app(_settings(tmp_path))
    legacy_embedding = Fernet(encryption_key.encode()).encrypt(
        struct.pack("<256f", 1.0, *([0.0] * 255))
    ).decode()
    pcm = struct.pack("<32000h", *([1000] * 32_000))

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_resolve", resolve)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator, "verify_command_audio", verification_must_not_run)
    monkeypatch.setattr(orchestrator, "_schedule_owner_voice_learning", lambda *_args: None)

    with TestClient(application):
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            db.add(VoiceEnrollment(
                user_id=owner.id,
                encrypted_embedding=legacy_embedding,
                model_name="legacy-test",
            ))
            db.commit()
        websocket = RecordingWebSocket()
        asyncio.run(orchestrator.process_command_audio(
            application, websocket, "legacy-voice-device", pcm,
        ))

    assert spoken == ["It is noon."]
    assert any(message["type"] == "audio.transcription" for message in websocket.messages)
    assert not any(message["type"] == "biometric.result" for message in websocket.messages)


@pytest.mark.parametrize("phrase", ["use voice security", "turn on voice security"])
def test_voice_security_requires_an_explicit_activation_phrase(phrase: str) -> None:
    assert orchestrator._voice_training_command(phrase) == "activate"


@pytest.mark.parametrize("phrase", ["turn off voice security", "disable voice recognition"])
def test_voice_security_can_be_explicitly_disabled(phrase: str) -> None:
    assert orchestrator._voice_training_command(phrase) == "deactivate"


def test_active_voice_security_can_be_disabled_without_comparing_the_deactivation_phrase(
    tmp_path: Path, monkeypatch,
) -> None:
    from cryptography.fernet import Fernet

    encryption_key = Fernet.generate_key().decode()
    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", encryption_key)
    encrypted_profile = speaker._encode_profile(
        [(f"2026-01-{day:02}", struct.pack("<256f", 1.0, *([0.0] * 255)))
         for day in range(1, 8)],
        active=True,
        training=False,
    )
    spoken: list[str] = []

    async def transcribe(*_args):
        return "turn off voice security", {
            "provider": "test", "model": "fixture", "language": "en",
        }

    async def speak(_application, _websocket, _device_id, text):
        spoken.append(text)

    def verification_must_not_run(*_args, **_kwargs):
        raise AssertionError("an explicit security-off request must not be speaker-verified")

    monkeypatch.setattr(orchestrator, "_transcribe", transcribe)
    monkeypatch.setattr(orchestrator, "_speak", speak)
    monkeypatch.setattr(orchestrator, "verify_command_audio", verification_must_not_run)
    application = create_app(_settings(tmp_path))
    pcm = struct.pack("<32000h", *([1000] * 32_000))

    with TestClient(application):
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            db.add(VoiceEnrollment(
                user_id=owner.id,
                encrypted_embedding=encrypted_profile,
                model_name="test",
            ))
            db.commit()
            user_id = owner.id

        asyncio.run(orchestrator.process_command_audio(
            application, RecordingWebSocket(), "disable-security-device", pcm,
        ))

        with application.state.db_factory() as db:
            enrollment = db.get(VoiceEnrollment, user_id)
            assert enrollment is not None
            status = speaker.voice_profile_status(enrollment.encrypted_embedding)

    assert not status["active"]
    assert spoken == ["Voice security is off. I will continue normally and keep learning your voice."]


def test_passive_learning_stores_an_encrypted_daily_voice_sample(
    tmp_path: Path, monkeypatch,
) -> None:
    from cryptography.fernet import Fernet

    monkeypatch.setenv("VOICE_ENCRYPTION_KEY", Fernet.generate_key().decode())
    embedding = struct.pack("<256f", 1.0, *([0.0] * 255))
    monkeypatch.setattr(speaker, "_embedding", lambda _audio: embedding)
    monkeypatch.setattr(
        orchestrator, "append_enrollment_sample", speaker.append_enrollment_sample,
    )
    application = create_app(_settings(tmp_path))

    with TestClient(application):
        with application.state.db_factory() as db:
            owner = db.query(User).filter(User.username == "admin").one()
            user_id = owner.id

        pcm = struct.pack("<48000h", *([1000] * 48_000))
        orchestrator._learn_owner_voice_sample(application, user_id, "voice-device", pcm)

        with application.state.db_factory() as db:
            enrollment = db.get(VoiceEnrollment, user_id)
            assert enrollment is not None
            status = speaker.voice_profile_status(enrollment.encrypted_embedding)

    assert not status["active"]
    assert status["training"]
    assert status["sample_count"] == 1
    assert status["training_days"] == 1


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
