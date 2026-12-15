#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

import subprocess
import sys
import unittest
from pathlib import Path


TOOLS = Path(__file__).resolve().parent
DIRECT = TOOLS.parent
FIXTURES = Path("tools/fixtures/objc_methods")


class ObjcMethodsTest(unittest.TestCase):
    def run_cli(self, *files):
        result = subprocess.run(
            [sys.executable, str(TOOLS / "objc_methods.py"), *map(str, files)],
            cwd=DIRECT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        return [tuple(row.split("\t")) for row in result.stdout.splitlines()]

    def assert_fixture(self, filename, *expected_methods):
        path = FIXTURES / filename
        expected_rows = [
            (class_name, selector, kind, f"{path}:{line}")
            for class_name, selector, kind, line in expected_methods
        ]
        self.assertEqual(self.run_cli(path), expected_rows)

    def test_zero_argument_instance_and_class_methods(self):
        self.assert_fixture(
            "basics.mm",
            ("Buffer", "clear", "instance", 8),
            ("Encoder", "begin", "instance", 4),
            ("Encoder", "create", "class", 3),
            ("Encoder", "wait", "instance", 2),
        )

    def test_category_in_include_file_belongs_to_its_class(self):
        self.assert_fixture(
            "category.inc",
            ("Encoder", "finish", "instance", 3),
            ("Encoder", "flush", "class", 2),
        )

    def test_superclass_and_ivar_blocks(self):
        self.assert_fixture(
            "ivars.mm",
            ("Counter", "count", "instance", 12),
            ("Derived", "value", "instance", 6),
        )

    def test_multiline_signature_reports_the_sign_line(self):
        self.assert_fixture(
            "multiline.inc",
            ("Queue", "enqueue:priority:context:", "instance", 2),
        )

    def test_block_function_pointer_and_protocol_types(self):
        self.assert_fixture(
            "types.inc",
            ("Queue", "submit:texture:transform:", "instance", 2),
        )

    def test_attributes_and_annotation_macros(self):
        self.assert_fixture(
            "annotations.inc",
            ("Resource", "copyObject", "instance", 13),
            ("Resource", "create", "class", 2),
            ("Resource", "setObject:callback:", "instance", 7),
        )

    def test_line_and_block_comments(self):
        self.assert_fixture(
            "comments.mm",
            ("Visible", "done", "instance", 16),
            ("Visible", "set:value:", "instance", 11),
        )

    def test_cpp_and_objc_literals(self):
        self.assert_fixture(
            "strings.mm",
            ("Visible", "done", "instance", 21),
            ("Visible", "write", "instance", 8),
        )

    def test_disabled_preprocessor_branches(self):
        self.assert_fixture(
            "conditionals.inc",
            ("Visible", "afterGuard", "instance", 26),
            ("Visible", "enabled", "class", 24),
        )

    def test_alternative_methods_share_the_rest_of_a_body(self):
        self.assert_fixture(
            "shared_body.inc",
            ("Encoder", "finish", "instance", 11),
            ("Encoder", "narrow", "instance", 7),
            ("Encoder", "wide", "instance", 5),
        )

    def test_parenthesized_literal_conditions(self):
        self.assert_fixture(
            "parenthesized_conditionals.inc",
            ("Encoder", "enabled", "instance", 9),
        )

    def test_splicing_happens_before_tokenization(self):
        self.assert_fixture(
            "spliced_directive.inc",
            ("Encoder", "enabled", "instance", 6),
        )

    def test_object_like_attribute_macro_before_parameter_name(self):
        self.assert_fixture(
            "parameter_annotation.inc",
            ("Resource", "take:other:", "instance", 3),
        )

    def test_pragma_operator_between_members(self):
        self.assert_fixture(
            "pragma_operator.inc",
            ("Encoder", "encode", "instance", 3),
        )

    def test_interface_and_protocol_declarations(self):
        self.assert_fixture("declarations.mm", ("RunnerImpl", "run", "instance", 12))

    def test_multiple_inputs_are_sorted_together(self):
        category = FIXTURES / "category.inc"
        basics = FIXTURES / "basics.mm"
        self.assertEqual(
            self.run_cli(category, basics),
            [
                ("Buffer", "clear", "instance", f"{basics}:8"),
                ("Encoder", "begin", "instance", f"{basics}:4"),
                ("Encoder", "create", "class", f"{basics}:3"),
                ("Encoder", "finish", "instance", f"{category}:3"),
                ("Encoder", "flush", "class", f"{category}:2"),
                ("Encoder", "wait", "instance", f"{basics}:2"),
            ],
        )

    def test_direct_sources(self):
        includes = sorted(path.name for path in DIRECT.glob("*.inc"))
        rows = self.run_cli("DirectMetal.mm", *includes)
        self.assertGreater(len(rows), 100)
        self.assertIn(
            ("NAMDirectTexture", "renderSurface:slice:", "instance", "DirectMetal.inc"),
            [(cls, selector, kind, location.rsplit(":", 1)[0])
             for cls, selector, kind, location in rows],
        )


if __name__ == "__main__":
    unittest.main()
