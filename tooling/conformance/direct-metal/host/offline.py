# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/cases/{Faults,Metal4}.mm
"""Queue and feedback contracts only. Logical milliseconds, no Metal or wall clock."""
from dataclasses import dataclass, field


@dataclass
class Commit:
    client: str
    submitted: int
    signal: int = 0
    metal4: bool = False
    callbacks: list = field(default_factory=list)
    error: tuple | None = None
    feedback: list = field(default_factory=list)
    elapsed: int = 0


class Queue:
    """Deliver completion to the affected commit while another client has work pending."""

    def __init__(self):
        self.pending = []
        self.signals = {}
        self.words = {}

    def submit(self, client, now, **kwargs):
        job = Commit(client, now, **kwargs)
        job.callbacks.append('scheduled')
        self.pending.append(job)
        return job

    def write(self, job, now, pages, stores, *, drop=False):
        # The same page number in another client must never resolve here.
        for page, value in stores:
            key = job.client, page
            if key in pages:
                pages[key] = value
            elif not drop:
                self.retire(job, now, cause='unmapped')
                return
        self.retire(job, now)

    def retire(self, job, now, *, cause=None, fill=None):
        self.pending.remove(job)
        job.elapsed = now - job.submitted
        if cause:
            domain = 'MTL4CommandQueueErrorDomain' if job.metal4 else 'MTLCommandBufferErrorDomain'
            job.error = domain, cause
        elif fill is not None:
            self.words[job.client] = fill
        if job.signal:
            self.signals[job.client] = job.signal, now
        job.callbacks.append('error' if job.error else 'completed')
        if job.metal4:
            job.feedback.append((now, job.error))


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def works(queue, client, now):
    job = queue.submit(client, now)
    queue.retire(job, now, fill=int.from_bytes(b'\x42' * 4, 'little'))
    require(job.callbacks[-1] == 'completed' and queue.words.get(client) == 0x42424242, 'subsequent fill failed')
    return job


def check_endless(job, signal):
    require(job.callbacks == ['scheduled', 'error'], 'wrong handler order or status')
    require(job.error and job.error[0] == 'MTLCommandBufferErrorDomain', 'missing command buffer error')
    require(0 <= job.elapsed < 20000, 'late recovery')
    require(signal and signal[0] >= 9 and signal[1] <= job.submitted + job.elapsed + 2000, 'lost promised event')


def endless():
    queue = Queue()
    job = queue.submit('affected', 0, signal=9)
    # Boundary input from Faults.mm, strictly inside its 20 second bound.
    queue.retire(job, 20000 - 1, cause='timeout')
    check_endless(job, queue.signals.get(job.client))
    works(queue, 'new', job.elapsed)
    return 'scheduled, error, event 9, fresh fill 0x42424242'


def check_bystanders(job, peers):
    require(job.callbacks[-1] == 'error', 'hung command completed')
    require(peers and all(p.callbacks == ['scheduled', 'completed'] for p in peers), 'lost or failed bystander')
    require(max(p.elapsed for p in peers) < job.elapsed + 1000, 'bystander delayed by a second beyond recovery')


def bystanders():
    queue = Queue()
    before = works(queue, 'peer', 0)
    job = queue.submit('affected', 0)
    during = queue.submit('peer', 0)
    queue.retire(job, 20000 - 1, cause='timeout')
    queue.retire(during, job.elapsed, fill=queue.words['peer'] + 1)
    require(queue.words['peer'] == 0x42424243, 'peer write lost')
    check_bystanders(job, [before, during, works(queue, 'peer', 20000)])
    return 'peer completed before, across and after recovery'


def check_wild(job, untouched):
    require(job.callbacks[-1] == 'completed' or job.error, 'failure without error')
    require(untouched, 'unmapped write escaped its client')


def wild():
    # Both permitted policies for an unmapped destination. No real address.
    for drop in (False, True):
        queue = Queue()
        # Faults.mm has 64 lanes, one word every 1024 uints.
        pages = {('peer', page): 0x42424242 for page in range(64)}
        stores = [(page, page) for page in range(64)]
        before = pages.copy()
        job = queue.submit('unmapped', 0)
        queue.write(job, 0, pages, stores, drop=drop)
        check_wild(job, pages == before)
        require(bool(job.error) != drop, 'unmapped policy was not exercised')
        queue.write(queue.submit('peer', 0), 0, pages, stores)
        require(all(pages['peer', page] == page for page in range(64)), 'mapped write failed')
        works(queue, 'new', 0)
    return 'error and dropped-write paths preserve peer data and subsequent work'


def check_feedback(job, following, word):
    require(len(job.feedback) == 1, 'missing or duplicate feedback')
    when, error = job.feedback[0]
    require(when - job.submitted < 30000, 'late Metal 4 feedback')
    require(error == ('MTL4CommandQueueErrorDomain', 'timeout'), 'wrong Metal 4 error')
    require(len(following.feedback) == 1 and following.feedback[0][1] is None and word == 7, 'next commit failed')


def feedback():
    queue = Queue()
    job = queue.submit('compute', 0, metal4=True)
    queue.retire(job, 30000 - 1, cause='timeout')
    following = queue.submit('compute', job.elapsed, metal4=True)
    queue.retire(following, job.elapsed, fill=7)
    check_feedback(job, following, queue.words.get('compute'))
    return 'one Metal 4 timeout, next commit returned 7'


CONTRACTS = {
    'fault.endless-kernel': endless,
    'fault.bystanders-live-on': bystanders,
    'fault.wild-pointer': wild,
    'fault.metal4-feedback': feedback,
}


def outcomes():
    for name, fixture in CONTRACTS.items():
        try:
            detail = fixture()
        except (ValueError, KeyError, IndexError) as error:
            yield name, 'offline-fail', str(error)
        else:
            yield name, 'offline-pass', detail
