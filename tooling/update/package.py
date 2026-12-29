# SPDX-License-Identifier: GPL-2.0-or-later
"""One signed update package (tooling/pipeline/MANIFEST.md): what publish writes and the tablet's updater reads.

package.json is {"manifest": TEXT, "signature": BASE64}: one file, so a reader never sees a new manifest with an old signature. TEXT is
the manifest's JSON exactly as it was signed. Every other byte of the package is a piece, a file named by its SHA-256 under blobs/.
The signature is ECDSA P-256 over SHA-256, by openssl on both sides."""
import base64
import hashlib
import json
import re
import subprocess
import tempfile
from pathlib import Path

SCHEMA = 1
NAME = re.compile(r'[A-Za-z0-9._-]+')
SHA = re.compile(r'[0-9a-f]{64}')
ESP_CONFIG = 'EFI/UniXNU/unixnu.toml'


class Bad(Exception):
    """The package must not be installed: the message is for the person at the tablet."""


def file_sha(path):
    digest = hashlib.sha256()   # hashlib.file_digest needs Python 3.11; macOS has Apple's 3.9
    with open(path, 'rb') as f:
        while chunk := f.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def openssl(*args):
    return subprocess.run(['openssl', 'dgst', '-sha256', *map(str, args)], capture_output=True)


def seal(manifest, key):
    """package.json's bytes for MANIFEST, signed with the private KEY."""
    text = json.dumps(manifest, indent=1, sort_keys=True)
    check(manifest)
    with tempfile.TemporaryDirectory() as tmp:
        body, sig = Path(tmp) / 'm', Path(tmp) / 's'
        body.write_text(text)
        done = openssl('-sign', key, '-out', sig, body)
        if done.returncode:
            raise Bad(f'openssl did not sign: {done.stderr.decode().strip()}')
        return json.dumps({'manifest': text, 'signature': base64.b64encode(sig.read_bytes()).decode()}).encode()


def unseal(raw, public):
    """The manifest in package.json's bytes RAW. Nothing of the manifest is looked at before its signature holds under PUBLIC."""
    try:
        box = json.loads(raw)
        text, signature = box['manifest'].encode(), base64.b64decode(box['signature'], validate=True)
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        raise Bad(f'this is not an update package ({error})') from None
    with tempfile.TemporaryDirectory() as tmp:
        body, sig = Path(tmp) / 'm', Path(tmp) / 's'
        body.write_bytes(text)
        sig.write_bytes(signature)
        if openssl('-verify', public, '-signature', sig, body).returncode:
            raise Bad('the signature is not from this tablet\'s owner: nothing was changed')
    manifest = json.loads(text)
    check(manifest)
    return manifest


def fixed_path(path):
    """A file of the EFI volume a package may replace: under EFI/UniXNU, not the menu and not a system's payload folder."""
    parts = path.split('/')
    return (parts[:2] == ['EFI', 'UniXNU'] and len(parts) > 2 and all(NAME.fullmatch(p) and p.strip('.') for p in parts)
            and parts[2].lower() != 'payloads' and path.lower() != ESP_CONFIG.lower())


def check(manifest):
    """Refuses what the updater could not install safely. Fields it does not know are left alone."""
    def need(ok, what):
        if not ok:
            raise Bad(f'bad manifest: {what}')
    need(isinstance(manifest, dict) and manifest.get('schema') == SCHEMA, f'schema {SCHEMA} expected')
    try:
        for name in ('unit', 'version'):
            need(NAME.fullmatch(manifest[name]) and manifest[name].strip('.'), name)
        for piece in pieces(manifest):
            need(SHA.fullmatch(piece['sha256']) and type(piece['bytes']) is int and piece['bytes'] >= 0, 'a piece')
        for name in manifest['system']:
            need(NAME.fullmatch(name) and name.strip('.'), f'system file {name}')
        for path in manifest['files']:
            need(fixed_path(path), f'file {path}')
        need(all(type(manifest['esp'][k]) is int for k in ('first_lba', 'blocks')), 'esp')
        ids = [entry['id'] for entry in manifest['menu']]
        need(manifest['default'] in ids and len(set(ids)) == len(ids), 'menu')
        for entry in manifest['menu']:
            need(entry['type'] == 'xnu' and entry['path'] in manifest['system'], f"menu entry {entry['id']}")
            need(entry.get('initrd', entry['path']) in manifest['system'], f"menu entry {entry['id']}")
            need(all(type(v) is str and v.isprintable() for v in entry.values()), f"menu entry {entry['id']}")
            for tail in ('.adt', '.trustcache'):   # the firmware reads both next to the kernel (Boot.c, Guard)
                need(entry['path'] + tail in manifest['system'], f"{entry['path']}{tail} is missing")
        need(NAME.fullmatch(manifest['userland']['stage']), 'userland')
        if manifest.get('maint'):
            need(set(manifest['maint']['files']) == {'Image', 'initrd.gz', 'piano.dtb'}, 'maint')
            need('piano.diag=maintenance' in manifest['maint']['args'].split(), 'maint')
    except (KeyError, TypeError, AttributeError) as error:
        raise Bad(f'bad manifest: {error!r}') from None


def pieces(manifest):
    """Every piece the manifest names."""
    yield from manifest['system'].values()
    yield from manifest['files'].values()
    if manifest.get('boot_a'):
        yield manifest['boot_a']
    yield manifest['userland']['archive']
    yield manifest['userland']['apply']
    if manifest.get('maint'):
        yield from manifest['maint']['files'].values()


# Standalone userland releases have no boot payloads or device-specific fields. Their local manifest is the trust anchor.
PACK_ABI = {'directmetal': 'a830_user_client', 'directinfer': 'piano_ane_control'}
ANE_PROGRAMS = ('piano-aned-helper', 'piano-ane-cpu', 'piano-ane-dsp')
SKELETON = 'libpiano_npu_skel.so'
RPC_FILES = ('libcdsprpc.dylib', 'piano-fastrpc-hello')
INFER_TOOLS = ('qwen4-infer', 'mlx', 'llama.cpp')


def metal_bundle(abi):
    return f'NativeAdrenoMetal{abi if abi > 5 else ""}.bundle'


def pack_filename(name, version, archive_format='tar.zst'):
    if name not in PACK_ABI or not isinstance(version, str) or not NAME.fullmatch(version) or not version.strip('.'):
        raise Bad('bad pack name or version')
    if archive_format not in ('tar.gz', 'tar.zst'):
        raise Bad('bad pack archive format')
    return f'{name}-{version}-arm64e.{archive_format}'


def check_pack(manifest, name, running=None):
    """Return the expected archive name. Match the interface the selected pack uses, independent of the OS build."""
    if name not in PACK_ABI or not isinstance(manifest, dict) or manifest.get('name') != name:
        raise Bad(f'expected a {name} manifest')
    if manifest.get('arch') != 'arm64e':
        raise Bad(f'{name}: architecture mismatch, expected arm64e')
    filename = pack_filename(name, manifest.get('version'), manifest.get('archive_format', 'tar.zst'))
    key = PACK_ABI[name]
    requirements = manifest.get('abi_requirements')
    abi = requirements.get(key) if isinstance(requirements, dict) else None
    if type(abi) is not int or abi <= 0:
        raise Bad(f'{name}: missing or invalid ABI requirement {key}')
    if running is not None and running.get(key) != abi:
        raise Bad(f'{name}: kernel ABI mismatch for {key}: needs {abi}, running {running.get(key, "unknown")}')
    if name == 'directmetal':
        bundle = metal_bundle(abi)
        required = {f'{bundle}/Contents/Info.plist', f'{bundle}/Contents/MacOS/NativeAdrenoMetal',
                    f'{bundle}/Contents/MacOS/libpiano_a830_direct.dylib', f'{bundle}/Contents/MacOS/libpiano_a830_compiler.dylib'}
        prefixes = (f'{bundle}/Contents/', 'metallib/')
    else:
        required = {*(f'piano-ane/{f}' for f in (*ANE_PROGRAMS, SKELETON)), *(f'fastrpc/{f}' for f in RPC_FILES)}
        prefixes = ('fastrpc/', *(f'{tool}/' for tool in INFER_TOOLS))
    seen = set()
    try:
        if not SHA.fullmatch(manifest['pack_sha256']) or not isinstance(manifest['files'], list):
            raise Bad(f'{name}: invalid pack SHA-256 or files')
        for row in manifest['files']:
            path = row['path']
            if (not isinstance(path, str) or any(not re.fullmatch(r'[A-Za-z0-9._+@-]+', p) or p in ('.', '..') for p in path.split('/'))
                    or not (path in required or path.startswith(prefixes)) or path.casefold() in seen):
                raise Bad(f'{name}: unsafe or duplicate file path {path!r}')
            if type(row['size']) is not int or row['size'] < 0 or not SHA.fullmatch(row['sha256']):
                raise Bad(f'{name}: invalid size or SHA-256 for {path}')
            seen.add(path.casefold())
    except (KeyError, TypeError) as error:
        raise Bad(f'{name}: malformed pack manifest: {error}') from None
    if missing := required - {row['path'] for row in manifest['files']}:
        raise Bad(f'{name}: missing {sorted(missing)[0]}')
    if name == 'directmetal' and not any(p.startswith('metallib/') and p.endswith('.metallib') for p in seen):
        raise Bad('directmetal: missing shaders')
    return filename
