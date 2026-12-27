#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Audit host test Git commands, including fixtures outside standalone test discovery.

Recognize literal Git commands and shared argv prefixes. Require an explicit
environment for each Python launch, or a Bash prefix unset before the command.
"""
import ast
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
TEST = re.compile(r'test|fixture|rehearse|host-repro-check|-host[.]|/suites\.sh$|/k27_xnu_input\.py$|/check-policy-header\.py$', re.I)
SHELL_GIT = re.compile(r'''(?:^|[;&|(]|\b(?:if|then|do|command|exec|env)\s+|!\s+)\s*(?:\w+=\S+\s+)*['"]?(?:/\S*/)?git['"]?\s''')


def strips_git(condition, key):
    if isinstance(condition, ast.BoolOp) and isinstance(condition.op, ast.And):
        return any(strips_git(term, key) for term in condition.values)
    if not isinstance(condition, ast.UnaryOp) or not isinstance(condition.op, ast.Not):
        return False
    test = condition.operand
    if not isinstance(test, ast.Call) or not test.args or ast.unparse(test.func) != key + '.startswith':
        return False
    arg = test.args[0]
    prefixes = arg.elts if isinstance(arg, ast.Tuple) else [arg]
    return any(isinstance(p, ast.Constant) and p.value == 'GIT_' for p in prefixes)


def clean(value, fresh):
    if isinstance(value, ast.DictComp):
        return any(strips_git(test, ast.unparse(value.key)) for loop in value.generators for test in loop.ifs)
    if isinstance(value, ast.Dict):
        return all(isinstance(k, ast.Constant) for k in value.keys)  # no **os.environ
    if isinstance(value, ast.Call) and isinstance(value.func, ast.Name):
        if value.func.id == 'dict':
            return all(k.arg for k in value.keywords) and all(clean(a, fresh) for a in value.args)
        return value.func.id in fresh
    return False


def git_command(node, prefixes):
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
        return git_command(node.left, prefixes)
    if isinstance(node, (ast.List, ast.Tuple)) and node.elts:
        first = node.elts[0]
        if isinstance(first, ast.Starred):
            return git_command(first.value, prefixes)
        return isinstance(first, ast.Constant) and str(first.value).split('/')[-1] == 'git'
    if isinstance(node, ast.Name):
        return node.id in prefixes
    if isinstance(node, ast.JoinedStr) and node.values:
        node = node.values[0]
    return isinstance(node, ast.Constant) and isinstance(node.value, str) and SHELL_GIT.match(node.value)


def python_calls(source):
    nodes = list(ast.walk(ast.parse(source)))
    fresh = {n.name for n in nodes if isinstance(n, ast.FunctionDef)
             and isinstance(n.body[-1], ast.Return) and clean(n.body[-1].value, set())}
    prefixes, environments = set(), {}
    forwarders = {n.name: n for n in nodes if isinstance(n, ast.FunctionDef) and n.args.vararg}

    # A fixture can assign self.env and pass it to Git as fixture.env.
    def binding(name):
        return '.' + name.attr if isinstance(name, ast.Attribute) else ast.unparse(name)

    for node in nodes:
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if git_command(node.value, prefixes):
                    prefixes.add(ast.unparse(target))
                if isinstance(target, (ast.Name, ast.Attribute)):
                    environments.setdefault(binding(target), []).append((node.lineno, node.value))
    for node in nodes:
        if not isinstance(node, ast.Call):
            continue
        command = node.args[0] if node.args else next((kw.value for kw in node.keywords if kw.arg == 'args'), None)
        call = node
        if isinstance(command, ast.Constant) and command.value == 'git' and isinstance(node.func, ast.Name):
            # A fixture forwarding *args to subprocess.run (e.g. test-release-contracts).
            if fn := forwarders.get(node.func.id):
                call = next((c for c in ast.walk(fn) if isinstance(c, ast.Call) and c.args
                             and getattr(c.args[0], 'id', None) == fn.args.vararg.arg), node)
        elif not git_command(command, prefixes):
            continue
        elif isinstance(command, (ast.Constant, ast.JoinedStr)) and isinstance(node.func, ast.Attribute):
            if not ast.unparse(node.func).startswith(('subprocess.', 'os.')):
                continue
        env = next((kw.value for kw in call.keywords if kw.arg == 'env'), None)
        if isinstance(env, (ast.Name, ast.Attribute)):
            definitions = environments.get(binding(env), ())
            _, env = max(((line, value) for line, value in definitions if line < call.lineno), default=(0, None))
        yield node.lineno, clean(env, fresh)


def shell_calls(source):
    cleared = False
    for number, line in enumerate(source.splitlines(), 1):
        if line.strip() == 'unset "${!GIT_@}"':
            cleared = True
        if not line.lstrip().startswith('#') and SHELL_GIT.search(line):
            yield number, cleared


def main():
    names = subprocess.check_output(['git', '-C', ROOT, 'ls-files', '-z', '--cached', '--others',
                                     '--exclude-standard', '--', 'tooling', 'scripts/ci', 'package'], env=GIT_ENV)
    failed = False
    for name in sorted(os.fsdecode(names).split('\0')):
        if not TEST.search(name):
            continue
        path = ROOT / name
        if path.suffix not in ('.py', '.sh', '.bash', '') or path.is_symlink() or not path.is_file():
            continue
        source = path.read_text(errors='replace')
        if 'git' not in source:
            continue
        scan = python_calls if path.suffix == '.py' or 'python' in source.partition('\n')[0] else shell_calls
        calls = sorted(scan(source))
        if calls:
            bad = [str(line) for line, safe in calls if not safe]
            print(f'{name}: ' + ('inherited Git environment at ' + ', '.join(bad) if bad else 'OK'))
            failed |= bool(bad)
    return int(failed)


if __name__ == '__main__':
    sys.exit(main())
