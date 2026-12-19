#!/usr/bin/env python3
"""Rename a sealed Step 76 kit's logs for Step 77 (derived from rc1/rename76.py; KC dir: KC77_KIT or the default).

rename77.py [--dry-run] PAD K TIP PURE DYL BENCH WHAT POLD INST REL KC9
Only PAD1, POLD=75, INST=76, REL=77 is accepted. Default apply edits build logs;
--dry-run computes and validates every replacement without writing.
"""
import os
import re
import sys
from pathlib import Path

SCRATCH = os.environ.get('PIANO_SCRATCH', str(Path.home() / 'scratch'))

dry = len(sys.argv) > 1 and sys.argv[1] == '--dry-run'
if dry:
    sys.argv.pop(1)
pad, K, new, pure, dyl, bench, what, pold, inst, rel, kc9 = sys.argv[1:]
src = '76'
assert pad == 'pad1' and pold == '75' and inst == '76' and rel == '77'
assert re.fullmatch(r'[0-9a-f]{40}', new) and re.fullmatch(r'[0-9a-f]{9}', kc9)
instpath = f'{SCRATCH}/wt-s36p55/out/step36p{inst}-{pad}'
poldpath = f'{SCRATCH}/wt-s36p55/out/step36p{pold}-{pad}'
KCOLD = '/Volumes/extssd2tb/scratch/s36p65-staging/audited-kcs-s36p65'
KCNEW = os.environ.get('KC77_KIT', '/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77')
KCLINE_NEW = f'KCs, kernel and forward ADT = S36p77 (audited beta1 collection, kc_source_commit {kc9}: '
KCTAIL = '): own KC, kPianoDpuYuvDefault 0 (KC map 77 -> 77, beta1-only; KC inputs identical to the tip)"'
COMMENT = "Step 3.6.77's own audited beta1 collection (KC map 77 -> 77, beta1-only): KC + userland release"
MARK = '\x01'
P = ('\x02KCDIR\x02', '\x02KCLINE\x02', '\x02KCPROV\x02', '\x02KCCOMMENT\x02', '\x02PRED\x02')
seen = set()
for path in sorted(Path(K, 'logs').iterdir()):
    if path.suffix not in ('.sh', '.py'):
        continue
    original = text = path.read_text()
    text = text.replace(KCOLD, P[0])
    text, n_line = re.subn(r'KCs, kernel and forward ADT = S36p65 \(audited beta1 collection, kc_source_commit [0-9a-f]+: ', P[1], text)
    text, n_prov = re.subn(r"kcprov\['release'\] in \([^)]*\)", P[2], text)
    if path.name.startswith('seal-'):
        assert n_line == 1 and n_prov == 1, (path.name, n_line, n_prov)
    text = re.sub(r"Step 3\.6\.65's audited beta1 collection reused \(KC map \d+ -> 65, beta1-only\): userland release", P[3], text)
    text = text.replace(f'{SCRATCH}/s{src}{pad}-wrap', f'{SCRATCH}/s7{MARK}7{pad}-wrap')
    text = text.replace(f'--predecessor-step {pold} --step{pold} {poldpath}',
                        P[4] + f'--predecessor-step {inst} --step{inst} {instpath}' + P[4])
    text = text.replace(f'--step{pold} {poldpath}', P[4] + f'--step{inst} {instpath}' + P[4])
    spans = re.findall(P[4] + '(.*?)' + P[4], text)
    text = re.sub(P[4] + '(.*?)' + P[4], '\x03', text)
    for old, new_name in ((f'step36p{src}', f'step36p7{MARK}7'), (f's36p{src}', f's36p7{MARK}7'),
                          (f'S36p{src}', f'S36p7{MARK}7'), (f'Step 3.6.{src}', f'Step 3.6.7{MARK}7'),
                          (f'--step {src}', f'--step 7{MARK}7')):
        text = text.replace(old, new_name)
    for old, new_name in ((f'step36p{pold}', f'step36p{inst}'), (f's36p{pold}', f's36p{inst}'),
                          (f'S36p{pold}', f'S36p{inst}'), (f'Step 3.6.{pold}', f'Step 3.6.{inst}'),
                          (f'--step{pold} ', f'--step{inst} ')):
        text = text.replace(old, new_name)
    text = text.replace(MARK, '')
    for span in spans:
        text = text.replace('\x03', span, 1)
    assert '\x03' not in text
    text = text.replace(P[0], KCNEW).replace(P[1], KCLINE_NEW)
    text = text.replace(P[2], "kcprov['release'] in ('Step 3.6.77',)").replace(P[3], COMMENT)
    if KCNEW in text:
        seen.add('kcdir:' + path.name)
    assert KCOLD not in text, (path.name, 'old KC directory left')
    assert f'step36p{pold}-' not in text and f'--step{pold} ' not in text, (path.name, 'old predecessor left')
    assert f's{src}{pad}-wrap' not in text, (path.name, 'old wrapper left')
    if path.name.startswith('seal-'):
        assert KCLINE_NEW in text
        text, count = re.subn(r'\): S36p65 KC reused \(KC map \d+ -> 65, beta1-only\), userland release"', KCTAIL, text)
        assert count == 1, (path.name, 'KC tail')
        text, count = re.subn(r"'Metal producer claude/next [^']*'",
            f"'Metal producer claude/next {new[:9]} ({what}): Pure {pure[:8]}, Direct {dyl[:8]}, bench Direct {bench[:8]} ({SCRATCH}/nam-s37/build.sh)'",
            text)
        assert count == 1, (path.name, 'producer line')
        text, count = re.subn(r"'recipe': '[^']+/nam-[a-z0-9]+/build\.sh at claude/next [0-9a-f]+:",
                              f"'recipe': '{SCRATCH}/nam-s37/build.sh at claude/next {new[:9]}:", text)
        assert count == 1, (path.name, 'recipe line')
        text, count = re.subn(r"\n(\s*)'USERLAND release S(?:76|77) \([^)]*\) of [^']*',",
            lambda m: f"\n{m.group(1)}'KC + USERLAND release S77 (display batch 1x) of {pad} over its installed Step 3.6.76 ({what})',",
            text)
        assert count == 1, (path.name, 'release line')
        assert f"{pad} ledger is not S36p{inst}'" in text
        assert 'display batch 1w' not in text, 'stale 1w batch label left in the seal script'
        if new[:9] != '11c43bb08':
            assert '11c43bb08' not in text, 'stale S76 producer sha left in the seal script'
        for guard in ("{pins['kc_26c60_sha256'][:8] if 'kc_26c60_sha256' in pins else 'omitted'}",
                      "'26c60': {'old': o_pins.get('kc_26c60_sha256'), 'new': pins.get('kc_26c60_sha256')}",
                      "'26c60': pins.get('kernel_26c60')"):
            assert guard in text, (path.name, 'missing one-lane guard')
    if text != original:
        print(('DRY would rename' if dry else 'renamed'), path)
        if not dry:
            temp = path.with_name(path.name + '.new')
            temp.write_text(text)
            temp.replace(path)
assert any(item.startswith('kcdir:run-compose') for item in seen), 'run-compose does not name the Step 77 KC kit'
print(f'RENAME77 {"DRY" if dry else "PASS"} {pad} S76->S77 predecessor=S76 KC={KCNEW}')
