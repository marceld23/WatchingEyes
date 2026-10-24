# /// script
# requires-python = ">=3.9"
# dependencies = ["numpy>=1.24", "scipy>=1.10"]
# ///
"""Convert the source WAVs into the raw PCM format the Core2 plays.

The Core2 streams sound effects over Bluetooth A2DP (and falls back to its
built-in speaker). A2DP wants 44.1 kHz / 16-bit; to halve the flash footprint
the files are stored MONO and duplicated to L/R at runtime.

    assets/sounds_src/*.wav  (any rate, mono/stereo, 16/24/32-bit PCM)
        -> data/sounds/<name>.pcm  (raw int16 little-endian, mono, 44100 Hz)

Processing per file: downmix to mono, resample (polyphase, 48k -> 44.1k is
147/160), trim leading/trailing silence, short fade in/out, peak-normalize.

The firmware lists /sounds on LittleFS at boot, so adding a sound is just:
drop a WAV into assets/sounds_src, rerun this, then flash the filesystem:

    uv run tools/convert_sounds.py
    pio run -e m5stack-core2 -t uploadfs
"""

from __future__ import annotations

import argparse
import re
import wave
from math import gcd
from pathlib import Path

import numpy as np
from scipy.signal import resample_poly

ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "assets" / "sounds_src"
OUT_DIR = ROOT / "data" / "sounds"

TARGET_RATE = 44100
PEAK_DBFS = -1.0          # normalize peak to this level
SILENCE_DBFS = -50.0      # trim threshold
FADE_MS = 8

# Short on-device names (LittleFS + UI tiles) for the generated source files.
# Anything not listed gets a slug derived from its filename.
NAMES = {
    "A_slow,_sinister_chu": "chuckle",
    "A_terrified_male_per": "terrified",
    "Demonic_whispers_and": "whispers",
    "Distressed,_hysteric": "hysteric",
    "Guttural,_terrifying": "guttural",
    "Low,_ominous_chantin": "chanting",
    "A_distorted,_out-of-": "distorted",
    "Violent,_sudden_poun": "pounding",
    "deep,_demonic_entity": "demonic",
}


def short_name(path: Path) -> str:
    for prefix, name in NAMES.items():
        if path.stem.startswith(prefix):
            return name
    slug = re.sub(r"[^a-z0-9]+", "_", path.stem.lower()).strip("_")
    return slug[:20] or "sound"


def read_wav(path: Path) -> tuple[np.ndarray, int]:
    """Return float32 samples shaped (frames, channels) in -1..1, and the rate."""
    with wave.open(str(path), "rb") as w:
        if w.getcomptype() != "NONE":
            raise ValueError(f"{path.name}: compressed WAV not supported")
        ch, width, rate, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    if width == 2:
        data = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0
    elif width == 3:
        b = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
        v = (b[:, 0].astype(np.int32) | (b[:, 1].astype(np.int32) << 8) | (b[:, 2].astype(np.int32) << 16))
        v = np.where(v & 0x800000, v - 0x1000000, v)
        data = v.astype(np.float32) / 8388608.0
    elif width == 4:
        data = np.frombuffer(raw, dtype="<i4").astype(np.float32) / 2147483648.0
    else:
        raise ValueError(f"{path.name}: unsupported sample width {width}")
    return data.reshape(-1, ch), rate


def process(samples: np.ndarray, rate: int) -> np.ndarray:
    mono = samples.mean(axis=1)

    if rate != TARGET_RATE:
        g = gcd(TARGET_RATE, rate)
        mono = resample_poly(mono, TARGET_RATE // g, rate // g).astype(np.float32)

    thresh = 10 ** (SILENCE_DBFS / 20)
    loud = np.nonzero(np.abs(mono) > thresh)[0]
    if loud.size:
        pad = int(0.02 * TARGET_RATE)  # keep 20 ms around the edges
        mono = mono[max(0, loud[0] - pad): loud[-1] + pad]

    fade = min(int(FADE_MS / 1000 * TARGET_RATE), mono.size // 2)
    if fade > 0:
        ramp = np.linspace(0.0, 1.0, fade, dtype=np.float32)
        mono[:fade] *= ramp
        mono[-fade:] *= ramp[::-1]

    peak = float(np.max(np.abs(mono))) if mono.size else 0.0
    if peak > 0:
        mono *= (10 ** (PEAK_DBFS / 20)) / peak

    return np.clip(np.round(mono * 32767.0), -32768, 32767).astype("<i2")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", type=Path, default=SRC_DIR)
    ap.add_argument("--out", type=Path, default=OUT_DIR)
    args = ap.parse_args()

    wavs = sorted(args.src.glob("*.wav"))
    if not wavs:
        raise SystemExit(f"no .wav files in {args.src}")

    args.out.mkdir(parents=True, exist_ok=True)
    for old in args.out.glob("*.pcm"):
        old.unlink()

    total = 0
    for path in wavs:
        samples, rate = read_wav(path)
        pcm = process(samples, rate)
        name = short_name(path)
        dst = args.out / f"{name}.pcm"
        dst.write_bytes(pcm.tobytes())
        total += dst.stat().st_size
        print(f"{name:<12} {pcm.size / TARGET_RATE:6.2f} s  {dst.stat().st_size / 1024:8.0f} KiB  <- {path.name}")
    print(f"total {total / 1024 / 1024:.2f} MiB in {args.out}")


if __name__ == "__main__":
    main()
