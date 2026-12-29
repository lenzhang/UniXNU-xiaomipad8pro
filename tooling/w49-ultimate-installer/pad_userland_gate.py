"""Bind an ESP's userland manifest and signed payloads to its checked trust cache."""

from dataclasses import dataclass
from hashlib import sha256
import os
from pathlib import Path
import posixpath
import re
import shlex

from installer_paths import load_records, release_description, required_record_path
from pad_userland import (
    DESTINATIONS, HASH, MODE, NAME, STAGE, STAGE_INSTALLER, File, Removal, check, deployment, manifest_checksum,
    parse_manifest, safe_path, sum_file,
)

from packaged_desktop import AGENT_DIR, desktop_destination, directory_entries, signatures, verify_bundles

CDHASH = re.compile(r"[0-9a-f]{40}")
LEGACY_RECORDS = Path(__file__).with_name("userland-records.json")
# Receipts name their deployment.tsv under the maintainer's scratch root as "${PIANO_SCRATCH_ROOT}/..." (the volume name
# stays private); the root comes from the environment, else the repository's out/scratch.
SCRATCH_ROOT_TOKEN = "${PIANO_SCRATCH_ROOT}"


def scratch_root():
    return Path(os.environ.get("PIANO_SCRATCH_ROOT") or Path(__file__).resolve().parents[2] / "out/scratch")


def scratch_path(value):
    if isinstance(value, str) and value.startswith(SCRATCH_ROOT_TOKEN + "/"):
        return str(scratch_root()) + value[len(SCRATCH_ROOT_TOKEN):]
    return value
# Both pads expose these two add-on targets through both bindfs views.
ADRENO_ADDON = "/private/var/ngpu/addons/NativeAdrenoMetal.bundle/Contents/MacOS/"
ADRENO_FRAMEWORKS = (
    "/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/",
    "/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/",
)
# The Face ID add-on (stage.py --recognizeme-dir). The consent client is deliberately outside the trust cache, and only
# the recorded untrusted CDHash may be absent from it. A framework's own relative links stay inside its bundle.
RECOGNIZEME_APP = "/Applications/RecognizeMe.app"
RECOGNIZEME_CLIENT = RECOGNIZEME_APP + "/Contents/MacOS/RecognizeMe"
RECOGNIZEME_LINK = re.compile(
    r"/Applications/RecognizeMe\.app/Contents/Frameworks/[A-Za-z0-9_-]+\.framework"
    r"(?:/[A-Za-z0-9_+-][A-Za-z0-9._+-]*)+")
RELATIVE_TARGET = re.compile(r"[A-Za-z0-9_+][A-Za-z0-9._+-]*(?:/[A-Za-z0-9_+][A-Za-z0-9._+-]*)*")
USR_LOCAL_LIB_LINK = re.compile(r"/usr/local/lib/[A-Za-z0-9_+-][A-Za-z0-9._+-]*")
SIBLING_TARGET = re.compile(r"[A-Za-z0-9_+][A-Za-z0-9._+-]*")
MAX_LINK_DEPTH = 64


@dataclass(frozen=True)
class Expected:
    dest: str
    digest: str
    mode: str
    owner: str
    cdhashes: dict
    target: str | None = None
    target_sha: str | None = None
    fields: tuple | None = None
    alternate_link_sha: str | None = None
    untrusted: bool = False


def _untrusted_hashes(value, where):
    if isinstance(value, str):
        values = [value]
    elif isinstance(value, dict):
        values = list(value.values())
    elif isinstance(value, (list, tuple)):
        values = list(value)
    else:
        raise ValueError(f"Invalid untrusted CDHash record for {where}: {value!r}")
    hashes = set()
    for item in values:
        check(isinstance(item, str) and CDHASH.fullmatch(item.lower()),
              f"Invalid untrusted CDHash for {where}: {item!r}")
        hashes.add(item.lower())
    check(hashes, f"Untrusted CDHash record for {where} is empty")
    return frozenset(hashes)


def _untrusted_block(raw, out):
    if isinstance(raw, dict):
        dests = [key for key in raw if isinstance(key, str) and key.startswith("/")]
        if dests:
            for dest in dests:
                out[dest.casefold()] = _untrusted_hashes(raw[dest], dest)
        elif raw:
            if all(isinstance(value, str) and CDHASH.fullmatch(value.lower()) for value in raw.values()):
                out[RECOGNIZEME_CLIENT.casefold()] = _untrusted_hashes(raw, RECOGNIZEME_CLIENT)
            else:
                raise ValueError(f"Invalid untrusted_cdhashes record: {raw!r}")
    elif isinstance(raw, list):
        if all(isinstance(item, str) for item in raw):
            if raw:
                out[RECOGNIZEME_CLIENT.casefold()] = _untrusted_hashes(raw, RECOGNIZEME_CLIENT)
        elif all(isinstance(item, dict) for item in raw):
            for entry in raw:
                dest = entry.get("dest")
                check(isinstance(dest, str), f"Invalid untrusted CDHash entry: {entry!r}")
                value = entry.get("untrusted_cdhashes", entry.get("cdhashes"))
                if value is not None:
                    out[dest.casefold()] = _untrusted_hashes(value, dest)
        else:
            raise ValueError(f"Invalid untrusted_cdhashes record: {raw!r}")
    elif isinstance(raw, str):
        out[RECOGNIZEME_CLIENT.casefold()] = _untrusted_hashes(raw, RECOGNIZEME_CLIENT)
    else:
        raise ValueError(f"Invalid untrusted_cdhashes record: {raw!r}")


def recorded_untrusted(record):
    """The CDHashes stage.py recorded as untrusted, by casefolded destination, for an ESP userland build record."""
    out = {}
    if not isinstance(record, dict):
        return out
    userland = record.get("userland")
    if isinstance(userland, dict):
        if userland.get("untrusted_cdhashes") is not None:
            _untrusted_block(userland["untrusted_cdhashes"], out)
        entries = userland.get("files")
        if isinstance(entries, list):
            for entry in entries:
                if isinstance(entry, dict) and isinstance(entry.get("dest"), str) and entry.get("untrusted_cdhashes") is not None:
                    out[entry["dest"].casefold()] = _untrusted_hashes(entry["untrusted_cdhashes"], entry["dest"])
        elif isinstance(entries, dict):
            for dest, entry in entries.items():
                if isinstance(dest, str) and isinstance(entry, dict) and entry.get("untrusted_cdhashes") is not None:
                    out[dest.casefold()] = _untrusted_hashes(entry["untrusted_cdhashes"], dest)
    if not out and record.get("untrusted_cdhashes") is not None:
        _untrusted_block(record["untrusted_cdhashes"], out)
    return out


def relative_link_target(dest, target):
    """A framework's own relative target inside RecognizeMe.app or a sibling SONAME link in /usr/local/lib."""
    if USR_LOCAL_LIB_LINK.fullmatch(dest) and SIBLING_TARGET.fullmatch(target) and dest.rpartition("/")[2] != target:
        return True
    if not RECOGNIZEME_LINK.fullmatch(dest) or not RELATIVE_TARGET.fullmatch(target) or ".." in target.split("/"):
        return False
    return posixpath.normpath(posixpath.join(posixpath.dirname(dest), target)).startswith(RECOGNIZEME_APP + "/")


def check_link_target(dest, target):
    if target.startswith("/"):
        check(safe_path(target) and not dest.startswith(RECOGNIZEME_APP + "/"),
              f"Invalid expected link target for {dest}: {target!r}")
    else:
        check(relative_link_target(dest, target), f"Invalid expected link target for {dest}: {target!r}")


def _resolve_link_target(dest, target, link_map):
    """Follow TARGET of the link at DEST through the expected links, component by component; return its absolute path."""
    def joined(base, value):
        return posixpath.normpath(value if value.startswith("/") else posixpath.join(posixpath.dirname(base), value))

    path = joined(dest, target)
    seen = set()
    for _ in range(MAX_LINK_DEPTH):
        state = path.casefold()
        check(state not in seen, f"Missing or cyclic expected link target: {dest} -> {target}")
        seen.add(state)
        if entry := link_map.get(state):
            link_dest, link_target = entry
            path = joined(link_dest, link_target)
            continue
        parts = [part for part in path.split("/") if part]
        prefix = ""
        for index, part in enumerate(parts):
            prefix += "/" + part
            if entry := link_map.get(prefix.casefold()):
                link_dest, link_target = entry
                resolved = joined(link_dest, link_target)
                rest = "/".join(parts[index + 1:])
                path = posixpath.normpath(resolved + ("/" + rest if rest else ""))
                break
        else:
            return path
    check(False, f"Missing or cyclic expected link target: {dest} -> {target}")


def installed_manifest(text):
    rows, problems = parse_manifest(text.splitlines())
    check(not problems, "Invalid installed manifest.tsv\n" + "\n".join(problems))
    return {key: row for key, (_, row) in rows.items()}


def published_release(sha):
    records = load_records(LEGACY_RECORDS)
    releases = records["releases"]
    check(all(isinstance(release["esp_sha256"], list) for release in releases),
          "Published userland deployment receipts must list their ESP SHA-256 values")
    matching = [release for release in releases if sha in release["esp_sha256"]]
    check(len(matching) <= 1, f"Ambiguous published userland deployment receipt for ESP {sha}")
    if not matching:
        return None, {}
    release = dict(matching[0])
    if "deployment" in release:
        deployment_path = required_record_path(release["deployment"], release_description(release, "deployment"))
        release["deployment"] = scratch_path(deployment_path)
    return release, records["links"]


def release_deployment(path, receipt):
    check(path.name == "deployment.tsv", f"ESP userland receipt must identify a deployment.tsv: {path}")
    sha = receipt["deployment_sha256"]
    check(isinstance(sha, str) and re.fullmatch(r"[0-9a-f]{64}", sha),
          f"Invalid ESP userland deployment SHA-256 in receipt: {path}")
    return deployment(path.parent, expected_sha=sha)


def rollback_changes(candidate_sha, predecessor, changes):
    """Recover release additions and predecessor files outside the old overlay."""
    candidate, _ = published_release(candidate_sha)
    if candidate is None:
        return changes
    plan = candidate.get("rollback_userland", {}).get(predecessor.sha)
    if not plan:
        return changes
    current = release_deployment(Path(candidate["deployment"]), candidate)
    result = dict(changes)
    for dest in plan.get("remove", []):
        key = dest.casefold()
        check(key in current and key not in result and current[key].dest == dest,
              f"Rollback removal does not belong to this release: {dest}")
        result[key] = Removal(dest, current[key].sha)
    for row in plan.get("restore", []):
        description = release_description(candidate, f"rollback restore {row.get('dest', 'unknown')} source")
        source = required_record_path(row.get("source"), description)
        file = File(**{**row, "source": Path(source)})
        key = file.dest.casefold()
        destination_ok = file.dest.startswith(DESTINATIONS) or (
            file.dest == STAGE_INSTALLER and (file.mode, file.owner) == ("0755", "root:wheel"))
        check(key in current and key not in result and safe_path(file.dest) and destination_ok
              and HASH.fullmatch(file.sha) and MODE.fullmatch(file.mode) and re.fullmatch(f"{NAME}:{NAME}", file.owner)
              and file.source.is_file() and file.source.resolve() == file.source and sum_file(file.source) == file.sha,
              f"Rollback file differs from its predecessor receipt: {file.dest}")
        check(set(signatures(file.source).values()) <= predecessor.cdhashes,
              f"Rollback file is missing predecessor trust: {file.dest}")
        result[key] = file
    return result


def deployment_input(changes, links, typed_rows=()):
    for alias, target in links.items():
        check(safe_path(alias) and alias.startswith("/") and target.casefold() in changes,
              f"Invalid released link mapping: {alias} -> {target}")
    rows = installed_manifest("\n".join(typed_rows))
    for key, row in rows.items():
        file = changes.get(key)
        check(file and row[1] in ("daemon", "agent")
              and (row[8], row[6], row[3], f"{row[4]}:{row[5]}") == (file.dest, file.sha, file.mode, file.owner),
              f"Published launch job differs from the deployment: {row[8]}")
    return (rows, {key: (file.dest, file.sha, file.source) for key, file in changes.items()},
            {key: (file.mode, file.owner) for key, file in changes.items()}, links)


def build_input(esp):
    userland = esp.record.get("userland")
    if userland is not None:
        check(isinstance(userland, dict), "ESP userland must be a build record object")
        directory = (esp.directory / userland["directory"]).resolve()
        manifest = (directory / userland.get("manifest", "manifest.tsv")).resolve()
        check(manifest.name == "manifest.tsv", "ESP userland must identify a manifest.tsv")
        text = manifest.read_bytes().decode()
        check(manifest_checksum(text) == userland.get("manifest_sha256"),
              f"ESP userland manifest SHA-256 differs from its build record: {manifest}")
        rows = installed_manifest(text)
        files = {}
        owners = {}
        links = {}
        for key, row in rows.items():
            _, kind, _, mode, user, group, sha, staged, dest, _ = row
            source = manifest.parent / staged
            check(source.is_file() and source.resolve() == source and sum_file(source) == sha,
                  f"ESP userland source is missing, linked or differs from its manifest: {source}")
            owners[key] = (mode, f"{user}:{group}")
            if kind == "link":
                target = source.read_text()
                check_link_target(dest, target)
                links[dest] = target
            else:
                files[key] = (dest, sha, source)
        targets = userland.get("link_target_sha256", {})
        for target in set(links.values()):
            if not target.startswith("/"):
                continue
            key = target.casefold()
            if key not in files and key not in rows:
                sha = targets.get(target)
                source = directory / "root" / target[1:]
                check(sha and source.is_file() and source.resolve() == source and sum_file(source) == sha,
                      f"Missing build-record SHA-256 or source for link target: {target}")
                files[key] = (target, sha, source)
        return rows, files, owners, links

    # The published older images named a deployment, or omitted that field.
    # Compatibility receipts identify the exact legacy ESP by its verified image SHA.
    legacy, links = published_release(esp.sha)
    if legacy is None:
        prior = esp.record.get("c179_userland", {})
        if prior.get("deployment"):
            legacy = {"deployment": prior["deployment"], "deployment_sha256": prior["deployment_sha256"]}
    check(legacy, "ESP has no checksum-bound userland manifest or published deployment receipt")
    path = (esp.directory / legacy["deployment"]).resolve()
    changes = release_deployment(path, legacy)
    stage = path.parent / "stage"
    stage_sha = esp.record.get("deployment_stage", {}).get("manifest_sha256")
    declared = esp.record.get("c179_userland", {}).get("desktop")
    check(not declared or stage_sha, "Desktop release has no checksum-bound stage manifest")
    if declared or (stage_sha and (stage / "manifest.tsv").is_file()):
        entries = list(directory_entries(stage, stage_sha))
        if declared or entries:
            verify_bundles(entries, required=bool(declared), trusted=esp.cdhashes)
            # The separately checksum-bound overlay must agree with the full stage.
            # An older overlay may carry only the changed executable or plist.
            staged_digests = {dest.casefold(): sha256(data).hexdigest() for dest, _, data in entries}
            for key, file in changes.items():
                if desktop_destination(file.dest):
                    check(staged_digests.get(key) == file.sha, f"Published desktop payload differs from the release stage: {file.dest}")
    return deployment_input(changes, links, legacy.get("typed_rows", ()))


def expected_userland(esp, *, pad=None):
    record = getattr(esp, "record", {})
    if desktop_stage := record.get("desktop_stage"):
        stage = (esp.directory / desktop_stage["directory"]).resolve()
        verify_bundles(directory_entries(stage, desktop_stage["manifest_sha256"]), required=True, trusted=esp.cdhashes)
    rows, files, owners, links = build_input(esp)
    userland = record.get("userland") or {}
    worker = "/usr/local/libexec/piano-first-login"
    # A full desktop receipt or login-item manifest must supply the entire
    # payload. Older deployment overlays are checked with their full stage above.
    desktop = (userland.get("desktop") or record.get("profile") == "daily" or worker in files
               or any(dest.startswith(AGENT_DIR) for dest in files))
    if userland and (desktop or any(map(desktop_destination, files))):
        verify_bundles(((dest, owners[key][0], source) for key, (dest, _, source) in files.items() if key in owners),
                       required=desktop, trusted=esp.cdhashes)
    return expected_paths(esp, rows, files, owners, links, pad=pad)


def expected_paths(esp, rows, files, owners, links, *, pad=None, untrusted=None):
    cache = set(esp.cdhashes)
    if untrusted is None:
        untrusted = recorded_untrusted(getattr(esp, "record", None))
    hashes = {}
    untrusted_keys = set()
    for key, (dest, _, source) in files.items():
        hashes[key] = signatures(source)
        values = set(hashes[key].values())
        outside = values - cache
        if dest == RECOGNIZEME_CLIENT:
            present = values & cache
            check(not present,
                  f"{dest}: the untrusted main binary CDHash {', '.join(sorted(present))} must stay out of the ESP trust cache"
                  " (only the nested Mach-Os belong there)")
            recorded = untrusted.get(RECOGNIZEME_CLIENT.casefold())
            check(recorded is not None and values == recorded,
                  f"{dest}: expected CDHash {', '.join(sorted(outside))} is absent from the ESP trust cache"
                  + ("" if recorded is None else " or differs from the recorded untrusted CDHash"))
            untrusted_keys.add(key)
        else:
            check(not outside, f"{dest}: expected CDHash {', '.join(sorted(outside))} is absent from the ESP trust cache")
    expected = {
        key: Expected(dest, sha, *owners[key], hashes[key],
                      fields=tuple(rows[key]) if key in rows else None, untrusted=key in untrusted_keys)
        for key, (dest, sha, _) in files.items() if key in owners
    }
    link_map = {}
    for dest, target in links.items():
        key = dest.casefold()
        check(key not in link_map, f"Repeated expected link destination: {dest}")
        link_map[key] = (dest, target)
    staged_keys = set(rows) | set(files) | set(link_map)
    for dest, target in links.items():
        key = dest.casefold()
        check_link_target(dest, target)
        resolved = _resolve_link_target(dest, target, link_map)
        resolved_key = resolved.casefold()
        alternate = None
        name = Path(dest).name
        if pad in ("pad1", "pad2") and name in ("NativeAdrenoMetal", "libvulkan_freedreno.dylib") and dest == ADRENO_ADDON + name:
            app_library, cryptex = (prefix + name for prefix in ADRENO_FRAMEWORKS)
            if target in (app_library, cryptex):
                alternate_target = cryptex if target == app_library else app_library
                alternate = sha256(alternate_target.encode()).hexdigest()
        fields = tuple(rows[key]) if key in rows else None
        digest = sha256(target.encode()).hexdigest()
        if resolved_key in files:
            expected[key] = Expected(dest, digest, *owners.get(key, ("0755", "root:wheel")),
                                     hashes[resolved_key], target, files[resolved_key][1], fields, alternate,
                                     resolved_key in untrusted_keys)
        else:
            check(any(staged.startswith(resolved_key + "/") for staged in staged_keys),
                  f"Missing or cyclic expected link target: {dest} -> {resolved}")
            expected[key] = Expected(dest, digest, *owners.get(key, ("0755", "root:wheel")),
                                     {}, target, None, fields, alternate)
    check(expected, "ESP userland manifest has no files")
    return expected


def manifest_differences(expected, installed):
    differences = {}
    for key, want in expected.items():
        # install.sh is bound by SHA256SUMS and the live scan, outside the payload manifest.
        if want.dest == STAGE_INSTALLER:
            continue
        got = installed.get(key)
        if got is None:
            differences[key] = f"{want.dest}: expected SHA-256 {want.digest}, installed manifest entry missing"
            continue
        kind, mode, owner, sha = got[1], got[3], f"{got[4]}:{got[5]}", got[6]
        desired_kind = want.fields[1] if want.fields else ("link" if want.target else "file")
        if ((kind, mode, owner, got[8]) != (desired_kind, want.mode, want.owner, want.dest)
                or sha not in (want.digest, want.alternate_link_sha)):
            differences[key] = (f"{want.dest}: expected {desired_kind} {want.mode} {want.owner} SHA-256 {want.digest}, "
                                f"installed {kind} {mode} {owner} SHA-256 {sha} ({got[8]})")
        elif want.fields:
            changed = [f"{label} expected {want.fields[i]!r}, installed {got[i]!r}"
                       for i, label in ((0, "unit"), (2, "on"), (7, "staged path"), (9, "label"))
                       if want.fields[i] != got[i]]
            if changed:
                differences[key] = f"{want.dest}: " + ". ".join(changed)
    # Published deployment.tsv files describe an overlay on the older full stage.
    if all(item.fields for item in expected.values()):
        for key in installed.keys() - expected.keys():
            got = installed[key]
            differences[key] = f"{got[8]}: expected manifest entry missing, installed SHA-256 {got[6]}"
    return differences


def validate_deployment(expected, changes):
    for key, change in changes.items():
        want = expected.get(key)
        check(want and not want.target and (change.dest, change.sha, change.mode, change.owner) ==
              (want.dest, want.digest, want.mode, want.owner),
              f"--userland does not match the ESP manifest at {change.dest}")


# One framed row per path. shasum follows link targets; a link's own separate
# digest is the SHA-256 of its readlink string, matching the stage format.
LIVE_SCAN = r'''
set -u
digest() {
    local sum
    sum=$(/usr/bin/shasum -a 256) || return 1
    printf '%s' "${sum%% *}"
}
while [ "$#" -gt 0 ]; do
    dest=$1; archs=$2; shift 2
    target_sha=-
    if [ -L "$dest" ]; then
        target=$(/usr/bin/readlink "$dest" && printf '.') || target=
        target=${target%.}
        nl='
'
        target=${target%"$nl"}
        target_sha=$(printf '%s' "$target" | digest) || target_sha=unavailable
    fi
    sha=unavailable
    hashes=-
    if [ -f "$dest" ]; then
        sha=$(digest < "$dest") || sha=unavailable
        if [ "$archs" != "-" ]; then
            hashes=
            for arch in $archs; do
                cd=unavailable
                if detail=$(/usr/bin/codesign -dvvv --arch "$arch" "$dest" 2>&1); then
                    cd=$(printf '%s\n' "$detail" | /usr/bin/sed -n 's/^CDHash=//p')
                    case "$cd" in *[!0-9a-fA-F]*|'') cd=unavailable;; esac
                fi
                hashes="$hashes$arch=$cd,"
            done
            after=$(digest < "$dest") || after=unavailable
            [ "$after" = "$sha" ] || sha=changed-during-scan
        fi
    fi
    printf 'PIANO_LIVE\t%s\t%s\t%s\t%s\n' "$dest" "$target_sha" "$sha" "$hashes"
done
'''


def live_scan_needs_root(items):
    return any(item.alternate_link_sha and item.cdhashes for item in items)


def verify_live(run, expected, cache, log, differing_files=None):
    good = True
    items = list(expected.values())
    for start in range(0, len(items), 16):
        batch = items[start:start + 16]
        argv = ["/bin/sh", "-c", LIVE_SCAN, "pad-userland-live"]
        for item in batch:
            argv.extend((item.dest, " ".join(item.cdhashes) or "-"))
        options = {"sudo": True} if live_scan_needs_root(batch) else {}
        result = run.remote(shlex.join(argv), log, timeout=120, **options)
        evidence = {}
        unexpected = False
        paths = {item.dest for item in batch}
        for line in result.stdout.splitlines():
            if not line.startswith("PIANO_LIVE\t"):
                continue
            cols = line.split("\t")
            if len(cols) != 5 or cols[1] not in paths or cols[1] in evidence:
                unexpected = True
                continue
            evidence[cols[1]] = cols[2:]
        scan_ok = result.returncode == 0 and not unexpected
        if not scan_ok:
            run.log(f"userland-mismatch live scan failed or returned ambiguous rows (exit {result.returncode}). See {log}")
            good = False
        for item in batch:
            link, sha, hashes = evidence.get(item.dest, ("unavailable",) * 3)
            want_sha = (item.target_sha if item.target_sha is not None else "unavailable") if item.target else item.digest
            want_link = item.digest if item.target else "-"
            link_matches = link in (want_link, item.alternate_link_sha)
            want_hashes = ",".join(f"{arch}={cd}" for arch, cd in item.cdhashes.items()) or "-"
            live_hashes = hashes.rstrip(",").lower()
            checked_hashes = live_hashes.split(",")
            if scan_ok and item.alternate_link_sha and link_matches and sha == want_sha:
                # The matching payload bytes include the CodeDirectory checked on the host.
                for index, pair in enumerate(checked_hashes):
                    arch, _, cd = pair.partition("=")
                    if cd == "unavailable" and arch in item.cdhashes:
                        checked_hashes[index] = f"{arch}={item.cdhashes[arch]}"
            checked_cd = {pair.partition("=")[2] for pair in checked_hashes} if item.cdhashes else set()
            outside = checked_cd & cache if item.untrusted else checked_cd - cache
            verified_hashes = ",".join(checked_hashes)
            if differing_files is not None and scan_ok and sha != want_sha and re.fullmatch(r"[0-9a-f]{64}", sha):
                differing_files.append(item.dest)
            if not link_matches or sha != want_sha or verified_hashes != want_hashes or outside:
                good = False
                path = f"{item.dest} -> {item.target}" if item.target else item.dest
                detail = (f". Present in ESP trust cache: {', '.join(sorted(outside))}" if item.untrusted
                          else f". Absent from ESP trust cache: {', '.join(sorted(outside))}") if outside else ""
                run.log(f"userland-mismatch {path}: expected SHA-256 {want_sha}, live {sha}. "
                        f"Expected link SHA-256 {want_link}, live {link}. "
                        f"Expected CDHash {want_hashes}, live {live_hashes}" + detail)
            elif verified_hashes != live_hashes:
                run.log(f"{item.dest}: CDHash verified using the matching ESP payload SHA-256")
    if good:
        run.log(f"Userland verified at {len(items)} live paths against the ESP manifest and trust cache")
    return good
