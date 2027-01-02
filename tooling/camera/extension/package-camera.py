#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and verify the native arm64 B-TC camera package. Identity details stay in the environment or local config; with no
Team ID configured the package is ad hoc around prebuilt/mac's extension."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parent
REPO = SOURCE.parents[2]
_ICON_SPEC = importlib.util.spec_from_file_location("camera_icon", SOURCE / "camera_icon.py")
_ICON_MOD = importlib.util.module_from_spec(_ICON_SPEC)
_ICON_SPEC.loader.exec_module(_ICON_MOD)
TEAM_ENV = "PIANO_CAMERA_TEAM"
TEAM_FILE_ENV = "PIANO_CAMERA_TEAM_FILE"
TEAM_RE = re.compile(r"[A-Z0-9]{10}")


def configured_team():
    """The Team ID from PIANO_CAMERA_TEAM or a local config file, else None (no personal literal in the repository)."""
    value = os.environ.get(TEAM_ENV)
    if value is None:
        explicit = os.environ.get(TEAM_FILE_ENV)
        paths = (Path(explicit),) if explicit else (REPO / "private/camera-team", Path.home() / ".config/piano/camera-team")
        for path in paths:
            if path.is_file():
                value = path.read_text()
                break
    if value is None:
        return None
    team = value.strip()
    if not TEAM_RE.fullmatch(team):
        raise SystemExit(f"{TEAM_ENV} / local camera-team config must be a 10-character Apple Team ID")
    return team


TEAM = configured_team()
HOST = "com.unixnu.PianoCamera"
EXT = HOST + ".Extension"
CAPTURE = HOST + "Capture"
GROUP = (TEAM + "." if TEAM else "") + HOST
SERVICE = GROUP + ".Extension.service"
INSTALL = "com.apple.developer.system-extension.install"
GROUPS = "com.apple.security.application-groups"
SANDBOX = "com.apple.security.app-sandbox"
IOKIT = "com.apple.security.temporary-exception.iokit-user-client-class"
TRANSPORT = "com.unixnu.piano-camera.client"
CAMERA = "com.apple.security.device.camera"
# The host is trust-cached (system-extension.install needs it), so tccd counts it as a platform binary and refuses its Camera prompt
# ("Platform binary prompting is 'Deny'", measured on tablet 1, 2027-01-01). This lets it ask; the user still answers.
PROMPT = "com.apple.private.tcc.allow-prompting"
# The host's tap to focus: a driver connection that can focus and nothing else, so the picture still needs the user's yes.
FOCUS = "com.unixnu.piano-camera.focus"


def group(team):
    return (team + "." if team else "") + HOST


def service(team):
    return group(team) + ".Extension.service"


def entitlements(team):
    members = group(team)
    return {
        HOST: {INSTALL: True, CAMERA: True, PROMPT: ["kTCCServiceCamera"], FOCUS: True, GROUPS: [members]},
        EXT: {SANDBOX: True, GROUPS: [members], IOKIT: ["PianoCameraUserClient"], TRANSPORT: True},
        CAPTURE: {CAMERA: True},
    }


GROUP = group(TEAM)
SERVICE = service(TEAM)
ENTITLEMENTS = entitlements(TEAM)
PREBUILT = REPO / "prebuilt/mac"
# Development branches of the 27.3 sysextd certificate requirement.
REQUIREMENT = ("anchor apple generic and (certificate leaf[field.1.2.840.113635.100.6.1.12] exists "
               "or (certificate 1[field.1.2.840.113635.100.6.2.1] exists and "
               "(certificate leaf[field.1.2.840.113635.100.6.1.25.1] exists or "
               "certificate leaf[field.1.2.840.113635.100.6.1.25.2] exists)))")


def quiet(args, label, *, data=None):
    result = subprocess.run(args, input=data, capture_output=True)
    if result.returncode:
        diagnostic = result.stderr.lower()
        reason = (" (keychain interaction unavailable)" if any(
            word in diagnostic for word in (b"interaction", b"errsecinternalcomponent", b"keychain")) else "")
        raise SystemExit(f"{label} failed (exit {result.returncode}){reason}")
    return result


def team_id():
    team = TEAM or configured_team()
    if team is None:
        raise SystemExit(f"camera team: set {TEAM_ENV} or write the Team ID in private/camera-team")
    return team


def identity():
    team = team_id()
    text = quiet(["security", "find-identity", "-v", "-p", "codesigning"], "identity lookup").stdout
    valid = set(re.findall(rb'^\s*\d+\) ([0-9A-Fa-f]{40}) ', text, re.M))
    certs = quiet(["security", "find-certificate", "-a", "-p", "-c", "Apple Development"], "certificate lookup").stdout
    matches = set()
    for pem in re.findall(rb'-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----', certs, re.S):
        der = quiet(["openssl", "x509", "-outform", "DER"], "certificate decoding", data=pem).stdout
        digest = hashlib.sha1(der).hexdigest().upper().encode()
        if digest not in valid:
            continue
        subject = quiet(["openssl", "x509", "-noout", "-subject", "-nameopt", "RFC2253"],
                        "certificate OU check", data=pem).stdout
        if re.search(rb'(?:^|[,=])OU=' + team.encode() + rb'(?:,|\s*$)', subject):
            matches.add(digest.decode())
    if len(matches) != 1:
        raise SystemExit("Expected one valid Apple Development signing identity for the configured team")
    return matches.pop()


def entries(package):
    app = package / "PianoCamera.app"
    extension = app / "Contents/Library/SystemExtensions" / (EXT + ".systemextension")
    capture = package / "PianoCameraCapture.app"
    return ((EXT, extension, EXT), (HOST, app, "PianoCamera"), (CAPTURE, capture, "PianoCameraCapture"))


def setup(bundle, identifier, executable, version, build, service=SERVICE):
    contents = bundle / "Contents"
    (contents / "MacOS").mkdir(parents=True, exist_ok=True)
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": executable,
        "CFBundleIdentifier": identifier,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": executable,
        "CFBundlePackageType": "SYSX" if identifier == EXT else "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": build,
        "LSMinimumSystemVersion": "14.0",
    }
    if identifier == EXT:
        info.update(CFBundleDisplayName="Piano Camera Extension",
                    CMIOExtension={"CMIOExtensionMachServiceName": service},
                    NSSystemExtensionUsageDescription="Publishes the front and rear cameras of the Xiaomi Pad 8 Pro.")
    else:
        info["LSUIElement"] = True
        info["CFBundleDisplayName"] = "Piano Camera" if identifier == HOST else "Piano Camera Capture"
        if identifier == HOST:
            info["CFBundleIconFile"] = "AppIcon"
            info["CFBundleIconName"] = "AppIcon"
            info["NSCameraUsageDescription"] = "Shows the selected camera and saves photos to Pictures."
            info["NSSystemExtensionUsageDescription"] = "Installs the Piano camera system extension."
            resources = contents / "Resources"
            resources.mkdir(parents=True, exist_ok=True)
            (resources / "AppIcon.icns").write_bytes(_ICON_MOD.build_icns())
        else:
            info["NSCameraUsageDescription"] = "Captures and saves test frames from the Piano cameras."
    (contents / "Info.plist").write_bytes(plistlib.dumps(info))


FRAMEWORKS = {
    HOST: ("Foundation", "CoreFoundation", "SystemExtensions", "AppKit", "AVFoundation", "CoreMedia", "CoreVideo",
           "CoreImage", "CoreGraphics", "QuartzCore", "IOKit"),
    EXT: ("Foundation", "CoreFoundation", "CoreMediaIO", "CoreMedia", "CoreVideo", "IOSurface", "IOKit", "CoreGraphics", "Accelerate"),
    CAPTURE: ("AppKit", "AVFoundation", "CoreMedia", "CoreVideo", "CoreImage", "CoreGraphics"),
}


def compile_executable(bundle, identifier, executable):
    env = dict(os.environ, DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer")
    cmd = ["xcrun", "--sdk", "macosx", "clang", "-arch", "arm64", "-mmacosx-version-min=14.0",
           "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fobjc-arc",
           "-o", str(bundle / "Contents/MacOS" / executable), str(SOURCE / f"{executable if identifier != EXT else 'PianoCameraExtension'}.m")]
    if identifier == HOST:
        cmd[-1:] = [str(SOURCE / "PianoCameraApp.m"), str(SOURCE / "PianoPreview.m")]
    for framework in FRAMEWORKS[identifier]:
        cmd.extend(("-framework", framework))
    subprocess.run(cmd, env=env, check=True)


def sign(bundle, identifier, signer, entitlements):
    with tempfile.TemporaryDirectory() as temp:
        rights = Path(temp) / "entitlements.plist"
        rights.write_bytes(plistlib.dumps(entitlements))
        cmd = ["codesign", "--force", "--sign", signer, "--timestamp=none", "--generate-entitlement-der",
               "--identifier", identifier, "--entitlements", str(rights)]
        if identifier == CAPTURE:
            cmd.extend(("--options", "runtime"))
        quiet([*cmd, str(bundle)], f"{identifier} signing")


def build_package(package, version, build, adhoc=None):
    if adhoc is None:
        adhoc = TEAM is None and configured_team() is None
    if adhoc:
        build_adhoc_package(package, version, build)
        return
    team = team_id()
    signing_hash = identity()
    for identifier, bundle, executable in entries(package):
        setup(bundle, identifier, executable, version, build, service=service(team))
        compile_executable(bundle, identifier, executable)
        sign(bundle, identifier, signing_hash, entitlements(team)[identifier])


def build_adhoc_package(package, version="1.1", build="2"):
    """The apps and extension with no certificate and no Team ID: the extension is the checked-in prebuilt/mac one (exact
    bytes and CDHash); the host and capture apps are built and signed ad hoc with the no-team group and Mach service."""
    for identifier, bundle, executable in entries(package):
        if identifier == EXT:
            copy_prebuilt_extension(bundle)
            continue
        setup(bundle, identifier, executable, version, build, service=service(None))
        compile_executable(bundle, identifier, executable)
        sign(bundle, identifier, "-", entitlements(None)[identifier])


def build_adhoc_extension(bundle, version="1.1", build="2"):
    """The extension alone, signed ad hoc for prebuilt/mac: no certificate and no team, so its group and Mach service have no team
    prefix. A package around it is built by build_adhoc_package (or package-camera.py --adhoc)."""
    setup(bundle, EXT, EXT, version, build, service=service(None))
    compile_executable(bundle, EXT, EXT)
    sign(bundle, EXT, "-", entitlements(None)[EXT])
    quiet(["codesign", "--verify", "--strict", str(bundle)], "ad-hoc signature verification")
    display = quiet(["codesign", "-dvvv", str(bundle)], "ad-hoc signing metadata").stderr.decode()
    if "Signature=adhoc" not in display or "TeamIdentifier=not set" not in display or "Authority=" in display:
        fail(EXT)


def has_der(data):
    # LC_CODE_SIGNATURE -> EmbeddedSignature superblob -> DER entitlements slot.
    _, cpu, subtype, _, cmds, _, _, _ = struct.unpack_from("<8I", data)
    if cpu != 0x100000c or subtype & 0xff != 0:
        return False
    offset = 32
    for _ in range(cmds):
        kind, length = struct.unpack_from("<2I", data, offset)
        if kind == 0x1d:
            start, size = struct.unpack_from("<2I", data, offset + 8)
            magic, total, count = struct.unpack_from(">3I", data, start)
            if magic != 0xfade0cc0 or total > size:
                return False
            for index in range(count):
                slot, child = struct.unpack_from(">2I", data, start + 12 + index * 8)
                if slot == 7:
                    magic, length = struct.unpack_from(">2I", data, start + child)
                    return magic == 0xfade7172 and 8 < length <= total - child
            return False
        offset += length
    return False


def macho_cdhash(data):
    """The exact CDHash (hex) of a thin arm64 Mach-O: SHA-256 of its SHA-256 CodeDirectory, truncated to 20 bytes, as
    XNU's trust cache and stage-soft-metal.py compute it."""
    if data[:4] != b"\xcf\xfa\xed\xfe":
        raise SystemExit("not a thin 64-bit Mach-O")
    cmds, = struct.unpack_from("<I", data, 16)
    offset = 32
    for _ in range(cmds):
        kind, length = struct.unpack_from("<2I", data, offset)
        if kind == 0x1D:
            start, size = struct.unpack_from("<2I", data, offset + 8)
            blob = data[start:start + size]
            magic, _, count = struct.unpack_from(">III", blob, 0)
            if magic != 0xFADE0CC0:
                raise SystemExit("no embedded signature")
            for index in range(count):
                _, child = struct.unpack_from(">II", blob, 12 + 8 * index)
                cd_magic, cd_length = struct.unpack_from(">II", blob, child)
                if cd_magic == 0xFADE0C02 and blob[child + 37] == 2:
                    return hashlib.sha256(blob[child:child + cd_length]).digest()[:20].hex()
            raise SystemExit("no SHA-256 CodeDirectory")
        offset += length
    raise SystemExit("not signed")


def prebuilt_extension():
    """The checked-in ad-hoc extension bundle, checked byte for byte against prebuilt/mac/manifest.json."""
    manifest_path = PREBUILT / "manifest.json"
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, ValueError) as error:
        raise SystemExit(f"prebuilt/mac/manifest.json: {error}") from None
    prefix = f"camera/{EXT}.systemextension/"
    members = manifest.get("members") if isinstance(manifest, dict) else None
    if not isinstance(members, dict):
        raise SystemExit("prebuilt/mac/manifest.json: no members")
    entries_ = {name[len(prefix):]: entry for name, entry in members.items()
                if isinstance(name, str) and name.startswith(prefix) and isinstance(entry, dict)}
    bundle = PREBUILT / "camera" / (EXT + ".systemextension")
    if bundle.is_symlink() or not bundle.is_dir():
        raise SystemExit(f"prebuilt/mac: no {EXT}.systemextension bundle")
    files = {path.relative_to(bundle).as_posix(): path for path in sorted(bundle.rglob("*"))
             if path.is_file() and not path.is_symlink()}
    if not entries_ or set(files) != set(entries_):
        raise SystemExit("prebuilt/mac extension files differ from manifest.json")
    for rel, path in files.items():
        data = path.read_bytes()
        entry = entries_[rel]
        if len(data) != entry.get("bytes") or hashlib.sha256(data).hexdigest() != entry.get("sha256"):
            raise SystemExit(f"prebuilt/mac extension {rel}: bytes differ from manifest.json")
    return bundle, files


def copy_prebuilt_extension(bundle):
    source, files = prebuilt_extension()
    if bundle.exists():
        raise SystemExit(f"{bundle}: extension destination exists")
    for rel, path in files.items():
        target = bundle / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, target)
        target.chmod(0o755 if rel == "Contents/MacOS/" + EXT else 0o644)


def verify_package(package, adhoc=None):
    if adhoc is None:
        adhoc = TEAM is None and configured_team() is None
    team = None if adhoc else team_id()
    expected_group, expected_service = group(team), service(team)
    expected_entitlements = entitlements(team)
    manifest = []
    for identifier, bundle, executable in entries(package):
        label = str(bundle)
        verify = ["codesign", "--verify", "--deep", "--strict"]
        if not adhoc:
            verify.extend(("-R", "=" + REQUIREMENT))
        quiet([*verify, label], f"{identifier} signature verification")
        display = quiet(["codesign", "-dvvv", "--arch", "arm64", label], f"{identifier} signing metadata").stderr.decode()
        fields = dict(re.findall(r"^(Identifier|TeamIdentifier|CDHash|Format|Hash type)=(.+)$", display, re.M))
        check = lambda condition: None if condition else fail(identifier)
        if adhoc:
            check(fields.get("Identifier") == identifier and fields.get("TeamIdentifier") == "not set"
                  and re.fullmatch("[0-9a-f]{40}", fields.get("CDHash", ""))
                  and "Signature=adhoc" in display and "Authority=" not in display)
        else:
            check(fields.get("Identifier") == identifier and fields.get("TeamIdentifier") == team
                  and re.fullmatch("[0-9a-f]{40}", fields.get("CDHash", "")))
        rights = quiet(["codesign", "-d", "--arch", "arm64", "--entitlements", ":-", label],
                       f"{identifier} signed entitlements").stdout
        check(plistlib.loads(rights) == expected_entitlements[identifier])
        info = plistlib.loads((bundle / "Contents/Info.plist").read_bytes())
        check(info.get("CFBundleIdentifier") == identifier and info.get("CFBundleExecutable") == executable
              and info.get("CFBundleShortVersionString") and info.get("CFBundleVersion"))
        if identifier == EXT:
            check(info.get("CFBundlePackageType") == "SYSX" and "NSCameraUsageDescription" not in info
                  and info.get("CMIOExtension", {}).get("CMIOExtensionMachServiceName") == expected_service
                  and expected_service.startswith(expected_group + "."))
        if identifier in (HOST, CAPTURE):
            check(info.get("NSCameraUsageDescription"))
        if identifier == HOST:
            icon_path = bundle / "Contents/Resources/AppIcon.icns"
            check(info.get("CFBundleIconFile") == "AppIcon" and icon_path.is_file()
                  and icon_path.read_bytes()[:4] == b"icns")
        binary = bundle / "Contents/MacOS" / executable
        data = binary.read_bytes()
        check(data[:4] == b"\xcf\xfa\xed\xfe" and has_der(data))
        try:
            computed = macho_cdhash(data)
        except SystemExit as error:
            raise SystemExit(f"{identifier}: {error}") from None
        check(fields.get("CDHash") == computed)
        manifest.append({"identifier": identifier, "team": team, "arch": "arm64", "cdhash": computed,
                         "sha256": hashlib.sha256(data).hexdigest(), "path": binary.relative_to(package).as_posix()})
    return manifest


def fail(identifier):
    raise SystemExit(f"{identifier} failed the signing, bundle or entitlement contract")


def source_commit():
    return subprocess.check_output(["git", "-C", REPO, "rev-parse", "HEAD"], text=True).strip()


def package_record(package, adhoc=None):
    return {"source_commit": source_commit(), "executables": verify_package(package, adhoc=adhoc)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--adhoc", action="store_true",
                        help="ad-hoc package with no Team ID: prebuilt/mac extension, host and capture signed ad hoc")
    parser.add_argument("--verify-adhoc", action="store_true",
                        help="verify an ad-hoc package and print the exact CDHashes for the ESP or dev trust cache")
    parser.add_argument("--build", default="2")
    args = parser.parse_args()
    package = args.package.resolve()
    if args.verify or args.verify_adhoc:
        adhoc = args.adhoc or args.verify_adhoc
        if not adhoc:
            try:
                declared = json.loads((package / "cdhashes.json").read_text())
                executables = declared.get("executables") if isinstance(declared, dict) else None
                if isinstance(executables, list) and executables and all(
                        isinstance(entry, dict) and entry.get("team") is None for entry in executables):
                    adhoc = True
            except (OSError, ValueError, TypeError):
                pass
        manifest = package_record(package, adhoc=adhoc)
        if manifest != json.loads((package / "cdhashes.json").read_text()):
            raise SystemExit("Signed executables differ from the package manifest")
        print(f"Verified {len(manifest['executables'])} final arm64 CDHashes")
        if args.verify_adhoc:
            for entry in manifest["executables"]:
                print(f"CDHASH {entry['identifier']} {entry['cdhash']}")
        return
    adhoc = args.adhoc or (TEAM is None and configured_team() is None)
    paths = ["tooling/camera/extension", "package/PianoCamera"] + (["prebuilt/mac"] if adhoc else [])
    dirty = subprocess.check_output(["git", "-C", REPO, "status", "--porcelain", "--untracked-files=no",
                                     "--", *paths], text=True)
    if dirty:
        raise SystemExit("Commit camera sources before packaging")
    package.parent.mkdir(parents=True, exist_ok=True)
    if package.exists():
        raise SystemExit("Package destination already exists")
    with tempfile.TemporaryDirectory(prefix=".camera-", dir=package.parent) as temp:
        working = Path(temp) / "package"
        build_package(working, "1.1", args.build, adhoc=adhoc)
        manifest = package_record(working, adhoc=adhoc)
        (working / "cdhashes.json").write_text(json.dumps(manifest, indent=2) + "\n")
        working.rename(package)
    print(package / "cdhashes.json")


if __name__ == "__main__":
    main()
