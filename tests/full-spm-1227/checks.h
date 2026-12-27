/* SPDX-License-Identifier: GPL-2.0-or-later */
static unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; \
    fprintf(stderr, "%d failed %s\n", __LINE__, #expr); } } while (0)
static int result(const char *suite)
{
    printf("%s %u checks, %u failures\n", suite, checks, failures);
    return failures != 0;
}
