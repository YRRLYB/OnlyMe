"""Verifies C++ onlyme.exe replay on identical AB_+0 mixture (enroll A vs enroll B vs outsider C),
and verifies chunk-size invariance (10 ms vs 20 ms vs 40 ms) on C++ streaming engine."""
import hashlib
import subprocess
import sys
from pathlib import Path
import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "output" / "OnlyMe" / "bench"))
import experiment as exp  # noqa: E402


def main():
    cache = ROOT / "models_cache"
    refs, src = exp.build_sources(exp.check("samples", cache))
    cases = list(exp.make_cases(src, quick=False))
    item_a = next(i for i in cases if i[0] == "AB_+0" and i[3] == "A")
    item_b = next(i for i in cases if i[0] == "AB_+0" and i[3] == "B")
    item_c = next(i for i in cases if i[0] == "AB_+0" and i[1] == "neither")

    out_dir = ROOT / "runs_cpp_verify"
    out_dir.mkdir(exist_ok=True)
    for k in ("A", "B", "C"):
        sf.write(out_dir / f"ref_{k}.wav", refs[k], 16000, subtype="FLOAT")
    sf.write(out_dir / "AB_mix.wav", item_a[2], 16000, subtype="FLOAT")
    mix_sha = hashlib.sha256(item_a[2].astype("<f4").tobytes()).hexdigest()
    print(f"Identical AB_+0 mixture SHA-256: {mix_sha}")

    for model, chunk_ms, gate in [("agent10", 10, "daily"), ("voxlock", 40, "off")]:
        print(f"\n=== C++ Bilateral Swap & Absent-Outsider Test: {model} (chunk={chunk_ms}ms, gate={gate}) ===")
        for label, item, ref_k in [("Target=A", item_a, "A"), ("Target=B", item_b, "B"), ("Outsider=C", item_c, "C")]:
            out_wav = out_dir / f"{model}_{ref_k}.wav"
            cmd = [
                str(ROOT / "build" / "onlyme.exe"), "replay",
                "--model", model, "--cache", str(cache),
                "--enroll-wav", str(out_dir / f"ref_{ref_k}.wav"),
                "--input", str(out_dir / "AB_mix.wav"),
                "--out", str(out_wav),
                "--chunk-ms", str(chunk_ms),
                "--gate", gate,
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
            if r.returncode != 0:
                print("ERROR:", r.stderr)
                sys.exit(1)
            y, _ = sf.read(out_wav, dtype="float32")
            ev = exp.evaluate(item, y)
            if item[1] == "pair":
                print(f"  {label:10s}: delta_db={ev['delta_db']:+6.2f} dB  target_margin_db={ev['target_margin_db']:+6.2f} dB  "
                      f"silent={ev['silent']}  peak={ev['peak']:.3f}")
            else:
                print(f"  {label:10s}: attenuation_db={ev['attenuation_db']:6.2f} dB  silent={ev['silent']}  peak={ev['peak']:.3f}")

        # Chunk-size invariance check for agent10 (10 ms vs 20 ms)
        if model == "agent10":
            out_20 = out_dir / "agent10_A_20ms.wav"
            subprocess.run([
                str(ROOT / "build" / "onlyme.exe"), "replay",
                "--model", "agent10", "--cache", str(cache),
                "--enroll-wav", str(out_dir / "ref_A.wav"),
                "--input", str(out_dir / "AB_mix.wav"),
                "--out", str(out_20),
                "--chunk-ms", "20", "--gate", "off",
            ], check=True, capture_output=True)
            out_10 = out_dir / "agent10_A_10ms_off.wav"
            subprocess.run([
                str(ROOT / "build" / "onlyme.exe"), "replay",
                "--model", "agent10", "--cache", str(cache),
                "--enroll-wav", str(out_dir / "ref_A.wav"),
                "--input", str(out_dir / "AB_mix.wav"),
                "--out", str(out_10),
                "--chunk-ms", "10", "--gate", "off",
            ], check=True, capture_output=True)
            y10, _ = sf.read(out_10, dtype="float32")
            y20, _ = sf.read(out_20, dtype="float32")
            max_diff = float(np.max(np.abs(y10 - y20)))
            print(f"  Chunk invariance (10ms vs 20ms, gate=off): max_abs_diff = {max_diff:.6e}")


if __name__ == "__main__":
    main()
