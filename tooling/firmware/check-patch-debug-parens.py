#!/usr/bin/env python3
"""Lint firmware patch files: every DEBUG ((...)); / Print (...); statement in a hunk's post-image closes its parentheses
before its terminating ';'. Guard for 12-17: D1 7d554b70b dropped one ')' in 0006's DEBUG "pil spans" line and DarwinBoot.c
did not compile, which no host check saw (the land chain does not build the FD)."""
import re, sys, pathlib

STMT = re.compile(r'\b(DEBUG\s*\(\(|Print\s*\(|AsciiPrint\s*\()')

def hunks(text):
    cur = None
    for line in text.splitlines():
        if line.startswith('@@'):
            if cur is not None:
                yield cur
            cur = []
        elif cur is not None and line[:1] in (' ', '+'):
            cur.append(line[1:])
        elif cur is not None and line.startswith('diff --git'):
            yield cur
            cur = None
    if cur is not None:
        yield cur

def strip_literals(s):
    s = re.sub(r'"(\\.|[^"\\])*"', '""', s)
    s = re.sub(r"'(\\.|[^'\\])*'", "''", s)
    return re.sub(r'//.*', '', s)

def check(path):
    errors = []
    for n, hunk in enumerate(hunks(path.read_text(errors='replace')), 1):
        body = '\n'.join(strip_literals(l) for l in hunk)
        for m in STMT.finditer(body):
            depth, i = 0, m.start()
            while i < len(body):
                c = body[i]
                if c == '(':
                    depth += 1
                elif c == ')':
                    depth -= 1
                elif c == ';':
                    break
                i += 1
            if i < len(body) and depth != 0:  # a statement cut off by the hunk end is not judged
                line = body[:m.start()].count('\n')
                errors.append(f'{path}: hunk {n} post-image line {line + 1}: {m.group(1)} statement ends with paren depth {depth}')
    return errors

def main(argv):
    files = [pathlib.Path(a) for a in argv] or sorted(pathlib.Path('firmware/patches').glob('**/*.patch'))
    errors = [e for f in files for e in check(f)]
    for e in errors:
        print(e)
    print(f'patch-debug-parens: {len(files)} files, {len(errors)} errors')
    return 1 if errors else 0

if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
