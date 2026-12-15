"""Offline VoxLock comparison on a continuous friend / overlap / friend stream."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess

from check_voice import bench, np, sf, ROOT


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe")
    args = parser.parse_args()
    refs, src = bench.build_sources(bench.check("samples", ROOT / "models_cache"))
    out = Path("runs_voice")
    out.mkdir(exist_ok=True)
    sr = bench.SR

    def run(k):
        # Use a different pairing from check_voice.py and the same mixture in both runs.
        other = src[dict(A="C", B="D", C="A", D="B")[k]]
        friend = np.tile(other[:4*sr], 3)
        target = np.pad(src[k][:4*sr], (4*sr, 4*sr))
        audio = target + friend * .65
        ref = out / f"ref_{k}.wav"
        wav = out / f"{k}_interrupt.wav"
        sf.write(ref, refs[k], sr, subtype="FLOAT")
        sf.write(wav, audio, sr, subtype="FLOAT")
        for flag, label in (([], "final"), (["--verify-speaker"], "verified")):
            result = out / f"{k}_interrupt_{label}.wav"
            subprocess.run([args.exe, "replay", "--model", "voxlock", "--enroll-wav", str(ref),
                            "--input", str(wav), "--out", str(result), "--gate", "strict",
                            "--hpf", "--keyboard", "--clarity", *flag], check=True, stdout=subprocess.PIPE)
            y, rate = sf.read(result)
            assert rate == sr and len(y) == len(audio) and np.isfinite(y).all()
            def change(start, stop):
                seg = slice(sr*start, sr*stop)
                return bench.db(bench.rms(y[seg])) - bench.db(bench.rms(audio[seg]))
            mid = slice(4*sr, 8*sr)
            score = bench.sisdr(target[mid], y[mid])
            correlation = abs(np.dot(target[mid], y[mid])) / np.dot(target[mid], target[mid])
            print(k, label, "friend before/after dB", round(change(0, 4), 1), round(change(8, 12), 1),
                  "target projection dB", round(bench.db(correlation), 1),
                  "overlap SI-SDR", round(score, 1) if score is not None else "silent", flush=True)

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(run, "ABCD"))


if __name__ == "__main__":
    main()
