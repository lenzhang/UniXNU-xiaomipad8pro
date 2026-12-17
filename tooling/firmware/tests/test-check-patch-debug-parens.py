#!/usr/bin/env python3
"""check-patch-debug-parens.py: the repo's firmware patches pass; a dropped ')' in a DEBUG statement fails (12-17, 7d554b70b)."""
import importlib.util, pathlib, subprocess, sys, tempfile, unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
TOOL = ROOT / 'tooling/firmware/check-patch-debug-parens.py'
spec = importlib.util.spec_from_file_location('lint', TOOL)
lint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lint)

GOOD = '''diff --git a/A.c b/A.c
@@ -1,2 +1,4 @@
 int f(void) {
+  DEBUG ((DEBUG_INFO, "a=%lu (x)\\n",
+          (UINT64)(Value), Ok ? "yes)" : "no"));
 }
'''
BAD = GOOD.replace('"no"));', '"no");')
CUT = '''diff --git a/A.c b/A.c
@@ -1,1 +1,2 @@
 int f(void) {
+  DEBUG ((DEBUG_INFO, "spans\\n",
'''

class PatchDebugParens(unittest.TestCase):
    def run_on(self, text):
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d) / 'x.patch'
            p.write_text(text)
            return lint.check(p)

    def test_balanced_statement_passes(self):
        self.assertEqual(self.run_on(GOOD), [])

    def test_dropped_paren_fails(self):
        errors = self.run_on(BAD)
        self.assertEqual(len(errors), 1)
        self.assertIn('paren depth 1', errors[0])

    def test_statement_cut_by_hunk_end_is_not_judged(self):
        self.assertEqual(self.run_on(CUT), [])

    def test_repo_patches_pass(self):
        r = subprocess.run([sys.executable, str(TOOL)], cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

if __name__ == '__main__':
    unittest.main()
