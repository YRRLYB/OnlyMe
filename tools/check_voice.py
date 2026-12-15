"""Offline VoxLock regression cases. Uses cached AISHELL-3 only, no microphone or saved profile."""
from pathlib import Path
import argparse
from concurrent.futures import ThreadPoolExecutor
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "output/OnlyMe/bench"))
import experiment as bench
import numpy as np
import soundfile as sf


def typing(n):
    rng = np.random.default_rng(314)
    keys = np.zeros(n)
    t = np.arange(400) / 16000
    for start in range(1200, n - 2000, 2300):
        for pos, scale in ((start, 1), (start + 860, 0.55)):
            click = (np.sin(2*np.pi*rng.uniform(2300, 5100)*t)
                     + 0.5*rng.normal(size=len(t))) * np.exp(-t/.002)
            click += 0.42*np.sin(2*np.pi*rng.uniform(550, 1200)*t)*np.exp(-t/.005)
            keys[pos:pos+len(t)] += scale * 0.14 * click
    return keys.astype('float32')


def level(x):
    return np.sqrt(np.mean(x.reshape(-1, 320).astype(float)**2, axis=1))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("exe")
    p.add_argument("label")
    p.add_argument("--gate", default="strict")
    p.add_argument("--fx", action="store_true")
    p.add_argument("--verify", action="store_true")
    p.add_argument("--speakers", default="ABCD")
    args = p.parse_args()
    refs, src = bench.build_sources(bench.check("samples", ROOT / "models_cache"))
    folder = Path("runs_voice")
    folder.mkdir(exist_ok=True)
    keys = typing(bench.N)
    print("ref case    RMS change (dB)   active frames lost (>12 dB)   SI-SDR (dB)   key projection (dB)")

    def test_speaker(k):
        speech = src[k]
        other = src[dict(A="B", B="A", C="D", D="C")[k]]
        ref = folder / f"ref_{k}.wav"
        sf.write(ref, refs[k], 16000, subtype="FLOAT")
        cases = dict(solo=speech, soft=speech*.14, other=other, keys=keys,
                     typing=speech+keys, pair=speech+other)
        for name, x in cases.items():
            wav = folder / f"{k}_{name}.wav"
            out = folder / f"{k}_{name}_{args.label}.wav"
            sf.write(wav, x, 16000, subtype="FLOAT")
            cmd = [args.exe, "replay", "--model", "voxlock", "--enroll-wav", str(ref),
                   "--input", str(wav), "--out", str(out), "--gate", args.gate, "--hpf"]
            if args.fx:
                cmd.extend(["--keyboard", "--clarity"])
            if args.verify:
                cmd.append("--verify-speaker")
            subprocess.run(cmd, check=True, stdout=subprocess.PIPE)
            y, sr = sf.read(out)
            assert sr == 16000 and len(y) == len(x) and np.isfinite(y).all()
            change = bench.db(bench.rms(y)) - bench.db(bench.rms(x))
            target = speech if name in ("typing", "pair") else x
            active = level(target) > level(target).max() * 0.05
            lost = np.mean((level(y) < level(target)*0.25)[active])
            score = bench.sisdr(target, y)
            metrics = "" if name in ("keys", "other") else f"{lost:23.1%}  {score if score is not None else 'silent'}"
            if name == "typing":
                # Project the output derivative on the known click derivative,
                # only in voiced windows. This is a proxy, not perceptual loudness.
                voiced = np.repeat(level(speech) > .015, 320)[:-1]
                edges = np.diff(keys.astype(float))[voiced]
                projection = abs(edges @ np.diff(y)[voiced]) / (edges @ edges)
                metrics += f"   {bench.db(projection):.2f}"
            print(f"{k}   {name:7} {change:9.2f}   {metrics}", flush=True)

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(test_speaker, dict.fromkeys(args.speakers)))


if __name__ == "__main__":
    main()
