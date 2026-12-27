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
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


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
