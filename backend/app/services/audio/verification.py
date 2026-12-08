from __future__ import annotations

import hashlib
import logging
import math
import struct
import time
from collections import OrderedDict
from dataclasses import dataclass

from sqlalchemy import select

from app.models import User, VoiceEmbeddingSample, VoiceEnrollment
from app.services.biometric.anti_spoof import AntiSpoofUnavailable, bona_fide_score, trim_silence
from app.services.biometric.speaker import BiometricUnavailable, compare_voice

logger = logging.getLogger(__name__)

# Active manual enrollment recordings: device_id -> (started_at_monotonic, bytearray_of_pcm16)
ACTIVE_RECORDINGS: dict[str, tuple[float, bytearray]] = {}
_MAX_RECORDING_BYTES = 16_000 * 2 * 20  # 20 seconds max at 16 kHz mono 16-bit
_VOICE_CHAIN_LIMIT = 32
_VOICE_CHAIN_THRESHOLD = 0.88


@dataclass(frozen=True)
class VerificationResult:
    accepted: bool
    reason: str
    confidence: float | None = None
    user_id: str | None = None


class ReplayGuard:
    def __init__(self, *, ttl_seconds: int = 600, max_entries: int = 4096) -> None:
        self.ttl_seconds = ttl_seconds
        self.max_entries = max_entries
        self._seen: OrderedDict[tuple[str, str], float] = OrderedDict()

    def accept(self, device_id: str, pcm: bytes, now: float | None = None) -> bool:
        current = time.monotonic() if now is None else now
        while self._seen:
            _, timestamp = next(iter(self._seen.items()))
            if timestamp > current - self.ttl_seconds:
                break
            self._seen.popitem(last=False)
        digest = hashlib.sha256(pcm).hexdigest()
        key = (device_id, digest)
        if key in self._seen:
            return False
        self._seen[key] = current
        while len(self._seen) > self.max_entries:
            self._seen.popitem(last=False)
        return True


def _quality(pcm: bytes) -> tuple[float, float]:
    if not pcm or len(pcm) % 2:
        raise ValueError("command audio must contain whole PCM16 samples")
    samples = struct.iter_unpack("<h", pcm)
    values = [sample[0] for sample in samples]
    rms = math.sqrt(sum(value * value for value in values) / len(values))
    clipped_ratio = sum(abs(value) >= 32760 for value in values) / len(values)
    return rms, clipped_ratio


def start_device_recording(device_id: str) -> None:
    ACTIVE_RECORDINGS[device_id] = (time.monotonic(), bytearray())
    logger.warning("Started manual enrollment recording for device '%s'", device_id)


def append_device_recording(device_id: str, pcm_chunk: bytes) -> bool:
    """Appends incoming PCM16 frames if device is in recording mode. Returns True if captured."""
    entry = ACTIVE_RECORDINGS.get(device_id)
    if entry is None:
        return False
    started_at, buf = entry
    if time.monotonic() - started_at > 30.0:
        ACTIVE_RECORDINGS.pop(device_id, None)
        return False
    remaining = _MAX_RECORDING_BYTES - len(buf)
    if remaining > 0:
        buf.extend(pcm_chunk[:remaining])
    return True


def finish_device_recording(device_id: str) -> bytes:
    entry = ACTIVE_RECORDINGS.pop(device_id, None)
    if entry is None:
        raise ValueError(f"No active recording session for device '{device_id}'")
    _, buf = entry
    raw_pcm = bytes(buf)
    raw_duration = len(raw_pcm) / (16_000 * 2)
    trimmed_pcm = trim_silence(raw_pcm, min_active_ms=2000)
    trimmed_duration = len(trimmed_pcm) / (16_000 * 2)
    logger.warning(
        "Finished manual enrollment recording for device '%s': raw=%.2fs trimmed=%.2fs",
        device_id,
        raw_duration,
        trimmed_duration,
    )
    if trimmed_duration < 3.0:
        raise ValueError(
            f"Active speech too short ({trimmed_duration:.1f}s after trimming silence). Speak continuously for at least 4 seconds."
        )
    return _pcm_to_wav(trimmed_pcm)


def cancel_device_recording(device_id: str) -> None:
    ACTIVE_RECORDINGS.pop(device_id, None)


def verify_command_audio(
    db_factory,
    *,
    device_id: str,
    pcm: bytes,
    threshold: float,
    replay_guard: ReplayGuard,
    anti_spoof_model_path: str,
    anti_spoof_threshold: float,
    require_enrollment: bool = True,
    owner_user_id: str | None = None,
) -> VerificationResult:
    duration = len(pcm) / (16_000 * 2)
    if not 0.2 <= duration <= 20:
        logger.warning("Biometric rejected: duration_out_of_range (%.2fs)", duration)
        return VerificationResult(False, "duration_out_of_range")

    rms, clipped_ratio = _quality(pcm)
    if rms < 50 or rms > 24_000 or clipped_ratio > 0.05:
        logger.warning("Biometric rejected: audio_quality_rejected (rms=%.1f clipped=%.3f)", rms, clipped_ratio)
        return VerificationResult(False, "audio_quality_rejected")

    if (require_enrollment or owner_user_id is not None) and not replay_guard.accept(device_id, pcm):
        logger.warning("Biometric rejected: replayed_audio")
        return VerificationResult(False, "replayed_audio")

    if not require_enrollment:
        with db_factory() as db:
            owner_id = owner_user_id
            enrollments_exist = False
            if owner_id is None:
                enrollments_exist = db.execute(select(VoiceEnrollment.user_id).limit(1)).first() is not None
                if not enrollments_exist:
                    owner_id = db.execute(
                        select(User.id).where(User.active.is_(True)).order_by(User.created_at).limit(1)
                    ).scalar_one_or_none()
            enrollment = db.get(VoiceEnrollment, owner_id) if owner_id is not None else None
            samples = db.execute(
                select(VoiceEmbeddingSample.encrypted_embedding)
                .where(VoiceEmbeddingSample.user_id == owner_id)
                .order_by(VoiceEmbeddingSample.created_at.desc())
                .limit(_VOICE_CHAIN_LIMIT)
            ).scalars().all() if owner_id is not None else []
        if enrollment is None and owner_id is not None:
            if duration >= 3.0 and samples:
                speech_pcm = trim_silence(pcm, min_active_ms=500)
                wav_bytes = _pcm_to_wav(speech_pcm)
                try:
                    best_score = max(compare_voice(wav_bytes, sample) for sample in samples)
                except BiometricUnavailable as exc:
                    logger.warning("Voice tracking unavailable: %s", exc)
                    return VerificationResult(False, "biometric_service_unavailable")
                except ValueError as exc:
                    logger.warning("Voice tracking rejected audio: %s", exc)
                    return VerificationResult(False, "audio_quality_rejected")
                if best_score >= _VOICE_CHAIN_THRESHOLD:
                    return VerificationResult(True, "tracked_voice", best_score, owner_id)
            return VerificationResult(True, "enrollment_not_required", None, owner_id)
        if enrollment is None and not enrollments_exist:
            return VerificationResult(False, "no_user_account")

    with db_factory() as db:
        query = select(VoiceEnrollment)
        if owner_user_id is not None:
            query = query.where(VoiceEnrollment.user_id == owner_user_id)
        enrollments = db.execute(query).scalars().all()
        candidates = [(row.user_id, row.encrypted_embedding) for row in enrollments]
    if require_enrollment and not candidates:
        return VerificationResult(False, "no_voice_enrollment")

    liveness_score: float | None = None
    if require_enrollment:
        try:
            liveness_score = bona_fide_score(pcm, anti_spoof_model_path)
        except AntiSpoofUnavailable as exc:
            logger.warning("Biometric rejected: anti_spoof_service_unavailable (%s)", exc)
            return VerificationResult(False, "anti_spoof_service_unavailable")

        if liveness_score < anti_spoof_threshold:
            logger.warning(
                "Biometric rejected: presentation_attack_suspected (liveness=%.4f < %.4f)",
                liveness_score,
                anti_spoof_threshold,
            )
            return VerificationResult(False, "presentation_attack_suspected", liveness_score)

    if not candidates:
        logger.warning("Biometric rejected: no_voice_enrollment")
        return VerificationResult(False, "no_voice_enrollment")

    # Trim leading/trailing silence before speaker embedding extraction so pauses don't dilute similarity
    speech_pcm = trim_silence(pcm, min_active_ms=500)

    best_user: str | None = None
    best_score = float("-inf")
    try:
        wav_bytes = _pcm_to_wav(speech_pcm)
        for user_id, encrypted_embedding in candidates:
            score = compare_voice(wav_bytes, encrypted_embedding)
            if score > best_score:
                best_user = user_id
                best_score = score
    except BiometricUnavailable as exc:
        logger.warning("Biometric rejected: biometric_service_unavailable (%s)", exc)
        return VerificationResult(False, "biometric_service_unavailable")
    except ValueError as exc:
        logger.warning("Biometric rejected: compare_voice ValueError (duration=%.2fs rms=%.1f): %s", duration, rms, exc)
        return VerificationResult(False, "audio_quality_rejected")

    if best_user is None or best_score < threshold:
        logger.warning(
            "Biometric rejected: speaker_not_verified (best_score=%.4f < threshold=%.4f, duration=%.2fs, rms=%.1f)",
            best_score,
            threshold,
            duration,
            rms,
        )
        return VerificationResult(False, "speaker_not_verified", best_score)

    logger.info(
        "Biometric accepted: user=%s similarity=%.4f threshold=%.4f liveness=%s duration=%.2fs",
        best_user,
        best_score,
        threshold,
        "disabled" if liveness_score is None else f"{liveness_score:.4f}",
        duration,
    )
    return VerificationResult(True, "verified", best_score, best_user)


def _pcm_to_wav(pcm: bytes) -> bytes:
    from app.services.stt.local_whisper import pcm16le_to_wav

    return pcm16le_to_wav(pcm)
