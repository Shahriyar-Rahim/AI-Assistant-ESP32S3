from dataclasses import dataclass


@dataclass
class VadGate:
    threshold: int
    end_silence_ms: int
    active: bool = False
    silence_ms: int = 0
    adaptive: bool = False
    noise_floor: float = 0.0
    previous_rms: int | None = None
    stable_ms: int = 0

    def reset(self) -> None:
        self.active = False
        self.silence_ms = 0
        self.previous_rms = None
        self.stable_ms = 0

    def _start_threshold(self) -> float:
        if not self.adaptive:
            return float(self.threshold)
        return max(float(self.threshold), self.noise_floor * 1.25 + 80.0)

    def _keep_threshold(self, start: float) -> float:
        if not self.adaptive:
            return start
        return max(start * 0.6, self.noise_floor * 1.1 + 20.0)

    def _track_noise(self, rms: int, duration_ms: int) -> None:
        # Rise slowly and fall quickly; update() withholds this from variable speech.
        if not self.adaptive:
            return
        if self.noise_floor <= 0.0:
            self.noise_floor = float(self.threshold)
        weight = min(1.0, duration_ms / (2000.0 if rms > self.noise_floor else 800.0))
        self.noise_floor += (rms - self.noise_floor) * weight

    def update(self, rms: int, duration_ms: int) -> str | None:
        if duration_ms <= 0:
            raise ValueError("duration_ms must be positive")
        if self.previous_rms is not None and abs(rms - self.previous_rms) <= max(
            20, self.previous_rms * 0.05
        ):
            self.stable_ms += duration_ms
        else:
            self.stable_ms = 0
        self.previous_rms = rms

        # Stable ambient noise can falsely activate VAD; only let it raise the floor after a sustained plateau.
        if not self.active or self.stable_ms >= 1000:
            self._track_noise(rms, duration_ms)
        start = self._start_threshold()
        keep = self._keep_threshold(start)
        if not self.active and rms >= start or self.active and rms >= keep:
            self.silence_ms = 0
            if not self.active:
                self.active = True
                return "speech_started"
            return None
        if not self.active:
            return None
        self.silence_ms += duration_ms
        if self.silence_ms >= self.end_silence_ms:
            self.active = False
            self.silence_ms = 0
            return "speech_ended"
        return None
