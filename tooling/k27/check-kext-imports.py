#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""List every import of a native kext that the k27 kernel does not define, before the KC link (which stops at the first one).

    check-kext-imports.py OBJECTS.json KERNEL.macho [--library-prefix PREFIX ...]
    check-kext-imports.py --collection [--repo DIR] [--kernel KERNEL.macho]
    check-kext-imports.py --manifest FIXTURE.json

A symbol is resolved by the KC builder (tooling/kc/kc-build.py) from the kernel's symbol table (any section
symbol, local or external, if its name is unique), the exports of the kept kexts the descriptor lists as libraries, and the natives
linked before. This check covers the kernel and the objects themselves; imports of IOGraphicsFamily's classes (IOAccelerator, the
default --library-prefix) are listed as library imports for the KC link to resolve. Exit 1 when anything else is missing.
Every mode also refuses a kext that registers classes by itself (REFUSED below), which can hang a start of macOS for good.

--collection is the fast whole-collection cross-kext check: for every kext in configs/k27-native-kexts.txt it builds the kext's
arm64e objects by reusing its tooling/k27/build-native-*.sh object step (host tests skipped), then fails when an undefined symbol
of one kext's objects is defined in ANOTHER of our kexts' objects and is not allowed as a library import (the kext is declared in
the descriptor's libraries, or the symbol matches the kext's --library-prefix allow-list parsed from its build script, or the
kernel defines it). Host suites link several kexts' sources together and cannot see a cross-kext call; the collection import
check used to catch it only after the whole build. A kext whose build script runs the per-kext gate gets no
declared-library exception. A weak default of a kernel export inside one of our kexts is not a cross-kext
import when no kernel table is given (with one, the weak owner still counts). --prebuilt analyses the objects
already in out/native-kexts and never rebuilds. --manifest runs the same rule on prebuilt object lists (the
regression fixture); the specification is a JSON list of {"name", "objects", "libraries", "allow_prefixes",
"gated"}.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

N_STAB, N_TYPE, N_EXT, N_SECT, N_UNDF = 0xe0, 0x0e, 0x01, 0x0e, 0x00
MH_FILESET, LC_SYMTAB, LC_FILESET_ENTRY = 12, 2, 0x80000035
DEFAULT_LIBRARY_PREFIXES = ('__ZN13IOAccelerator', '__ZTV13IOAccelerator',
                             '__ZNK13IOAccelerator', '__ZN13IOAccelerator10gMetaClassE')
# OSMetaClass::preModLoad .. postModLoad keep the stalled-classes lock while they wait for sKextLock; a kext load takes the two the
# other way round. A kext that calls them while another loads hangs both, and with them every later kext and mount (W-569).
REFUSED = ('__ZN11OSMetaClass10preModLoadEPKc', '__ZN11OSMetaClass11postModLoadEPv')
PIANO = Path(__file__).resolve().parents[2]


def symbols(data, base=0):
    magic, cpu, _, filetype, count, _, _, _ = struct.unpack_from('<8I', data, base)
    if magic != 0xfeedfacf:
        raise SystemExit('check-kext-imports: not a 64-bit Mach-O')
    offset = base + 32
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, offset)
        if filetype == MH_FILESET and cmd == LC_FILESET_ENTRY:
            fileoff = struct.unpack_from('<Q', data, offset + 16)[0]
            yield from symbols(data, fileoff)
        elif cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', data, offset + 8)
            strings = data[stroff:stroff + strsize]
            for i in range(nsyms):
                strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
                yield strings[strx:strings.index(b'\0', strx)].decode(errors='replace'), n_type, n_value, n_desc
            return
        offset += size


N_WEAK_DEF = 0x0080


def load_objects(paths):
    """(defined external symbols, {undefined symbol: {object names}}, {defined symbol: [object names]},
    {symbol: [object names defining it weak]}) of a kext."""
    defined, undefined, defined_in, weak_in = set(), {}, {}, {}
    for path in paths:
        path = Path(path)
        for name, n_type, n_value, n_desc in symbols(path.read_bytes()):
            if n_type & N_STAB:
                continue
            if n_type & N_TYPE == N_SECT and n_type & N_EXT:
                defined.add(name)
                defined_in.setdefault(name, []).append(path.name)
                if n_desc & N_WEAK_DEF:
                    weak_in.setdefault(name, []).append(path.name)
            elif n_type & N_TYPE == N_UNDF and n_type & N_EXT and not n_value:
                undefined.setdefault(name, set()).add(path.name)
    return defined, undefined, defined_in, weak_in


def refused_imports(kext, undefined):
    """The lines for the imports no kext may have; prefix kext with its separator, '' for a single kext."""
    return [f'  {kext}refused {name} (in {", ".join(sorted(undefined[name]))}): classes register with the kext\'s own module start'
            for name in REFUSED if name in undefined]


def kernel_symbols(path):
    names = set()
    if not path:
        return names
    for name, n_type, _, _ in symbols(Path(path).read_bytes()):
        if not n_type & N_STAB and n_type & N_TYPE == N_SECT:
            names.add(name)
    return names


def demangle(names):
    """{mangled: demangled}; c++filt is shipped on macOS, failure keeps the mangled name."""
    names = list(dict.fromkeys(names))
    if not names:
        return {}
    filt = shutil.which('c++filt') or ('/usr/bin/c++filt' if Path('/usr/bin/c++filt').is_file() else None)
    if not filt:
        return {name: name for name in names}
    result = subprocess.run([filt], input='\n'.join(names) + '\n', text=True, capture_output=True)
    lines = result.stdout.splitlines()
    if result.returncode or len(lines) != len(names):
        return {name: name for name in names}
    return dict(zip(names, lines))


def logical_lines(text):
    """Join POSIX shell backslash continuations; each returned string is one logical line with its newline."""
    out, buf = [], ''
    for line in text.splitlines(keepends=True):
        buf = (buf + line) if buf else line
        if buf.rstrip('\n').rstrip().endswith('\\'):
            buf = buf.rstrip('\n').rstrip()[:-1] + ' '
            continue
        out.append(buf)
        buf = ''
    if buf:
        out.append(buf)
    return out


# Comment out the direct shell test wrappers (run-dp-host.sh, package/common/tests/run.sh, ...): the object step is reused
# unchanged, and the CXX/CC compiler stub plus python3 shim below make the remaining host-test commands instant.
SHELL_TEST = re.compile(r'^\s*(?:\(\s*)?(?:(?:bash|sh)\s+)?"?\$[A-Za-z_]\w*/[^"\n]*\.sh"')


def object_step_script(text, repo, common):
    """The build script with host-test shell wrappers commented and shared private inputs substituted if absent."""
    if common:
        for name in ('audio', 'charging'):
            if not (repo / 'private' / name).is_dir() and (common / 'private' / name).is_dir():
                text = text.replace(f'$D/private/{name}', str(common / 'private' / name))
    out = []
    for line in logical_lines(text):
        stripped = line.lstrip()
        if stripped and not stripped.startswith('#') and stripped.startswith(('(', '"', 'bash ', 'sh ')) and SHELL_TEST.match(line):
            out.append('# check-kext-imports: host test skipped: ' + line)
        else:
            out.append(line)
    return ''.join(out)


FASTCC = """#!/bin/sh
out=
prev=
for a in "$@"; do
  if [ "$prev" = "-o" ]; then out="$a"; fi
  prev="$a"
done
if [ -n "$out" ]; then
  mkdir -p "$(dirname "$out")" 2>/dev/null || true
  printf '#!/bin/sh\\nexit 0\\n' > "$out"
  chmod +x "$out" 2>/dev/null || true
fi
exit 0
"""

XCRUN = """#!/bin/sh
if [ "$1" = "--find" ]; then exec /usr/bin/xcrun "$@"; fi
case " $* " in *" --show-sdk-path "*) exec /usr/bin/xcrun "$@";; esac
out=
prev=
for a in "$@"; do
  if [ "$prev" = "-o" ]; then out="$a"; fi
  prev="$a"
done
if [ -n "$out" ]; then
  mkdir -p "$(dirname "$out")" 2>/dev/null || true
  printf '#!/bin/sh\\nexit 0\\n' > "$out"
  chmod +x "$out" 2>/dev/null || true
fi
exit 0
"""


def setup_stubs(tmp):
    binp = Path(tmp) / 'bin'
    binp.mkdir(parents=True, exist_ok=True)
    for name, body in (('fastcc', FASTCC), ('xcrun', XCRUN)):
        path = binp / name
        path.write_text(body)
        path.chmod(0o755)
    py = binp / 'python3'
    py.write_text(f'''#!/bin/sh
script=
want=
for a in "$@"; do
  if [ "$want" = 1 ]; then want=; continue; fi
  case "$a" in
    -I|-B|-u|-E|-s|-S|-O|-OO) ;;
    -W|-X) want=1 ;;
    -c|-m) script="$a"; break ;;
    -) script="-"; break ;;
    -*) ;;
    *) script="$a"; break ;;
  esac
done
case "$script" in
  */tests/*|*/run-*.py|*/check-*.py) exit 0;;
esac
exec "{sys.executable}" "$@"
''')
    py.chmod(0o755)
    return binp


def config_kexts(repo):
    result = []
    for line in (repo / 'configs/k27-native-kexts.txt').read_text().splitlines():
        token = line.split('#', 1)[0].strip()
        if token:
            result.append(token)
    return result


def build_scripts(repo):
    text = (repo / 'tooling/k27/build-native-image.sh').read_text()
    return {name: repo / f'tooling/k27/build-native-{slug}.sh'
            for name, slug in re.findall(r'\b([A-Za-z][A-Za-z0-9]*)\)\s*b=([a-z0-9-]+)', text)}


def common_checkout(repo):
    try:
        out = subprocess.check_output(['git', '-C', str(repo), 'rev-parse', '--path-format=absolute',
                                       '--git-common-dir'], text=True, stderr=subprocess.PIPE).strip()
        return Path(out).parent if out else None
    except (OSError, subprocess.CalledProcessError) as error:
        if (repo / '.git').exists():   # a checkout: git failed, which is not "no common checkout, so no firmware or KC there"
            raise SystemExit(f'Error: build probe "common checkout" could not decide: {getattr(error, "stderr", "") or error}') from None
        return None


def first_file(paths):
    return next((p for p in paths if p and p.is_file()), None)


def first_dir(paths):
    return next((p for p in paths if p and p.is_dir()), None)


def sha256_16(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()[:16]


def seed_iomfb_cache(repo, common, kc):
    if not kc or not common:
        return
    key = sha256_16(kc)
    src = common / 'out/k27/iomfb-abi' / key
    dst = repo / 'out/k27/iomfb-abi' / key
    if not (src / 'IOMobileFramebufferABI.h').is_file() or not (src / 'abi').is_file():
        return
    if (dst / 'IOMobileFramebufferABI.h').is_file() and (dst / 'abi').is_file():
        return
    dst.mkdir(parents=True, exist_ok=True)
    for name in ('IOMobileFramebufferABI.h', 'abi'):
        shutil.copyfile(src / name, dst / name)


def build_kext(repo, common, kext, script, binp, shared, timeout):
    text = object_step_script(script.read_text(), repo, common)
    env = dict(os.environ)
    env['PATH'] = f"{binp}{os.pathsep}{env.get('PATH', '')}"
    env['CXX'] = str(binp / 'fastcc')
    env['CC'] = str(binp / 'fastcc')
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    env['PIANO_COMPUTE'] = 'mac'      # the stand-in tools are here
    env['PIANO_A830_HOST_TESTS'] = '0'
    dtb = shared['dtb']
    env['PIANO_DTB'] = str(dtb) if ('gen-piano-gpu-inputs.py' in text and dtb) else '/nonexistent-dtb'
    env['PIANO_STOP_AFTER'] = 'kexts'   # the objects only: no wrapper's own link check
    env['PIANO_PROBE_INPUTS'] = 'none'   # no kernel and no DT below is deliberate: nothing links these objects (tooling/k27/probe.sh)
    # Two wrappers refuse to build without a kernel. Their own import check is stubbed here, this tool's replaces it.
    if kext == 'PianoA830' and not env.get('K27_KERNEL'):
        env['K27_KERNEL'] = '/dev/null'
    elif kext == 'PianoCamera' and not env.get('K27_KERNEL'):
        env['K27_KERNEL'] = str(binp / 'no-kernel')
        (binp / 'no-kernel').touch()
    if shared['kc']:
        env['KC_BASE'] = str(shared['kc'])
    if shared['research']:
        env['UNIXNU_RESEARCH'] = str(shared['research'])
    fw = shared['firmware']
    if fw:
        env.setdefault('PIANO_GPU_FW', str(fw['root']))
        for var, key in (('PIANO_VIDEO_FW', 'video'), ('PIANO_AUDIO_PRESET', 'audio')):
            if fw.get(key) and not env.get(var):
                env[var] = str(fw[key])
        if fw.get('touch') and not env.get('PIANO_TOUCH_FW_DIR'):
            env['PIANO_TOUCH_FW_DIR'] = str(fw['touch'])
        if fw.get('keyboard') and not env.get('PIANO_KEYBOARD_FW'):
            env['PIANO_KEYBOARD_FW'] = str(fw['keyboard'])
    if not (fw and fw.get('keyboard')) and not env.get('PIANO_KEYBOARD_FW'):
        env.setdefault('PIANO_KEYBOARD_NO_FIRMWARE', '1')
    if 'iomfb-abi' in text:
        seed_iomfb_cache(repo, common, shared['kc'])
    started = time.monotonic()
    try:
        run = subprocess.run(['bash', '-c', text, str(script)], cwd=str(repo), env=env,
                             capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise RuntimeError(f'{kext}: object build timed out after {timeout}s ({script})') from None
    seconds = time.monotonic() - started
    objects = repo / 'out/native-kexts' / kext / 'objects.json'
    if run.returncode or not objects.is_file():
        detail = (run.stdout + run.stderr).strip().splitlines()
        tail = '\n  '.join(detail[-20:])
        raise RuntimeError(f'{kext}: object build failed (exit {run.returncode}, {script})\n  {tail}')
    return seconds


def library_prefixes(script):
    text = re.sub(r'\\\n', ' ', script.read_text())
    prefixes = set(DEFAULT_LIBRARY_PREFIXES)
    for match in re.finditer(r'--library-prefix(?:\s+|=)([^\s|;]+)', text):
        value = match.group(1).strip('"\'')
        if value:
            prefixes.add(value)
    return prefixes


def declared_libraries(repo, kext, all_kexts):
    # The descriptor's libraries are the kexts the KC link may resolve an import from. Build scripts that run
    # check-kext-imports.py also list the same library symbols in --library-prefix (PianoDp -> PianoA830/PianoPower);
    # NativeRamBlock declares NativeUfs without a prefix list because its build script runs no per-kext check.
    path = repo / 'tooling/k27/kext' / f'{kext}.json'
    try:
        spec = json.loads(path.read_text())
    except (OSError, ValueError):
        return set()
    result = set()
    for library in spec.get('libraries', {}):
        if library.startswith('com.unixnu.driver.'):
            name = library.rsplit('.', 1)[-1]
            if name in all_kexts:
                result.add(name)
    return result


def find_firmware(repo, common):
    candidates = []
    if os.environ.get('PIANO_GPU_FW'):
        candidates.append(Path(os.environ['PIANO_GPU_FW']))
    candidates.append(repo.parent / 'xiaomipad-8pro-mainline' / 'firmware')
    if common:
        candidates.append(common.parent / 'xiaomipad-8pro-mainline' / 'firmware')
    root = first_dir(candidates)
    if not root:
        return None
    def pick(rel):
        path = root / rel
        return path if path.is_file() else None
    touch = root / 'novatek' / 'piano'
    return {'root': root,
            'video': pick('qcom/sm8750/vpu35_4v.mbn'),
            'audio': pick('foursemi/piano/fs19xx.fsm'),
            'touch': touch if touch.is_dir() else None,
            'keyboard': pick('nanosic/piano/MCU_Upgrade.bin')}


def find_research(repo, common):
    candidates = []
    if os.environ.get('UNIXNU_RESEARCH'):
        candidates.append(Path(os.environ['UNIXNU_RESEARCH']))
    candidates += [repo / 'unixnu-research', repo.parent / 'mirrors']
    if common:
        candidates.append(common.parent / 'unixnu-research')
    for path in candidates:
        if (path / 'UniXNU-sm8750-common/kits/Sm8750Platform').is_dir():
            return path
    return None


def find_kc(repo, common):
    candidates = []
    if os.environ.get('KC_BASE'):
        candidates.append(Path(os.environ['KC_BASE']))
    candidates += [repo / 'out/inputs/k27/kc27.bin', repo / 'out/inputs/k273/kc/kc273-mac17j.bin']
    if common:
        candidates += [common / 'out/inputs/k27/kc27.bin', common / 'out/inputs/k273/kc/kc273-mac17j.bin']
    return first_file(candidates)


def find_dtb(repo, common):
    candidates = []
    if os.environ.get('PIANO_DTB'):
        candidates.append(Path(os.environ['PIANO_DTB']))
    candidates.append(repo / 'out/inputs/piano-boot.dtb')
    if common:
        candidates.append(common / 'out/inputs/piano-boot.dtb')
    return first_file(candidates)


def prepare_shared(repo, common):
    return {'firmware': find_firmware(repo, common), 'research': find_research(repo, common),
            'kc': find_kc(repo, common), 'dtb': find_dtb(repo, common)}


def load_manifest(path):
    path = Path(path).resolve()
    entries = json.loads(path.read_text())
    records = []
    for entry in entries:
        name = entry['name']
        objects = entry.get('objects')
        if objects is None and entry.get('objects_json'):
            listing = Path(entry['objects_json'])
            if not listing.is_absolute():
                listing = path.parent / listing
            objects = json.loads(listing.read_text())
        if not isinstance(objects, list):
            raise SystemExit(f'check-kext-imports: manifest {name}: objects must be a list or objects_json')
        resolved = []
        for item in objects:
            item = Path(item)
            resolved.append(str(item if item.is_absolute() else path.parent / item))
        prefixes = set(DEFAULT_LIBRARY_PREFIXES) | set(entry.get('allow_prefixes', ()))
        records.append({'name': name, 'objects': resolved,
                        'libraries': set(entry.get('libraries', ())), 'prefixes': prefixes,
                        'gated': bool(entry.get('gated', False))})
    return records


def prebuilt_records(repo, all_names):
    """--prebuilt: analyse the objects already in out/native-kexts, never rebuild and never write."""
    scripts = build_scripts(repo)
    records = []
    for listing in sorted((repo / 'out/native-kexts').glob('*/objects.json')):
        kext = listing.parent.name
        script = scripts.get(kext)
        records.append({'name': kext, 'objects': json.loads(listing.read_text()),
                        'libraries': declared_libraries(repo, kext, all_names),
                        'prefixes': library_prefixes(script) if script else set(DEFAULT_LIBRARY_PREFIXES),
                        'gated': bool(script and 'check-kext-imports.py' in script.read_text())})
    if not records:
        raise SystemExit('check-kext-imports: --prebuilt: no objects.json under out/native-kexts')
    return records


def analyze(records, kernel_syms):
    names = [record['name'] for record in records]
    defined, undefined, defined_in, weak_in = {}, {}, {}, {}
    for record in records:
        (defined[record['name']], undefined[record['name']],
         defined_in[record['name']], weak_in[record['name']]) = load_objects(record['objects'])
    failures, allowed = [], 0
    for record in records:
        name = record['name']
        own = defined[name]
        for symbol, importing in sorted(undefined[name].items()):
            if symbol in own:
                continue
            owners = [other for other in names if other != name and symbol in defined[other]]
            if not kernel_syms:
                # Without a kernel table a weak default of a kernel export (PianoA830's armcpu_spi_*,
                # boot_progress_*) is not a cross-kext import: the KC link resolves it from the kernel.
                # With a kernel supplied the weak owner still counts, so an extern template instantiated
                # in another kext is not a false negative.
                owners = [other for other in owners
                          if not (weak_in[other].get(symbol)
                                  and set(weak_in[other][symbol]) == set(defined_in[other][symbol]))]
            if not owners:
                continue
            if (symbol in kernel_syms or any(symbol.startswith(prefix) for prefix in record['prefixes'])
                    or (not record.get('gated') and any(owner in record['libraries'] for owner in owners))):
                allowed += 1
            else:
                failures.append((name, symbol, sorted(importing), owners))
    refused = [line for name in names for line in refused_imports(name + ': ', undefined[name])]
    return names, allowed, failures, defined_in, refused


def report(records, kernel_syms, label):
    names, allowed, failures, defined_in, refused = analyze(records, kernel_syms)
    if refused:
        print(f'check-kext-imports: {label}: {len(refused)} refused imports')
        print('\n'.join(refused))
    if not failures:
        print(f'check-kext-imports: {label}: {len(names)} kexts, {allowed} allowed cross-kext imports, '
              f'0 unresolved cross-kext imports')
        return 1 if refused else 0
    pretty = demangle([row[1] for row in failures])
    print(f'check-kext-imports: {label}: {len(names)} kexts, {allowed} allowed cross-kext imports, '
          f'{len(failures)} unresolved cross-kext imports')
    for kext, symbol, importing, owners in sorted(failures):
        print(f'  {kext}: {pretty.get(symbol, symbol)} ({symbol})')
        print(f'    imported by: {", ".join(importing)}')
        for owner in owners:
            objects = sorted(defined_in[owner].get(symbol, ()))
            where = f' ({", ".join(objects)})' if objects else ''
            print(f'    defined in: {owner}{where}')
    return 1


def collection_main(args):
    repo = (args.repo or PIANO).resolve()
    kernel_path = args.collection_kernel
    if args.manifest:
        records = load_manifest(args.manifest)
        return report(records, kernel_symbols(kernel_path) if kernel_path else set(), 'manifest')
    names = config_kexts(repo)
    scripts = build_scripts(repo)
    missing = [name for name in names if name not in scripts or not scripts[name].is_file()]
    if missing:
        raise SystemExit('check-kext-imports: no build-native script for ' + ', '.join(missing))
    all_names = set(names)
    if args.prebuilt:
        records = prebuilt_records(repo, all_names)
    else:
        common = common_checkout(repo)
        shared = prepare_shared(repo, common)
        timeout = int(os.environ.get('K27_IMPORT_BUILD_TIMEOUT', '300'))
        timings = {}
        with tempfile.TemporaryDirectory(prefix='check-kext-imports-') as tmp:
            binp = setup_stubs(tmp)
            for kext in names:
                try:
                    seconds = build_kext(repo, common, kext, scripts[kext], binp, shared, timeout)
                except RuntimeError as error:
                    raise SystemExit(f'check-kext-imports: {error}') from None
                timings[kext] = seconds
                print(f'check-kext-imports: {kext}: objects in {seconds:.1f}s', flush=True)
        print(f'check-kext-imports: built {len(names)} kexts in {sum(timings.values()):.1f}s', flush=True)
        records = []
        for kext in names:
            listing = repo / 'out/native-kexts' / kext / 'objects.json'
            if not listing.is_file():
                raise SystemExit(f'check-kext-imports: {kext}: no objects.json at {listing}')
            records.append({'name': kext, 'objects': json.loads(listing.read_text()),
                            'libraries': declared_libraries(repo, kext, all_names),
                            'prefixes': library_prefixes(scripts[kext]),
                            # A kext whose build script runs the per-kext gate accepts only kernel symbols and
                            # --library-prefix matches: a declared library does not count there (P1-1).
                            'gated': 'check-kext-imports.py' in scripts[kext].read_text()})
    if kernel_path is None and os.environ.get('K27_KERNEL'):
        candidate = Path(os.environ['K27_KERNEL'])
        if candidate.is_file() and candidate.stat().st_size >= 32:
            kernel_path = candidate
    return report(records, kernel_symbols(kernel_path) if kernel_path else set(), 'collection')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('objects', type=Path, nargs='?')
    parser.add_argument('kernel', type=Path, nargs='?')
    parser.add_argument('--library-prefix', action='append', default=list(DEFAULT_LIBRARY_PREFIXES))
    parser.add_argument('--collection', action='store_true', help='build and check every native kext of the collection')
    parser.add_argument('--prebuilt', action='store_true',
                        help='with --collection: analyse the objects already in out/native-kexts, never rebuild')
    parser.add_argument('--repo', type=Path, help='repository to check in --collection mode (default: this checkout)')
    parser.add_argument('--manifest', type=Path, help='prebuilt kext object lists: JSON list of {name, objects, libraries, allow_prefixes}')
    parser.add_argument('--kernel', dest='collection_kernel', type=Path, help='the kernel whose symbols are allowed in --collection/--manifest')
    args = parser.parse_args()
    if args.collection or args.manifest:
        if args.objects is not None or args.kernel is not None:
            parser.error('OBJECTS.json and KERNEL.macho are positional only without --collection/--manifest')
        return collection_main(args)
    if args.objects is None or args.kernel is None:
        parser.error('OBJECTS.json and KERNEL.macho are required')
    kernel = set()
    for name, n_type, _, _ in symbols(args.kernel.read_bytes()):
        if not n_type & N_STAB and n_type & N_TYPE == N_SECT:
            kernel.add(name)
    defined, undefined, _, _ = load_objects(json.loads(args.objects.read_text()))
    missing = sorted(n for n in undefined if n not in defined and n not in kernel)
    library = [n for n in missing if any(n.startswith(p) for p in args.library_prefix)]
    missing = [n for n in missing if n not in library]
    from_kernel = sum(1 for n in undefined if n not in defined and n in kernel)
    print(f'check-kext-imports: {from_kernel} imports from the kernel, {len(library)} from the libraries '
          f'({", ".join(library) if library else "none"}), {len(missing)} unresolved')
    for name in missing:
        print(f'  unresolved {name} (in {", ".join(sorted(undefined[name]))})')
    refused = refused_imports('', undefined)
    for line in refused:
        print(line)
    return 1 if missing or refused else 0


if __name__ == '__main__':
    sys.exit(main())
