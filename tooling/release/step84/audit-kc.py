#!/usr/bin/env python3
"""Assemble one lane's Step 3.6.65 collection audit (host only; reads the lane's files, executes nothing from them).
  audit-kc.py LANE
Reads <lane>/audit/ (audit-lane.sh wrote it), the collection, the standalone kernel and the firmware the lane staged;
writes <lane>/audit/KC-s36p65-<lane>-audit.json and prints its table. The JSON carries the three keys the release composer
reads (mh_fileset, fileset_entries, kernel_uuid: tooling/release/compose-step36p16.py rebuilt_kernel_pins) and every
figure of the audit. A private pin's digest is compared by the tooling, never written. Every expected feature set
is one table row: a set with no log, no pass line or rc other than 0 is a FAIL row and makes the audit exit non-zero."""
import hashlib
import json
import os
import re
import sys
from pathlib import Path

W = Path(os.environ.get('KC_AUDIT_WORK') or Path.home() / 'scratch' / 'kc-cursor-1217')
S = Path('/Volumes/extssd2tb/scratch/s36p26-staging')
FEATURE_SETS = ('group-a', 'step36p25', 'step36p26')


def digest(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def feature_rows(feature_dir, rc, names=FEATURE_SETS):
    """Return (features, rows): each expected set is a table row; missing or rc != 0 is a FAIL row."""
    features, rows = {}, []
    for name in names:
        key = f'features/{name}'
        log = feature_dir / f'{name}.log'
        present = log.is_file()
        body = log.read_text(errors='replace') if present else ''
        match = re.search(r'(\d+) fileset feature checks passed', body)
        passed = int(match.group(1)) if match else None
        set_rc = rc.get(key)
        ok = present and set_rc == 0 and passed is not None
        features[name] = {'passed': passed or 0, 'rc': set_rc, 'log': 'present' if present else 'missing',
                          'result': 'PASS' if ok else 'FAIL'}
        detail = json.dumps({'rc': set_rc, 'passed': passed, 'log': 'present' if present else 'missing'})
        rows.append((f'feature set {name} passed', ok, detail))
    return features, rows


def main():
    LANE = sys.argv[1]
    COMMIT = (W / 'SOURCE_COMMIT').read_text().strip()
    assert re.fullmatch(r'[0-9a-f]{40}', COMMIT), f'invalid SOURCE_COMMIT: {COMMIT!r}'
    D = W / LANE / 'src'
    A = W / LANE / 'audit'
    sys.path.insert(0, str(D / 'tooling/kc'))
    sys.path.insert(0, str(D / 'tooling/persist'))
    import firmware as fw  # noqa: E402
    from fileset_kc import Kernelcache  # noqa: E402
    from kc_vtable import Vtables  # noqa: E402

    def env(name):
        for line in (A / 'lane.log').read_text().splitlines():
            if line.startswith(f'  {name}='):
                return line[len(f'  {name}='):].strip()
        raise SystemExit(f'{name} is not in the lane log')

    def text(name):
        return (A / name).read_text(errors='replace')

    lane = {'beta1': ('26C5035r', 'K-beta1.macho'), '26c60': ('26C60', 'K-0168-26c60.macho'),
            'beta1-brief-literal': ('26C5035r', 'K-beta1.macho')}[LANE]
    kc_path = D / 'out/k27/kc-k27-native.bin'
    kernel = (W / 'K-beta1.macho') if LANE.startswith('beta1') else (S / 'kernels-0168' / lane[1])
    kc_base = Path(env('KC_BASE').split(' sha256')[0])
    checks = []   # (name, ok, detail)

    def check(name, ok, detail=''):
        checks.append({'check': name, 'result': 'PASS' if ok else 'FAIL', 'detail': detail})
        return ok

    # ---- identity
    identity = json.loads((A / 'kc-identity.json').read_text())
    check('mh_fileset arm64 kernelcache with a com.apple.kernel entry', identity['kernel_macho_kind'] == '0x2'
          and 'com.apple.kernel' in identity['fileset_entry_ids'] and identity['fileset_entries'] == 99,
          f"{identity['fileset_entries']} fileset entries")
    check('kernel UUID in the collection == the standalone kernel UUID',
          identity['kernel_uuid'] == identity['standalone_kernel_uuid'], identity['kernel_uuid'])
    check('standalone kernel is the brief\'s file', digest(kernel) == identity['standalone_header']['sha256']
          and identity['standalone_header']['filetype'] == '0x2', f"{kernel.name} {identity['standalone_header']['sha256']}")
    sections = identity['kernel_text_sections_vs_standalone']
    identical = [k for k, v in sections.items() if isinstance(v, dict) and v['identical']]
    slide = [k for k, v in sections.items() if isinstance(v, dict) and not v['identical']
             and v.get('differing_bytes_outside_chained_pointer_slots') == 0]
    other = [k for k, v in sections.items() if isinstance(v, dict) and not v['identical'] and k not in slide]
    check('kernel sections vs the standalone kernel: identical or slid pointers only', not other,
          f'{len(identical)} byte-identical, {len(slide)} differ only inside chained-pointer slots, {len(other)} other')
    natives = identity['native_executables']
    check('31 native executables', len(natives) == 31, ' '.join(n.split('.')[-1] for n in natives))

    # ---- the steps of audit-lane.sh
    steps = dict(line.rsplit(' ', 1) for line in text('steps.txt').splitlines() if ' ' in line)
    rc = {name: int(value[len('rc='):]) for name, value in steps.items()}
    features, feature_table = feature_rows(A / 'features', rc)
    for label, ok, detail in feature_table:
        check(label, ok, detail)
    refused = next((line for line in text('features/refused-group-a-with-step36p25.log').splitlines() if 'duplicate' in line), '')
    check('the combined run is refused (duplicate check names)', rc.get('features/refused-group-a-with-step36p25') == 1
          and 'duplicate feature checks' in refused, refused[:230])
    for name in ('bootargs-kc', 'bootargs-kernel', 'a830-abi', 'check-kc-output', 'kc-space', 'kc-identity', 'import-verdicts'):
        check(f'{name}: rc 0', rc.get(name) == 0, text(f'{name}.log').strip().splitlines()[-1][:200] if (A / f'{name}.log').is_file() else 'no log')
    check('kc_vtable.py\'s command line refuses to name a native table without a symbol table (the record of why the link map is used)',
          rc.get('fastrpc-vtable-cli-refused') == 1, text('fastrpc-vtable-cli-refused.log').strip().splitlines()[1][:200])

    # ---- the builder's vtable rows and the import checks of the kext builds
    build = text('kc-build-native.log')
    vtables = re.findall(r'^vtable check (\S+) vs (\S+): (\d+) problem slots', build, re.M)
    check('at least 15 vtable checks, 0 problem slots', len(vtables) >= 15 and sum(int(v[2]) for v in vtables) == 0,
          f'{len(vtables)} checks, {sum(int(v[2]) for v in vtables)} problem slots')
    imports = text('import-verdicts.log')
    union = re.search(r'the union run over the (\d+) wrapper-checked kexts: (\d+) with an unresolved import', imports)
    link = re.search(r'the (\d+) kexts without a wrapper check: (\d+) linked by the collection builder', imports)
    unresolved = int(union.group(2)) if union else -1
    check('0 unresolved imports in every wrapper-checked kext (the checker run again uncut with every wrapper\'s prefixes)',
          unresolved == 0, f'{union.group(1)} kexts re-checked' if union else 'not read')
    check('every kext without a wrapper import check is linked by the collection builder (which stops at an unresolved import)',
          link is not None and int(link.group(1)) == int(link.group(2)) and len(build_linked := re.findall(
              r'^com\.unixnu\.driver\.[A-Za-z0-9]+: linked, header at', build, re.M)) == 31 and not re.search('LinkError|unresolved', build),
          f'{link.group(1)} kexts' if link else 'not read')

    # ---- the FastRPC service and user-client vtables: slot, PAC diversity and target against the Apple base's classes.
    link_map = json.loads((D / 'out/k27/kc-k27-native.natives.json').read_text())
    kc_obj = Kernelcache(kc_path.read_bytes())
    sites = {site: (target, diversity) for site, _, target, _, diversity, *_ in kc_obj.chained_sites()}
    names_at = {}
    for sym, va in link_map.items():
        names_at.setdefault(va, set()).add(sym)
    for sym, _, index, _, va in kc_obj.symbols(kc_obj.macho('com.apple.kernel')):
        if index and va:
            names_at.setdefault(va, set()).add(sym)
    base = Vtables(Kernelcache(kc_base.read_bytes()))
    tuples, table_rows = {}, []
    for native, parent in (('PianoFastrpc', 'IOService'), ('PianoFastrpcUserClient', 'IOUserClient')):
        table = f'__ZTV{len(native)}{native}'
        theirs = base.raw(parent)[1]
        address = link_map[table]
        diversity_bad, foreign, unresolvable, own, inherited = [], [], [], [], []
        table_rows.append(f'{table} at {address:#x}: {len(theirs)} slots, the Apple base\'s {parent} vtable')
        for i, (target, diversity) in enumerate(theirs):
            site = address + 16 + i * 8
            parent_name = base.symbol_at(target)
            mine = sites.get(site)
            names = names_at.get(mine[0], set()) if mine else set()
            if mine is None or not names:
                unresolvable.append(i)
                table_rows.append(f'  {i:4d}  UNRESOLVED {hex(mine[0]) if mine else "no pointer at the site"}   base: {parent_name}')
                continue
            if mine[1] != diversity:
                diversity_bad.append(i)
            if parent_name in names:
                kind, inherited = 'base', inherited + [i]
            elif any(native in n for n in names):
                kind, own = 'fastrpc', own + [i]
            else:
                kind, foreign = 'OTHER', foreign + [i]
            table_rows.append(f'  {i:4d}  {kind:8s} pac {mine[1]:#06x} (base {diversity:#06x})  {" | ".join(sorted(names))[:96]}'
                              f'{"" if mine[1] == diversity else "   PAC DIFFERS"}' + (f'   base: {parent_name}' if kind != 'base' else ''))
        tuples[parent] = {'entry': f'com.unixnu.driver.{native}', 'table': table, 'slots': len(theirs), 'apple_base_slots': len(theirs),
                          'tuples_compared': len(theirs) - len(unresolvable), 'inherited_base_slots': len(inherited),
                          'fastrpc_overrides': len(own), 'pac_diversity_mismatches': len(diversity_bad),
                          'targets_neither_base_nor_fastrpc': len(foreign), 'unresolved_slots': len(unresolvable)}
        check(f'FastRPC {native} vs {parent}: every slot is a base or FastRPC target with the Apple PAC diversity',
              not unresolvable and not diversity_bad and not foreign, json.dumps(tuples[parent]))
    (A / 'fastrpc-pac-tuples.log').write_text(
        f'{LANE}: the FastRPC service and user-client vtables, slot by slot (site = table + 16 + slot * 8)\n' + '\n'.join(table_rows) + '\n')

    # ---- firmware pins and the files the lane staged for them
    pins = fw.pins_in(kc_path.read_bytes())
    found, problems = fw.staged(pins, D / 'out/firmware')
    check('every pin has its staged file (size and digest)', not problems and len(found) == len(pins),
          '; '.join(f"{p['path']}: {t}" for p, t in problems) or f'{len(pins)} pins, {len(found)} staged')
    pin_rows = [{'path': p['path'], 'size': p['size'], 'flags': p['flags'], 'private': bool(p['private'])}
                for p in sorted(pins, key=lambda p: p['path'])]
    for row, p in zip(pin_rows, sorted(pins, key=lambda p: p['path'])):
        if not p['private']:
            row['sha256'] = p['sha256']
    audio = (D / 'out/k27/build-native-piano-audio.log').read_text(errors='replace')
    mic = "mic-ns1's private file pinned and staged" in audio
    endfire = [line for line in audio.splitlines() if 'Endfire' in line and 'pinned' in line]
    check('PianoAudio pinned mic-ns1\'s private file and the Endfire pack', mic and len(endfire) == 1, endfire[0] if endfire else '')
    power = (D / 'out/k27/build-native-piano-power.log').read_text(errors='replace')
    check('PianoPower pinned the MiPPS key file', "MiPPS's private key file pinned and staged" in power)

    result = 'PASS' if all(c['result'] == 'PASS' for c in checks) else 'FAIL'
    audit = {
        'release': 'Step 3.6.65', 'lane': LANE, 'apple_base': lane[0], 'source_commit': COMMIT,
        'source': 'git archive of the source commit (one tar for every lane)', 'result': result,
        'mh_fileset': True, 'mach_o': {'magic': '0xfeedfacf', 'cputype': 'arm64e', 'filetype': 'MH_FILESET',
                                       'kernel_entry_kind': identity['kernel_macho_kind']},
        'fileset_entries': identity['fileset_entries'], 'fileset_entry_ids': identity['fileset_entry_ids'],
        'fileset_bytes': identity['kc_bytes'], 'kc_sha256': identity['kc_sha256'], 'kc_uuid': identity['kc_uuid'],
        'kernel_uuid': identity['kernel_uuid'], 'standalone_kernel': {'file': kernel.name, 'sha256': digest(kernel),
                                                                       'uuid': identity['standalone_kernel_uuid'],
                                                                       'origin': (W / 'K-beta1.origin').read_text().strip() if LANE.startswith('beta1') else 'K-0168-26c60'},
        'apple_kc_base': {'file': str(kc_base), 'sha256': digest(kc_base)},
        'native_executables': len(natives), 'native_executable_ids': natives,
        'kernel_sections_vs_standalone': {'byte_identical': len(identical), 'slid_pointers_only': len(slide), 'other': len(other),
                                          'zero_fill_not_compared': len(identity['zero_fill_sections_not_compared'])},
        'vtable_checks': {'checked': len(vtables), 'problem_slots': sum(int(v[2]) for v in vtables)},
        'unresolved_symbols': unresolved, 'kexts_rechecked_with_every_wrapper_prefix': int(union.group(1)) if union else 0,
        'fastrpc_pac_tuples': tuples,
        'feature_checks': {'earlier_sets': features.get('group-a', {}).get('passed'),
                           'step36p25': features.get('step36p25', {}).get('passed'),
                           'step36p26': features.get('step36p26', {}).get('passed'),
                           'total': sum(f['passed'] for f in features.values()),
                           'earlier_sets_and_step36p26': features.get('group-a', {}).get('passed', 0) + features.get('step36p26', {}).get('passed', 0)},
        'a830_abi': next((line.strip() for line in text('a830-abi.log').splitlines() if 'both speak' in line), 'not read'),
        'bootargs': {'collection': 'PASS' if rc.get('bootargs-kc') == 0 else 'FAIL', 'standalone_kernel': 'PASS' if rc.get('bootargs-kernel') == 0 else 'FAIL'},
        'firmware_pins': pin_rows, 'firmware_pins_staged': len(found),
        'audio_pin_lines': {'mic_ns': mic, 'endfire': endfire},
        'checks': checks,
    }
    assert audit['native_executables'] == 31 == len(audit['native_executable_ids']) \
        and all(i.startswith('com.unixnu.driver.') for i in audit['native_executable_ids']), 'native executables miscounted'
    assert isinstance(audit['unresolved_symbols'], int), 'unresolved_symbols is not a count'
    assert all(p['private'] or 'sha256' in p for p in audit['firmware_pins']) \
        and not any('sha256' in p for p in audit['firmware_pins'] if p['private']), 'a private pin carries a digest'
    (A / f'KC-s36p65-{LANE}-audit.json').write_text(json.dumps(audit, indent=2, sort_keys=True) + '\n')
    for row in checks:
        print(f"{row['result']}  {row['check']}" + (f"  [{row['detail']}]" if row['detail'] else ''))
    print(f"{LANE}: {result} | {sum(c['result'] == 'PASS' for c in checks)}/{len(checks)} audit rows | KC {identity['kc_sha256']} "
          f"{identity['kc_bytes']} B | kernel UUID {identity['kernel_uuid']} | KC UUID {identity['kc_uuid']}")
    sys.exit(0 if result == 'PASS' else 1)


if __name__ == '__main__':
    main()
