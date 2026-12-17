#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-test the k27 commpage decoder against synthetic EL1 registers.

Pass the source checkout printed by tooling/kernel/daily-kernel.sh xnu.
The test compiles XNU's actual decoder, constants and feature declarations.
"""

import argparse
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

from k27_xnu_input import resolve_xnu

NEEDED_XNU_FILES = (
    'osfmk/arm/commpage/commpage.c',
    'osfmk/arm64/proc_reg.h',
    'osfmk/arm/cpu_capabilities.h',
    'osfmk/arm/arm_features.inc',
    'bsd/kern/kern_mib.c',
)


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define ARM_FEATURE_FLAG(name) static int gARM_ ## name
#include "arm/arm_features.inc"
#undef ARM_FEATURE_FLAG

enum { ARM_FEAT_SME = 1, ARM_FEAT_SME2, ARM_FEAT_SME2p1 };
static unsigned arm_sme_version(void) { return 0; }

static struct {
    const char *name;
    uint64_t value;
} registers[] = {
    {"ID_AA64ISAR0_EL1", 0}, {"ID_AA64ISAR1_EL1", 0}, {"ID_AA64ISAR2_EL1", 0},
    {"ID_AA64MMFR0_EL1", 0}, {"ID_AA64MMFR1_EL1", 0}, {"ID_AA64MMFR2_EL1", 0},
    {"ID_AA64PFR0_EL1", 0}, {"ID_AA64PFR1_EL1", 0}, {"ID_AA64PFR2_EL1", 0},
    {"S3_0_C0_C4_4", 0}, {"SCTLR_EL1", 0}, {"CPACR_EL1", 0}, {"FPCR", 0},
};
static uint64_t *reg(const char *name)
{
    for (size_t i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i) {
        if (strcmp(registers[i].name, name) == 0) return &registers[i].value;
    }
    fprintf(stderr, "Unknown register %s\n", name);
    abort();
}

#define __builtin_arm_rsr64(name) (*reg(name))
#define __builtin_arm_wsr64(name, value) (*reg(name) = (value))
uint32_t piano_user_ssbs64;
#define os_atomic_store(p, v, order) (*(p) = (v))
#include "decoder.inc"

#ifdef TEST_SIMD_ALIASES
// Expand kern_mib.c's real legacy registrations onto the decoder's flags.
enum { CTLFLAG_RD = 1, CTLFLAG_LOCKED = 2, CTLFLAG_KERN = 4, CTLFLAG_WR = 8 };
#define SYSCTL_INT(parent, nbr, name, access, ptr, val, descr) \
    _Static_assert(((access) & (CTLFLAG_RD | CTLFLAG_WR)) == CTLFLAG_RD, "read only"); \
    static int *const __unused parent ## _ ## name = ptr
#include "aliases.inc"
#undef SYSCTL_INT
#endif

static uint64_t capabilities(void)
{
#define ARM_FEATURE_FLAG(name) gARM_ ## name = 0
#include "arm/arm_features.inc"
#undef ARM_FEATURE_FLAG
    uint64_t caps = kHasVfp | kHasFMA;
    commpage_init_arm_optional_features(&caps);
    return caps;
}

static unsigned checks;
#define CHECK(condition) do { ++checks; assert(condition); } while (0)

#if defined(ARM64_BOARD_CONFIG_BCM2837)
static void speculation_restriction(void)
{
    // The Oryon register has APA=5, API=0, GPA=1 and GPI=0.
    // EnRCTX is per CPU and must be read back before advertising.
    for (unsigned level = 0; level <= 2; ++level) {
        *reg("ID_AA64ISAR1_EL1") = 0x10101101211052ULL |
            ((uint64_t)level << ID_AA64ISAR1_EL1_SPECRES_OFFSET);
        for (unsigned enabled = 0; enabled <= 1; ++enabled) {
            *reg("SCTLR_EL1") = enabled ? SCTLR_EnRCTX : 0;
            const uint64_t caps = capabilities();
            CHECK(!!(caps & kHasFeatSPECRES) == (level && enabled));
            CHECK(gARM_FEAT_SPECRES == (level && enabled));
            CHECK(!(caps & (kHasFeatPAuth | kHasArmv8GPI)));
        }
    }
    *reg("ID_AA64ISAR1_EL1") = *reg("SCTLR_EL1") = 0;
}

static void crypto_aliases(void)
{
    *reg("CPACR_EL1") = CPACR_FPEN_ENABLE;
    for (unsigned aes = 0; aes <= 2; ++aes) {
        for (unsigned sha1 = 0; sha1 <= 1; ++sha1) {
            for (unsigned sha2 = 0; sha2 <= 2; ++sha2) {
                *reg("ID_AA64ISAR0_EL1") = (uint64_t)aes << 4 | (uint64_t)sha1 << 8 | (uint64_t)sha2 << 12;
                const uint64_t caps = capabilities();
                CHECK(gARM_FEAT_AES == (aes >= 1));
                CHECK(gARM_FEAT_PMULL == (aes >= 2));
                CHECK(gARM_FEAT_SHA1 == (sha1 == 1));
                CHECK(gARM_FEAT_SHA256 == (sha2 >= 1));
                CHECK(gARM_FEAT_SHA512 == (sha2 >= 2));
                CHECK(!!(caps & kHasFeatSHA512) == (sha2 >= 2));
                CHECK(!!(caps & kHasARMv8Crypto) == (aes >= 2 && sha1 == 1 && sha2 >= 1));
            }
        }
    }
}

static void feature_matrix(void)
{
    const uint64_t scalar_isar0 = ID_AA64ISAR0_EL1_ATOMIC_8_1 | ID_AA64ISAR0_EL1_TS_FLAGM2_EN |
        ID_AA64ISAR0_EL1_CRC32_EN;
    const uint64_t scalar_isar1 = ID_AA64ISAR1_EL1_LRCP2C_EN | ID_AA64ISAR1_EL1_SB_EN;
    const uint64_t simd_isar0 = ID_AA64ISAR0_EL1_AES_PMULL_EN | ID_AA64ISAR0_EL1_SHA1_EN |
        ID_AA64ISAR0_EL1_SHA2_512_EN | ID_AA64ISAR0_EL1_DP_EN;
    const uint64_t simd_isar1 = ID_AA64ISAR1_EL1_FCMA_EN | ID_AA64ISAR1_EL1_FRINTTS_EN |
        ID_AA64ISAR1_EL1_JSCVT_EN | ID_AA64ISAR1_EL1_I8MM_EN;
    const unsigned pfr_fields[] = {0, 1, 15};
    *reg("ID_AA64ISAR2_EL1") = ID_AA64ISAR2_EL1_WFxT_EN;
    *reg("ID_AA64MMFR0_EL1") = ID_AA64MMFR0_EL1_ECV_EN;
    *reg("ID_AA64MMFR1_EL1") = ID_AA64MMFR1_EL1_AFP_EN;
    *reg("ID_AA64MMFR2_EL1") = ID_AA64MMFR2_EL1_AT_LSE2_EN;
    *reg("ID_AA64PFR1_EL1") = ID_AA64PFR1_EL1_SSBS_EN;
    for (unsigned fpen = 0; fpen <= 3; ++fpen) {
        *reg("CPACR_EL1") = (uint64_t)fpen << 20;
        for (size_t fp = 0; fp < sizeof(pfr_fields) / sizeof(pfr_fields[0]); ++fp) {
            for (size_t adv = 0; adv < sizeof(pfr_fields) / sizeof(pfr_fields[0]); ++adv) {
                *reg("ID_AA64PFR0_EL1") = ID_AA64PFR0_EL1_DIT_EN |
                    (uint64_t)pfr_fields[fp] << 16 | (uint64_t)pfr_fields[adv] << 20;
                const bool fp_enabled = fpen == 3 && pfr_fields[fp] != 15;
                const bool simd_enabled = fp_enabled && pfr_fields[adv] != 15;
                for (unsigned sha3 = 0; sha3 <= 1; ++sha3) {
                    *reg("ID_AA64ISAR0_EL1") = scalar_isar0 | simd_isar0 | (uint64_t)sha3 << 32;
                    for (unsigned bf16 = 0; bf16 <= 2; ++bf16) {
                        *reg("ID_AA64ISAR1_EL1") = scalar_isar1 | simd_isar1 | (uint64_t)bf16 << 44;
                        const uint64_t caps = capabilities();
                        CHECK(gARM_FEAT_BF16 == (simd_enabled && bf16 >= 1));
                        CHECK(gARM_FEAT_EBF16 == (simd_enabled && bf16 >= 2));
                        CHECK(gARM_FEAT_SHA3 == (simd_enabled && sha3 == 1));
                        CHECK(!!(caps & kHasFeatSHA3) == gARM_FEAT_SHA3);
                        CHECK(gARM_FEAT_SHA512 == simd_enabled && gARM_FEAT_I8MM == simd_enabled);
                        CHECK(!!(caps & kHasFeatSHA512) == gARM_FEAT_SHA512);
                        CHECK(gARM_FEAT_PMULL == simd_enabled && gARM_FEAT_AES == simd_enabled);
                        CHECK(!!(caps & kHasARMv8Crypto) == simd_enabled);
                        CHECK(gARM_FEAT_FCMA == simd_enabled && !!(caps & kHasFeatFCMA) == simd_enabled);
                        CHECK(gARM_FEAT_FRINTTS == simd_enabled && gARM_FEAT_JSCVT == simd_enabled);
                        CHECK(gARM_AdvSIMD == simd_enabled && !!(caps & kHasAdvSIMD) == simd_enabled);
                        CHECK(gARM_AdvSIMD_HPFPCvt == simd_enabled && !!(caps & kHasAdvSIMD_HPFPCvt) == simd_enabled);
#ifdef TEST_SIMD_ALIASES
                        CHECK(_hw_optional_AdvSIMD == &gARM_AdvSIMD);
                        CHECK(_hw_optional_AdvSIMD_HPFPCvt == &gARM_AdvSIMD_HPFPCvt);
                        CHECK(_hw_optional_AdvSIMD == _hw_optional_neon);
                        CHECK(_hw_optional_AdvSIMD_HPFPCvt == _hw_optional_neon_hpfp);
                        // A dispatcher checks this spelling before DotProd and BF16.
                        CHECK(!!(gARM_FEAT_AES && *_hw_optional_AdvSIMD_HPFPCvt &&
                                 gARM_FEAT_DotProd && gARM_FEAT_BF16) == (simd_enabled && bf16 >= 1));
#endif
                        CHECK(gARM_FEAT_FP16 == (simd_enabled && pfr_fields[adv] == 1));
                        CHECK(gARM_FEAT_AFP == fp_enabled && gARM_FP_SyncExceptions == fp_enabled);
                        CHECK(!!(caps & kHasVfp) == fp_enabled && !!(caps & kHasFMA) == fp_enabled);
                        CHECK(gARM_FEAT_FlagM && gARM_FEAT_FlagM2 && (caps & kHasFEATFlagM2));
                        CHECK(gARM_FEAT_LRCPC && gARM_FEAT_LRCPC2 && (caps & kHasFeatLRCPC2));
                        CHECK(gARM_FEAT_LSE && gARM_FEAT_LSE2 && (caps & kHasFeatLSE2));
                        CHECK(gARM_FEAT_DIT && gARM_FEAT_SB && gARM_FEAT_CRC32);
                        CHECK(gARM_FEAT_WFxT && gARM_FEAT_ECV && gARM_FEAT_SSBS);
                        CHECK(!gARM_FEAT_SVE_B16B16 && !gARM_FEAT_SME && !(caps & kHasFeatSME));
                        CHECK(!gARM_FEAT_SME2 && !gARM_FEAT_SME2p1 && !(caps & (kHasFeatSME2 | kHasFeatSME2p1)));
                    }
                }
            }
        }
    }
    // Even a virtual ID change cannot supply missing kernel context support.
    *reg("ID_AA64PFR1_EL1") |= UINT64_C(1) << 24;
    *reg("CPACR_EL1") |= UINT64_C(3) << 24;
    const uint64_t caps = capabilities();
    CHECK(!(caps & (kHasFeatSME | kHasFeatSME2 | kHasFeatSME2p1)));
    CHECK(!gARM_FEAT_SME && !gARM_FEAT_SME2 && !gARM_FEAT_SME2p1);
}
#endif

static int compare_banks(char **bank)
{
    static const char *const names[] = {
        "CPACR_EL1", "ID_AA64ISAR0_EL1", "ID_AA64ISAR1_EL1", "ID_AA64ISAR2_EL1",
        "ID_AA64PFR0_EL1", "ID_AA64PFR1_EL1", "ID_AA64MMFR0_EL1",
        "ID_AA64MMFR1_EL1", "ID_AA64MMFR2_EL1",
    };
    uint64_t first_caps = 0;
#define ARM_FEATURE_FLAG(name) int first_ ## name = 0
#include "arm/arm_features.inc"
#undef ARM_FEATURE_FLAG
    unsigned differences = 0, flags = 0;
    for (unsigned cluster = 0; cluster < 2; ++cluster) {
        // The decoder writes registers as well as gARM_* flags.
        for (size_t i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i) registers[i].value = 0;
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
            *reg(names[i]) = strtoull(*bank++, NULL, 16);
        const uint64_t caps = capabilities();
        if (cluster == 0) {
            first_caps = caps;
#define ARM_FEATURE_FLAG(name) first_ ## name = gARM_ ## name
#include "arm/arm_features.inc"
#undef ARM_FEATURE_FLAG
            continue;
        }
        if (first_caps != caps) {
            fputs("c0 and c1 commpage words differ\n", stderr);
            ++differences;
        }
#define ARM_FEATURE_FLAG(name) do { \
        ++flags; \
        if (first_ ## name != gARM_ ## name) { \
            fputs("c0 and c1 differ on " #name "\n", stderr); \
            ++differences; \
        } \
    } while (0)
#include "arm/arm_features.inc"
#undef ARM_FEATURE_FLAG
    }
    if (differences) return 1;
    printf("piano-arm-isa: optional decoder 0x%016llx and %u feature flags match\n",
           (unsigned long long)first_caps, flags);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 19) return compare_banks(argv + 1);
    if (argc != 1) return 2;
#if defined(ARM64_BOARD_CONFIG_BCM2837)
    speculation_restriction();
    crypto_aliases();
    feature_matrix();
#else
    const uint64_t caps = capabilities();
    CHECK(gARM_FEAT_AES && gARM_FEAT_PMULL && gARM_FEAT_SHA1 && gARM_FEAT_SHA256);
    CHECK(caps & kHasARMv8Crypto);
    CHECK(!gARM_FEAT_BF16 && !gARM_FEAT_SHA3 && !gARM_FEAT_SHA512);
    CHECK(gARM_AdvSIMD && (caps & kHasVfp));
#endif
    printf("piano-arm-isa: %u checks passed\n", checks);
}
'''


def decoder_source(xnu):
    osfmk = xnu / 'osfmk'
    source = (osfmk / 'arm/commpage/commpage.c').read_text()
    start = source.index('static void\ncommpage_init_arm_optional_features_isar0(')
    end = source.index('#endif /* __arm64__ */', start)
    definitions = []
    for name in ('arm64/proc_reg.h', 'arm/cpu_capabilities.h'):
        definitions.extend(re.findall(
            r'^#define (?:ID_AA64|FPCR_|CPACR_FPEN_|SCTLR_EnRCTX|PSR64_SSBS_(?:SHIFT_)?64|kHas)[^\n]+',
            (osfmk / name).read_text(), re.MULTILINE))
    single_line_definitions = (definition for definition in definitions if not definition.endswith('\\'))
    return '\n'.join(dict.fromkeys(single_line_definitions)) + '\n' + source[start:end]


IDENTITY = ('midr', 'mpidr', 'cpacr', 'isar0', 'isar1', 'isar2')
FEATURES = ('pfr0', 'pfr1', 'mmfr0', 'mmfr1', 'mmfr2')
RAW = IDENTITY[2:] + FEATURES
MUTATIONS = (
    ('I8MM', 'isar1', 52), ('BF16', 'isar1', 44), ('SHA3', 'isar0', 32),
    ('SHA2', 'isar0', 13), ('AES', 'isar0', 4), ('FP', 'pfr0', 16),
    ('AdvSIMD', 'pfr0', 20), ('CPACR.FPEN', 'cpacr', 20), ('MMFR2', 'mmfr2', 20),
    ('SME', 'pfr1', 24), ('CPACR.SMEN', 'cpacr', 24),
)


def parse_report(report):
    records = {}
    for line in report.splitlines():
        if 'piano-arm-isa: cpu=' not in line:
            continue
        cpu_text, *fields = line.split('piano-arm-isa: cpu=', 1)[1].split()
        cpu = int(cpu_text, 10)
        values = {}
        for field in fields:
            key, _, value = field.partition('=')
            if key not in IDENTITY + FEATURES:
                continue
            if key in values or not re.fullmatch(r'(?:0x)?[0-9a-fA-F]{1,16}', value):
                raise ValueError(f'cpu{cpu}: malformed or duplicate {key}')
            values[key] = int(value, 16)
        known = set(values)
        if known == set(IDENTITY):
            kind = 'identity'
        elif known == set(FEATURES):
            kind = 'features'
        else:
            raise ValueError(f'cpu{cpu}: incomplete ISA record')
        bank = records.setdefault(cpu, {})
        if kind in bank:
            if bank[kind] != values:
                raise ValueError(f'cpu{cpu}: conflicting {kind} records')
        else:
            bank[kind] = values
    if set(records) != set(range(8)) or any(len(bank) != 2 for bank in records.values()):
        raise ValueError('need both ISA records for each CPU 0–7')
    return {cpu: bank['identity'] | bank['features'] for cpu, bank in records.items()}


def check_equivalence(banks):
    if len({bank['mpidr'] for bank in banks.values()}) != 8:
        raise ValueError('need eight unique MPIDRs')
    topology = Counter()
    for cpu, bank in banks.items():
        # SM8750 joins the MIDR cluster variant with MPIDR Aff2 (cluster) and Aff1 (core).
        midr = bank['midr'] & 0xff0ffff0  # compare the cluster variant separately and allow later revisions
        cluster = (bank['mpidr'] >> 16) & 0xff
        core = (bank['mpidr'] >> 8) & 0xff
        variant = (bank['midr'] >> 20) & 0xf
        if cluster != (cpu >= 6) or midr != 0x510f0010 or variant != (3 if cluster else 4):
            raise ValueError(f'cpu{cpu}: unexpected MIDR/MPIDR topology')
        topology[cluster, core] += 1
    if topology != Counter((cluster, core) for cluster, size in enumerate((6, 2)) for core in range(size)):
        raise ValueError('need six Perf cores and two Prime cores')
    for cpu, bank in sorted(banks.items()):
        for key in RAW:
            if bank[key] != banks[0][key]:
                raise ValueError(f'cpu{cpu}: raw {key} differs from cpu0')


def report_fixture(banks, binary):
    check_equivalence(banks)
    subprocess.run([binary, *(f'{banks[cpu][key]:x}' for cpu in (0, 6) for key in RAW)], check=True)
    for cpu in (6, 7):
        for name, key, bit in MUTATIONS:
            changed = banks | {cpu: banks[cpu] | {key: banks[cpu][key] ^ (1 << bit)}}
            try:
                check_equivalence(changed)
            except ValueError as err:
                if str(err) != f'cpu{cpu}: raw {key} differs from cpu0':
                    raise
            else:
                raise ValueError(f'cpu{cpu}: accepted single-bit {name} mutation')
    # Independently check that resetting gARM_* exposes a flag-only difference.
    # I8MM has no dedicated bit in this commpage ABI.
    synthetic = ['300000', '0', '10000000000000', '0', '0', '0', '0', '0', '0']
    without_i8mm = synthetic[:2] + ['0'] + synthetic[3:]
    decoded = subprocess.run([binary, *synthetic, *without_i8mm], capture_output=True, text=True)
    if decoded.returncode != 1 or decoded.stderr.strip() != 'c0 and c1 differ on FEAT_I8MM':
        raise ValueError(f'decoder did not reject an I8MM-only difference: {decoded.stderr.strip()}')
    print(f'piano-arm-isa: eight MPIDRs, 6+2 topology, {len(RAW)} equal raw registers, '
          f'{2 * len(MUTATIONS)} rejected raw mutations and one decoded flag mutation', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', nargs='?', type=Path)
    parser.add_argument('--report', type=Path, help='also qualify an eight-CPU piano-arm-isa.txt capture')
    parser.add_argument('--aliases', action='store_true', help='test the flat Advanced SIMD names in staged 0152')
    args = parser.parse_args()
    try:
        banks = parse_report(args.report.read_text()) if args.report else None
    except ValueError as err:
        parser.error(str(err))
    with TemporaryDirectory(prefix='piano-arm-isa-') as directory:
        root = Path(directory)
        xnu = resolve_xnu(args.xnu, NEEDED_XNU_FILES, root / 'staged-xnu')
        if xnu is None:
            print('SKIP: staged k27 XNU tree not found (pass XNU or provide K27_SOURCE_REPO and K27_BASELINE_DIR)')
            return
        (root / 'decoder.inc').write_text(decoder_source(xnu))
        if args.aliases:
            mib = (xnu / 'bsd/kern/kern_mib.c').read_text()
            start = mib.index('#define LEGACY_ARM_SYSCTL(')
            end = mib.index('/* Misc ARM Optional Feature Sysctls */', start)
            (root / 'aliases.inc').write_text(mib[start:end])
        fixture = root / 'fixture.c'
        fixture.write_text(HARNESS)
        cases = (
            ('BCM2837', ['-DARM64_BOARD_CONFIG_BCM2837', '-D__ARM_V8_CRYPTO_EXTENSIONS__=0']),
            ('BCM2837 with Apple crypto define', ['-DARM64_BOARD_CONFIG_BCM2837', '-D__ARM_V8_CRYPTO_EXTENSIONS__=1']),
            ('Apple crypto workaround', ['-D__ARM_V8_CRYPTO_EXTENSIONS__=1']),
        )
        for name, defines in cases:
            print(name, flush=True)
            if args.aliases and name.startswith('BCM2837'):
                defines.append('-DTEST_SIMD_ALIASES')
            binary = root / 'fixture'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', *defines,
                            '-I', str(xnu / 'osfmk'), str(fixture), '-o', str(binary)], check=True)
            subprocess.run([binary], check=True)
            if banks is not None and name == 'BCM2837':
                try:
                    report_fixture(banks, binary)
                except ValueError as err:
                    parser.error(str(err))


if __name__ == '__main__':
    main()
