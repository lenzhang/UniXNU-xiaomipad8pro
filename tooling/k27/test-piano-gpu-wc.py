#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the reserved GPU WC policy from the actual XNU patch (k27 0077, and 0089 when present).

The kernel's WC table is inert on the unified memory line (IMPL-WP1 section 1: the probed window starts at the DDR base, so the
runs select nothing) and WP8 removes it with these patches. The kext-side reference it was cross-checked against (A830GpuTier.h
and PianoExtraRam.h) is deleted by IMPL-WP3 with the GPU tier; the driver half below is now the retired tier's classification as
a model inside this test (its rows: the same constants the test always pinned), so the kernel policy stays verified until then.
"""

import ctypes
import re
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / 'patches/k27/0077-k27-gpu-tier-normal-write-combining.patch'
HEADER = 'pmap_piano_gpu_wc.h'
WINDOW = 0x8C0000000
SLAB = 2 << 20
RUNS = (
    (0x880000000, 758 << 20, 1, 1),
    (0x8B0000000, 84 << 20, 1, 1),
    (0x8B5800000, 28 << 20, 1, 1),
)
MODEM = (0x89E00000, 274 << 20, 0, 3)
TAIL = (0x9EE00000, 70 << 20, 0, 2)
# k27 0089 (when present): the region0 GPU runs of an S3 FD (stage 3) get Normal WC too.
PATCH89 = next(iter(sorted(ROOT.glob('patches/k27/0089-*.patch'))), None)
POOL2 = (
    (0xA7000000, 6 << 20, 0, 1),        # fd-kernel, below the FD runtime slab
    (0xA7800000, 264 << 20, 0, 1),      # fd-kernel: FD rest + Kernel load area
    (0xC7400000, 192 << 20, 0, 1),      # dxe-gpu
    (0xD5200000, 16 << 20, 0, 1),       # dxe-tail
)
DXE_VIDEO = (0xBDA00000, 154 << 20, 0, 3)


def records(*runs):
    return b''.join(struct.pack('<QQII', *run) for run in runs).ljust(384, b'\0')


def test(lib, driver):
    match = lib.match
    match.argtypes = (ctypes.c_uint, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64, ctypes.c_uint64)
    match.restype = ctypes.c_int
    driver.match.argtypes = match.argtypes
    driver.match.restype = match.restype
    for parse in (lib.boot_mode, driver.boot_mode):
        parse.argtypes = (ctypes.c_char_p,)
        parse.restype = ctypes.c_uint
        for args, expected in (
            (None, 0), (b'piano-extra-ram=0 piano-video-extra-ram=0 piano-gpu-tier=0', 0),
            (b'piano-extra-ram=1 piano-video-extra-ram=1', 0), (b'piano-gpu-tier=0x1', 0), (b'piano-gpu-tier=01', 0),
            (b'piano-gpu-tier=1 piano-gpu-tier=', 0),
            (b'piano-gpu-tier=2\tpiano-gpu-tier=0', 0),
            (b'piano-gpu-tier=0\tpiano-gpu-tier=1', 1),
            (b'piano-gpu-tier=2 xpiano-gpu-tier=0', 2),
        ):
            assert parse(args) == expected, args
    payload = records(*RUNS, MODEM, TAIL)

    for mode in (0, 1, 2, 3):
        for base, size, _, _ in RUNS:
            for pa in (base, base + size - 1):
                assert match(mode, payload, len(payload), WINDOW, pa) == (mode in (1, 2))
                assert driver.match(mode, payload, len(payload), WINDOW, pa) == (mode in (1, 2))
            for pa in (base - 1, base + size):
                assert not match(mode, payload, len(payload), WINDOW, pa)
        for addr in (MODEM[0], TAIL[0], WINDOW, 0x3D00000):
            assert not match(mode, payload, len(payload), WINDOW, addr)

    base = RUNS[0][0]
    subset = records((base + SLAB, SLAB, 1, 1))
    assert match(1, subset, len(subset), WINDOW, base + SLAB)
    assert not match(1, subset, len(subset), WINDOW, base)
    for check in (match, driver.match):
        assert not check(1, payload, len(payload), base + RUNS[0][1], base)  # later runs overlap XNU
        assert check(1, subset, len(subset), base + 2 * SLAB, base + SLAB)
        assert not check(1, subset, len(subset), base + 2 * SLAB - 1, base + SLAB)

    for malformed in (
        None, b'', payload[:136], payload[:-1], payload + b'\0', records(),
        payload[:24], payload[:48],
        records((base, SLAB, 1, 2)), records((base, SLAB, 0, 1)),
        records(RUNS[0], RUNS[0]), records(RUNS[0], (base + SLAB, SLAB, 1, 1)),
        records(RUNS[0], (base + SLAB, SLAB, 0, 3)),
        records((base + SLAB, SLAB, 0, 3), RUNS[0]),
        records(RUNS[0], (base + RUNS[0][1], SLAB, 1, 1)),  # crosses into the first hole
        records(RUNS[0], (base + 4096, SLAB, 1, 1)), records(RUNS[0], (base, 0, 1, 1)),
        records(RUNS[0], (base + SLAB, 0, 0, 3)),
        records(RUNS[0], (0xffffffffffc00000, SLAB * 2, 1, 1)),
        records(RUNS[0], (0xffffffffffc00000, SLAB * 2, 0, 3)),
        records(RUNS[0], (0, 0, 0, 0), RUNS[1]),
        records(*((base + i * SLAB, SLAB, 1, 1) for i in range(9 if not PATCH89 else 17))),
    ):
        assert not match(1, malformed, len(malformed or b''), WINDOW, base), malformed
        assert not driver.match(1, malformed, len(malformed or b''), WINDOW, base), malformed
    if PATCH89:
        test89(match, driver)


def test89(match, driver):
    """0089: region0 GPU runs WC-typed as region1, in agreement with PianoA830's pool 2 at stage 3."""
    driver.match3.argtypes = driver.match.argtypes
    driver.match3.restype = driver.match.restype
    payload = records(*RUNS, MODEM, TAIL, *POOL2, DXE_VIDEO)
    for mode in (0, 1, 2):
        for base, size, _, _ in RUNS + POOL2:
            for pa in (base, base + size - 1):
                assert match(mode, payload, len(payload), WINDOW, pa) == (mode in (1, 2)), hex(pa)
                assert driver.match3(mode, payload, len(payload), WINDOW, pa) == (mode in (1, 2)), hex(pa)
            for pa in (base - 1, base + size):
                assert not match(mode, payload, len(payload), WINDOW, pa) or any(
                    b <= pa < b + z for b, z, _, _ in RUNS + POOL2), hex(pa)
        for pa in (DXE_VIDEO[0], MODEM[0], TAIL[0], 0xA7600000, 0xD4E00000, 0xD7F00000):
            assert not match(mode, payload, len(payload), WINDOW, pa), hex(pa)
            assert not driver.match3(mode, payload, len(payload), WINDOW, pa), hex(pa)
    # Stage 1 (the default): PianoA830 serves no region0 run; the kernel's WC typing of them is then unused.
    assert not driver.match(1, payload, len(payload), WINDOW, POOL2[0][0])
    # A region0 GPU record that does not fit drops region0 only, in both.
    for bad in ((MODEM[0], SLAB, 0, 1), (0xD4C00000, 4 << 20, 0, 1), (0xD7C00000, 4 << 20, 0, 1),
                (0xA7100000, SLAB, 0, 1), (POOL2[0][0], SLAB, 0, 3)):
        p = records(*RUNS, POOL2[0], POOL2[2], bad)
        for check in (match, driver.match3):
            assert check(1, p, len(p), WINDOW, RUNS[0][0]), bad
            assert not check(1, p, len(p), WINDOW, POOL2[2][0]), bad
    # A bad region1 record still turns everything off.
    p = records(*POOL2, (RUNS[0][0] + 4096, SLAB, 1, 1))
    for check in (match, driver.match3):
        assert not check(1, p, len(p), WINDOW, POOL2[0][0])
    # 16 GPU runs fit (3 region1 + 13 region0 slabs); the record limit is the property's.
    many = records(*RUNS, *((0xC7400000 + 2 * i * SLAB, SLAB, 0, 1) for i in range(13)))
    for check in (match, driver.match3):
        assert check(1, many, len(many), WINDOW, 0xC7400000 + 24 * SLAB) and check(1, many, len(many), WINDOW, RUNS[2][0])


def header89(header, scratch):
    """0077's header with 0089's hunks for it applied (patch(1) on a scratch copy)."""
    text = PATCH89.read_text()
    start = text.index(f'diff --git a/osfmk/arm/pmap/{HEADER} ')
    end = text.find('\ndiff --git ', start + 1)
    section = text[start:] if end < 0 else text[start:end + 1]
    tree = scratch / 'tree/osfmk/arm/pmap'
    tree.mkdir(parents=True)
    (tree / HEADER).write_text(header)
    subprocess.run(['patch', '-s', '-p1', '-d', str(scratch / 'tree')], input=section.encode(), check=True)
    pmap = text[:start] + (text[end + 1:] if end >= 0 else '')
    assert 'piano_gpu_wc_region0(piano_gpu_wc_runs, piano_gpu_wc_count)' in pmap
    return (tree / HEADER).read_text()


def main():
    text = PATCH.read_text()
    pmap, header = text.split(f'+++ b/osfmk/arm/pmap/{HEADER}\n')
    assert 'case VM_WIMG_WCOMB:\n-\t\tif (is_dram_addr(pa)) {\n' in pmap
    assert 'piano_gpu_wc_contains(piano_gpu_wc_runs, piano_gpu_wc_count, pa)' in pmap
    assert 'piano_gpu_wc_mode(PE_boot_args())' in pmap
    header = ''.join(line[1:] for line in header.splitlines(keepends=True) if line.startswith('+'))
    with tempfile.TemporaryDirectory(prefix='piano-gpu-wc-') as scratch:
        scratch = Path(scratch)
        if PATCH89:
            header = header89(header, scratch)
            # The retired tier's rows (PianoExtraRam.h kAllowed, the GPU rows: region1 first, then the stage-3 region0 runs;
            # the kernel's table holds {base, end, bank}), as the test's own fixture since the header is gone.
            region1 = [('0x880000000', '0x8af6fd000'), ('0x8b0000000', '0x8b5500000'), ('0x8b5700000', '0x8b7500000')]
            region0 = [('0xa7000000', '0xb8000000'), ('0xc7400000', '0xd4e00000'), ('0xd5200000', '0xd7e00000')]
            rows = re.findall(r'\{(0x\w+)ULL, (0x\w+)ULL, ([01])\}', header)
            assert [(a.lower(), b.lower()) for a, b, bank in rows if bank == '1'] == region1
            assert [(a.lower(), b.lower()) for a, b, bank in rows if bank == '0'] == region0
        else:
            bounds = re.findall(r'{(0x\w+)ULL, (0x\w+)ULL}', header)
            assert bounds == [(f'0x{b:X}', f'0x{e - b:X}') for b, e in
                              ((0x880000000, 0x8AF6FD000), (0x8B0000000, 0x8B5500000), (0x8B5700000, 0x8B7500000))]
        (scratch / HEADER).write_text(header)
        source = scratch / 'policy.c'
        source.write_text(f'''#include "{HEADER}"
unsigned boot_mode(const char *args) {{ return piano_gpu_wc_mode(args); }}
int match(unsigned mode, const uint8_t *property, size_t length, uint64_t window, uint64_t pa)
{{
    struct piano_gpu_wc_run runs[PIANO_GPU_WC_RUNS];
    unsigned count = piano_gpu_wc_load(mode, property, length, window, runs);
    return piano_gpu_wc_contains(runs, count, pa);
}}
''')
        library = scratch / 'policy.so'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fPIC', '-shared',
                        str(source), '-o', str(library)], check=True)
        driver_source = scratch / 'driver.cpp'
        # The retired tier's classification (A830GpuTier.h, deleted by IMPL-WP3) as a model: piano-gpu-tier's mode, then the
        # records the validator accepted for the GPU use (region1 at any stage; region0 only at stage 3, below the window).
        driver_source.write_text('''#include <stdint.h>
#include <stddef.h>
#include <string.h>
struct Run { uint64_t base, size; unsigned bank, use; };
static uint64_t rd64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = (v << 8) | p[i]; return v; }
extern "C" unsigned boot_mode(const char *args)
{
    static const char key[] = "piano-gpu-tier=";
    unsigned mode = 0;
    if (!args) return 0;
    for (const char *s = args; *s;) {
        while (*s == ' ' || *s == '\t') ++s;
        const char *end = s;
        while (*end && *end != ' ' && *end != '\t') ++end;
        const size_t len = size_t(end - s);
        if (len >= sizeof key - 1 && __builtin_memcmp(s, key, sizeof key - 1) == 0)
            mode = len == sizeof key && (s[sizeof key - 1] == '1' || s[sizeof key - 1] == '2') ? unsigned(s[sizeof key - 1] - '0') : 0u;
        s = end;
    }
    return mode;
}
/* A region0 GPU record the tier served: whole 2 MiB slabs, lying whole inside one of kAllowed's stage-3 GPU spans of region0. */
static bool region0Served(uint64_t base, uint64_t size)
{
    if (!size || ((base | size) & ((2ull << 20) - 1))) return false;
    static const struct { uint64_t base, end; } spans[] = {{0xA7000000ull, 0xB8000000ull}, {0xC7400000ull, 0xD4E00000ull},
                                                           {0xD5200000ull, 0xD7E00000ull}};
    for (const auto &s : spans) if (base >= s.base && base + size <= s.end) return true;
    return false;
}
static int matchStage(unsigned mode, const uint8_t *property, size_t length, uint64_t window, uint64_t pa, unsigned stage)
{
    if (mode != 1 && mode != 2) return 0;
    if (!property || length != 384) return 0;
    /* Pass 1: a region1 GPU record the validator refuses turns everything off, wherever it sits: at or past the window (or one
     * the window reaches), touching a never-use span (region1's three holes), or overlapping another record, whatever its use. */
    static const struct { uint64_t base, end; } never[] = {{0x8af6fd000ull, 0x8b0000000ull}, {0x8b5500000ull, 0x8b5700000ull},
                                                           {0x8b7500000ull, 0x8c0000000ull}};
    const size_t count = length / 24;
    bool padded = false, pool2Off = false;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *r = property + i * 24;
        const uint64_t base = rd64(r), size = rd64(r + 8);
        const unsigned bank = r[16], use = r[20];
        if (!base && !size && !bank && !use) { padded = true; continue; }
        if (padded) return 0;   // the publication packs its records before the padding
        if (!size || size > UINT64_MAX - base) return 0;   // the tier refused any such record, whatever its tag
        bool refused = bank == 1 && use == 1 && (base >= window || size > window - base);
        if (bank == 1 && use == 1 && ((base | size) & ((2ull << 20) - 1))) refused = true;   // whole 2 MiB slabs
        if (bank == 1 && use == 1) {   // whole inside one of kAllowed's region1 runs
            static const struct { uint64_t base, end; } spans[] = {{0x880000000ull, 0x8AF6FD000ull}, {0x8B0000000ull, 0x8B5500000ull},
                                                                   {0x8B5700000ull, 0x8B7500000ull}};
            bool in = false;
            for (const auto &sp : spans) if (base >= sp.base && base + size <= sp.end) in = true;
            if (!in) refused = true;
        }
        if (bank == 0 && use == 1 && !region0Served(base, size)) { pool2Off = true; continue; }   // region0's runs drop alone
        for (const auto &n : never) if (base < n.end && n.base < base + size) refused = true;
        for (size_t j = 0; j < count && !refused; ++j) {
            if (j == i) continue;
            const uint8_t *o = property + j * 24;
            const uint64_t ob = rd64(o), os = rd64(o + 8);
            if (os && os <= UINT64_MAX - ob && base < ob + os && ob < base + size) refused = true;
        }
        if (refused && bank == 1) return 0;          // a refused region1 GPU record turns everything off
        if (refused && bank == 0 && use == 1) pool2Off = true;   // a refused region0 GPU record drops region0 only
        if (refused && bank > 1 && use == 1) return 0;
    }
    /* Pass 2: the first served record that holds the page. */
    for (size_t i = 0; i < length / 24; ++i) {
        const uint8_t *r = property + i * 24;
        const uint64_t base = rd64(r), size = rd64(r + 8);
        const unsigned bank = r[16], use = r[20];
        if (!base && !size && !bank && !use) continue;
        if (use != 1) continue;
        if (bank == 0 && (stage < 3 || pool2Off || !region0Served(base, size))) continue;
        if (bank > 1) continue;
        if (pa >= base && pa - base < size) return 1;
    }
    return 0;
}
extern "C" int match(unsigned mode, const uint8_t *property, size_t length, uint64_t window, uint64_t pa)
{
    return matchStage(mode, property, length, window, pa, 1);
}
extern "C" int match3(unsigned mode, const uint8_t *property, size_t length, uint64_t window, uint64_t pa)
{
    return matchStage(mode, property, length, window, pa, 3);
}
''')
        driver = scratch / 'driver.so'
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fPIC', '-shared',
                        str(driver_source), '-o', str(driver)], check=True)
        test(ctypes.CDLL(str(library)), ctypes.CDLL(str(driver)))
    print('PASS: XNU GPU WC policy, switches and published bounds, holes, window and malformed records' +
          (' + k27 0089 region0 GPU runs (stage 3), against the retired tier model' if PATCH89 else ''))


if __name__ == '__main__':
    main()
