"""Explicit download and offline verification for the listening experiment.
Run with --fetch to access upstream sources. No private audio is read here.
"""
from pathlib import Path
from argparse import ArgumentParser
from urllib.request import Request, urlopen
import hashlib
import json
import os
import tempfile
import time

ROOT = Path(__file__).resolve().parent
CACHE = ROOT / 'cache'
META = json.loads((ROOT / 'aishell.json').read_text(encoding='utf-8'))
SC_REV = 'b5d2c532a322c4a3a851b9fbe1db4854cf201d3d'
VL_REV = '2413b292bc2c337bfc19a9802aaf3e011e68e9c4'
SC = 'https://huggingface.co/Scicom-intl/voice-isolator-cpu/resolve/' + SC_REV + '/'
VL = 'https://huggingface.co/arbazsiddiqui/voxlock/resolve/' + VL_REV + '/onnx/v2/'
WHEEL = 'voxlock-1.3.1-py3-none-any.whl'
SOURCES = {
    'camp': [
        ('campplus.onnx',
         'https://github.com/k2-fsa/sherpa-onnx/releases/download/speaker-recongition-models/3dspeaker_speech_campplus_sv_zh-cn_16k-common.onnx',
         'e6af4d4c444f3dab01d991bb9b7d5af98eb979e329f6c8880a19d5553561ed25')],
    'sc10': [
        ('config.json', SC+'10m/int8/config.json', 'e07db8fee1d4f909d85fbe156db97f09b5e9b05b16246e6ff2e59906270a93d4'),
        ('enroll.onnx', SC+'10m/int8/enroll.onnx', '7ef5dffece521ceae4a4f75576f4f59b67d66b271299565c0fceae63e61b960b'),
        ('step.onnx', SC+'10m/int8/step.onnx','125b1bab05eb0d19cf1e5b271c0fc6e13708e81693534778256266d2356c07dd'),
        ('onnx_stream.py', SC+'voice_isolator/onnx_stream.py','7006fc06cf3a0a376d59fcfd2ab6ebba8aeae3539541982184c2f15896dce481')],
    'agent10': [
        ('config.json', SC+'agent-10m/int8/config.json', '0bfbd62ccc4f744d635db90ff0c48df9c25e86b988705678991274e15ced6a05'),
        ('enroll.onnx', SC+'agent-10m/int8/enroll.onnx', '9c7d8e5af26b16a129bf1165a235cb426308bf27dd3f93b600481ee43bb79b9f'),
        ('step.onnx', SC+'agent-10m/int8/step.onnx','e7560952f72dc4582f584034c1fc9aba060a689217a3f7353dfe6179d6cddb10'),
        ('onnx_stream.py', SC+'voice_isolator/onnx_stream.py','7006fc06cf3a0a376d59fcfd2ab6ebba8aeae3539541982184c2f15896dce481')],
    'voxlock': [
        ('enroll.onnx', VL+'enroll.onnx','81f305c9b7a32f13d1401f53bb4c6301826a607c9e807e60912f36ef1b9fae29'),
        ('chunk_int8.onnx',VL+'chunk_int8.onnx','c50ffdc8d723fd4f91cb08889f3d0143491f95967b705f35c444a0b4afe88172'),
        (WHEEL, 'https://files.pythonhosted.org/packages/6e/39/9c7a06688caab808a6e7c25c2f14a9f902c3779e3d113ad901801a135e6e/'+WHEEL,
         '1bbc2e285e9d6d8b84844f631db9e2995545c612b998234347129d34e6523d2a')],
    'samples': [(Path(f['path']).name, META['base_url'] + f['path'], f['sha256']) for f in META['files']]
}

def sha(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()

def download(url, dest, expected):
    dest.parent.mkdir(parents=True, exist_ok=True)
    for attempt in range(3):
        pending = None
        try:
            req = Request(url, headers={'User-Agent':'OnlyMeResearch/1.0'})
            with urlopen(req, timeout=45) as src, tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as dst:
                pending = Path(dst.name)
                while buf := src.read(262144):
                    dst.write(buf)
                    if dst.tell() > 70000000:
                        raise ValueError('unexpected size')
            if sha(pending) != expected:
                raise ValueError('SHA-256 mismatch for '+dest.name)
            os.replace(pending, dest)
            return
        except OSError:
            if attempt == 2:
                raise
            time.sleep(1+attempt)
        finally:
            if pending is not None:
                pending.unlink(missing_ok=True)

def check(group, cache=CACHE, fetch=False):
    folder = cache / group
    for name, url, digest in SOURCES[group]:
        path = folder / name
        if not path.is_file() or sha(path) != digest:
            if not fetch:
                raise RuntimeError(f'Missing or changed file {path}. Verify before running prepare.py --fetch {group}')
            print('Fetching '+group+'/'+name, flush=True)
            download(url, path, digest)
    return folder

if __name__ == '__main__':
    p = ArgumentParser(description='Without --fetch the check is offline. Review README and upstream terms before download.')
    p.add_argument('groups', nargs='+', choices=sorted(SOURCES))
    p.add_argument('--fetch', action='store_true', help='download missing/invalid pinned upstream artifacts')
    p.add_argument('--cache', type=Path, default=CACHE)
    args = p.parse_args()
    for group in args.groups:
        check(group, args.cache, args.fetch)
        print(group, 'OK',len(SOURCES[group]),'SHA-256 checks')
