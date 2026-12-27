# SPDX-License-Identifier: MIT
"""Exercise the real device answer methods and the two existing family assertions without opening a device."""
from pathlib import Path
import re
import subprocess
import tempfile

here = Path(__file__).resolve().parent
direct = here.parents[1] / 'c179/direct'
device = (direct / 'DirectDevice.inc').read_text()
case = (direct / 'cases/224-metal4-compiler.inc').read_text()
families = (direct / 'failure_accounting_tests.mm').read_text()


def between(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


with tempfile.TemporaryDirectory(dir=here) as tmp:
    build = Path(tmp)
    methods = between(device, '- (BOOL)supportsFamily:', '- (MTLArchitecture*)architecture')
    methods += '\n'.join(re.findall(r'^- \(BOOL\)(?:supports|isQuad)\w+ \{ return (?:YES|NO); \}$', device, re.M))
    (build / 'answers.inc').write_text(methods)
    (build / 'check.inc').write_text(
        between(case, '    const auto answers =', '    auto* libraryDescriptor') +
        between(families, '    const MTLGPUFamily proven[]', '    require(((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("supportsTessellation"))') +
        '    require(wrong.empty() && yes == std::size(proven), "family mismatch");\n')
    subprocess.run(['clang++', '-std=c++20', '-mmacosx-version-min=27.0', '-fobjc-arc',
                    '-Wno-deprecated-declarations', '-I', tmp, '-I', str(here.parent),
                    str(here / 'selectors.mm'), str(here.parent / 'tex/DirectTextureDescriptors.cpp'),
                    '-framework', 'Foundation', '-framework', 'Metal', '-o', str(build / 'check')], check=True)
    subprocess.run([str(build / 'check')], check=True)
