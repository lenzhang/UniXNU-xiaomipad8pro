#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the governed boot-argument defaults: every removed token's compiled default equals its installed value.

Args governance (private evidence notes, owner 2026-12-01): a boot argument that was
qualified on the installed c17.x line becomes its reader's compiled default and leaves the ESP line. This is
the CI gate for that: tooling/k27/args-governed-defaults.txt carries one row per governed token,

    name|class|installed-value|reader|needle[|note]

- class A (compiled default replaces the token), E (the installed value already was the default; the row
  pins it), P (the value comes from the GPU Android-curve preset, PianoGpuAndroidPreset.h; the row pins
  the preset entry), or V (args governance step 2, 2026-12-01: the token is DERIVED at boot - the store
  partition by its GPT name, the window binding, the shared_data partition, the RTC-invalid clock floor
  in the ADT - and the row pins the derivation site), with the READER (the file of the parse site or the
  initializer) and NEEDLE, a regex that must match at exactly ONE place in the reader file and whose
  FIRST GROUP is the default: a numeric (decimal or hex) or string literal, or an identifier
  the checker resolves one hop (`#define ID n` / `constexpr ... ID = n` / `enum { ... ID = n ... }`) - captured
  whole, never the start of a longer name - and compares against the installed value (numerically when both sides parse as integers). Class A and V
  rows must additionally carry the argument's name literal within WINDOW non-blank lines of the needle's
  match; E/P rows pin values at initializers and preset tables, so only their needle must hold;
- a V row with value "-" is a SITE-PIN row: the derived value is computed (the store window's LBA) or is
  a property name; only the needle must match;
- other rows (B/C/D/X: the token stays on the line) carry reader "-" and are not checked here.

  check-args-defaults.py [REPO]    default: this checkout; every governed row must hold
  check-args-defaults.py --self-test

The needle sits AT the default: the PE_parse_boot_argn fallback argument, the field initializer, or the
`?:` fallback that replaces absence. It is also the row's anchor - the argument's name literal and the
reader call - so the row names its reader by text, never by line: a reader that only moves (lines added
or removed above it) needs no row change, while one whose text changes, or that is removed, fails here,
not on the tablet. Where one file reads a token at several sites the needle carries the text that
identifies its site. The name-literal window counts non-blank lines, so blank lines added anywhere - above
a reader, or between a default and the line naming its argument - change no verdict. The builders consume
classes and matching values in the same file: build-k273-esp.py --drop-args-file.

A row may still name a line (`reader:line`): it is checked as every row was before 2026-12-09, by the
first match within WINDOW lines of that one and with the name literal in a window of raw lines. Only
archived revisions carry such rows (prove-args-defaults.py --base reads the governed file of the installed
line's revision); the checked-in file has none, and tooling/k27/test-args-defaults-bytext.py holds it to that.
"""
import argparse
import importlib.util
from bisect import bisect_left
from functools import lru_cache
import re
import sys
import tempfile
from pathlib import Path

GOVERNED = Path(__file__).resolve().parents[1] / 'k27/args-governed-defaults.txt'
WINDOW = 8              # non-blank lines around a needle's match (a line-numbered row: raw lines around its line) searched for an A/V row's name literal
IDENT = r'[A-Za-z_][A-Za-z0-9_]*'


def rows(text):
    """[(lineno, name, cls, value, reader, needle, note)] of the non-comment rows."""
    out = []
    for n, raw in enumerate(text.splitlines(), 1):
        body = raw.split('#', 1)[0].strip()
        if not body:
            continue
        fields = [f.strip() for f in body.split('|')]
        if len(fields) < 5:
            raise SystemExit(f'{GOVERNED.name}:{n}: want name|class|value|reader|needle[,note], got {raw.strip()!r}')
        name, cls, value, reader, needle = fields[:5]
        note = fields[5] if len(fields) > 5 else ''
        if not re.fullmatch(r'[a-z0-9_-]+', name) or '=' in name:
            raise SystemExit(f'{GOVERNED.name}:{n}: bad name {name!r}')
        if cls not in 'ABCDEPVX' or len(cls) != 1:
            raise SystemExit(f'{GOVERNED.name}:{n}: class {cls!r} is not one of A B C D E P V X')
        if cls in 'AEPV':
            if reader in ('', '-'):
                # a documented V row (droidvm-tz: the OS image's own /etc/localtime) has no repo reader to pin
                if not (cls == 'V' and needle in ('', '-')):
                    raise SystemExit(f'{GOVERNED.name}:{n}: class {cls} needs a reader file')
            try:
                re.compile(needle)
            except re.error as error:
                raise SystemExit(f'{GOVERNED.name}:{n}: bad needle {needle!r}: {error}')
            if re.compile(needle).groups < 1 and value != '-':
                raise SystemExit(f'{GOVERNED.name}:{n}: needle {needle!r} has no capture group to carry the default '
                                 '(a site-pin row declares value -)')
        elif reader not in ('', '-'):
            raise SystemExit(f'{GOVERNED.name}:{n}: class {cls} rows are not checked here: reader must be "-"')
        out.append((n, name, cls, value, reader, needle, note))
    return out


def as_int(text):
    """The integer the literal denotes (decimal or hex), else None."""
    try:
        return int(text, 0)
    except ValueError:
        return None


@lru_cache(maxsize=None)
def definition(ident):
    """The pattern whose group 1 or 2 is the number IDENT denotes: a #define, a constexpr/= initializer or an enum entry."""
    return re.compile(rf'^\s*(?:#\s*define\s+{ident}\s+(\d+|0[xX][0-9a-fA-F]+)|(?:constexpr[^=]*|static\s+const[^=]*|int(?:32_t|64_t)?\s+)?{ident}\s*=\s*(\d+|0[xX][0-9a-fA-F]+)\s*[,;])', re.M)


def source_paths(repo):
    for root in repo.iterdir():
        if root.name in ('.git', 'out'):
            continue
        yield root
        if root.is_dir():
            yield from root.rglob('*')


@lru_cache(maxsize=None)
def resolve_ident(repo, ident):
    """The integer an identifier denotes, one hop, and the file it is defined in."""
    header = repo / 'package/include/PianoDriverDefaults.h'
    paths = [header] if ident.startswith('kDefault') and ident.endswith('Level') and header.is_file() else sorted(source_paths(repo))
    for path in paths:
        if path.suffix not in ('.h', '.hpp', '.c', '.cpp') or not path.is_file():
            continue
        m = definition(ident).search(path.read_text(errors='replace'))
        if m:
            return int(m.group(1) or m.group(2), 0), path
    return None, None


def locate(text, needle):
    """[(line, match)] where NEEDLE matches TEXT, a file as splitlines() joined with '\\n'; LINE is the match's first."""
    return [(text[:m.start()].count('\n') + 1, m) for m in re.finditer(needle, text)]


def context(lines, at):
    """The text of the WINDOW non-blank lines above and below 1-based line AT: blank lines carry nothing to find."""
    code = [index for index, line in enumerate(lines) if line.strip()]
    pos = bisect_left(code, at - 1)
    return '\n'.join(lines[index] for index in code[max(0, pos - WINDOW):pos + WINDOW + 1])


def check_row(repo, n, name, cls, value, reader, needle):
    path_text = reader.split(':')
    path = repo / path_text[0]
    if not path.is_file():
        return f'{GOVERNED.name}:{n}: {name}: reader {reader} does not exist'
    at = int(path_text[1]) if len(path_text) > 1 and path_text[1].isdigit() else 0
    lines = path.read_text(errors='replace').splitlines()
    flat = '\n'.join(lines)
    if at:
        # A line-numbered row (a revision archived before readers were located by text): the first match in the window.
        lo, hi = max(0, at - 1 - WINDOW), min(len(lines), at + WINDOW)
        window_text = '\n'.join(lines[lo:hi])
        m, searched = re.search(needle, window_text), window_text
        near = f'{WINDOW} lines of {reader}'
        if not m:
            return (f'{GOVERNED.name}:{n}: {name}: needle {needle!r} does not match near {reader} '
                    '(the compiled default moved: update the row, or the default is wrong)')
    else:
        hits = locate(flat, needle)
        if not hits:
            return (f'{GOVERNED.name}:{n}: {name}: needle {needle!r} does not match in {reader} '
                    '(the reader changed or was removed: update the row, or the default is wrong)')
        if len(hits) > 1:
            return (f'{GOVERNED.name}:{n}: {name}: needle {needle!r} matches {len(hits)} places in {reader} '
                    f'(lines {", ".join(str(line) for line, _ in hits)}): add the text that identifies this reader')
        at, m = hits[0]
        window_text, searched = context(lines, at), flat
        near = f'{WINDOW} non-blank lines of the needle\'s match in {path_text[0]}'
    if at and cls in ('A', 'V') and not re.search(rf'["\']?{re.escape(name)}["\']?', window_text):
        return f'{GOVERNED.name}:{n}: {name}: no "{name}" literal within {near}'
    if value == '-':
        return None   # a site-pin row: the default is symbolic (e.g. kGapDefault = kGapAll); the inventory carries the chain
    got = m.group(1)
    if got == 'true':
        got = '1'
    elif got == 'false':
        got = '0'
    if re.fullmatch(IDENT, got) and as_int(value) is not None:
        if re.match(r'\w', searched[m.end(1):m.end(1) + 1]):   # kDefaultX captured out of kDefaultX2 is another default
            return (f'{GOVERNED.name}:{n}: {name}: needle default {got!r} is only the start of the reader\'s identifier '
                    f'{searched[m.start(1):m.end(1) + 1]!r}: the row must capture the whole identifier')
        resolved, where = resolve_ident(repo, got)
        if resolved is None:
            return f'{GOVERNED.name}:{n}: {name}: needle default {got!r} not resolvable to a number'
        got, reader = str(resolved), f'{reader} ({where.relative_to(repo)} {got})'
    # a hex or decimal default and a hex or decimal value compare numerically; anything else is a string
    want_number, got_number = as_int(value), as_int(got)
    if want_number is not None and got_number is not None:
        got, value = str(got_number), str(want_number)
    if got != value:
        return (f'{GOVERNED.name}:{n}: {name}: compiled default {got} != the removed token\'s installed value {value} '
                f'({reader}): the governed boot would change behavior')
    return None


SOURCE = (
    '// a header comment that grows and shrinks with every pick\n'
    '\n'
    '\n'
    'bool on = PE_parse_boot_argn("piano-x", &v, sizeof v) ? v : 1;\n'          # line 4: default literal 1
    'uint32_t gain = bootArg("piano-gain", kFallback);\n'                       # line 5: ident default
    'int s = PE_parse_boot_argn("piano-s", &v, sizeof v) && v <= 1 ? v : -1;\n'  # line 6: a site pin
    '\n'
    'uint64_t b = pick("piano-b", kBase);\n'                                    # line 8: hex ident default
    'uint32_t alsoGain = bootArg("piano-gain", kFallback);\n'                   # line 9: the token's second reader
    'PE_parse_boot_arg_str("data-store-part", part, sizeof part); strlcpy(part, "macos_data", sizeof part);\n'  # line 10: derived
    'l.flag = piano_audio_boot_enabled(PE_boot_args(), "piano-flag", true);\n'  # line 11
    'uint32_t orphan = kMissing;   // piano-gone\n'                              # line 12: an identifier nothing defines
    '// piano-pair: the argument whose default stands below\n' + '\n' * 12 + 'uint32_t paired = 1;\n'
    '// piano-far\n' + ''.join(f'int filler{index} = 0;\n' for index in range(9)) + 'uint32_t alone = 1;\n'
)


def self_test():
    with tempfile.TemporaryDirectory() as tmp:
        repo = Path(tmp)
        (repo / 'checkout.cpp').mkdir()
        (repo / 'out').mkdir()
        (repo / 'out/generated.h').write_text('#define kGeneratedDefault 1\n')
        assert resolve_ident(repo, 'kGeneratedDefault') == (None, None)
        (repo / 'drv.h').write_text('#define kFallback 243\nconstexpr uint64_t kBase = 0x9cb00000;\n')
        (repo / 'drv.cpp').write_text(SOURCE)
        rows_txt = ('\n# comment\n'
                    'piano-x|A|1|drv.cpp|"piano-x", &v, sizeof v\\) \\? v : (\\d+)\n'
                    'piano-gain|A|243|drv.cpp|gain = bootArg\\("piano-gain", (kFallback)\\)\n'
                    'piano-bad|A|7|drv.cpp|bootArg\\("piano-bad", (\\d+)\\)|\n'
                    'piano-b|A|0x9cb00000|drv.cpp|pick\\("piano-b", (kBase)\\)|\n'
                    'data-store-part|V|macos_data|drv.cpp|strlcpy\\(part, "(macos_data)"|\n'
                    'droidvm-tz|V|-|-|-|documented: no repo reader\n')

        def verdict(text):
            return check_row(repo, *rows(text)[0][:-1])

        def one(name, cls, value, reader, needle):
            """The verdict of one ad-hoc row."""
            return verdict(f'{name}|{cls}|{value}|{reader}|{needle}')

        rows_out = rows(rows_txt)
        assert [r[1] for r in rows_out] == ['piano-x', 'piano-gain', 'piano-bad', 'piano-b', 'data-store-part', 'droidvm-tz']
        assert check_row(repo, *rows_out[0][:-1]) is None
        assert check_row(repo, *rows_out[1][:-1]) is None
        assert check_row(repo, *rows_out[3][:-1]) is None   # hex ident resolves and compares numerically
        assert check_row(repo, *rows_out[4][:-1]) is None   # a derived string compares as a string
        bad = check_row(repo, *rows_out[2][:-1])
        assert bad and 'does not match in drv.cpp' in bad, bad
        verdicts = [check_row(repo, *row[:-1]) for row in rows_out]
        twice = verdict(r'piano-gain|A|243|drv.cpp|bootArg\("piano-gain", (kFallback)\)|')
        assert twice and 'matches 2 places in drv.cpp (lines 5, 9)' in twice, twice   # a needle must name one reader
        assert verdict(r'piano-s|E|-|drv.cpp|v <= 1 \? v : -1|') is None              # a site-pin row
        assert verdict(r'piano-flag|A|1|drv.cpp|"piano-flag", (true)\)|') is None     # true is 1
        assert 'compiled default 1' in verdict(r'piano-flag|A|0|drv.cpp|"piano-flag", (true)\)|')
        assert 'compiled default 1' in one('piano-x', 'A', '2', 'drv.cpp', r'"piano-x", &v, sizeof v\) \? v : (\d+)')
        assert 'compiled default 243' in one('piano-gain', 'A', '9', 'drv.cpp', r'gain = bootArg\("piano-gain", (kFallback)\)')
        ghost = one('piano-ghost', 'A', '0x9cb00000', 'drv.cpp', r'pick\("piano-b", (kBase)\)')
        assert ghost and 'no "piano-ghost" literal within 8 non-blank lines' in ghost, ghost   # an A row names its argument
        assert verdict(r'piano-pair|A|1|drv.cpp|paired = (1);|') is None     # twelve blank lines between the name and the default
        far = verdict(r'piano-far|A|1|drv.cpp|alone = (1);|')
        assert far and 'no "piano-far" literal within 8 non-blank lines' in far, far   # nine code lines is too far
        cut = verdict(r'piano-gone|A|5|drv.cpp|orphan = (kMiss)|')
        assert cut and "is only the start of the reader's identifier 'kMissi'" in cut, cut   # a capture must be whole
        gone = verdict(r'piano-gone|A|5|drv.cpp|orphan = (kMissing);|')
        assert gone and "'kMissing' not resolvable to a number" in gone, gone
        x_needle = r'"piano-x", &v, sizeof v\) \? v : (\d+)'
        assert verdict(f'piano-x|A|1|drv.cpp:4|{x_needle}') is None        # a line-numbered row
        assert verdict(f'piano-x|A|1|drv.cpp:9|{x_needle}') is None        # stale, inside its window
        stale = verdict(f'piano-x|A|1|drv.cpp:14|{x_needle}')
        assert stale and 'does not match near drv.cpp:14' in stale, stale
        for broken in ('piano-x|Z|1|drv.cpp|x|',
                       'piano-x|A|1|-|-|',
                       'piano-x|A|1|drv.cpp|no-group-here',
                       'piano-x|B|0|drv.cpp|x|',
                       'piano-b|A|0x9cb00000|-|-|'):
            try:
                rows(' '.join([broken]) + '\n')
            except SystemExit:
                continue
            raise AssertionError(f'row {broken!r} must be refused')
        header = repo / 'package/include/PianoDriverDefaults.h'
        header.parent.mkdir(parents=True)
        header.write_text('namespace pianoboot {\nconstexpr unsigned kDefaultWifiLevel = 8;\n}\n')
        (repo / 'level.cpp').write_text('auto level = bootArg("piano-wifi", pianoboot::kDefaultWifiLevel);\n')
        level = rows(r'piano-wifi|A|8|level.cpp|bootArg\("piano-wifi", pianoboot::(kDefaultWifiLevel)\)|driver level')[0]
        assert check_row(repo, *level[:-1]) is None
        wrong_level = (*level[:3], '2', *level[4:])
        assert 'compiled default 8' in check_row(repo, *wrong_level[:-1])
        assert rows('native_legacy|C|1|-|-\npiano-exp|X|1|-|-')[1][2] == 'X'
        # the readers move 30 lines down (more than the window): every by-text row keeps its verdict, the line-numbered one is lost
        (repo / 'drv.cpp').write_text('// added above every reader\n' * 30 + SOURCE)
        assert [check_row(repo, *row[:-1]) for row in rows_out[:5]] == verdicts[:5]   # (the reader-less V row is main()'s to skip)
        assert 'matches 2 places' in verdict(r'piano-gain|A|243|drv.cpp|bootArg\("piano-gain", (kFallback)\)|')
        assert 'does not match near' in verdict(f'piano-x|A|1|drv.cpp:4|{x_needle}')
    print('check-args-defaults.py: self-test passed')


# -- knob-row flattening (2026-12-15) -----------------------------------------------------------------------------------
# PianoThermal's readCpuKnobs: an explicit boot argument such as piano-cpufreq-hot fills its WHOLE per-power-state knob row
# (gCpuKnobs.fillRow), so one value replaces CpuKnobs.h's row in every state - hot=105 on a line raised battery-auto,
# low-power and battery-low from 95 to 105 C without anyone choosing it. Such an argument on a line FAILs unless the line
# marks it intended with a comment naming every power state whose row value it changes:
#     # intended piano-cpufreq-hot: battery-auto low-power battery-low (why)
# (a line file's comment line; a profile module's INTENDED_KNOB_ARGS {name: comment}; build-k273-esp.py --intended-knob-arg).
KNOB_STATES = ('ac-strong', 'ac-weak', 'battery-high', 'battery-auto', 'low-power', 'battery-low')
KNOB_READER = 'package/PianoThermal/PianoThermal.cpp'
KNOB_TABLE = 'package/PianoThermal/CpuKnobs.h'


def knob_rows(repo):
    """{boot argument: (knob row name, [value per KNOB_STATES], boolean)} from readCpuKnobs and CpuKnobs.h."""
    table = (repo / KNOB_TABLE).read_text()
    enum = re.search(r'enum\s+CpuKnob\s*\{([^}]*)\}', table)
    order = [x.strip() for x in enum.group(1).split(',') if x.strip()]
    specs = re.findall(r'\{\s*"(\w+)"\s*,[^{]*\{\{([^}]*)\}\}\s*\}', table)
    if len(specs) != order.index('cpuKnobCount'):
        raise SystemExit(f'{KNOB_TABLE}: {len(specs)} knob rows for {order.index("cpuKnobCount")} CpuKnob entries')
    reader = (repo / KNOB_READER).read_text()
    out = {}
    for arg, knob, expr in re.findall(r'PE_parse_boot_argn\("([^"]+)",[^;]*\)\)\s*gCpuKnobs\.fillRow\(knobs::(\w+),\s*([^;]*)\);',
                                      reader):
        name, values = specs[order.index(knob)]
        vals = [int(v) for v in values.split(',')]
        if len(vals) != len(KNOB_STATES):
            raise SystemExit(f'{KNOB_TABLE}: row {name} has {len(vals)} values for {len(KNOB_STATES)} power states')
        out[arg] = (name, vals, '!= 0' in expr)
    if 'piano-cpufreq-hot' not in out:
        raise SystemExit(f'{KNOB_READER}: readCpuKnobs no longer fills the hot row from piano-cpufreq-hot: update this check')
    return out


def knob_flatten_failures(repo, words, intended, where):
    """[problem] for every row-filling argument in WORDS whose value differs from its row in some power state and whose
    INTENDED comment ({name: text}) does not name each such state."""
    problems = []
    for arg, (row, vals, boolean) in knob_rows(repo).items():
        for word in words:
            name, eq, value = word.partition('=')
            if name != arg:
                continue
            try:
                v = int(value, 0) if eq else 1
            except ValueError:
                problems.append(f'{where}: {word}: not a number')
                continue
            if boolean:
                v = int(v != 0)
            affected = [st for st, rv in zip(KNOB_STATES, vals) if v != rv or (row == 'hot' and v == 0)]
            if not affected:
                continue
            note = intended.get(arg, '')
            missing = [st for st in affected if not re.search(r'(?<![\w-])' + re.escape(st) + r'(?![\w-])', note)]
            if missing:
                problems.append(f'{where}: {word} replaces the whole {row} knob row ({KNOB_TABLE}: '
                                f'{dict(zip(KNOB_STATES, vals))}); it changes {", ".join(affected)}: mark it intended '
                                f'(# intended {arg}: <those states> (why)) or leave it off the line'
                                + (f' (the mark lacks {", ".join(missing)})' if note else ''))
    return problems


def line_file(path):
    """(words, intended) of a line file: argument words on non-comment lines, '# intended NAME: text' marks."""
    words, intended = [], {}
    for raw in path.read_text().splitlines():
        m = re.match(r'\s*#\s*intended\s+(\S+?)\s*:\s*(.*)$', raw)
        if m:
            intended[m.group(1)] = m.group(2)
        elif not raw.lstrip().startswith('#'):
            words += raw.split()
    return words, intended


def profile_lines(repo):
    """[(where, words, intended)] of the boot-argument profiles this checkout composes (the M2 deep-sleep profile)."""
    out = []
    m2_path = repo / 'tooling/k273/m2-sleep-args.py'
    if m2_path.is_file():
        spec = importlib.util.spec_from_file_location('m2_sleep_args', m2_path)
        m2 = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(m2)
        line = m2.build()[0]
        out.append((str(m2_path.relative_to(repo)), line.split(), dict(getattr(m2, 'INTENDED_KNOB_ARGS', {}))))
    return out


def knob_self_test(repo):
    hot = knob_rows(repo)['piano-cpufreq-hot']
    assert hot[0] == 'hot' and len(hot[1]) == len(KNOB_STATES)
    top, low = max(hot[1]), min(hot[1])
    assert knob_flatten_failures(repo, ['piano-smc=1'], {}, 't') == []
    if top == low:   # a uniform row (95 C in every state since smooth-1220 round 7): any other value changes all six states
        assert knob_flatten_failures(repo, [f'piano-cpufreq-hot={top}'], {}, 't') == []
        top = low - 5
    fail = knob_flatten_failures(repo, [f'piano-cpufreq-hot={top}'], {}, 't')
    assert len(fail) == 1 and 'low-power' in fail[0], fail
    changed = ' '.join(st for st, rv in zip(KNOB_STATES, hot[1]) if rv != top)
    assert knob_flatten_failures(repo, [f'piano-cpufreq-hot={top}'], {'piano-cpufreq-hot': changed + ' (test)'}, 't') == []
    partial = knob_flatten_failures(repo, [f'piano-cpufreq-hot={top}'], {'piano-cpufreq-hot': 'low-power'}, 't')
    assert len(partial) == 1 and 'the mark lacks' in partial[0], partial
    if top != low - 5:
        assert knob_flatten_failures(repo, [f'piano-cpufreq-hot={low}'], {}, 't')   # the lowest value changes the other rows
    assert len(knob_flatten_failures(repo, ['piano-cpufreq-hot=0'], {'piano-cpufreq-hot': 'ac-strong'}, 't')) == 1
    if 'piano-cpufreq-fullopp' in knob_rows(repo) and len(set(knob_rows(repo)['piano-cpufreq-fullopp'][1])) == 1:
        assert knob_flatten_failures(repo, ['piano-cpufreq-fullopp=1'], {}, 't') == []   # a uniform row: nothing changes
    with tempfile.TemporaryDirectory() as tmp:
        f = Path(tmp) / 'line'
        f.write_text(f'# intended piano-cpufreq-hot: {changed} (self-test)\npiano-smc=1 piano-cpufreq-hot={top}\n')
        words, intended = line_file(f)
        assert words == ['piano-smc=1', f'piano-cpufreq-hot={top}'] and knob_flatten_failures(repo, words, intended, 't') == []
    print('check-args-defaults.py: knob-row self-test passed')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('repo', nargs='?', type=Path, default=Path(__file__).resolve().parents[2],
                   help='the checkout the reader paths are relative to (default: this one)')
    p.add_argument('--self-test', action='store_true')
    p.add_argument('--line', type=Path, action='append', default=[], metavar='FILE',
                   help='also check a boot-argument line file for row-filling knob arguments (# intended NAME: states marks)')
    a = p.parse_args()
    if a.self_test:
        self_test()
        knob_self_test(a.repo.resolve())
        return
    parsed = rows(GOVERNED.read_text())
    checked = failures = 0
    for row in parsed:
        if row[2] not in 'AEPV' or row[4] in ('', '-'):
            continue
        checked += 1
        problem = check_row(a.repo.resolve(), *row[:-1])
        if problem:
            print(problem, file=sys.stderr)
            failures += 1
    print(f'args-governed-defaults: {checked} governed defaults checked, {failures} failed, '
          f'{len(parsed) - checked} rows kept on the line or documented (B/C/D/X and the reader-less V rows)')
    repo = a.repo.resolve()
    lines = profile_lines(repo) + [(str(f), *line_file(f)) for f in a.line]
    for where, words, intended in lines:
        for problem in knob_flatten_failures(repo, words, intended, where):
            print(problem, file=sys.stderr)
            failures += 1
    print(f'knob rows: {len(lines)} line(s) checked for row-filling arguments ({", ".join(sorted(knob_rows(repo)))})')
    if failures:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
