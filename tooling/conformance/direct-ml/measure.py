# SPDX-License-Identifier: MIT
"""Observe completed Piano jobs. Never read a device on the host path."""
import hashlib
import os
import re
import subprocess
import time


def digest(data):
    return hashlib.sha256(data).hexdigest()


def ledger(text):
    rows = {}
    lines = text.strip().splitlines()
    if not lines or not lines[0].startswith('piano_gpu_frames ') or not lines[-1].startswith('end '):
        raise ValueError('incomplete piano_gpu_frames')
    def fields(line):
        return {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line.split(' name=')[0])}
    count=0
    for line in lines:
        if line.startswith('p '):
            count+=1
            if ' role=app ' not in line:
                continue
            row = fields(line)
            rows[(row['pid'], row['row'])] = row['jobs']
    if fields(lines[-1])['rows'] != count:
        raise ValueError('incomplete process rows')
    header = fields(lines[0])
    return rows, {k: header[k] for k in ('lost', 'skipped', 'rows_full')}


def refusals(text):
    # NativeAdrenoMapLines.h also prints live/closed residency on this endpoint.
    return sorted(set(re.findall(r'^refusal n=(\d+)', text, re.MULTILINE)))


def snapshot():
    def read(name):
        return subprocess.check_output(['/usr/sbin/sysctl', '-n', 'machdep.piano_gpu_'+name],
                                       text=True, stderr=subprocess.DEVNULL).rstrip('\0\n')
    rows, health = ledger(read('frames'))
    recovery = dict(re.findall(r'(\w+) (\d+)', read('recovery')))
    for key in ('recoveries', 'jobs_failed', 'watchdog', 'failures'):
        health[key] = int(recovery[key])
    health['refusals'] = refusals(read('refusals'))
    return rows, health


def attribute(before, after, pid, backend):
    previous, start = before
    rows, stop = after
    changed = [k for k in start if start[k] != stop[k]]
    deltas = {serial: n-previous.get((p, serial), 0)
              for (p, serial), n in rows.items() if p == pid}
    jobs = sum(deltas.values())
    evidence = dict(pid=pid, jobs=jobs, rows=deltas, changed=changed, before=start, after=stop)
    if changed or any(n < 0 for n in deltas.values()):
        return 'disrupted', evidence
    if (backend == 'gpu') != (jobs > 0):
        return 'backend_mismatch', evidence
    return 'pass', evidence


def operation(result, backend, before):
    """Exclude framework initialization, discovery and model loading from backend proof."""
    if before is not None:
        status, evidence = attribute(before, snapshot(), os.getpid(), backend)
        result['operation']=evidence
        if status=='disrupted' or (status!='pass' and result['status']=='pass'):
            result['status']=status
    return result


def isolate(cmd, backend, timeout=None, **kwargs):
    """One exact child, no retries. Timeout, if supplied, is the operator's workload budget."""
    timed_out = False
    try:
        if backend != 'host':
            before = snapshot()
        start = time.monotonic_ns()
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **kwargs) as p:
            try:
                out, err = p.communicate(timeout=timeout)
            except subprocess.TimeoutExpired:
                p.kill()
                out, err = p.communicate()
                timed_out = True
        result = dict(pid=p.pid, backend=backend, elapsed_ns=time.monotonic_ns()-start,
                      returncode=p.returncode, stderr_sha256=digest(err))
        if backend != 'host':
            status, evidence = attribute(before, snapshot(), p.pid, backend)
            result.update(evidence=evidence, observation=status)
        if timed_out or p.returncode < 0:
            result['status'] = 'hang' if timed_out else 'crash'
        return result, out, err
    except (OSError, KeyError, ValueError, subprocess.CalledProcessError) as e:
        return dict(status='missing', backend=backend, error=str(e)), b'', b''


def verdict(result):
    if result.get('observation') == 'disrupted':
        result['status'] = 'disrupted'
    elif result.get('status') == 'pass' and result.get('observation') == 'backend_mismatch':
        result['status'] = 'backend_mismatch'
    return result
