// SPDX-License-Identifier: GPL-2.0-or-later
#include "GopSwapAccounting.h"
#include <cassert>
#include <cstdio>

int main()
{
    using namespace gopaccount;
    Queue q;
    int a = 0, b = 0, c = 0, first = 0, second = 0;
    q.aborted(&a, 0, &first);  // never verified
    q.clear(&b);              // synthetic clear-up request
    assert(!q.family.total());
    q.verify(&a);
    q.verify(&b);
    q.verify(&c);
    assert(q.cancels.observe(&first, [&] {
        q.aborted(&a, 8, &first);
        q.aborted(&b, 8, &second);
        return q.cancels.observe(&second, [&] {
            assert(q.cancels.owns(&first) && !q.cancels.owns(&second));
            return -7;
        });
    }) == -7);
    assert(q.cancels.requests() == 2 && q.cancels.overlap() == 1);
    assert(q.family.cancel == 1 && q.family.abort == 1 && q.pending() == 1);
    q.aborted(&c, 6, &first);
    q.aborted(&c, 8, &first);
    q.verify(&a);
    q.aborted(&a, 0, &first);
    assert(q.family.expiry == 1 && q.family.reject == 1);
    q.verify(&b);
    q.cancels.observe(&first, [] { return 0; }); // mark only
    assert(q.pending() == 1 && !q.cancels.owns(&first));
    q.path = Path::marked;
    q.aborted(&b, 8, &first);
    q.verify(&b);
    q.path = Path::obsolete;
    q.aborted(&b, 8, &first);
    q.verify(&a);
    q.path = Path::noop;
    q.drop(&a);
    q.clear(&a); // nested bool completion
    q.verify(&a);
    q.path = Path::dummy;
    q.drop(&a);
    q.path = Path::ordinary;
    q.verify(&a);
    q.drop(&a);
    q.verify(&a);
    q.clear(&a);
    q.verify(&c);
    q.local(&c);
    q.drop(&c);
    assert(q.family.marked == 1 && q.family.obsolete == 1);
    assert(q.family.noop == 1 && q.family.dummy == 1 && q.family.other == 1 && q.family.clear == 1);
    assert(q.family.total() == 10 && q.driver == 1 && !q.pending() && !q.untracked);
    Queue reused;
    reused.verify(&a);
    reused.verify(&a);
    reused.local(&a);
    reused.clear(&a);
    assert(reused.untracked == 1 && reused.driver == 1 && !reused.family.total() && !reused.pending());
    int burst[100]{};
    for (int &r : burst) q.verify(&r);
    assert(q.pending() + q.untracked == 100 && q.untracked);
    for (int &r : burst) q.local(&r);
    assert(q.driver + q.untracked == 101 && !q.pending());
    std::puts("queue: 11 terminal requests + 100-request diagnostic overflow reconciled");
}
