#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-test the k27 commpage decoder against synthetic EL1 registers.

Pass the source checkout printed by tooling/kernel/daily-kernel.sh xnu.
The test compiles XNU's actual decoder, constants and feature declarations.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory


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
#include "decoder.inc"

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
                        CHECK(gARM_FEAT_FP16 == (simd_enabled && pfr_fields[adv] == 1));
                        CHECK(gARM_FEAT_AFP == fp_enabled && gARM_FP_SyncExceptions == fp_enabled);
                        CHECK(!!(caps & kHasVfp) == fp_enabled && !!(caps & kHasFMA) == fp_enabled);
                        CHECK(gARM_FEAT_FlagM && gARM_FEAT_FlagM2 && (caps & kHasFEATFlagM2));
                        CHECK(gARM_FEAT_LRCPC && gARM_FEAT_LRCPC2 && (caps & kHasFeatLRCPC2));
                        CHECK(gARM_FEAT_LSE && gARM_FEAT_LSE2 && (caps & kHasFeatLSE2));
                        CHECK(gARM_FEAT_DIT && gARM_FEAT_SB && gARM_FEAT_CRC32);
                        CHECK(gARM_FEAT_WFxT && gARM_FEAT_ECV && gARM_FEAT_SSBS);
                        CHECK(!gARM_FEAT_SVE_B16B16 && !gARM_FEAT_SME && !(caps & kHasFeatSME));
                    }
                }
            }
        }
    }
}
#endif

int main(void)
{
#if defined(ARM64_BOARD_CONFIG_BCM2837)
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
            r'^#define (?:ID_AA64|FPCR_|CPACR_FPEN_|SCTLR_EnRCTX|kHas)[^\n]+',
            (osfmk / name).read_text(), re.MULTILINE))
    single_line_definitions = (definition for definition in definitions if not definition.endswith('\\'))
    return '\n'.join(dict.fromkeys(single_line_definitions)) + '\n' + source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path)
    args = parser.parse_args()
    xnu = args.xnu.resolve(strict=True)
    with TemporaryDirectory(prefix='piano-arm-isa-') as directory:
        root = Path(directory)
        (root / 'decoder.inc').write_text(decoder_source(xnu))
        fixture = root / 'fixture.c'
        fixture.write_text(HARNESS)
        cases = (
            ('BCM2837', ['-DARM64_BOARD_CONFIG_BCM2837', '-D__ARM_V8_CRYPTO_EXTENSIONS__=0']),
            ('BCM2837 with Apple crypto define', ['-DARM64_BOARD_CONFIG_BCM2837', '-D__ARM_V8_CRYPTO_EXTENSIONS__=1']),
            ('Apple crypto workaround', ['-D__ARM_V8_CRYPTO_EXTENSIONS__=1']),
        )
        for name, defines in cases:
            print(name, flush=True)
            binary = root / 'fixture'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', *defines,
                            '-I', str(xnu / 'osfmk'), str(fixture), '-o', str(binary)], check=True)
            subprocess.run([binary], check=True)


if __name__ == '__main__':
    main()
