"""Fetch the noncommercial VoxDesk 48 kHz models only on explicit --fetch."""
import argparse
import hashlib
from pathlib import Path
import tempfile
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[1] / 'models_cache' / 'vox48'
REV = '16b227a69e148b156ce61eb801d4deaf3d50c740'
BASE = f'https://huggingface.co/babihoba/VoxDesk-VoxLock-48kHz/resolve/{REV}/onnx/'
FILES = {
    'enroll48.onnx': (43467203, '1c119f67cb4a629e4996c509542652e96e97a2bb183a82c7135f0a6bee01d6af'),
    'chunk48_int8_1.onnx': (55317550, 'eea6eff69b9fb0df4c186f183393c73b5535075548370c3c6758429f1b27491a'),
    'chunk48_int8_full.onnx': (19721892, '8af1dc42415ce66eb79bda6163386fd7a28f9e66858fe94066ae45f017e9ffdb'),
}


def check(name, fetch):
    size, digest = FILES[name]
    target = ROOT / name
    if not target.is_file() and fetch:
        ROOT.mkdir(exist_ok=True, parents=True)
        print('Fetching', name, flush=True)
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            pending = Path(tmp) / name
            with urlopen(Request(BASE + name, headers={'User-Agent': 'OnlyMeResearch/1.0'}), timeout=90) as src, pending.open('wb') as dst:
                while chunk := src.read(262144):
                    dst.write(chunk)
                    if dst.tell() > size:
                        raise ValueError('Unexpected model size')
            if pending.stat().st_size != size or hashlib.sha256(pending.read_bytes()).hexdigest() != digest:
                raise ValueError('Unexpected model: ' + name)
            pending.rename(target)
    with target.open('rb') as file:
        if hashlib.file_digest(file, 'sha256').hexdigest() != digest:
            raise ValueError('SHA-256 mismatch: ' + name)
    print('Verified', name, flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fetch', action='store_true')
    args = parser.parse_args()
    for name in FILES:
        check(name, args.fetch)
