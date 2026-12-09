#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The governed rows locate their readers by text: check-args-defaults.py against mutations of this checkout's sources.

    python3 tooling/k27/test-args-defaults-bytext.py

The checked-in rows run against a temporary copy of the files they read:
  - as copied, every row holds, and no row names a line;
  - SHIFT blank lines above every governed reader (four name-literal windows deep): still nothing fails, although
    every reader moved;
  - every row's default changed at its reader: that row fails, and only rows whose own matched text contains the
    changed characters fail with it; restored, it holds again;
  - every identifier default's definition changed: each row that reads that identifier fails, and no row that does
    not read it fails; restored, they hold again;
  - every row's reader lines removed: that row fails, and only rows whose own matched text was on those lines fail
    with it; restored, it holds again.
"""
import importlib.util
import re
import shutil
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location('check_args_defaults', REPO / 'tooling/k27/check-args-defaults.py')
cad = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cad)
SHIFT = cad.WINDOW * 4 + 1    # blank lines above every reader: four times the window around a needle's match


def flat(text):
    """TEXT as the checker reads a file: splitlines(), joined with newlines."""
    return '\n'.join(text.splitlines())


def bump(literal):
    """A different value of the same kind: another number, the other boolean, an identifier nothing defines."""
    if literal in ('true', 'false'):
        return 'false' if literal == 'true' else 'true'
    if cad.as_int(literal) is not None:
        return str(cad.as_int(literal) + 1)
    return literal + 'x'


class TextAnchoredRows(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.table = [row[:-1] for row in cad.rows(cad.GOVERNED.read_text()) if row[2] in 'AEPV' and row[4] not in ('', '-')]
        sources, needed, cls.ident_where = {}, set(), {}
        for *_, value, reader, needle in cls.table:
            needed.add(reader)
            text = sources.setdefault(reader, flat((REPO / reader).read_text(errors='replace')))
            hits = cad.locate(text, needle)
            assert len(hits) == 1, (reader, needle, [hit[0] for hit in hits])
            m = hits[0][1]
            if (m.re.groups and value != '-' and re.fullmatch(cad.IDENT, m.group(1)) and m.group(1) not in ('true', 'false')
                    and cad.as_int(value) is not None):
                where = cad.resolve_ident(REPO, m.group(1))[1]     # the file the identifier's number is defined in
                assert where is not None, (reader, m.group(1))
                cls.ident_where[m.group(1)] = where.relative_to(REPO).as_posix()
                needed.add(cls.ident_where[m.group(1)])
        cls.tmp = Path(tempfile.mkdtemp(prefix='args-bytext-'))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.files = sorted(needed)
        for relative in cls.files:
            (cls.tmp / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO / relative, cls.tmp / relative)
        cls.readers = []    # per checked row: the row, its file, the needle's match, the lines it takes, the default, its identifier
        for row in cls.table:
            reader, needle = row[4], row[5]
            line, m = cad.locate(sources[reader], needle)[0]
            got = m.group(1) if m.re.groups and row[3] != '-' else None
            cls.readers.append(dict(row=row, file=reader, label=f'{row[1]} ({reader})', span=m.span(),
                                    lines=(line, line + m.group(0).count('\n')), default=m.span(1) if got is not None else None,
                                    ident=got if got in cls.ident_where else None))
        cls.counts = dict(default=0, definition=0, removed=0)

    def restore(self):
        cad.resolve_ident.cache_clear()
        for relative in self.files:
            shutil.copy2(REPO / relative, self.tmp / relative)

    def tearDown(self):
        self.restore()

    @classmethod
    def tearDownClass(cls):
        print(f'args-by-text: {len(cls.readers)} rows in {len(set(r["file"] for r in cls.readers))} reader files; '
              f'{cls.counts["default"]} changed defaults, {cls.counts["definition"]} changed definitions and '
              f'{cls.counts["removed"]} removed readers each failed exactly the rows that read the changed text')

    def failing(self, readers):
        """The labels of READERS that fail against the temporary copy."""
        return [r['label'] for r in readers if cad.check_row(self.tmp, *r['row'])]

    def with_text(self, relative, text, readers):
        """The failing labels of READERS once the copy's RELATIVE file reads TEXT; the file is restored afterwards."""
        path = self.tmp / relative
        keep = path.read_bytes()
        try:
            path.write_text(text, encoding='utf-8')
            return self.failing(readers)
        finally:
            path.write_bytes(keep)

    def test_as_copied_every_row_holds_and_names_no_line(self):
        self.assertTrue(self.readers)
        self.assertEqual(self.failing(self.readers), [])
        for *_, reader, _ in self.table:
            self.assertNotIn(':', reader)

    def test_blank_lines_above_every_reader_fail_nothing(self):
        sources = {r['file'] for r in self.readers}
        for relative in sources:
            lines = flat((REPO / relative).read_text(errors='replace')).splitlines()
            for line in sorted({r['lines'][0] for r in self.readers if r['file'] == relative}, reverse=True):
                lines[line - 1:line - 1] = [''] * SHIFT
            (self.tmp / relative).write_text('\n'.join(lines), encoding='utf-8')
        for r in self.readers:
            above = {s['lines'][0] for s in self.readers if s['file'] == r['file'] and s['lines'][0] <= r['lines'][0]}
            hits = cad.locate(flat((self.tmp / r['file']).read_text(errors='replace')), r['row'][5])
            self.assertEqual([hit[0] for hit in hits], [r['lines'][0] + SHIFT * len(above)], r['label'])   # the reader did move
        self.assertEqual(self.failing(self.readers), [])

    def test_a_changed_default_fails_its_row_and_only_its_own_text(self):
        for r in (r for r in self.readers if r['default'] is not None):
            with self.subTest(row=r['label']):
                start, end = r['default']
                text = flat((REPO / r['file']).read_text(errors='replace'))
                touched = {s['label'] for s in self.readers
                           if s['file'] == r['file'] and s['span'][0] < end and start < s['span'][1]}
                failing = self.with_text(r['file'], text[:start] + bump(text[start:end]) + text[end:],
                                         [s for s in self.readers if s['file'] == r['file']])
                self.assertIn(r['label'], failing)
                self.assertLessEqual(set(failing), touched, 'a row whose own text did not change failed')
                self.assertIsNone(cad.check_row(self.tmp, *r['row']))
                type(self).counts['default'] += 1

    def test_a_changed_definition_fails_the_rows_that_read_the_identifier(self):
        for ident, relative in sorted(self.ident_where.items()):
            mine = [r for r in self.readers if r['ident'] == ident]
            with self.subTest(identifier=ident, defined_in=relative, rows=len(mine)):
                self.assertTrue(mine)
                text = flat((REPO / relative).read_text(errors='replace'))
                m = cad.definition(ident).search(text)
                assert m, (ident, relative)
                number = 1 if m.group(1) is not None else 2
                touched = {r['label'] for r in self.readers
                           if r['file'] == relative and r['span'][0] < m.end(number) and m.start(number) < r['span'][1]}
                watchers = [r for r in self.readers if r['ident'] or r['file'] == relative]
                cad.resolve_ident.cache_clear()
                failing = self.with_text(relative, text[:m.start(number)] + bump(m.group(number)) + text[m.end(number):], watchers)
                cad.resolve_ident.cache_clear()
                self.assertLessEqual(set(failing), {r['label'] for r in mine} | touched, 'a row that does not read it failed')
                self.assertGreaterEqual(set(failing), {r['label'] for r in mine})
                self.assertEqual(self.failing(mine), [])
                type(self).counts['definition'] += 1

    def test_a_removed_reader_fails_its_row_and_only_its_own_lines(self):
        for r in self.readers:
            with self.subTest(row=r['label']):
                first, last = r['lines']
                lines = flat((REPO / r['file']).read_text(errors='replace')).splitlines()
                touched = {s['label'] for s in self.readers
                           if s['file'] == r['file'] and s['lines'][0] <= last and first <= s['lines'][1]}
                del lines[first - 1:last]
                failing = self.with_text(r['file'], '\n'.join(lines), [s for s in self.readers if s['file'] == r['file']])
                self.assertIn(r['label'], failing)
                self.assertLessEqual(set(failing), touched, 'a row whose own lines stayed failed')
                self.assertIsNone(cad.check_row(self.tmp, *r['row']))
                type(self).counts['removed'] += 1


if __name__ == '__main__':
    unittest.main()
