# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the desktop bundles using the exact bytes shipped at each destination."""
from hashlib import sha256
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile

MONITOR_APP = "/Applications/PianoMonitor.app"
MONITOR = MONITOR_APP + "/Contents/MacOS/PianoMonitor"
AGENT_DIR = MONITOR_APP + "/Contents/Library/LaunchAgents/"
SEAL = "Contents/_CodeSignature/CodeResources"
# The retired settings app and pane stay here: stage.py --verify-desktop-archive,
# rollback pairing and the W49 gate still verify older kits that carry them.
# Only Piano Monitor is required in a new desktop kit.
DESKTOP_BUNDLES = {
    MONITOR_APP: MONITOR,
    "/Applications/PianoTabletSettings.app": "/Applications/PianoTabletSettings.app/Contents/MacOS/PianoTabletSettings",
    "/Library/PreferencePanes/PianoTablet.prefPane": "/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet",
}
REQUIRED_DESKTOP_BUNDLES = frozenset((MONITOR_APP,))
MACHO_MAGIC = {
    bytes.fromhex(value) for value in (
        "feedface", "cefaedfe", "feedfacf", "cffaedfe", "cafebabe", "bebafeca", "bfbafeca"
    )
}


def signatures(path):
    with path.open("rb") as stream:
        if stream.read(4) not in MACHO_MAGIC:
            return {}
    architectures = subprocess.run(["/usr/bin/lipo", "-archs", str(path)], text=True,
                                   capture_output=True, timeout=15, check=True).stdout.split()
    if not architectures:
        raise ValueError(f"Cannot identify Mach-O architectures for {path}")
    hashes = {}
    for arch in architectures:
        result = subprocess.run(["/usr/bin/codesign", "-dvvv", "--arch", arch, str(path)], text=True,
                                capture_output=True, timeout=15)
        values = re.findall(r"^CDHash=([0-9a-fA-F]{40})$", result.stderr, re.M)
        if result.returncode or len(values) != 1:
            raise ValueError(f"Cannot read {arch} CDHash for {path}")
        hashes[arch] = values[0].lower()
    return hashes



def desktop_destination(dest):
    return any(dest.startswith(bundle + "/") for bundle in DESKTOP_BUNDLES)


def manifest_entries(manifest, read_file):
    """Return bundle members from the manifest and verify their checksums."""
    for line in manifest.splitlines():
        if not line or line.startswith("#"):
            continue
        row = line.split("\t")
        if len(row) < 9 or not desktop_destination(row[8]):
            continue
        _, kind, _, mode, _, _, digest, staged, dest = row[:9]
        parts = staged.split("/")
        if kind != "file" or parts[0] != "files" or any(part in ("", ".", "..") for part in parts):
            raise ValueError(f"{dest}: invalid staged desktop bundle file {staged}")
        data = read_file(staged)
        if sha256(data).hexdigest() != digest:
            raise ValueError(f"{dest}: staged file differs from manifest SHA-256")
        yield dest, mode, data


def directory_entries(stage, manifest_sha=None):
    manifest = (stage / "manifest.tsv").read_bytes()
    if manifest_sha and sha256(manifest).hexdigest() != manifest_sha:
        raise ValueError(f"{stage}: manifest differs from the release receipt")

    def read_file(name):
        path = stage / name
        if not path.is_file() or path.resolve() != path:
            raise ValueError(f"{path}: missing or linked desktop bundle file")
        return path.read_bytes()

    return manifest_entries(manifest.decode(), read_file)


def verify_archive(path, trusted, *, manifest_sha=None):
    with tarfile.open(path) as archive:
        def read_file(name):
            member = archive.getmember("userland/" + name)
            if not member.isfile():
                raise ValueError(f"{path}: {member.name} is not a regular file")
            with archive.extractfile(member) as stream:
                return stream.read()

        try:
            manifest = read_file("manifest.tsv")
            if manifest_sha and sha256(manifest).hexdigest() != manifest_sha:
                raise ValueError(f"{path}: manifest differs from the desktop stage")
            hashes, _ = verify_bundles(manifest_entries(manifest.decode(), read_file), required=True, trusted=trusted)
        except KeyError as exc:
            raise ValueError(f"{path}: missing archive member {exc}") from None
    return hashes

def verify_bundles(entries, *, required=False, trusted=None, reseal_monitor=False):
    """Check (destination, mode, bytes or Path) rows, returning executable hashes and any resealed bytes.

    Resealing is for explicit Monitor carry overrides. Verification of existing
    artifacts never changes their signatures or treats a missing seal as repairable.
    """
    files = {}
    for dest, mode, source in entries:
        if not desktop_destination(dest):
            continue
        path = Path(dest)
        if dest in files or ".." in path.parts or path.as_posix() != dest:
            raise ValueError(f"Invalid or repeated desktop bundle destination: {dest}")
        files[dest] = (mode, source)
    cdhashes, changes = {}, {}
    for bundle, exe in DESKTOP_BUNDLES.items():
        prefix = bundle + "/"
        members = {dest.removeprefix(prefix): value for dest, value in files.items() if dest.startswith(prefix)}
        if not members and (not required or bundle not in REQUIRED_DESKTOP_BUNDLES):
            continue
        for name in (exe.removeprefix(prefix), "Contents/Info.plist", SEAL):
            if name not in members:
                raise ValueError(f"Desktop userland is missing {prefix}{name}")
        if not int(files[exe][0], 8) & 0o111:
            raise ValueError(f"Desktop userland executable has no execute permission: {exe}")
        with tempfile.TemporaryDirectory(prefix="piano-desktop-seal-") as scratch:
            app = Path(scratch) / Path(bundle).name
            for name, (mode, source) in members.items():
                path = app / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(source if isinstance(source, bytes) else source.read_bytes())
                path.chmod(int(mode, 8))
            command = ["/usr/bin/codesign", "--verify", "--strict", str(app)]
            result = subprocess.run(command, capture_output=True, text=True, timeout=30)
            if result.returncode and reseal_monitor and bundle == MONITOR_APP:
                signing = subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", "-r-", str(app)],
                                         input='designated => identifier "com.unixnu.piano-monitor"\n',
                                         capture_output=True, text=True, timeout=30)
                if signing.returncode:
                    raise ValueError(f"{bundle}: cannot reseal carried bundle: {signing.stderr.strip()}")
                result = subprocess.run(command, capture_output=True, text=True, timeout=30)
                changes.update({exe: (app / exe.removeprefix(prefix)).read_bytes(),
                                prefix + SEAL: (app / SEAL).read_bytes()})
            if result.returncode:
                raise ValueError(f"{bundle}: strict bundle verification failed: {result.stderr.strip()}")
            hashes = signatures(app / exe.removeprefix(prefix))
            if not hashes:
                raise ValueError(f"{exe}: no signed Mach-O CDHash")
            if trusted is not None:
                missing = set(hashes.values()) - trusted
                if missing:
                    raise ValueError(f"{exe}: CDHash {', '.join(sorted(missing))} absent from kernel.macho.trustcache")
            cdhashes[exe] = hashes
    return cdhashes, changes
