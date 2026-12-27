# SPDX-License-Identifier: MIT
"""Offline MLX discovery. Upstream collectors own expansion, selection and assertions."""
import json
import os
from pathlib import Path
import random
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

from measure import digest, isolate, verdict, operation, snapshot

HERE = Path(__file__).resolve().parent
PYTHON = ('pytest', 'unittest')


def provenance(plan):
    import hashlib
    path = Path(plan['path']).resolve()
    files = {}
    roots = [path, *(Path(p).resolve() for p in plan.get('fixtures', []))]
    for i, root in enumerate(roots):
        if not root.exists():
            raise FileNotFoundError(root.name)
        for f in sorted(root.rglob('*')) if root.is_dir() else [root]:
            name = f.relative_to(root).as_posix() if root.is_dir() else f.name
            if {'.git', '__pycache__', '.pytest_cache'} & set(Path(name).parts) or not f.is_file():
                continue
            sha = hashlib.sha256()
            with f.open('rb') as stream:
                for block in iter(lambda: stream.read(1024*1024), b''):
                    sha.update(block)
            files[f'{i}/{name}' if i else name] = sha.hexdigest()
    return dict(collector=plan['collector'], revision=plan['revision'], seed=plan['seed'],
                fixtures=files, sha256=digest(json.dumps(files, sort_keys=True).encode()))


def select(backend, seed):
    random.seed(seed)
    if backend == 'host':
        return
    import mlx.core as mx
    mx.set_default_device(mx.gpu if backend == 'gpu' else mx.cpu)
    mx.random.seed(seed)
    if 'numpy' in sys.modules:
        sys.modules['numpy'].random.seed(seed)


def assertion_error(message):
    if any(s in message.lower() for s in ('pipeline state', 'compilation failed',
                                          'compile error', 'failed to compile', 'metallib')):
        return 'compile'
    return 'mismatch'


class PytestNodes:
    def __init__(self, target, backend, seed):
        self.target, self.backend, self.seed = target, backend, seed
        self.cases, self.exclusions, self.errors = [], [], []
        self.status = 'uncollected'
        self.reasons = []
        self.ran = []
        self.before = None

    def pytest_collectreport(self, report):
        if report.failed or report.skipped:
            (self.errors if report.failed else self.exclusions).append(
                dict(id=report.nodeid, reason=str(report.longrepr)))

    def pytest_deselected(self, items):
        self.exclusions.extend(dict(id=i.nodeid, reason='deselected') for i in items)

    def pytest_collection_finish(self, session):
        for item in session.items:
            spec = getattr(item, 'callspec', None)
            self.cases.append(dict(id=item.nodeid, params={k: repr(v) for k, v in
                                   getattr(spec, 'params', {}).items()},
                                   fixture_names=list(getattr(item, 'fixturenames', [])),
                                   marks=[m.name for m in item.iter_markers()]))

    def pytest_runtest_setup(self, item):
        select(self.backend, self.seed)
        if self.backend != 'host':
            self.before = snapshot()

    def pytest_runtest_logreport(self, report):
        if report.when == 'call':
            self.ran.append(report.nodeid)
        if report.skipped or hasattr(report, 'wasxfail'):
            self.status = 'skip'
            self.reasons.append(str(report.longrepr))
        elif report.failed:
            self.status = assertion_error(str(report.longrepr))
            self.errors.append(dict(id=report.nodeid, reason=str(report.longrepr)))
        elif report.when == 'call':
            self.status = 'pass'


def python_nodes(plan, target, backend):
    select(backend, plan['seed'])
    sys.path.insert(0, os.getcwd())
    if plan['collector'] == 'pytest':
        import pytest
        plugin = PytestNodes(target, backend, plan['seed'])
        args = ['-p', 'no:cacheprovider', '-q', '--rootdir=.',
                *([target] if target else ['--collect-only', '.'])]
        rc = pytest.main(args, plugins=[plugin])
        if not target:
            return dict(cases=plugin.cases, exclusions=plugin.exclusions, errors=plugin.errors)
        status = plugin.status
        if status == 'pass' and (rc or plugin.ran != [target]):
            status = 'uncollected'
        return operation(dict(status=status, errors=plugin.errors, reasons=plugin.reasons),backend,plugin.before)

    loader = unittest.TestLoader()
    def flat(suite):
        for item in suite:
            if isinstance(item, unittest.TestSuite):
                yield from flat(item)
            else:
                yield item
    tests = list(flat(loader.discover('.')))
    if not target:
        return dict(cases=[dict(id=t.id(), params={'method': t._testMethodName},
                                fixture_names=[type(t).__qualname__])
                           for t in tests if not isinstance(t, unittest.loader._FailedTest)],
                    errors=loader.errors, exclusions=[])
    chosen = [t for t in tests if t.id() == target]
    if len(chosen) != 1 or loader.errors:
        return dict(status='uncollected', errors=loader.errors)
    result = unittest.TestResult()
    select(backend, plan['seed'])
    before = snapshot() if backend!='host' else None
    unittest.TestSuite(chosen).run(result)
    errors = [msg for _, msg in result.errors + result.failures]
    if not result.wasSuccessful():
        status = assertion_error(' '.join(errors))
    elif result.skipped or result.expectedFailures:
        status = 'skip'
    else:
        status = 'pass' if result.testsRun == 1 else 'uncollected'
    return operation(dict(status=status, errors=errors, reasons=[s for _, s in result.skipped]),
                     backend,before)


def python_child(plan, target, backend):
    with tempfile.TemporaryDirectory(dir=HERE) as folder:
        result = Path(folder)/'result.json'
        args = [sys.executable, '-B', str(Path(__file__).resolve()), str(result),
                json.dumps(plan), target or '', backend]
        run, _, _ = isolate(args, backend, plan.get('timeout'), cwd=plan['path'],
                            env=dict(os.environ, PYTHONHASHSEED=str(plan['seed'])))
        if 'status' not in run:
            run.update(json.loads(result.read_text()) if result.exists() and not run['returncode']
                       else dict(status='crash'))
        return verdict(run)


def native_cases(kind, text):
    doc = ET.fromstring(text)
    rows = []
    for node in doc.iter('TestCase'):
        params = dict(node.attrib)
        if kind == 'catch2':
            params.update({child.tag: child.text for child in node if child.text})
        name = params.pop('name', None) or params.pop('Name')
        location = node.find('SourceInfo')
        if location is not None:
            params['location'] = {k.tag:k.text for k in location}
        rows.append(dict(id=name, params=params, fixture_names=[params.get('testsuite', '')]))
    return rows


def native_result(doc, target, returncode):
    # Doctest reports filtered siblings with skipped="true". They did not run.
    tests=[n for n in doc.iter('TestCase') if n.get('skipped')!='true' or n.get('name')==target]
    if len(tests)!=1 or tests[0].get('name')!=target:
        return dict(status='uncollected')
    test=tests[0]
    if test.get('skipped')=='true' or test.find('.//Skip') is not None:
        return dict(status='skip',reason=' '.join(test.itertext()).strip() or 'native skip')
    if returncode or any(n.get('success')=='false' or n.get('test_case_success')=='false'
                         for n in test.iter()):
        error=' '.join(test.itertext()).strip()
        return dict(status=assertion_error(error),error=error)
    return dict(status='pass')


def native_child(plan, target, backend):
    kind, seed = plan['collector'], plan['seed']
    with tempfile.TemporaryDirectory(dir=HERE) as folder:
        xml = Path(folder)/'cases.xml'
        cmd = [str(Path(plan['path']).resolve())]
        if kind == 'doctest':
            cmd += ['--case-sensitive=true', '--reporters=xml', f'--out={xml}', f'--rand-seed={seed}']
            cmd += ['--test-case='+target.replace(',', '\\,')] if target else ['--list-test-cases', '--no-skip']
        elif kind == 'catch2':
            cmd += ['--reporter', 'xml', '--out', str(xml), '--rng-seed', str(seed)]
            cmd += ['"'+target.replace('\\', '\\\\').replace('"', '\\"').replace(',', '\\,')+'"'] if target else ['--list-tests', '*']
        else:
            raise ValueError('expected pytest, unittest, doctest or catch2')
        run, _, err = isolate(cmd, backend, plan.get('timeout'),
                              env=dict(os.environ, DIRECT_ML_BACKEND=backend, DIRECT_ML_SEED=str(seed)))
        if 'status' in run:
            return run
        if not xml.exists():
            return dict(run, status='crash')
        try:
            doc = ET.parse(xml).getroot()
        except ET.ParseError:
            return dict(run, status='crash')
        if not target:
            return dict(run, cases=native_cases(kind, xml.read_text()), exclusions=[], errors=[])
        run.update(native_result(doc,target,run['returncode']))
        if (run['status']=='pass' and backend!='host'
                and f'direct-ml selected {backend} {seed}\n'.encode() not in err):
            run['status']='backend_mismatch'
        return verdict(dict(run,report_sha256=digest(xml.read_bytes())))


def child(plan, target, backend):
    return (python_child if plan['collector'] in PYTHON else native_child)(plan, target, backend)


def collect(plan):
    try:
        meta = provenance(plan)
        data = child(plan, None, 'host')
        if 'cases' not in data:
            return dict(cases=[], missing=[data.get('error', data.get('status'))], errors=[data])
        seen = set()
        for row in data['cases']:
            if row['id'] in seen:
                data['errors'].append('ambiguous ID '+row['id'])
            seen.add(row['id'])
            row.update(meta, suite='upstream', framework='mlx')
        data['missing'] = [] if seen else ['no IDs collected']
        return data
    except (OSError, ValueError) as e:
        return dict(cases=[], missing=[str(e)])


def execute(plan, row, backend):
    try:
        meta = provenance(plan)
    except OSError as e:
        return dict(status='missing', error=str(e))
    if any(row.get(k) != v for k, v in meta.items()):
        return dict(status='stale')
    return child(plan, row['id'], backend)


if __name__ == '__main__':
    destination, raw, target, backend = sys.argv[1:]
    try:
        result = python_nodes(json.loads(raw), target, backend)
    except ImportError as exc:
        result = dict(status='missing', error=str(exc))
    Path(destination).write_text(json.dumps(result))
