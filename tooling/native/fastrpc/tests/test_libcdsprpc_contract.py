#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the stable public libcdsprpc contract for DirectInfer and unmodified llama.cpp Hexagon HTP."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
FASTRPC = HERE.parent
REPO = FASTRPC.parents[2]

PUBLIC_HEADERS = (
    'remote.h',
    'remote64.h',
    'rpcmem.h',
    'dspqueue.h',
    'AEEStdDef.h',
    'AEEStdErr.h',
    'fastrpc_import.h',
)

REQUIRED_DLSYM_SYMBOLS = (
    'rpcmem_alloc',
    'rpcmem_alloc2',
    'rpcmem_free',
    'rpcmem_to_fd',
    'fastrpc_mmap',
    'fastrpc_munmap',
    'dspqueue_create',
    'dspqueue_close',
    'dspqueue_export',
    'dspqueue_write',
    'dspqueue_read',
    'dspqueue_read_noblock',
    'remote_handle64_open',
    'remote_handle64_invoke',
    'remote_handle64_close',
    'remote_handle_control',
    'remote_handle64_control',
    'remote_session_control',
    'fastrpc_import_readonly',
    'fastrpc_import_release',
    'fastrpc_window_map',
    'fastrpc_window_unmap',
    'fastrpc_window_map_domain',
    'fastrpc_window_unmap_domain',
)


PROBE_CPP = r"""
#include <AEEStdDef.h>
#include <AEEStdErr.h>
#include <dspqueue.h>
#include <fastrpc_import.h>
#include <remote.h>
#include <remote64.h>
#include <rpcmem.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

static const char *const kRequired[] = {
    "rpcmem_alloc",
    "rpcmem_alloc2",
    "rpcmem_free",
    "rpcmem_to_fd",
    "fastrpc_mmap",
    "fastrpc_munmap",
    "dspqueue_create",
    "dspqueue_close",
    "dspqueue_export",
    "dspqueue_write",
    "dspqueue_read",
    "dspqueue_read_noblock",
    "remote_handle64_open",
    "remote_handle64_invoke",
    "remote_handle64_close",
    "remote_handle_control",
    "remote_handle64_control",
    "remote_session_control",
};

int main(void) {
    // Unmodified llama.cpp htp-drv.cpp opens the bare SONAME "libcdsprpc.so".
    void *h = dlopen("libcdsprpc.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "dlopen(libcdsprpc.so) failed: %s\n", dlerror());
        return 1;
    }
    for (size_t i = 0; i < sizeof(kRequired) / sizeof(kRequired[0]); ++i) {
        dlerror();
        void *sym = dlsym(h, kRequired[i]);
        const char *err = dlerror();
        if (!sym || err) {
            fprintf(stderr, "missing required dlsym %s: %s\n", kRequired[i], err ? err : "null");
            dlclose(h);
            return 1;
        }
    }

    auto session_ctl = reinterpret_cast<decltype(&remote_session_control)>(dlsym(h, "remote_session_control"));
    remote_rpc_control_unsigned_module um = {CDSP_DOMAIN_ID, 1};
    if (session_ctl(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof(um)) != 0) {
        fprintf(stderr, "DSPRPC_CONTROL_UNSIGNED_MODULE failed\n");
        dlclose(h);
        return 1;
    }
    remote_rpc_effective_domain_id_t eff = {};
    eff.domain_name = const_cast<char *>(CDSP_DOMAIN_NAME);
    eff.domain_name_len = 4;
    if (session_ctl(FASTRPC_GET_EFFECTIVE_DOMAIN_ID, &eff, sizeof(eff)) != 0 ||
        eff.effective_domain_id != CDSP_DOMAIN_ID) {
        fprintf(stderr, "FASTRPC_GET_EFFECTIVE_DOMAIN_ID failed\n");
        dlclose(h);
        return 1;
    }
    const char *mod = "file:///libggml-htp-v79.so?htp_iface_skel_handle_invoke&_modver=1.0";
    char uri[160] = {};
    remote_rpc_get_uri_t get_uri = {};
    get_uri.domain_name = const_cast<char *>(CDSP_DOMAIN_NAME);
    get_uri.domain_name_len = 4;
    get_uri.module_uri = const_cast<char *>(mod);
    get_uri.module_uri_len = static_cast<uint32_t>(strlen(mod));
    get_uri.uri = uri;
    get_uri.uri_len = sizeof(uri);
    if (session_ctl(FASTRPC_GET_URI, &get_uri, sizeof(get_uri)) != 0 || strcmp(uri, mod) != 0) {
        fprintf(stderr, "FASTRPC_GET_URI failed\n");
        dlclose(h);
        return 1;
    }
    dlclose(h);
    return 0;
}
"""

PROBE_C = r"""
#include <AEEStdDef.h>
#include <AEEStdErr.h>
#include <dspqueue.h>
#include <fastrpc_import.h>
#include <remote.h>
#include <remote64.h>
#include <rpcmem.h>

int check_headers_c11(void) {
    return CDSP_DOMAIN_ID == 3 ? 0 : 1;
}
"""


class LibCdsprpcPublicContract(unittest.TestCase):
    def test_staged_dylib_symlink_headers_and_dlsym_surface(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            root = Path(tmpdir)
            libdir = root / 'usr/local/lib'
            incdir = root / 'usr/local/include/piano-fastrpc'
            libdir.mkdir(parents=True)
            incdir.mkdir(parents=True)

            dylib = libdir / 'libcdsprpc.dylib'
            subprocess.run(['bash', str(FASTRPC / 'build-fastrpc.sh'), str(dylib), 'dylib'],
                           cwd=REPO, check=True)
            self.assertTrue(dylib.is_file())
            soname = libdir / 'libcdsprpc.so'
            soname.symlink_to('libcdsprpc.dylib')
            self.assertEqual(os.readlink(soname), 'libcdsprpc.dylib')

            for header in PUBLIC_HEADERS:
                shutil.copyfile(FASTRPC / 'include' / header, incdir / header)
            self.assertEqual(sorted(p.name for p in incdir.iterdir()), sorted(PUBLIC_HEADERS))

            nm = subprocess.check_output(['nm', '-gU', str(dylib)], text=True)
            exported = {line.split()[-1].removeprefix('_') for line in nm.splitlines() if line.strip()}
            for sym in REQUIRED_DLSYM_SYMBOLS:
                self.assertIn(sym, exported, f'libcdsprpc.dylib missing exported symbol {sym}')

            c_src = root / 'headers_only.c'
            c_src.write_text(PROBE_C, encoding='utf-8')
            subprocess.run(['xcrun', 'clang', '-arch', 'arm64', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', str(incdir), '-c', str(c_src), '-o', str(root / 'headers_only.o')],
                           check=True)

            cpp_src = root / 'probe.cpp'
            cpp_src.write_text(PROBE_CPP, encoding='utf-8')
            probe_bin = root / 'probe'
            subprocess.run(['xcrun', 'clang++', '-arch', 'arm64', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                            '-I', str(incdir), str(cpp_src), '-o', str(probe_bin)],
                           check=True)
            env = {**os.environ, 'DYLD_FALLBACK_LIBRARY_PATH': f'{libdir}:/usr/local/lib:/usr/lib'}
            subprocess.run([str(probe_bin)], env=env, check=True)

    def test_userland_manifest_declares_public_fastrpc_layout(self):
        sys.path.insert(0, str(REPO / 'tooling/userland'))
        import stage

        plan = stage.load_manifest(REPO / 'configs/userland.toml')
        units = {u['name']: u for u in plan['units']}
        self.assertIn('piano-fastrpc-tools', units)
        unit = units['piano-fastrpc-tools']
        files = {f['dest']: f for f in unit['files']}
        self.assertIn('/usr/local/lib/libcdsprpc.dylib', files)
        self.assertEqual(files['/usr/local/lib/libcdsprpc.dylib']['mode'], '0755')
        self.assertEqual(files['/usr/local/lib/libcdsprpc.dylib']['trust'], True)
        for header in PUBLIC_HEADERS:
            dest = f'/usr/local/include/piano-fastrpc/{header}'
            self.assertIn(dest, files)
            self.assertEqual(files[dest]['mode'], '0644')
            self.assertEqual(files[dest]['trust'], False)
        links = dict(unit.get('links', []))
        self.assertEqual(links.get('/usr/local/lib/libcdsprpc.so'), 'libcdsprpc.dylib')


if __name__ == '__main__':
    unittest.main()
