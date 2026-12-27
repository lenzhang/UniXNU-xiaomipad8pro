#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check k27 patch 0174, the generation of the cache attributes of a VM object's pages, and PianoDpu's use of it.

    test-piano-wimg-generation.py XNU [--sanitize address,undefined | --sanitize thread]

XNU is a source tree with the k27 series applied, 0174 included (tooling/kernel/daily-kernel.sh xnu); it is read only.

The model: the patched functions themselves (the field's arm, begin and end, vm_object_change_wimg_mode, vm_object_set_pmap_cache_attr,
the attribute steps of vm_page_insert_internal, vm_page_remove and vm_object_transpose, what upl_transpose tells its two UPLs, the arming at
the end of vm_object_iopl_request, upl_get_wimg_generation, the descriptors' accessors and piano_memory_wimg_generation) are cut from the tree and compiled over a model of
the VM objects, the attribute table and the CPU caches, with package/PianoDpu/DpuClean.h's epoch on top
(piano-wimg-generation-model.cpp). Then each step of the protocol is taken away in turn: the model must notice.

The source: no other place of the kernel changes the attribute of a page or the mode of an object, and no driver of ours does except the
GPU's own memory; and the pages a prepared UPL wires are in the object it names and stay there, but for vm_object_transpose. A new writer,
mover or alias makes this test fail until it is looked at.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

REPO = Path(__file__).resolve().parents[2]
MODEL = REPO / 'tooling/k27/piano-wimg-generation-model.cpp'
XNU = None
SANITIZE = None


def text(path):
    return (XNU / path).read_text()


def code(source):
    """The source without comments."""
    return re.sub(r'//[^\n]*', ' ', re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m[0]), source, flags=re.S))


def block(source, signature):
    """From the start of signature's line to the brace that ends its block."""
    assert source.count(signature) == 1, f'{source.count(signature)} of {signature!r}'
    at = source.index(signature)
    depth = 0
    for i in range(source.index('{', at), len(source)):
        depth += (source[i] == '{') - (source[i] == '}')
        if depth == 0:
            return source[source.rfind('\n', 0, at) + 1:i + 1] + '\n'
    raise AssertionError(signature)


def between(source, start, end):
    assert source.count(start) == 1, f'{source.count(start)} of {start!r}'
    at = source.index(start)
    return source[at:source.index(end, at)]


def pieces():
    """The files the model includes, as the tree has them."""
    internal, objects = text('osfmk/vm/vm_object_internal.h'), text('osfmk/vm/vm_object.c')
    pageout, resident = text('osfmk/vm/vm_pageout.c'), text('osfmk/vm/vm_resident.c')
    pmap, md = text('osfmk/vm/pmap.h'), text('iokit/Kernel/IOMemoryDescriptor.cpp')
    defines = re.compile(r'^#define (?:VM_MEM_(?:COHERENT|NOT_CACHEABLE)|VM_WIMG_(?:USE_DEFAULT|MASK|DEFAULT|WCOMB))\s.*$', re.M)
    transpose = block(objects, 'vm_object_transpose(\n')
    return {
        'wimg.inc': '\n'.join([*defines.findall(text('osfmk/vm/memory_types.h')), *defines.findall(text('osfmk/arm/memory_types.h')),
                               between(text('osfmk/vm/memory_types.h').split('#else /* !HAS_MTE */')[1], '#define HAS_DEFAULT_CACHEABILITY', '#endif'),
                               *re.findall(r'^#define UPL_(?:IO_WIRE|VECTOR)\s.*$', text('osfmk/vm/vm_pageout_xnu.h'), re.M), '']),
        'generation.inc': '\n'.join([between(pmap, '#define PMAP_SET_CACHE_ATTR(', '#endif'), between(pmap, '#define PMAP_BATCH_SET_CACHE_ATTR(', '#endif'),
                                     between(internal, 'extern uint64_t vm_object_wimg_generation_last;', 'vm_object_wimg_update_end('),
                                     block(internal, 'vm_object_wimg_update_end('),
                                     re.search(r'^uint64_t vm_object_wimg_generation_last = 0;', objects, re.M)[0], '']),
        'pageout.inc': 'void\n' + block(pageout, 'vm_object_set_pmap_cache_attr(\n') + 'uint64_t\n' + block(pageout, 'upl_get_wimg_generation(\n'),
        'object.inc': 'void\n' + block(objects, 'vm_object_change_wimg_mode(vm_object_t object, uint8_t wimg_mode)'),
        'insert.inc': re.sub(r'#if HAS_MTE.*?#endif[^\n]*\n', '', between(block(resident, 'vm_page_insert_internal(\n\tvm_page_t               mem,\n\tvm_object_t             object,\n\tvm_object_offset_t      offset,\n\tvm_tag_t                tag,\n\tvmpi_flags_t            flags,'),
                                                                          'cache_attr = object->wimg_bits & VM_WIMG_MASK;', '\t}\n\n\t/*\n\t *\tNow link into'), flags=re.S),
        'remove.inc': block(block(resident, 'vm_page_remove(vm_page_t mem)'), 'if (m_object->set_cache_attr == TRUE)'),
        'transpose-begin.inc': '\n'.join(re.findall(r'^\t\(void\)vm_object_wimg_update_begin\(.*;$', transpose, re.M)) + '\n',
        'transpose-end.inc': '\n'.join(re.findall(r'^\tobject\d->transposed = .*;$', transpose, re.M)) + '\n',
        'repoint.inc': '\n'.join(re.findall(r'^\t\tupl\d->map_object = .*;$', block(pageout, 'upl_transpose(\n'), re.M)) + '\n',
        'finish.inc': between(block(pageout, 'vm_object_iopl_request(\n'), '\tif (user_page_list && set_cache_attr_needed == TRUE)', '\n\tif (page_list_count != NULL)'),
        'descriptor.inc': '\n'.join(['#define IOTRACKING 0', block(md, 'struct ioPLBlock {') + ';', 'enum { kMaxWireTags = 6 };', block(md, 'struct ioGMDData {') + ';',
                                     between(md, '#define getDataP(osd)', '#define getPageList(d)'),
                                     'uint64_t\n' + block(md, 'IOGeneralMemoryDescriptor::getWimgGeneration( void )'),
                                     'uint64_t\n' + block(text('iokit/Kernel/IOSubMemoryDescriptor.cpp'), 'IOSubMemoryDescriptor::getWimgGeneration( void )'),
                                     'uint64_t\n' + block(text('iokit/Kernel/IOMultiMemoryDescriptor.cpp'), 'IOMultiMemoryDescriptor::getWimgGeneration( void )'),
                                     'uint64_t\n' + block(md, 'IOMemoryDescriptor::getWimgGeneration( void )\n{\n\tif (IOGeneral'),
                                     'extern "C" uint64_t\n' + block(md, 'piano_memory_wimg_generation(IOMemoryDescriptor * memory)')]),
    }


class Model:
    def __init__(self, directory):
        self.directory = Path(directory)

    def run(self, name, files, warnings=('-Wall', '-Wextra', '-Werror')):
        out = self.directory / name
        out.mkdir()
        for file, content in files.items():
            (out / file).write_text(content)
        flags = [f'-fsanitize={SANITIZE}', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer'] if SANITIZE else []
        subprocess.run([*os.environ.get('CXX', 'c++').split(), '-std=c++20', '-O1', '-g', *warnings, '-pthread', *flags,
                        '-I', out, '-I', REPO / 'package/PianoDpu', MODEL, '-o', out / 'model'], check=True)
        return subprocess.run([out / 'model'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)


# (what is missing, the file, the text taken out, what stands there instead)
BEGIN, END = r'vm_object_wimg_update_begin\((?:m_)?object\)', r'vm_object_wimg_update_end\([^\n]*\);'
MUTANTS = [
    ('begin publishes nothing', 'generation.inc', r'os_atomic_store\(&object->wimg_generation, 0, relaxed\);', ''),
    ('end repeats the value', 'generation.inc', r'return os_atomic_inc\(&vm_object_wimg_generation_last, relaxed\);', 'return vm_object_wimg_generation_last = 1;'),
    ('end publishes nothing', 'generation.inc', r'if \(armed\)', 'if (false && armed)'),
    ('the object rewrite', 'object.inc', BEGIN, 'false'),
    ('the UPL batch', 'pageout.inc', BEGIN, 'false'),
    ('the page insert', 'insert.inc', BEGIN, 'false'),
    ('the page remove', 'remove.inc', BEGIN, 'false'),
    ('the transpose', 'transpose-begin.inc', r'(?s).*', ''),
    ('a new value after the transpose', 'transpose-end.inc', r'\Z',
     'vm_object_wimg_update_end(object1, true); vm_object_wimg_update_end(object2, true);\n'),
    ('a transposed object is not armed again', 'generation.inc', r'!object->transposed && ', ''),
    ('the mark of a transposed object', 'transpose-end.inc', r'(?s).*', ''),
    ("a device pager's object is not armed", 'generation.inc', r'!object->private &&', ''),
    ('the arming', 'finish.inc', r'vm_object_wimg_generation_arm\(object\);', ''),
    ('an insert that changes nothing', 'insert.inc', r'!\(flags & VMPI_BATCH_PMAP_OP\) &&', ''),
    ('the kernel object is left alone', 'finish.inc', r'!is_kernel_object\(object\)', 'true'),
    ('one IOPL without a value', 'descriptor.inc', r'(?s)(upl_get_wimg_generation\(ioplList\[ind\]\.fIOPL\);\s*)if \(!one\) \{\s*return 0;\s*\}', r'\1'),
    ('the first IOPL only', 'descriptor.inc', r'ind < count; ind\+\+', 'ind < 1; ind++'),
    ('an unprepared descriptor', 'descriptor.inc', r'!_wireCount \|\| ', ''),
    ('a UPL not wired for I/O', 'pageout.inc', r'\|\| \(upl->flags & \(UPL_IO_WIRE \| UPL_VECTOR\)\) != UPL_IO_WIRE', ''),
]
# Taken out alone, these leave the answer right (another check behind them says the same); they are here to be told apart from the rest.
EQUIVALENT = {'an unprepared descriptor'}


class WimgGenerationTests(unittest.TestCase):
    maxDiff = None

    def test_model(self):
        with tempfile.TemporaryDirectory(prefix='piano-wimg-') as tmp:
            result = Model(tmp).run('patched', pieces())
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertIn('all passed', result.stdout)
            print(result.stdout.strip())

    def test_model_notices(self):
        files = pieces()
        with tempfile.TemporaryDirectory(prefix='piano-wimg-') as tmp, ThreadPoolExecutor(4) as pool:
            model = Model(tmp)

            def mutant(entry):
                index, (what, file, old, new) = entry
                changed, count = re.subn(old, new, files[file], count=1)
                self.assertEqual(count, 1, what)
                return what, model.run(f'mutant-{index}', {**files, file: changed}, ('-w',))
            for what, result in pool.map(mutant, enumerate(MUTANTS)):
                with self.subTest(without=what):
                    if what in EQUIVALENT:
                        self.assertEqual(result.returncode, 0, result.stdout)
                    else:
                        self.assertNotEqual(result.returncode, 0, 'the model did not notice')
                        self.assertIn('FAIL ', result.stdout)

    def test_transpose(self):
        """Both objects lose their value before the first page moves and are marked before the locks are dropped, with no way out in between; no
        other place changes the mark, or names another object for a UPL that is wired."""
        body = code(block(text('osfmk/vm/vm_object.c'), 'vm_object_transpose(\n'))
        order = [body.index(s) for s in ('(void)vm_object_wimg_update_begin(object1);', '(void)vm_object_wimg_update_begin(object2);',
                                         'if (object1->phys_contiguous ||', '__TRANSPOSE_FIELD(wimg_bits);',
                                         'object1->transposed = TRUE;', 'object2->transposed = TRUE;', 'done:')]
        self.assertEqual(order, sorted(order))
        self.assertNotIn('goto', body[order[0]:order[-1]])
        self.assertNotIn('__TRANSPOSE_FIELD(wimg_generation)', body)
        self.assertNotIn('vm_object_wimg_update_end', body)
        self.assertEqual(self.lines(r'(?:->|\.)transposed\s*=(?!=)'), {'osfmk/vm/vm_object.c': 3})   # the template and these two
        self.assertEqual(self.lines(r'\bvm_object_transpose\s*\('), {'osfmk/vm/vm_pageout.c': 1})
        self.assertEqual(self.lines(r'\bupl_transpose\s*\(\w'), {'iokit/Kernel/IOMemoryDescriptor.cpp': 1})   # IOMemoryMap::redirect
        # upl_transpose; the UPL's creation (2 + 1); the stand-in object of a UPL that is mapped, which starts without a value
        self.assertEqual(self.lines(r'->map_object\s*=(?!=)'), {'osfmk/vm/vm_pageout.c': 6})
        self.assertIn('upl->map_object = vm_object_allocate(', block(text('osfmk/vm/vm_pageout.c'), 'vm_map_enter_upl_range(\n'))

    @staticmethod
    def lines(pattern):
        """Where the kernel has it, by file: calls and assignments, not definitions and declarations."""
        found = {}
        for path in sorted((XNU / 'osfmk').rglob('*.[ch]')) + sorted((XNU / 'iokit/Kernel').glob('*.cpp')) + sorted((XNU / 'bsd').rglob('*.[ch]')):
            name = str(path.relative_to(XNU))
            raw = path.read_text(errors='replace') if path.is_file() and not re.match(r'osfmk/(tests/|vm/vm_tests\.c)', name) else ''
            if not re.search(pattern, raw):
                continue
            count = sum(1 for line in code(raw).splitlines() if line[:1].isspace() and re.search(pattern, line))
            if count:
                found[name] = count
        return found

    def test_pages_stay(self):
        """The pages of a prepared UPL are in the object it names, when it is made and until it is given back."""
        objects, pageout = code(text('osfmk/vm/vm_object.c')), code(text('osfmk/vm/vm_pageout.c'))
        request = block(pageout, 'vm_object_iopl_request(\n')
        # A page of a shadowed object is copied up: the fault is always one for writing.
        self.assertRegex(request, r'vm_fault_page\(object, dst_offset,\s*prot \| VM_PROT_WRITE,')
        # A page is exchanged for another (below 4 GiB) only while it is not wired.
        replace = request[:request.index('VMPI_REPLACE')]
        self.assertRegex(replace[replace.rindex('UPL_NEED_32BIT_ADDR'):], r'if \(VM_PAGE_WIRED\(dst_page\)\) \{\s*ret = KERN_PROTECTION_FAILURE;')
        self.assertRegex(block(code(text('osfmk/vm/vm_resident.c')), 'vm_page_relocate(\n'), r'if \(VM_PAGE_WIRED\(m1\) \|\|')
        # A page is renamed by the collapse, which leaves both objects alone while one has a UPL, and by the transpose.
        self.assertEqual(self.lines(r'\bvm_page_rename\s*\('), {'osfmk/vm/vm_object.c': 4})
        self.assertEqual(block(objects, 'vm_object_transpose(\n').count('vm_page_rename('), 3)
        self.assertEqual(block(objects, 'vm_object_do_collapse(\n\tvm_object_t object,\n\tvm_object_t backing_object)\n{').count('vm_page_rename('), 1)
        collapse = block(objects, '\nvm_object_collapse(\n')
        for held in ('object->activity_in_progress != 0', 'backing_object->activity_in_progress != 0'):
            self.assertLess(collapse.index(held), collapse.index('vm_object_do_collapse(object, backing_object);'))
        # A memory entry over a submap or a copy has no UPL.
        self.assertRegex(block(code(text('osfmk/vm/memory_object.c')), 'memory_object_iopl_request(\n'),
                         r'if \(named_entry->is_sub_map \|\|\s*named_entry->is_copy\) \{\s*return KERN_INVALID_ARGUMENT;')

    def test_second_names(self):
        """A physical page in a second object: a private page. Its insert and its end change the attribute of the page the surface has, under the
        other object. Who can make one of a wired surface: nobody."""
        self.assertEqual(self.lines(r'\bvm_page_(?:create|make)_private\s*\('), {
            'osfmk/vm/vm_object.c': 2,     # vm_object_populate_with_private: a device pager
            'osfmk/vm/vm_pageout.c': 2,    # a UPL of the pageout, and one that is mapped (ubc_upl_map): buffers of a file system
        })
        self.assertEqual(self.lines(r'\bdevice_pager_(?:setup|populate_object)\s*\('), {
            'iokit/Kernel/IOMemoryDescriptor.cpp': 2, 'osfmk/kern/exclaves_memory.c': 2})   # the exclaves' memory: not in this kernel
        self.assertRegex(block(code(text('osfmk/vm/device_vm.c')), 'device_pager_init(\n'), r'VM_OBJECT_SET_PRIVATE\(vm_object, TRUE\);')
        # A descriptor of physical addresses wires nothing, so it has no value of its own either.
        self.assertRegex(block(code(text('iokit/Kernel/IOMemoryDescriptor.cpp')), 'IOGeneralMemoryDescriptor::prepare(IODirection forDirection)'),
                         r'if \(\(kIOMemoryTypePhysical == type\) \|\| \(kIOMemoryTypePhysical64 == type\)\) \{[^}]*return kIOReturnSuccess;')
        # Our kexts: one makes a descriptor of several physical ranges, for the CPU view of a buffer of the GPU, which it refuses for an
        # imported surface; none redirects a mapping.
        listed = subprocess.run(['git', 'grep', '-lF', '-e', 'withAddressRanges(', '-e', 'withPhysicalRanges(', '-e', '->redirect(', '--', 'package'],
                                env=GIT_ENV, cwd=REPO, capture_output=True, text=True, check=True).stdout.split()
        self.assertEqual([path for path in listed if '/tests/' not in path], ['package/PianoA830/adreno830/NativeAdrenoPublish.cpp'])
        self.assertNotIn('->redirect(', (REPO / listed[0]).read_text())
        view = code(block((REPO / 'package/PianoA830/adreno830/NativeAdrenoUserClient.cpp').read_text(), 'IOReturn NativeAdrenoUserClient::cpuMap('))
        self.assertLess(view.index('if(entry->memory.imported() || entry->imported)return kIOReturnUnsupported;'), view.index('++entry->mapping_leases;'))

    def test_new_object(self):
        """An object starts from the template: without a value."""
        objects = code(text('osfmk/vm/vm_object.c'))
        self.assertRegex(block(objects, 'static const struct vm_object vm_object_template ='), r'\.wimg_generation = 0,')
        self.assertIn('*object = vm_object_template;', block(objects, '_vm_object_allocate(\n\tvm_object_size_t        size,\n\tvm_object_t             object,'))

    def test_reaper_leaves_wired_pages(self):
        """vm_object_reap_pages resets the attribute of pages it took out of the object, and takes no wired page of a living one."""
        reap = code(block(text('osfmk/vm/vm_object.c'), 'vm_object_reap_pages(\n'))
        for case in ('case REAP_DATA_FLUSH:', 'case REAP_PURGEABLE:'):
            part = reap[reap.index(case):]
            wired = part.index('if (VM_PAGE_WIRED(p)) {')
            self.assertLess(part.index('continue;' if 'continue;' in part[wired:wired + 400] else 'break;', wired), part.index('vm_page_free_prepare_queues' if 'vm_page_free_prepare_queues' in part else 'VM_PAGE_FREE'))

    def test_writers(self):
        """Every caller of the attribute setters and every write of an object's mode in the kernel (the pmap itself aside)."""
        calls = re.compile(r'\b(pmap_set_cache_attributes|pmap_batch_set_cache_attributes|PMAP_SET_CACHE_ATTR|PMAP_BATCH_SET_CACHE_ATTR|IOMapPages|IOSetProcessorCacheMode)\s*\(')
        modes = re.compile(r'(?:->|\.)wimg_bits\s*=(?!=)|\bvm_object_change_wimg_mode\s*\(|\bvm_object_set_pmap_cache_attr\s*\(')
        found = {}
        for top in ('osfmk', 'iokit', 'bsd', 'libkern', 'pexpert', 'security', 'san'):
            for path in sorted((XNU / top).rglob('*')):
                name = str(path.relative_to(XNU))
                if path.suffix not in ('.c', '.cpp', '.h') or not path.is_file() or re.match(
                        r'osfmk/(arm/pmap/|arm64/sptm/|x86_64/|i386/|mach/i386/|tests/|vm/vm_tests\.c|vm/pmap\.h)', name):
                    continue
                raw = path.read_text(errors='replace')
                if 'wimg_bits' not in raw and not calls.search(raw) and not modes.search(raw):
                    continue
                source = code(raw)
                for match in [*calls.finditer(source), *modes.finditer(source)]:
                    start = source.rfind('\n', 0, match.start()) + 1
                    line = source[start:source.index('\n', match.start())]
                    if not line[0].isspace() and '=' not in line:
                        continue   # a definition or a declaration
                    if line.lstrip().startswith(('extern', '__private_extern__')):
                        continue
                    key = (name, re.sub(r'\W', '', match[0]))
                    found[key] = found.get(key, 0) + 1
        self.assertEqual(found, {
            # begin and end around each (the model runs them)
            ('osfmk/vm/vm_object.c', 'pmap_batch_set_cache_attributes'): 2,   # vm_object_change_wimg_mode, and the reaper (above)
            ('osfmk/vm/vm_pageout.c', 'PMAP_BATCH_SET_CACHE_ATTR'): 1,
            ('osfmk/vm/vm_resident.c', 'PMAP_SET_CACHE_ATTR'): 1,
            ('osfmk/vm/vm_resident.c', 'pmap_set_cache_attributes'): 1,
            ('osfmk/vm/vm_pageout.c', 'vm_object_set_pmap_cache_attr'): 1,
            ('osfmk/vm/vm_map.c', 'vm_object_change_wimg_mode'): 1,
            ('osfmk/vm/vm_memory_entry.c', 'vm_object_change_wimg_mode'): 2,
            # the mode of an object that has no pages of its own yet, or whose pages are the device's
            ('osfmk/vm/vm_object.c', 'wimg_bits'): 4,        # the template, change_wimg_mode, two objects of the MTE build
            ('osfmk/vm/vm_memory_entry.c', 'wimg_bits'): 1,  # mach_make_memory_entry's new object
            ('osfmk/vm/device_vm.c', 'wimg_bits'): 1,
            ('osfmk/vm/vm_pageout.c', 'wimg_bits'): 2,       # the stand-in object of a UPL that is not wired for I/O
            ('osfmk/vm/vm_map.c', 'wimg_bits'): 1,           # MTE
            ('osfmk/vm/vm_kern.c', 'wimg_bits'): 1,          # MTE
            ('osfmk/vm/vm_object_xnu.h', 'wimg_bits'): 1,    # MTE
            # kernel virtual addresses mapped by hand: no VM object's wired surface
            ('osfmk/device/iokit_rpc.c', 'pmap_set_cache_attributes'): 1,
            ('iokit/Kernel/IOLib.cpp', 'IOMapPages'): 1,
            ('iokit/Kernel/IOHibernateIO.cpp', 'IOMapPages'): 1,
        })

    def test_drivers(self):
        """Our kexts: the GPU's own memory is the only one whose attributes a driver sets behind the VM's back. An imported surface is
        not among it (NativeAdreno: makeWriteCombined is skipped for `imported_`)."""
        setters = ('pmap_set_cache_attributes', 'pmap_batch_set_cache_attributes', 'IOSetProcessorCacheMode', 'IOMapPages')
        listed = subprocess.run(['git', 'grep', '-lwF', *(word for name in setters for word in ('-e', name)), '--', 'package'],
                                env=GIT_ENV, cwd=REPO, capture_output=True, text=True, check=True).stdout.split()
        users = {}
        for path in listed:
            # A call, not the `extern "C" void` declaration of the function.
            calls = re.findall(rf'(?<!void )\b({"|".join(setters)})\s*\(', code((REPO / path).read_text()))
            if '/tests/' not in path and calls:
                users[path] = calls
        self.assertEqual(users, {'package/PianoA830/adreno830/NativeAdrenoCpu.cpp': ['pmap_set_cache_attributes'] * 2})

    def test_no_vtable_change(self):
        for header in ('IOMemoryDescriptor.h', 'IOSubMemoryDescriptor.h', 'IOMultiMemoryDescriptor.h'):
            lines = [line for line in text(f'iokit/IOKit/{header}').splitlines() if 'getWimgGeneration' in line]
            self.assertTrue(lines)
            self.assertFalse([line for line in lines if 'virtual' in line])

    def test_kpi_copy(self):
        """The drivers' declaration is the kernel's, and the compiler of IOMemoryDescriptor.cpp sees it, whatever HAS_MTE is."""
        self.assertIn('\tpiano_vm_kpi.h \\\n', text('osfmk/arm64/Makefile'))
        self.assertIn('#endif /* HAS_MTE */\n#include <arm64/piano_vm_kpi.h>\n', text('iokit/Kernel/IOMemoryDescriptor.cpp'))
        declaration = 'uint64_t piano_memory_wimg_generation(IOMemoryDescriptor *memory);'
        self.assertIn('extern ' + declaration, text('osfmk/arm64/piano_vm_kpi.h'))
        self.assertIn(declaration, (REPO / 'package/include/PianoRam.h').read_text())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('xnu', type=Path)
    parser.add_argument('--sanitize')
    options, rest = parser.parse_known_args()
    XNU, SANITIZE = options.xnu.resolve(strict=True), options.sanitize
    unittest.main(argv=['test-piano-wimg-generation.py', *rest])
