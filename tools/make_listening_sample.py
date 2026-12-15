"""Build a 60 s continuous A/B test using only the existing public sample clips."""
from pathlib import Path
import subprocess

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[1]
FOLDER = ROOT / "runs_voice"
SCENES = ("solo", "other", "interrupt", "soft", "typing", "keys", "pair")


def main():
    clips = []
    for scene in SCENES:
        x, rate = sf.read(FOLDER / f"A_{scene}.wav", dtype="float32")
        assert rate == 16000 and x.ndim == 1
        # Smooth only the joins, without changing scene durations.
        ramp = np.linspace(0, 1, 80)
        x[:80] *= ramp
        x[-80:] *= ramp[::-1]
        clips.append(x)
    full = np.concatenate(clips)
    assert len(full) == 60 * 16000
    base = Path("runs_voice/A_full.wav")
    sf.write(ROOT / base, full, 16000, subtype="FLOAT")
    for tag, flags in (("verified", ["--verify-speaker"]), ("final", [])):
        out = base.with_name(f"A_full_{tag}.wav")
        subprocess.run(["build/onlyme.exe", "replay", "--model", "voxlock",
                        "--enroll-wav", "runs_voice/ref_A.wav", "--input", str(base),
                        "--out", str(out), "--gate", "strict", "--keyboard",
                        "--hpf", "--clarity", *flags], cwd=ROOT, check=True)
        y, rate = sf.read(ROOT / out)
        assert rate == 16000 and y.shape == full.shape and np.isfinite(y).all()


if __name__ == "__main__":
    main()
