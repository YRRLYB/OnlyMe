"""Build and smoke-test a user-mode-only Windows x64 archive from an explicit allowlist."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
NOTICES = ROOT / 'packaging'
ORT = ROOT / 'third_party/onnxruntime-win-x64-1.19.2'
WEIGHTS = {
    'voxlock/enroll.onnx': '81f305c9b7a32f13d1401f53bb4c6301826a607c9e807e60912f36ef1b9fae29',
    'voxlock/chunk_int8.onnx': 'c50ffdc8d723fd4f91cb08889f3d0143491f95967b705f35c444a0b4afe88172',
    'camp/campplus.onnx': 'e6af4d4c444f3dab01d991bb9b7d5af98eb979e329f6c8880a19d5553561ed25',
}


def digest(file):
    with file.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def find_crt():
    vswhere = Path(os.environ['ProgramFiles(x86)']) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    path = subprocess.check_output([vswhere, '-latest', '-products', '*', '-requires',
                                    'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
                                    '-property', 'installationPath', '-utf8'], encoding='utf-8').strip()
    root = Path(path) / 'VC/Redist/MSVC'
    versions = [p for p in root.iterdir() if p.name[0].isdigit()]
    return max(versions, key=lambda p: tuple(map(int, p.name.split('.')))) / 'x64/Microsoft.VC143.CRT'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=ROOT/'build')
    parser.add_argument('--crt', type=Path)
    args = parser.parse_args()
    crt = args.crt or find_crt()
    files = {
        'OnlyMe.exe': args.build/'OnlyMePortable.exe',
        'onnxruntime.dll': ORT/'lib/onnxruntime.dll',
        'START.txt': NOTICES/'START.txt',
        'licenses/ONNXRuntime-LICENSE.txt': ORT/'LICENSE',
        'licenses/ONNXRuntime-ThirdPartyNotices.txt': ORT/'ThirdPartyNotices.txt',
    }
    for name in ['Apache-2.0.txt', 'VoxLock-NOTICE.txt', 'NOTICE.txt']:
        files['licenses/'+name] = NOTICES/name
    for name in ['msvcp140.dll', 'msvcp140_1.dll', 'vcruntime140.dll', 'vcruntime140_1.dll']:
        files[name] = crt/name
    for name, expected in WEIGHTS.items():
        path = ROOT/'models_cache'/name
        if digest(path) != expected:
            raise ValueError(f'Unexpected weights: {name}')
        files['models_cache/'+name] = path

    dist = ROOT/'dist'
    dist.mkdir(exist_ok=True)
    final = dist/'OnlyMe-Windows-x64.zip'
    with tempfile.TemporaryDirectory(dir=dist) as tmp:
        archive = Path(tmp)/final.name
        with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=4) as z:
            for name, source in files.items():
                z.write(source, 'OnlyMe/'+name)
        with zipfile.ZipFile(archive) as z:
            if sorted(z.namelist()) != sorted('OnlyMe/'+name for name in files):
                raise ValueError('Invalid archive contents')
            z.extractall(tmp)
        extracted = Path(tmp)/'OnlyMe'
        for name, source in files.items():
            if digest(extracted/name) != digest(source):
                raise ValueError('ZIP round trip failed: '+name)
        subprocess.run([extracted/'OnlyMe.exe', '--self-test'], cwd=extracted, check=True, timeout=90)
        os.replace(archive, final)
    final.with_suffix('.zip.sha256').write_text(digest(final)+'  '+final.name+'\n', encoding='ascii')
    print(f'PASS: verified {len(files)} files, extracted model smoke test, {final.stat().st_size} bytes')


if __name__ == '__main__':
    main()
