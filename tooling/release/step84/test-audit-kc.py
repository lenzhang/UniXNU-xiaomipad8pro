#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for audit-kc.py's feature-set table rows.

A feature set that ended rc != 0, or whose log is missing, must be a FAIL row (and so make the audit exit
non-zero); a passing set is a PASS row with its check count."""
import importlib.util
import tempfile
from pathlib import Path

AUDIT = Path(__file__).resolve().parent / 'audit-kc.py'


def load():
    spec = importlib.util.spec_from_file_location('audit_kc', AUDIT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    audit = load()
    with tempfile.TemporaryDirectory(prefix='test-audit-kc-') as td:
        features_dir = Path(td) / 'features'
        features_dir.mkdir()
        (features_dir / 'passing.log').write_text(
            'kc-k27-native.bin: 42 fileset feature checks passed\nrc=0\n')
        (features_dir / 'failing.log').write_text(
            'kc-k27-native.bin: row absent from __TEXT_EXEC,__text\nrc=1\n')
        (features_dir / 'stale.log').write_text(
            'kc-k27-native.bin: 7 fileset feature checks passed\nrc=1\n')
        rc = {'features/passing': 0, 'features/failing': 1, 'features/stale': 1}
        features, rows = audit.feature_rows(
            features_dir, rc, names=('passing', 'failing', 'missing', 'stale'))
        by_name = {row[0]: row for row in rows}
        assert set(features) == {'passing', 'failing', 'missing', 'stale'}, features
        assert set(by_name) == {f'feature set {n} passed' for n in features}, by_name

        assert features['passing'] == {'passed': 42, 'rc': 0, 'log': 'present', 'result': 'PASS'}, features['passing']
        assert by_name['feature set passing passed'][1] is True, by_name
        assert features['failing'] == {'passed': 0, 'rc': 1, 'log': 'present', 'result': 'FAIL'}, features['failing']
        assert by_name['feature set failing passed'][1] is False, by_name
        assert features['missing'] == {'passed': 0, 'rc': None, 'log': 'missing', 'result': 'FAIL'}, features['missing']
        assert by_name['feature set missing passed'][1] is False, by_name
        assert features['stale'] == {'passed': 7, 'rc': 1, 'log': 'present', 'result': 'FAIL'}, features['stale']
        assert by_name['feature set stale passed'][1] is False, by_name
        assert '"rc": 1' in by_name['feature set failing passed'][2]
        assert 'missing' in by_name['feature set missing passed'][2]
    print('test-audit-kc: 4 feature-set rows (passing, failing, missing, stale rc) OK')


if __name__ == '__main__':
    main()
