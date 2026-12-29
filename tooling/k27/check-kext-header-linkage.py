#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Header variables shared between a kext's translation units must be `extern` + one definition (docs/drivers/dpu.md).

    check-kext-header-linkage.py [--lint] [--objects] [--require-objects] [--self-test] [FILE.h ...]

Under -fapple-kext (the kexts' compile flags, tooling/k27/build-native-kext.py) a C++17 `inline` variable at namespace scope is
NOT merged at link time (kxld and the fileset KC have no weak coalescing): every translation unit keeps a private copy, so a
hook bound in PianoDpu.cpp stays null in DpuFlip.cpp. The host tests link with a normal compiler, merge the variable, and never
see it. Two checks:

  Part B (--lint, no compiler): over package/**/*.h, a namespace-scope `inline` variable that is not const/constexpr is refused
      unless it sits in the host-test branch of `#ifdef KERNEL ... #else`, `#ifndef KERNEL`, or `#ifdef *HOST_TEST*`
      (the pattern of PianoVideo/VideoDecodeControls.h and PianoA830/adreno830/A830ExitTrace.h).
  Part A (--objects): compile PianoDpu/DpuFlip.cpp, PianoDpu/PianoDpu.cpp and PianoVideo/PianoVideo.cpp with the exact kext flags
      (build-native-kext.py) and require with `nm -m` that each hook is one external definition (PianoDpu.o, PianoVideo.o) and an
      undefined external reference elsewhere (DpuFlip.o). Needs the kext SDK, K27_RECIPE_DIR or PIANO_K27_TREE; without
      it Part A prints SKIP and is not a pass (--require-objects turns the skip into a failure).

With neither flag both parts run. Exit status 1 on any failure.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = Path(__file__).with_name('kext-header-linkage-fixtures')

# ----------------------------------------------------------------------------------------------------------- Part B: the lint


def mask(text):
    """Blank comments and string/char literal contents (newlines kept); a "C" / "C++" string stays for `extern "C"`."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('//', i):
            j = i
            while j < n and text[j] != '\n':
                j += 1
                if text[j - 1] == '\\' and j < n and text[j] == '\n':   # a continued line comment
                    j += 1
            out.append(' ' * (j - i)); i = j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(''.join(ch if ch == '\n' else ' ' for ch in text[i:j])); i = j
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c and text[j] != '\n':
                j += 2 if text[j] == '\\' else 1
            body = text[i + 1:j]
            out.append(c + (body if body in ('C', 'C++') else '_' * len(body)) + (c if j < n and text[j] == c else ''))
            i = j + 1
        else:
            out.append(c); i += 1
    return ''.join(out)


def host_branch(frame):
    """True when the frame's current branch is the host-test one (the branch where `inline` variables are allowed)."""
    if frame['kind'] is None or frame['elif']:
        return False
    defined = (not frame['in_else']) != frame['negated']    # is the macro defined in this branch?
    return (not defined) if frame['kind'] == 'KERNEL' else defined


def parse_condition(directive, rest):
    negated = directive == 'ifndef' or (directive == 'if' and rest.lstrip().startswith('!'))
    idents = re.findall(r'[A-Za-z_]\w*', rest)
    if directive == 'if':
        idents = [i for i in idents if i not in ('defined', '__cplusplus')]
    kinds = {'KERNEL' if i == 'KERNEL' else 'HOST' for i in idents if i == 'KERNEL' or 'HOST_TEST' in i}
    kind = None
    if len(idents) == 1 and len(kinds) == 1:      # `#ifdef KERNEL`, `#if defined(X_HOST_TEST)`; anything compound is not trusted
        kind = kinds.pop()
        kind = 'KERNEL' if kind == 'KERNEL' else 'HOST_TEST'
    return {'kind': kind, 'negated': negated, 'in_else': False, 'elif': False}


def is_const(head):
    """The variable is const/constexpr itself (a `const T*` is a mutable pointer, a `T* const` is not)."""
    return re.search(r'\bconstexpr\b', head) is not None or re.search(r'\bconst\b', head.rsplit('*', 1)[-1]) is not None


def declaration(text):
    # A default template argument precedes the declarator. Its '=' cannot
    # start the initializer of an inline variable.
    return re.sub(r'^\s*template\s*<[^<>]*>\s*', '', text)


def classify(text):
    """None, or the reason `text` (one namespace-scope declaration, without its `;`) is a mutable inline variable."""
    text = ' '.join(declaration(text).split())
    if not re.search(r'\binline\b', text) or re.match(r'(using|typedef|friend|static_assert)\b', text):
        return None
    depth, cut = 0, len(text)
    for index, ch in enumerate(text):        # the declaration head: up to the first `=` or `{` outside parentheses
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        elif ch in '={' and depth == 0:
            cut = index
            break
    head = text[:cut]
    pointer_variable = re.search(r'\(\s*[*&]+\s*[\w:]+\s*(\[[^\]]*\])?\s*\)\s*\(', head)   # `T (*name)(args)`; not `T (*name(args))(args)`
    if '(' in head and not pointer_variable:
        return None                          # a function (an inline function is fine)
    if is_const(head):
        return None
    return text[:100]


def lint_text(text):
    """[(line, declaration)] of the mutable namespace-scope inline variables of one header outside host-test branches."""
    found, pp, stack = [], [], []            # stack: 'ns' | 'block' | 'init'
    current, start = [], 0
    lines = mask(text).split('\n')
    index = 0
    while index < len(lines):
        line = lines[index]
        number = index + 1
        index += 1
        if line.lstrip().startswith('#'):
            directive = line.lstrip()[1:]
            while directive.rstrip().endswith('\\') and index < len(lines):   # a continued directive line
                directive = directive.rstrip()[:-1] + ' ' + lines[index]
                index += 1
            m = re.match(r'\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)', directive)
            if m:
                word, rest = m.groups()
                if word in ('if', 'ifdef', 'ifndef'):
                    pp.append(parse_condition(word, rest))
                elif word == 'elif' and pp:
                    pp[-1]['elif'] = True
                elif word == 'else' and pp:
                    pp[-1]['in_else'] = True
                elif word == 'endif' and pp:
                    pp.pop()
            continue
        for ch in line + '\n':
            top = stack[-1] if stack else 'ns'
            if top == 'block':
                if ch == '{':
                    stack.append('block')
                elif ch == '}':
                    stack.pop()
                continue
            if ch == '{':
                head = declaration(''.join(current))
                if top == 'init':
                    stack.append('init'); current.append(ch)
                elif re.search(r'\bnamespace\b', head) or re.search(r'extern\s*"C(\+\+)?"\s*$', head.strip()):
                    stack.append('ns'); current.clear()
                elif '=' in head.split('(')[0] or re.search(r'\b(inline|static|constexpr)\b[^()]*\w\s*$', ' '.join(head.split())):
                    stack.append('init'); current.append(ch)        # `inline T x = {..}` / `inline T x{..}`
                else:
                    stack.append('block'); current.clear()
                continue
            if ch == '}':
                if top == 'init':
                    stack.pop(); current.append(ch)
                elif stack:
                    stack.pop(); current.clear()
                continue
            if ch == ';' and top == 'ns':
                reason = classify(''.join(current))
                if reason and not any(host_branch(frame) for frame in pp):
                    found.append((start, reason))
                current.clear()
                continue
            if not current and not ch.isspace():
                start = number
            if current or not ch.isspace():
                current.append(ch)
    return found


# Known mutable inline variables the lint does not refuse, each with its reason (path, a name in the declaration). Empty since
# 2026-12-09: PianoSpmi.h's piano_spmi_kext_lock, the last one, is `extern` + one definition per kext now (each kext's .cpp), so
# its entry is gone; an entry here defers a fix for the header's owner, it is not one.
ALLOWED = {}


def tracked_headers():
    """Every tracked package/**/*.h(pp) except the host-test support under tests/ (a host compiler builds those, never a kext)."""
    out = subprocess.run(['git', '-C', str(ROOT), 'ls-files', 'package'], capture_output=True, text=True)
    names = out.stdout.split() if out.returncode == 0 else [str(p.relative_to(ROOT)) for p in (ROOT / 'package').rglob('*')]
    return [ROOT / n for n in sorted(names)
            if n.endswith(('.h', '.hpp')) and '/tests/' not in n.lower() and '/test/' not in n.lower() and (ROOT / n).is_file()]


def lint(paths):
    bad = 0
    for path in paths:
        for line, text in lint_text(path.read_text(errors='replace')):
            shown = path.relative_to(ROOT) if ROOT in path.parents else path
            if any(str(shown) == where and name in text for (where, name) in ALLOWED):
                continue
            print(f'LINT FAIL {shown}:{line}: mutable namespace-scope inline variable (per-TU storage under -fapple-kext; '
                  f'use `#ifdef KERNEL extern` + one definition in the kext .cpp): {text}')
            bad += 1
    return bad


# -------------------------------------------------------------------------------------------------------- Part A: the objects

# (object, source, driver, include dirs, namespace, [(name, role)]); role: 'def' one external definition, 'ref' undefined external.
HOOKS = (('pageManagedHook', 'pageManaged'), ('dramTopHook', 'dramTop'))
CASES = (
    ('DpuFlip', 'PianoDpu', 'package/PianoDpu/DpuFlip.cpp', ('package/PianoDpu',), 'pianodpu', 'ref'),
    ('PianoDpu', 'PianoDpu', 'package/PianoDpu/PianoDpu.cpp', ('package/PianoDpu',), 'pianodpu', 'def'),
    ('PianoVideo', 'PianoVideo', 'package/PianoVideo/PianoVideo.cpp', ('package/PianoVideo', 'package/PianoPower', 'package/common'), 'pianovideo', 'def'),
)
VIDEO_PINS_STUB = '''#pragma once
#include <PianoFirmware.h>
PIANO_FW_PIN(piano_fw_pianovideo_vpu35_4v_pin, "PianoVideo/vpu35_4v.mbn", 1, 0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0);
extern "C" { extern const uint8_t piano_fw_pianovideo_vpu35_4v[]; extern const uint64_t piano_fw_pianovideo_vpu35_4v_size; }
'''


def mangled(namespace, name):
    return f'__ZN{len(namespace)}{namespace}{len(name)}{name}E'


def nm_entries(text):
    """{symbol: [(section, linkage)]} from `nm -m`: `ADDR (SEG,sect) external _sym` / `(undefined) external _sym`."""
    entries = {}
    for line in text.splitlines():
        m = re.match(r'^\s*(?:[0-9a-f]+\s+)?\((undefined|[^)]*)\)\s+((?:non-)?external)(?:\s+\[[^\]]*\])?\s+(\S+)', line)
        if m:
            entries.setdefault(m.group(3), []).append(('undefined' if m.group(1) == 'undefined' else 'defined', m.group(2)))
    return entries


def verdict(entries, symbol, role):
    """None when `symbol` is what `role` wants, else a description of what the object has."""
    have = entries.get(symbol, [])
    want = [('defined', 'external')] if role == 'def' else [('undefined', 'external')]
    return None if have == want else (f'{have}' if have else 'absent')


def object_tree():
    from k27_tree import find_sdk
    if find_sdk():
        return True
    tree, recipe = os.environ.get('PIANO_K27_TREE'), os.environ.get('K27_RECIPE_DIR')
    return bool((tree and Path(tree).expanduser().is_dir()) or (recipe and Path(recipe).expanduser().is_dir()))


def objects(require):
    if not object_tree():
        print('OBJECTS SKIP: set PIANO_K27_SDK, K27_RECIPE_DIR or PIANO_K27_TREE; the object check did not run, this is not a pass')
        return 1 if require else 0
    bad = 0
    with tempfile.TemporaryDirectory(prefix='kext-header-linkage-') as work:
        work = Path(work)
        stubs = work / 'stubs'
        stubs.mkdir()
        (stubs / 'PianoVideoFirmwarePins.h').write_text(VIDEO_PINS_STUB)   # linkage only: the pin's contents do not matter here
        # PianoVideo.cpp and VideoFirmware.h also include the generated firmware known-set tables (firmware/known-sets/README.md,
        # piano-fwset): their real header, generated beside the pin stub (hash tables only; no link step follows).
        generated = subprocess.run([sys.executable, str(ROOT / 'tooling/firmware/make-fwset-header.py'), '--out-dir', str(stubs)],
                                   capture_output=True, text=True)
        if generated.returncode:
            print(f'OBJECTS FAIL: make-fwset-header.py: {(generated.stdout + generated.stderr).strip()[-600:]}')
            return 1
        for stem, kext, source, includes, namespace, role in CASES:
            out = work / stem
            command = [sys.executable, str(ROOT / 'tooling/k27/build-native-kext.py'), kext, str(ROOT / source), '--out', str(out)]
            for include in includes:
                command += ['-I', str(ROOT / include)]
            if kext == 'PianoVideo':
                command += ['-I', str(stubs)]
            built = subprocess.run(command, capture_output=True, text=True)
            if built.returncode:
                print(f'OBJECTS FAIL {source}: the kext compile failed: {(built.stdout + built.stderr).strip()[-600:]}')
                bad += 1
                continue
            nm = subprocess.run(['nm', '-m', str(out / (Path(source).stem + '.o'))], capture_output=True, text=True)
            entries = nm_entries(nm.stdout)
            for name, _ in HOOKS:
                symbol = mangled(namespace, name)
                problem = verdict(entries, symbol, role)
                wanted = 'one external definition' if role == 'def' else '(undefined) external'
                if problem:
                    print(f'OBJECTS FAIL {Path(source).stem}.o: {symbol} wants {wanted}, has {problem}')
                    bad += 1
                else:
                    line = [l for l in nm.stdout.splitlines() if symbol in l][0].strip()
                    print(f'OBJECTS ok {Path(source).stem}.o: {line}')
    return bad


# ------------------------------------------------------------------------------------------------------------------ self-test

def self_test():
    """The lint on a planted bad and a planted good header (kext-header-linkage-fixtures/), and the nm reader on canned output."""
    bad = lint_text((FIXTURES / 'bad.h').read_text())
    lines = [line for line, _ in bad]
    marks = [n + 1 for n, row in enumerate((FIXTURES / 'bad.h').read_text().split('\n')) if '// EXPECT-FAIL' in row]
    problems = []
    if lines != marks or len(marks) < 6:
        problems.append(f'bad.h: lint found lines {lines}, the planted ones are {marks}')
    good = lint_text((FIXTURES / 'good.h').read_text())
    if good:
        problems.append(f'good.h: lint refused {good}')
    sample = '''0000000000000010 (__DATA,__bss) external __ZN8pianodpu11dramTopHookE
                 (undefined) external __ZN8pianodpu15pageManagedHookE
0000000000000020 (__DATA,__bss) non-external __ZN8pianodpu8otherVarE
0000000000000000 (__DATA,__data) external __ZN10pianovideo15pageManagedHookE
0000000000000008 (__DATA,__data) external __ZN10pianovideo15pageManagedHookE
'''
    entries = nm_entries(sample)
    checks = (
        (verdict(entries, mangled('pianodpu', 'dramTopHook'), 'def'), None),
        (verdict(entries, mangled('pianodpu', 'dramTopHook'), 'ref'), "[('defined', 'external')]"),
        (verdict(entries, mangled('pianodpu', 'pageManagedHook'), 'ref'), None),
        (verdict(entries, mangled('pianodpu', 'otherVar'), 'def'), "[('defined', 'non-external')]"),
        (verdict(entries, mangled('pianovideo', 'pageManagedHook'), 'def'), "[('defined', 'external'), ('defined', 'external')]"),
        (verdict(entries, mangled('pianovideo', 'dramTopHook'), 'def'), 'absent'),
    )
    for n, (got, want) in enumerate(checks):
        if got != want:
            problems.append(f'nm reader case {n}: got {got!r}, want {want!r}')
    assert mangled('pianodpu', 'dramTopHook') == '__ZN8pianodpu11dramTopHookE'
    assert mangled('pianovideo', 'pageManagedHook') == '__ZN10pianovideo15pageManagedHookE'
    for problem in problems:
        print('SELF-TEST FAIL', problem)
    print('self-test: ' + ('FAIL' if problems else f'ok (lint refused {len(bad)} planted, accepted the good header; nm reader {len(checks)} cases)'))
    return len(problems)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--lint', action='store_true')
    parser.add_argument('--objects', action='store_true')
    parser.add_argument('--require-objects', action='store_true', help='missing compile inputs fail Part A instead of skipping it')
    parser.add_argument('--self-test', action='store_true')
    parser.add_argument('files', nargs='*', type=Path, help='headers for --lint (default: every tracked package/**/*.h)')
    args = parser.parse_args()
    if args.self_test:
        return 1 if self_test() else 0
    both = not (args.lint or args.objects)
    bad = 0
    if args.lint or both:
        headers = [p.resolve() for p in args.files] or tracked_headers()
        failures = lint(headers)
        print(f'LINT {"FAIL" if failures else "PASS"}: {len(headers)} headers, {failures} mutable namespace-scope inline variable(s)')
        bad += failures
    if args.objects or both:
        failures = objects(args.require_objects)
        print(f'OBJECTS {"FAIL" if failures else "done"}: {failures} failure(s)')
        bad += failures
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
