from __future__ import annotations

import os

import httpx
import numpy as np


class TTSServiceError(RuntimeError):
    pass


def resample_pcm(pcm: bytes, source_rate: int, target_rate: int) -> bytes:
    if len(pcm) % 2:
        raise ValueError("PCM16 audio must contain whole samples")
    if source_rate <= 0 or target_rate <= 0:
        raise ValueError("PCM sample rates must be positive")
    if source_rate == target_rate:
        return pcm
    samples = np.frombuffer(pcm, dtype="<i2").astype(np.float64)
    if samples.size == 0:
        return b""
    output_count = (len(samples) * target_rate + source_rate - 1) // source_rate
    converted = np.empty(output_count, dtype="<i2")
    cutoff = min(1.0, target_rate / source_rate)
    radius = 16
    offsets = np.arange(-radius + 1, radius + 1)
    window_phase = np.pi / radius
    for start in range(0, output_count, 8192):
        end = min(start + 8192, output_count)
        positions = np.arange(start, end, dtype=np.float64) * source_rate / target_rate
        centers = np.floor(positions).astype(np.int64)
        indices = centers[:, None] + offsets
        distances = positions[:, None] - indices
        inside_window = np.abs(distances) < radius
        window = np.where(
            inside_window,
            0.42 + 0.5 * np.cos(window_phase * distances) +
            0.08 * np.cos(2 * window_phase * distances),
            0.0,
        )
        weights = cutoff * np.sinc(cutoff * distances) * window
        edge_indices = np.clip(indices, 0, len(samples) - 1)
        values = np.sum(samples[edge_indices] * weights, axis=1) / np.sum(weights, axis=1)
        converted[start:end] = np.rint(values).clip(-32768, 32767).astype("<i2")
    return converted.tobytes()


def resample_24k_to_16k(pcm: bytes) -> bytes:
    return resample_pcm(pcm, 24_000, 16_000)


async def synthesize_pcm(
    text: str,
    model: str,
    voice: str,
    instructions: str = "",
) -> bytes:
    api_key = os.getenv("OPENAI_API_KEY", "")
    if not api_key:
        raise TTSServiceError("OPENAI_API_KEY is required for OpenAI TTS")
    if voice not in {"alloy", "ash", "ballad", "coral", "echo", "fable", "onyx", "nova", "sage", "shimmer", "verse"}:
        raise ValueError("unsupported OpenAI voice")
    try:
        async with httpx.AsyncClient(timeout=httpx.Timeout(90, connect=5)) as client:
            response = await client.post(
                "https://api.openai.com/v1/audio/speech",
                headers={"Authorization": f"Bearer {api_key}"},
                json={
                    "model": model,
                    "voice": voice,
                    "input": text,
                    "response_format": "pcm",
                    **({"instructions": instructions} if instructions else {}),
                },
            )
        response.raise_for_status()
        result = resample_24k_to_16k(response.content)
        if not result:
            raise TTSServiceError("TTS provider returned empty audio")
        return result
    except httpx.HTTPStatusError as exc:
        raise TTSServiceError(f"TTS API returned HTTP {exc.response.status_code}") from exc
    except httpx.TransportError as exc:
        raise TTSServiceError("TTS API request failed") from exc
