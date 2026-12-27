# SPDX-License-Identifier: MIT
"""Run Direct's binding and pipeline translation code with CPU-only recipients."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
direct = here.parents[1] / 'c179/direct'
commands = (direct / 'DirectMetal4.inc').read_text()
compiler = (direct / 'DirectMetal4Compiler.inc').read_text()


def section(text, start, end):
    a = text.index(start)
    return text[a:text.index(end, a)]


with tempfile.TemporaryDirectory(dir=here) as tmp:
    p = Path(tmp)
    (p / 'binding.inc').write_text(
        section(commands, 'struct Direct4Bindings {', 'struct Direct4Sample') +
        section(commands, 'struct Direct4Bound {', '// Order between') +
        section(commands, '@interface NAMDirect4ArgumentTable', 'namespace {'))
    (p / 'stage.inc').write_text(section(commands, '- (void)setArgumentTable:(id<MTL4ArgumentTable>)table atStages:',
                                       '- (void)setRenderPipelineState:'))
    (p / 'kernel.inc').write_text(section(commands, '    void bindKernel(', '    void encoderBarrier('))
    (p / 'pipeline.inc').write_text(
        section(compiler, 'static id<MTLFunction> direct4Function', '// The blend fields') +
        section(compiler, '@interface NAMDirect4ComputePipeline', '#pragma mark - Compiler') +
        section(compiler, 'static MTL4RenderPipelineDescriptor* direct4RenderDescriptor', 'static id<MTLRenderPipelineState> direct4RenderPipeline'))
    subprocess.run(['clang++', '-std=c++20', '-fobjc-arc', '-mmacosx-version-min=26.0',
                    '-Wno-deprecated-declarations', '-I', tmp, str(here / 'tables.mm'),
                    '-framework', 'Foundation', '-framework', 'Metal', '-o', str(p / 'tables')], check=True)
    subprocess.run([str(p / 'tables')], check=True)
