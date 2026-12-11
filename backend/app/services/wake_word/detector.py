from __future__ import annotations

import math
from pathlib import Path
import re
import struct
from typing import Callable


class WakeWordUnavailable(RuntimeError):
    pass


class WakeWordDetector:
    def __init__(
        self,
        model_path: str,
        threshold: float,
        *,
        wake_phrase: str = "hey buddy",
        inference: Callable[[object], dict[str, float]] | None = None,
    ) -> None:
        if not 0.1 <= threshold <= 0.99:
            raise ValueError("wake word threshold must be between 0.1 and 0.99")
        if not wake_phrase.strip():
            raise ValueError("wake phrase cannot be empty")
        self.model_path = model_path
        self.threshold = threshold
        self.wake_phrase = wake_phrase
        self._wake_label = re.sub(r"[^a-z0-9]", "", wake_phrase.casefold())
        self._inference = inference or self._load_model(model_path)
        self._buffer = bytearray()

    @staticmethod
    def _normalize_quiet_window(pcm: bytes) -> bytes:
        samples = [sample[0] for sample in struct.iter_unpack("<h", pcm)]
        if not samples:
            return pcm
        rms = math.sqrt(sum(sample * sample for sample in samples) / len(samples))
        if rms < 250.0:
            return pcm
        gain = min(3.0, 3200.0 / rms)
        if gain <= 1.0:
            return pcm

        normalized = bytearray(len(pcm))
        for index, sample in enumerate(samples):
            amplified = max(-32768, min(32767, round(sample * gain)))
            struct.pack_into("<h", normalized, index * 2, amplified)
        return bytes(normalized)

    @staticmethod
    def _load_model(model_path: str) -> Callable[[object], dict[str, float]]:
        path = Path(model_path)
        if not path.is_file():
            raise WakeWordUnavailable(f"configured wake-word model does not exist: {path}")
        try:
            import numpy as np
            from openwakeword.model import Model
            model = Model(wakeword_models=[str(path)], inference_framework="onnx")
        except ImportError as exc:
            raise WakeWordUnavailable("install backend/requirements-wakeword.txt") from exc
        except Exception as exc:
            detail = str(exc)
            if "NO_SUCHFILE" in detail.upper() and any(
                name in detail for name in ("melspectrogram.onnx", "embedding_model.onnx")
            ):
                raise WakeWordUnavailable(
                    "OpenWakeWord's shared ONNX feature assets are missing. Run this in the backend "
                    "virtual environment: python -c \"from openwakeword.utils import download_models; "
                    "download_models(model_names=['hey_buddy'])\""
                ) from exc
            raise WakeWordUnavailable(f"wake-word model or OpenWakeWord assets could not be loaded: {exc}") from exc

        def infer(pcm: object) -> dict[str, float]:
            samples = np.frombuffer(pcm, dtype="<i2")
            return {str(name): float(score) for name, score in model.predict(samples).items()}

        return infer

    def process(self, pcm_s16le: bytes) -> tuple[bool, float | None]:
        if len(pcm_s16le) % 2:
            raise ValueError("PCM data must contain whole 16-bit samples")
        self._buffer.extend(pcm_s16le)
        window_bytes = 1280 * 2
        detected = False
        strongest: float | None = None
        while len(self._buffer) >= window_bytes:
            window = bytes(self._buffer[:window_bytes])
            del self._buffer[:window_bytes]
            scores = self._inference(self._normalize_quiet_window(window))
            if not scores:
                continue
            matching_scores = [
                score for label, score in scores.items()
                if re.sub(r"[^a-z0-9]", "", str(label).casefold()).startswith(self._wake_label)
            ]
            if not matching_scores:
                continue
            score = max(matching_scores)
            strongest = score if strongest is None else max(strongest, score)
            detected = detected or score >= self.threshold
        return detected, strongest
