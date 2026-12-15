"""Compare VoxLock daily and quality on a continuous pitch and speaker change.

Uses the public WAVs from check_voice.py, never the user's enrollment.
Resampling also changes tempo and formants. This is a stress test, not a
measurement of natural prosody or intelligibility.
"""
from pathlib import Path
import argparse
import subprocess
import tempfile

import numpy as np
import soundfile as sf
import soxr


def levels(x):
    return 10 * np.log10(np.mean(x.reshape(-1, 320) ** 2, axis=1) + 1e-14)


def compare(exe, speaker, folder):
    base = Path("runs_voice")
    speech, sr = sf.read(base / f"{speaker}_solo.wav")
    other, other_sr = sf.read(base / f"{speaker}_other.wav")
    assert sr == other_sr == 16000
    clips = []
    for x, semitones in [(speech, 0), (speech, 2), (speech, -2), (other, 0)]:
        y = soxr.resample(x, sr, sr * 2 ** (-semitones / 12))
        clips.append(np.pad(y[:8*sr], (0, max(0, 8*sr - len(y)))))
    src = folder / "sequence.wav"
    dst = folder / "output.wav"
    sf.write(src, np.concatenate(clips), sr, subtype="FLOAT")
    for quality in (False, True):
        subprocess.run([exe, "replay", "--model", "voxlock", "--gate", "daily",
                        "--enroll-wav", str(base / f"ref_{speaker}.wav"),
                        "--input", str(src), "--out", str(dst),
                        "--keyboard", "--clarity", "--verify-speaker", "--hpf",
                        *(["--quality"] if quality else [])], stdout=subprocess.PIPE, check=True)
        result, rate = sf.read(dst)
        assert rate == (48000 if quality else 16000) and len(result) == 32*rate
        assert np.isfinite(result).all()
        result = soxr.resample(result, rate, sr)
        for label, x, y in zip(("normal", "+2", "-2", "other"), clips, np.split(result, 4)):
            dry = levels(x)
            loss = np.mean((levels(y) < dry - 15)[dry > -42])
            gain = 10*np.log10((np.mean(y*y) + 1e-14) / np.mean(x*x))
            print(speaker, "quality" if quality else "legacy", label,
                  f"RMS {gain:+.1f} dB, active frames down >15 dB: {loss:.1%}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe")
    parser.add_argument("--speakers", default="ABCD")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir="runs_voice") as directory:
        for k in args.speakers:
            compare(args.exe, k, Path(directory))
