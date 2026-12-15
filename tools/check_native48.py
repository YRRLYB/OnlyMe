"""Native 48 kHz regression on held-out public AISHELL speech, without a mic or personal profile."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np
import soundfile as sf
import soxr


SR = 48000
ROOT = Path(__file__).resolve().parents[1]
META = json.loads((ROOT / 'output/OnlyMe/bench/aishell.json').read_text(encoding='utf-8'))


def source(k, role):
    files = META['speakers'][k]
    assert not set(files['enroll']).intersection(files['test'])
    chunks = []
    for filename in files[role]:
        x, rate = sf.read(ROOT / 'models_cache/samples' / filename)
        # These are the 44.1 kHz originals, not the 16 kHz regression fixtures.
        assert rate >= 44100
        chunks.append(soxr.resample(x, rate, SR))
    x = np.concatenate(chunks)
    return x / np.max(np.abs(x)) * 0.35


def upper_coherence(x, y):
    def spectrum(z):
        frames = z[:len(z)//960*960].reshape(-1, 960)
        return np.fft.rfft(frames * np.hanning(960))[:, 160:320]
    a, b = spectrum(x), spectrum(y)
    return abs(np.vdot(a, b)) / max(1e-12, np.linalg.norm(a)*np.linalg.norm(b))


def db(x):
    return 10*np.log10(max(1e-14, np.mean(x*x)))


def check(exe, k, folder):
    def write(name, x):
        path = folder / name
        sf.write(path, x, SR, subtype='FLOAT')
        return path
    def test_clip(key):
        x = source(key, 'test')
        start = max(0, np.argmax(abs(x) > 0.01) - 2400)
        return x[start:start+SR*3]
    mine, other = test_clip(k), test_clip(dict(A='B', B='A', C='D', D='C')[k])
    n = min(len(mine), len(other))
    mine, other = mine[:n], other[:n]
    ref = write('ref.wav', source(k, 'enroll'))
    mix = write('sequence.wav', np.concatenate([other, mine+other, mine]))
    out, profile = folder / 'wet.wav', folder / 'test.omprof'
    common = ['--model', 'vox48', '--cache', str(ROOT/'models_cache')]
    subprocess.run([exe, 'enroll', *common, '--wav', str(ref), '--out', str(profile)],
                   check=True, stdout=subprocess.PIPE)
    subprocess.run([exe, 'replay', *common, '--profile', str(profile), '--quality',
                    '--input', str(mix), '--out', str(out)], check=True, stdout=subprocess.PIPE)
    y, rate = sf.read(out)
    assert rate == SR and len(y) == n*3 and np.isfinite(y).all()
    absent, overlap, solo = np.split(y, 3)
    target, leak = np.linalg.lstsq(np.column_stack([mine, other]), overlap, rcond=None)[0]
    print(f'{k}: other-only attenuation {db(other)-db(absent):.1f} dB, '
          f'overlap projections target {target:.3f} other {leak:.3f}, '
          f'solo change {db(solo)-db(mine):+.1f} dB, 8–16 kHz coherence {upper_coherence(mine, solo):.3f}',
          flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('exe')
    parser.add_argument('--speakers', default='ABCD')
    args = parser.parse_args()
    for speaker in args.speakers:
        with tempfile.TemporaryDirectory(dir=ROOT/'build') as temporary:
            check(args.exe, speaker, Path(temporary))
