#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Import a direct-metal conformance run. No transport or Metal dependency."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

if __package__:
    from .index import INDEX, LIVE, OFFLINE, PIN, check_list
    from .host.offline import outcomes
else:
    from index import INDEX, LIVE, OFFLINE, PIN, check_list
    from host.offline import outcomes

# Standard conformance result plus the exact distinction the comparison loses.
STATUS = {
    'ok': ('pass', 'success'),
    'unsupported': ('skip', 'expected-unsupported'),
    'unexpected-refusal': ('fail', 'unexpected-refusal'),
    'fail': ('fail', 'fail'),
    'crash': ('crash', 'crash'),
    'timeout': ('timeout', 'timeout'),
    'skip': ('skip', 'skip'),
    'unavailable': ('fail', 'unavailable'),
}
GOOD = {'success', 'expected-unsupported'}


def bind_run(state, bin_root, target, program_sha256):
    """Keep an interrupted run bound to the same workload and integration pair."""
    path = Path(bin_root).resolve().parent / 'pair.json'
    supplied = read_json(path) if path.exists() else {}
    pair = {k: supplied.get(k) for k in ('D', 'K')}
    identity = dict(pair=pair, index_sha256=PIN, target=target, program_sha256=program_sha256, suite='direct-metal')
    if state.meta and any(state.meta.get(k) != v for k, v in identity.items()):
        raise ValueError('stale run identity, use a fresh run directory')
    if state.done:
        if not state.meta:
            raise ValueError('results without a run identity')
        rows, summary = assemble(state.dir)
        # Unrun cases can resume after an interruption. Never run past an
        # observed failure, stale attribution or incomplete shard evidence.
        if any(r['disposition'] not in GOOD | {'unrun', 'offline-pass'} or r.get('gpu_events') for r in rows):
            raise ValueError('prior failure in run directory')
        if any(error != state.meta.get('stop_reason') for error in summary['errors']):
            raise ValueError('prior evidence incomplete: ' + str(summary['errors']))
    state.meta.update(identity)


def validate_listing(directory, names):
    check_list((directory / 'list/list.out').read_text())
    if names != list(LIVE):
        raise ValueError('stale ordinary case list')


def select(state, names, selected):
    validate_listing(state.dir, names)
    if not selected or set(selected) - LIVE.keys():
        raise ValueError('no matching ordinary case or unsafe selection')
    wanted = state.done.keys() | set(selected)
    state.meta['ordinary_ids'] = [name for name in LIVE if name in wanted]


def shard_result(name, raw, meta):
    """Judge exactly one outer process. Never infer success from exit status alone."""
    case = LIVE[name]

    def result(code, detail, ms=0, support="unqueried"):
        status, disposition = STATUS[code]
        return dict(status=status, disposition=disposition, support=support, ms=ms, detail=detail,
                    owner=case.owner, seconds=case.seconds)

    rc = meta.get('rc')
    if meta.get('wd', 'none') != 'none':
        return result('timeout', 'outer watchdog: ' + meta['wd'])
    if rc is not None and rc >= 128:
        return result('crash', f'outer process exit {rc}')
    lines = [line for line in raw.decode('utf-8', 'replace').split('\n')
             if line.startswith(('@@CASE ', '@@RESULT '))]
    if len(lines) != 2 or lines[0] != '@@CASE ' + name:
        return result('unavailable', 'missing, duplicate or mismatched case record')
    head, _, quoted = lines[1].partition(' msg=')
    words = head.split()
    if words[:2] != ['@@RESULT', name]:
        return result('unavailable', 'wrong result ID')
    try:
        fields = {}
        for word in words[2:]:
            key, _, value = word.partition('=')
            if key in fields and key in ('status', 'seconds', 'ms', 'support'):
                raise ValueError('duplicate ' + key)
            fields[key] = value
        code, ms, seconds = fields['status'], int(fields['ms']), int(fields['seconds'])
        detail = json.loads(quoted)
        support = fields.get('support', 'unqueried')
        if code == 'unsupported' and support not in ('no', 'probe'):
            code = 'unexpected-refusal'
        if code not in STATUS or seconds != case.seconds or ms < 0 or not isinstance(detail, str):
            raise ValueError('unknown outcome, wrong limit or invalid measurement')
        if (code == 'ok' and detail) or (code == 'unsupported' and not detail.strip()):
            raise ValueError('contradictory success or unsupported result')
        if code in ('ok', 'unsupported') and (rc != 0 or meta.get('padside_rc', 0) != 0):
            raise ValueError(f'incomplete outer process (rc={rc})')
    except (KeyError, ValueError) as exc:
        return result('unavailable', str(exc))
    return result(code, detail, ms, support)


def stop_reason(record):
    if record['disposition'] not in GOOD:
        return record['disposition']
    if record.get('gpu_events'):
        return 'GPU counter event'
    return ''


def read_json(path):
    return json.loads(path.read_text())


def imported(directory, record):
    """Verify against the full shard, including the result the parent actually wrote."""
    name = record['actual']
    shard = record['shard']
    if not re.fullmatch(r's[0-9]+', shard) or record['case'] != name:
        raise ValueError('stale case or shard')
    base = directory / 'shards' / shard
    meta = read_json(base / 'meta.json')
    if meta['shard'] != shard or meta['cases'] != 1:
        raise ValueError('shard identity or size differs')
    raw = base / (shard + '.out')
    actual = shard_result(name, raw.read_bytes() if raw.exists() else b'', meta)
    actual['gpu_events'] = meta['gpu_events']
    if any(record.get(k) != v for k, v in actual.items()):
        raise ValueError('result, owner or evidence differs from shard')
    return dict(actual, shard=shard)


def assemble(directory):
    errors = []
    records = {}
    run = {}
    selected = []
    pair = {}
    try:
        metadata = read_json(directory / 'run.json')
        if not isinstance(metadata, dict):
            raise ValueError('invalid run metadata')
        run = metadata
        if run['suite'] != 'direct-metal' or run['index_sha256'] != PIN:
            raise ValueError('wrong suite or ownership index')
        if not isinstance(run.get('pair'), dict) or not isinstance(run.get('ordinary_ids'), list):
            raise ValueError('missing pair or selection')
        pair = run['pair']
        for key in ('D', 'K'):
            if not pair.get(key):
                errors.append('missing paired revision ' + key)
        selected = run['ordinary_ids']
        if not selected or not all(isinstance(name, str) for name in selected) or len(set(selected)) != len(selected) or set(selected) - LIVE.keys():
            raise ValueError('empty, duplicate or nonordinary selection')
        validate_listing(directory, (directory / 'list-actual.txt').read_text().splitlines())
        with (directory / 'results.jsonl').open() as stream:
            for number, line in enumerate(stream, 1):
                try:
                    rec = json.loads(line)
                    name = rec['actual']
                    if name not in LIVE or name not in selected:
                        raise ValueError(f'unscheduled or offline result {name}')
                    if name in records:
                        records[name] = dict(disposition='unavailable', detail='duplicate result')
                        raise ValueError(f'duplicate {name}')
                    try:
                        records[name] = imported(directory, rec)
                    except (OSError, ValueError, KeyError, TypeError) as exc:
                        records[name] = dict(disposition='unavailable', detail=str(exc))
                        raise ValueError(f'{name}: {exc}') from exc
                except (ValueError, KeyError, TypeError) as exc:
                    errors.append(f'result line {number}: {exc}')
    except (OSError, ValueError, KeyError, TypeError) as exc:
        errors.append(str(exc))
    if run.get('stop_reason'):
        errors.append(run['stop_reason'])
    if (directory / 'GUI-DOWN').exists():
        errors.append('GUI-DOWN')
    fixtures = {name: dict(disposition=verdict, detail=detail) for name, verdict, detail in outcomes()}
    if list(fixtures) != list(OFFLINE):
        errors.append('offline fixture coverage differs')
    rows, failures = [], []
    for case in INDEX:
        data = (fixtures if case.offline else records).get(case.name, {})
        row = dict(case=case.name, owner=case.owner, triage=case.triage, source=case.source,
                   seconds=case.seconds, execution='offline' if case.offline else 'ordinary',
                   disposition='unrun', detail='not selected')
        row.update(data)
        if case.name in selected and not data:
            row['detail'] = 'no result'
        if case.offline or case.name in selected:
            reason = '' if row['disposition'] == 'offline-pass' else stop_reason(row)
            if reason:
                failures.append(dict(case=case.name, owner=case.owner, reason=reason, detail=row['detail']))
        rows.append(row)
    summary = dict(pair={k: pair.get(k) for k in ('D', 'K')}, run_id=run.get('run_id'),
                   program_sha256=run.get('program_sha256'), index_sha256=PIN, workload='direct-metal',
                   ordinary=len(LIVE), selected=len(selected), offline=len(OFFLINE),
                   distribution=dict(Counter(row['disposition'] for row in rows)),
                   errors=errors, failures=failures)
    return rows, summary


def write(directory):
    rows, summary = assemble(directory)
    (directory / 'ledger.jsonl').write_text(''.join(json.dumps(r, sort_keys=True) + '\n' for r in rows))
    (directory / 'ledger.json').write_text(json.dumps(summary, sort_keys=True, indent=2) + '\n')
    print(json.dumps(summary['distribution'], sort_keys=True))
    for error in summary['errors']:
        print(error)
    for failure in summary['failures']:
        print(f"{failure['owner']} {failure['case']} {failure['reason']}")
    return int(bool(summary['errors'] or summary['failures']))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run_dir', type=Path)
    raise SystemExit(write(parser.parse_args().run_dir))
