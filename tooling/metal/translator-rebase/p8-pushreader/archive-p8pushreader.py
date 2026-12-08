from hashlib import sha256
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile

root = Path(__file__).resolve().parent
bundle = root / 'nam2-r4a/build/host-candidate-p8pushreader/NativeAdrenoMetal.bundle'
release = root / 'delivery-p8-pushreader'
release.mkdir(exist_ok=True)
copy = release / bundle.name
if copy.exists():
    shutil.rmtree(copy)
shutil.copytree(bundle, copy, symlinks=True)


def digest(path):
    with path.open('rb') as file:
        return sha256(file.read()).hexdigest()


def normalize(info):
    info.uid = 0
    info.gid = 0
    info.uname = 'root'
    info.gname = 'wheel'
    info.mtime = 0
    return info


tar_path = release / 'NativeAdrenoMetal-NAM2-R4a-p8pushreader-20261208.tar'
with tarfile.open(tar_path, 'w', format=tarfile.USTAR_FORMAT) as tar:
    tar.add(copy, arcname=copy.name, filter=normalize)
with tempfile.TemporaryDirectory(dir=release) as scratch:
    with tarfile.open(tar_path) as tar:
        tar.extractall(scratch, filter='data')
    extracted = Path(scratch) / bundle.name
    subprocess.run(['codesign', '--verify', '--deep', '--strict', extracted], check=True)
    lines = []
    for path in sorted(copy.rglob('*')):
        if not path.is_file():
            continue
        relative = path.relative_to(copy)
        sha = digest(path)
        assert sha == digest(extracted / relative)
        cd = arch = '-'
        if path.parent.name == 'MacOS':
            subprocess.run(['codesign', '--verify', '--strict', '--all-architectures', path], check=True)
            sig = subprocess.run(['codesign', '-d', '--verbose=4', path],
                                 capture_output=True, text=True, check=True).stderr
            cd = re.search(r'^CDHash=(.*)$', sig, re.M)[1]
            arch = subprocess.check_output(['lipo', '-archs', path], text=True).strip()
        lines.append(f'{relative}\t{arch}\t{sha}\t{cd}')
(release / 'artifact-identities.tsv').write_text('path\tarch\tSHA-256\tCDHash\n' + '\n'.join(lines) + '\n')
(release / 'SHA256SUMS').write_text(
    ''.join(f'{digest(p)}  {p.relative_to(release)}\n' for p in sorted(copy.rglob('*')) if p.is_file())
    + f'{digest(tar_path)}  {tar_path.name}\n')
print('\n'.join(lines))
print(tar_path.name, digest(tar_path))
