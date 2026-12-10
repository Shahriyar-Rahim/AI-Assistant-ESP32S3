from __future__ import annotations

import os
import base64
import json
import wave
from datetime import datetime, timezone
from functools import lru_cache
from io import BytesIO
from typing import Any


MODEL_NAME = "resemblyzer-voice-encoder"
VOICE_CHAIN_FORMAT = "voice-chain-v1"
MIN_VOICE_TRAINING_DAYS = 7


class BiometricUnavailable(RuntimeError):
    pass


def _fernet():
    key = os.getenv("VOICE_ENCRYPTION_KEY", "")
    if not key:
        raise BiometricUnavailable("VOICE_ENCRYPTION_KEY must be configured")
    try:
        from cryptography.fernet import Fernet
        return Fernet(key.encode())
    except ImportError as exc:
        raise BiometricUnavailable("install backend/requirements-voice.txt for encrypted voice embeddings") from exc
    except (ValueError, TypeError) as exc:
        raise BiometricUnavailable("VOICE_ENCRYPTION_KEY must be a valid Fernet key") from exc


@lru_cache(maxsize=1)
def _encoder():
    try:
        from resemblyzer import VoiceEncoder
        return VoiceEncoder(device="cpu", verbose=False)
    except (ImportError, OSError, RuntimeError) as exc:
        raise BiometricUnavailable(
            "install backend/requirements-voice.txt and provide the Resemblyzer model weights"
        ) from exc


def _audio_array(audio: bytes, min_seconds: float = 3.0, min_rms: float = 0.005):
    try:
        import numpy as np
    except ImportError as exc:
        raise BiometricUnavailable("install backend/requirements-voice.txt for voice embedding support") from exc
    try:
        with wave.open(BytesIO(audio), "rb") as wav:
            rate, channels, width, count = wav.getframerate(), wav.getnchannels(), wav.getsampwidth(), wav.getnframes()
            raw = wav.readframes(count)
    except (wave.Error, EOFError) as exc:
        raise ValueError("audio upload must be a valid PCM WAV file") from exc
    if channels not in (1, 2) or width not in (1, 2, 3, 4):
        raise ValueError("unsupported WAV channel count or sample width")
    if not 8_000 <= rate <= 96_000:
        raise ValueError("WAV sample rate must be between 8000 and 96000 Hz")
    if not min_seconds <= count / rate <= 20:
        raise ValueError(f"voice sample must be between {min_seconds} and 20 seconds")
    if width == 1:
        samples = (np.frombuffer(raw, dtype=np.uint8).astype(np.float32) - 128) / 128
    elif width == 2:
        samples = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768
    elif width == 3:
        octets = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
        values = octets[:, 0].astype(np.int32) | (octets[:, 1].astype(np.int32) << 8) | (octets[:, 2].astype(np.int32) << 16)
        values = (values ^ 0x800000) - 0x800000
        samples = values.astype(np.float32) / 8388608
    else:
        samples = np.frombuffer(raw, dtype="<i4").astype(np.float32) / 2147483648
    if channels == 2:
        samples = samples.reshape(-1, 2).mean(axis=1)
    # Remove DC offset (common on I2S MEMS microphones like INMP441)
    if samples.size > 0:
        samples = samples - float(np.mean(samples))
    rms = float(np.sqrt(np.mean(np.square(samples))))
    clipped = float(np.mean(np.abs(samples) >= 0.999))
    if rms < min_rms or clipped > 0.05:
        raise ValueError("voice sample audio quality is insufficient or clipped")
    target_count = round(len(samples) * 16_000 / rate)
    source_positions = np.arange(len(samples), dtype=np.float64)
    target_positions = np.arange(target_count, dtype=np.float64) * rate / 16_000
    normalized = np.interp(target_positions, source_positions, samples).astype(np.float32)
    return normalized, 16_000


def _embedding(audio: bytes):
    waveform, sample_rate = _audio_array(audio, min_seconds=3.0, min_rms=0.005)
    import numpy as np
    try:
        from resemblyzer import preprocess_wav
        processed = preprocess_wav(waveform, source_sr=sample_rate)
        embedding = np.asarray(_encoder().embed_utterance(processed), dtype="<f4")
    except BiometricUnavailable:
        raise
    except ImportError as exc:
        raise BiometricUnavailable(
            "install backend/requirements-voice.txt for voice embedding support"
        ) from exc
    except (ValueError, RuntimeError, OSError) as exc:
        raise BiometricUnavailable("voice embedding model could not process the sample") from exc
    if embedding.ndim != 1 or embedding.size < 10 or not np.isfinite(embedding).all():
        raise BiometricUnavailable("voice embedding model returned invalid data")
    norm = float(np.linalg.norm(embedding))
    if norm == 0:
        raise BiometricUnavailable("voice embedding model returned a zero vector")
    return (embedding / norm).astype("<f4").tobytes()


def _decode_profile(encrypted_profile: str) -> tuple[bool, bool, list[tuple[str | None, bytes]]]:
    import numpy as np
    from cryptography.fernet import InvalidToken

    try:
        plaintext = _fernet().decrypt(encrypted_profile.encode())
    except InvalidToken as exc:
        raise BiometricUnavailable("stored voice embedding could not be decrypted") from exc

    try:
        payload: Any = json.loads(plaintext)
    except (UnicodeDecodeError, json.JSONDecodeError):
        payload = None
    if isinstance(payload, dict) and payload.get("format") == VOICE_CHAIN_FORMAT:
        raw_samples = payload.get("samples")
        if not isinstance(raw_samples, list):
            raise BiometricUnavailable("stored voice chain is malformed")
        samples: list[tuple[str | None, bytes]] = []
        for item in raw_samples:
            if not isinstance(item, dict) or not isinstance(item.get("embedding"), str):
                raise BiometricUnavailable("stored voice chain sample is malformed")
            try:
                embedding = base64.b64decode(item["embedding"], validate=True)
            except ValueError as exc:
                raise BiometricUnavailable("stored voice chain sample is malformed") from exc
            vector = np.frombuffer(embedding, dtype="<f4")
            if vector.ndim != 1 or vector.size < 10 or not np.isfinite(vector).all():
                raise BiometricUnavailable("stored voice chain vector is invalid")
            day = item.get("day")
            if day is not None and not isinstance(day, str):
                raise BiometricUnavailable("stored voice chain date is invalid")
            samples.append((day, embedding))
        return bool(payload.get("active", False)), bool(payload.get("training", False)), samples

    vector = np.frombuffer(plaintext, dtype="<f4")
    if vector.ndim != 1 or vector.size < 10 or not np.isfinite(vector).all():
        raise BiometricUnavailable("stored voice embedding dimensions are invalid")
    return False, False, [(None, vector.astype("<f4").tobytes())]


def _encode_profile(
    samples: list[tuple[str | None, bytes]],
    *,
    active: bool,
    training: bool,
) -> str:
    payload = {
        "format": VOICE_CHAIN_FORMAT,
        "active": active,
        "training": training,
        "samples": [
            {"day": day, "embedding": base64.b64encode(embedding).decode("ascii")}
            for day, embedding in samples
        ],
    }
    return _fernet().encrypt(json.dumps(payload, separators=(",", ":")).encode()).decode()


def voice_profile_status(encrypted_profile: str | None) -> dict[str, int | bool]:
    if encrypted_profile is None:
        return {
            "active": False,
            "training": False,
            "sample_count": 0,
            "training_days": 0,
            "days_remaining": MIN_VOICE_TRAINING_DAYS,
        }
    active, training, samples = _decode_profile(encrypted_profile)
    training_days = len({day for day, _ in samples if day is not None})
    return {
        "active": active,
        "training": training,
        "sample_count": len(samples),
        "training_days": training_days,
        "days_remaining": max(0, MIN_VOICE_TRAINING_DAYS - training_days),
    }


def create_training_profile(encrypted_profile: str | None = None) -> str:
    if encrypted_profile is None:
        samples: list[tuple[str | None, bytes]] = []
    else:
        _, _, samples = _decode_profile(encrypted_profile)
    return _encode_profile(samples, active=False, training=True)


def set_voice_recognition_active(encrypted_profile: str, active: bool) -> str:
    _, training, samples = _decode_profile(encrypted_profile)
    if active and len({day for day, _ in samples if day is not None}) < MIN_VOICE_TRAINING_DAYS:
        raise ValueError("voice recognition requires seven distinct training days")
    return _encode_profile(samples, active=active, training=not active and training)


def set_voice_training_mode(encrypted_profile: str, training: bool) -> str:
    active, _, samples = _decode_profile(encrypted_profile)
    return _encode_profile(samples, active=False if training else active, training=training)


def append_voice_sample(
    audio: bytes,
    encrypted_profile: str,
    *,
    allow_active: bool = False,
    minimum_similarity: float = 0.65,
) -> str | None:
    """Append one suitable daily sample without replacing any learned voice pattern."""
    import numpy as np

    active, training, samples = _decode_profile(encrypted_profile)
    if not training and not (active and allow_active):
        return None
    today = datetime.now(timezone.utc).date().isoformat()
    if any(day == today for day, _ in samples):
        return None
    sample = np.frombuffer(_embedding(audio), dtype="<f4").astype(np.float32)
    if samples:
        references = [np.frombuffer(raw, dtype="<f4").astype(np.float32) for _, raw in samples]
        similarities = [
            float(np.dot(sample, reference) / (np.linalg.norm(sample) * np.linalg.norm(reference)))
            for reference in references
            if np.linalg.norm(reference) > 0
        ]
        if not similarities or max(similarities) < minimum_similarity:
            return None
    samples.append((today, sample.astype("<f4").tobytes()))
    return _encode_profile(samples, active=active, training=training)


def append_enrollment_sample(audio: bytes, encrypted_profile: str) -> str | None:
    return append_voice_sample(audio, encrypted_profile)


def merge_enrollment_profiles(existing_profile: str, new_profile: str) -> str:
    _, _, existing_samples = _decode_profile(existing_profile)
    _, _, new_samples = _decode_profile(new_profile)
    known_days = {day for day, _ in existing_samples if day is not None}
    for day, embedding in new_samples:
        if day is None or day not in known_days:
            existing_samples.append((day, embedding))
            if day is not None:
                known_days.add(day)
    return _encode_profile(
        existing_samples,
        active=False,
        training=True,
    )


def create_enrollment(audio: bytes) -> str:
    embedding = _embedding(audio)
    day = datetime.now(timezone.utc).date().isoformat()
    return _encode_profile([(day, embedding)], active=False, training=True)


def adapt_enrollment(audio: bytes, encrypted_embedding: str) -> str | None:
    """Compatibility wrapper: append high-confidence samples rather than replacing the profile."""
    return append_voice_sample(
        audio,
        encrypted_embedding,
        allow_active=True,
        minimum_similarity=0.88,
    )


def compare_voice(audio: bytes, encrypted_embedding: str) -> float:
    # Allow shorter (0.6s+) and quieter (min_rms=0.0015, ~RMS 50 on int16) live ESP32 utterances
    waveform, sample_rate = _audio_array(audio, min_seconds=0.6, min_rms=0.0015)
    import numpy as np
    try:
        from resemblyzer import preprocess_wav
        processed = preprocess_wav(waveform, source_sr=sample_rate)
        if processed.size < 1600:
            processed = waveform
        actual = np.asarray(
            _encoder().embed_utterance(processed),
            dtype=np.float32,
        )
        _, _, samples = _decode_profile(encrypted_embedding)
    except BiometricUnavailable:
        raise
    except (ImportError, ValueError, RuntimeError, OSError) as exc:
        raise BiometricUnavailable("voice embedding model could not process the sample") from exc
    if not np.isfinite(actual).all():
        raise BiometricUnavailable("voice embedding dimensions are invalid")
    actual_norm = float(np.linalg.norm(actual))
    if actual_norm == 0:
        return 0.0
    scores = []
    for _, reference_bytes in samples:
        reference = np.frombuffer(reference_bytes, dtype="<f4").astype(np.float32)
        if actual.shape != reference.shape or not np.isfinite(reference).all():
            raise BiometricUnavailable("voice embedding dimensions are invalid")
        denominator = actual_norm * float(np.linalg.norm(reference))
        if denominator > 0:
            scores.append(float(np.dot(actual, reference) / denominator))
    return max(scores, default=0.0)
