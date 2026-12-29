// SPDX-License-Identifier: BSD-2-Clause-Patent
// How far an output of the graph library is from our CPU executor's (test tools and test builds only).
#ifndef PIANO_ANECOMPARE_H
#define PIANO_ANECOMPARE_H
#include <math.h>
#include <stddef.h>

typedef struct { double top, diff, cosine; } AGDistance;      // the largest magnitude of ours, the largest difference
#define kAGCosine 0.995                                       // the acceptance used on the tablet

static inline AGDistance ag_distance(const float *ours, const float *theirs, size_t n)
{
    double top = 0, diff = 0, dot = 0, na = 0, nb = 0;
    for (size_t k = 0; k < n; k++) {
        const double a = ours[k], b = theirs[k];
        if (fabs(a) > top) top = fabs(a);
        if (!(fabs(a - b) <= diff)) diff = fabs(a - b);        // a NaN makes the difference NaN
        dot += a * b; na += a * a; nb += b * b;
    }
    return (AGDistance){top, diff, dot / (sqrt(na) * sqrt(nb) + 1e-30)};
}
#endif
