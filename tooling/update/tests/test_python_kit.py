#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests of the Python that piano-update brings along (tooling/update/python), as configs/userland.toml installs it (W-617)."""
import ast
import http.server
import json
import os
from pathlib import Path
import re
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import tomllib
import unittest

UPDATE = Path(__file__).resolve().parents[1]
REPO = UPDATE.parents[1]
HOME = '/usr/local/libexec/piano-update/python/'


def install_kit(root):
    """The kit's Python below ROOT, at the places and with the modes of the manifest: its program."""
    rows = {row['dest'][len(HOME):]: row for unit in tomllib.loads((REPO / 'configs/userland.toml').read_text())['unit']
            for row in unit.get('file', ()) if row['dest'].startswith(HOME)}
    place = Path(f'{root}{HOME}')
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([sys.executable, UPDATE / 'python/build', f'{tmp}/made'], check=True)
        for name, row in rows.items():
            source = REPO / row['source'] if 'source' in row else Path(tmp, 'made', Path(row['output']).relative_to('out/piano-python'))
            (place / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, place / name)
            (place / name).chmod(int(row['mode'], 8))
    return place / 'bin/python3'


def imported(source):
    """The modules a Python text imports, wherever in it."""
    for node in ast.walk(ast.parse(source)):
        if isinstance(node, ast.Import):
            yield from (name.name for name in node.names)
        elif isinstance(node, ast.ImportFrom):
            yield node.module
            yield from (f'{node.module}:{name.name}' for name in node.names)


class PythonKit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='piano-python-kit-')
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name).resolve()
        cls.python = install_kit(cls.root / 'kit')

    def run_kit(self, *args, **options):
        return subprocess.run([self.python, '-IB', *args], capture_output=True, text=True, **options)

    def files(self):
        return sorted(str(path) for path in (self.root / 'kit').rglob('*'))

    def test_has_what_the_scripts_import(self):
        """A script that piano-update runs imports a module the kit left out: put it back (LEFT_OUT, configs/userland.toml)."""
        shell = (UPDATE / 'piano-update.sh').read_text()
        inline = re.findall(r"\"\$PYTHON\" -IB - <<'PY'.*?\n(.*?)\nPY\n", shell, re.S)
        files = shell.count('"$PYTHON" -IB "$helper" ')   # stage_system.py
        self.assertEqual((len(inline), files), (1, shell.count('"$PYTHON"') - 1))
        names = sorted({name for text in (*inline, (UPDATE / 'stage_system.py').read_text()) for name in imported(text)})
        code = ('import importlib, json, sys\nfor name in json.loads(sys.argv[1]):\n    module, _, item = name.partition(":")\n'
                '    found = importlib.import_module(module)\n    if item and not hasattr(found, item):\n'
                '        importlib.import_module(f"{module}.{item}")\n'
                '"\\u00fc.example".encode("idna")\nprint("all")')
        done = self.run_kit('-c', code, json.dumps(names))
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, 'all\n', ''))

    def test_is_alone(self):
        """Neither the caller's variables and folder nor another Python's modules reach it, and it writes nothing beside itself."""
        before, folder = self.files(), self.root / 'folder'
        folder.mkdir()
        (folder / 'json.py').write_text('raise SystemExit("the folder\'s json.py")\n')
        done = self.run_kit('-c', 'import json, sys; print(json.dumps([sys.prefix, *sys.path]))', cwd=folder,
                            env={**os.environ, 'PYTHONPATH': str(folder), 'PYTHONHOME': str(folder), 'PYTHONPYCACHEPREFIX': str(folder)})
        self.assertEqual(done.returncode, 0, done.stderr)
        home = self.python.parents[1]
        self.assertEqual(json.loads(done.stdout), [str(home / part) for part in ('', 'lib/python314.zip', 'lib/python3.14',
                                                                                 'lib/python3.14/lib-dynload')])
        self.assertEqual(self.files(), before)

    def test_programs_need_only_macos(self):
        programs = [path for path in (self.root / 'kit').rglob('*') if path.is_file() and path.read_bytes()[:4] == b'\xcf\xfa\xed\xfe']
        self.assertGreater(len(programs), 1)
        for path in programs:
            libraries = [line.split()[0] for line in subprocess.check_output(['otool', '-L', path], text=True).splitlines()[1:]]
            self.assertEqual([name for name in libraries if not name.startswith(('/usr/lib/', '/System/Library/'))], [], path.name)
            subprocess.run(['codesign', '--verify', '--strict', path], check=True)

    def test_checks_certificates_against_macos(self):
        """stage_system.py's connections trust the roots macOS has in /etc/ssl/cert.pem, and no certificate that is not from them."""
        code = ('import runpy, ssl, sys\nstage = runpy.run_path(sys.argv[1])\n'
                'print(ssl.get_default_verify_paths().cafile, len(ssl.create_default_context().get_ca_certs()) > 50, flush=True)\n'
                'stage["build_opener"]({}).open(sys.argv[2], timeout=10)')
        cert, key = self.root / 'cert.pem', self.root / 'key.pem'
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=localhost',
                        '-addext', 'subjectAltName=DNS:localhost', '-keyout', key, '-out', cert], check=True, capture_output=True)
        server = http.server.HTTPServer(('127.0.0.1', 0), http.server.SimpleHTTPRequestHandler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        server.socket = context.wrap_socket(server.socket, server_side=True)
        server.handle_error = lambda *_: None
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        env = {name: value for name, value in os.environ.items() if not name.startswith('SSL_')}
        done = self.run_kit('-c', code, UPDATE / 'stage_system.py', f'https://localhost:{server.server_port}/', env=env)
        self.assertEqual(done.stdout, '/private/etc/ssl/cert.pem True\n', done.stderr)
        self.assertIn('CERTIFICATE_VERIFY_FAILED', done.stderr)


if __name__ == '__main__':
    unittest.main()
