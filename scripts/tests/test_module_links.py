#!/usr/bin/env python3
"""Isolated regression tests for transitive CMake target-link boundary checks."""

from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

LINK_CHECK = (Path(__file__).resolve().parents[2] / "cmake/module_link_checks.cmake").as_posix()
HEADER = f"""cmake_minimum_required(VERSION 3.28)
project(linkcheck LANGUAGES NONE)
include("{LINK_CHECK}")
"""


class ModuleLinkCheckTests(unittest.TestCase):
    def configure(self, body: str) -> subprocess.CompletedProcess[str]:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / "CMakeLists.txt").write_text(HEADER + body, encoding="utf-8")
        return subprocess.run(
            ["cmake", "-S", str(root), "-B", str(root / "build")],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
        )

    def assert_violation(self, body: str, expected_path: str) -> None:
        result = self.configure(body)
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("Module boundary violation", output)
        self.assertIn(expected_path, output)

    def test_direct_link_libraries_property(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Root INTERFACE)\n"
            "set_target_properties(Root PROPERTIES LINK_LIBRARIES ULRE.Forbidden)\n"
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> ULRE.Forbidden",
        )

    def test_direct_interface_link(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Root INTERFACE)\n"
            "target_link_libraries(Root INTERFACE ULRE.Forbidden)\n"
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> ULRE.Forbidden",
        )

    def test_transitive_interface_link_reports_chain(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Mid INTERFACE)\n"
            "target_link_libraries(Mid INTERFACE ULRE.Forbidden)\n"
            "add_library(Root INTERFACE)\n"
            "target_link_libraries(Root INTERFACE Mid)\n"
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> Mid -> ULRE.Forbidden",
        )

    def test_static_private_link_reports_chain(self):
        self.assert_violation(
            'file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/dummy.cpp" "int boundary_dummy = 0;\\n")\n'
            "add_library(ULRE.Forbidden INTERFACE)\n"
            'add_library(Root STATIC "${CMAKE_CURRENT_BINARY_DIR}/dummy.cpp")\n'
            "target_link_libraries(Root PRIVATE ULRE.Forbidden)\n"
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> ULRE.Forbidden",
        )

    def test_alias_link_reports_real_target(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Hidden ALIAS ULRE.Forbidden)\n"
            "add_library(Root INTERFACE)\n"
            "target_link_libraries(Root INTERFACE Hidden)\n"
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> Hidden => ULRE.Forbidden",
        )

    def test_link_only_generator_expression(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Root INTERFACE)\n"
            'target_link_libraries(Root INTERFACE "$<LINK_ONLY:ULRE.Forbidden>")\n'
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> ULRE.Forbidden",
        )

    def test_nested_supported_generator_expressions(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Root INTERFACE)\n"
            'target_link_libraries(Root INTERFACE "$<LINK_ONLY:$<TARGET_NAME_IF_EXISTS:ULRE.Forbidden>>")\n'
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
            "Root -> ULRE.Forbidden",
        )

    def test_conditional_generator_expression_reports_unverifiable_target(self):
        result = self.configure(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Root INTERFACE)\n"
            'target_link_libraries(Root INTERFACE "$<$<CONFIG:Debug>:ULRE.Forbidden>")\n'
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
        )
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("cannot verify generator expression", output)
        self.assertIn("ULRE.Forbidden", output)

    def test_unrelated_external_generator_expression_not_rejected(self):
        result = self.configure(
            "add_library(Root INTERFACE)\n"
            'target_link_libraries(Root INTERFACE "$<$<BOOL:1>:SomeExternalLibrary>")\n'
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_alias_referencing_upward_assembly_target(self):
        self.assert_violation(
            "add_library(Root INTERFACE)\n"
            "add_library(Assembly INTERFACE)\n"
            "add_library(ULRE::Engine ALIAS Assembly)\n"
            'target_link_libraries(Root INTERFACE "$<LINK_ONLY:ULRE::Engine>")\n'
            'ulre_assert_no_link(Root "^ULRE::(Runtime|Engine)$")\n',
            "Root -> ULRE::Engine",
        )

    def test_interface_backflow_through_public_link_reports_chain(self):
        self.assert_violation(
            "add_library(ULRE.Forbidden INTERFACE)\n"
            "add_library(Backflow INTERFACE)\n"
            "target_link_libraries(Backflow INTERFACE ULRE.Forbidden)\n"
            "add_library(Consumer INTERFACE)\n"
            "target_link_libraries(Consumer INTERFACE Backflow)\n"
            'ulre_assert_no_link(Consumer "^ULRE\\\\.Forbidden$")\n',
            "Consumer -> Backflow -> ULRE.Forbidden",
        )

    def test_legal_narrow_interface_dependency_passes(self):
        result = self.configure(
            "add_library(ULRE.Allowed INTERFACE)\n"
            "add_library(Consumer INTERFACE)\n"
            "target_link_libraries(Consumer INTERFACE ULRE.Allowed)\n"
            'ulre_assert_no_link(Consumer "^ULRE\\\\.Forbidden$")\n',
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_legal_dependency_cycle_terminates(self):
        result = self.configure(
            "add_library(A INTERFACE)\n"
            "add_library(B INTERFACE)\n"
            "target_link_libraries(A INTERFACE B)\n"
            "target_link_libraries(B INTERFACE A)\n"
            "add_library(Root INTERFACE)\n"
            "target_link_libraries(Root INTERFACE A)\n"
            'ulre_assert_no_link(Root "^ULRE\\\\.Forbidden$")\n',
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
