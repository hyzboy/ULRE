#!/usr/bin/env python3
"""Fixture tests for explicit example CMake dependency checks."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from check_example_dependencies import check_repo

REPO_ROOT = Path(__file__).resolve().parents[2]


class ExampleDependencyCheckTests(unittest.TestCase):
    def configure_cmake_fixture(self, body: str) -> subprocess.CompletedProcess[str]:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        header = (
            "cmake_minimum_required(VERSION 3.28)\n"
            "project(examplelinkcheck LANGUAGES NONE)\n"
            'include("' + (REPO_ROOT / "cmake/module_link_checks.cmake").as_posix() + '")\n'
        )
        footer = 'include("' + (REPO_ROOT / "cmake/example_dependency_checks.cmake").as_posix() + '")\n'
        (root / "CMakeLists.txt").write_text(header + body + footer, encoding="utf-8")
        return subprocess.run(
            ["cmake", "-S", str(root), "-B", str(root / "build")],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
        )

    def test_cmake_fixture_rejects_aggregate_link(self):
        result = self.configure_cmake_fixture(
            "set(ULRE_ENABLE_SHADER_PROGRAM_BUILD ON)\n"
            "add_library(ULRE_Engine INTERFACE)\n"
            "add_library(ULRE::Engine ALIAS ULRE_Engine)\n"
            "file(WRITE \"${CMAKE_CURRENT_BINARY_DIR}/dummy.cpp\" \"int x;\\n\")\n"
            "add_library(Demo STATIC \"${CMAKE_CURRENT_BINARY_DIR}/dummy.cpp\")\n"
            "target_link_libraries(Demo PRIVATE ULRE::Engine)\n"
            "set_property(GLOBAL APPEND PROPERTY ULRE_DECLARED_EXAMPLE_TARGETS Demo)\n"
        )
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("Module boundary violation", output)

    def test_cmake_fixture_rejects_jolt_physics_in_off_form(self):
        result = self.configure_cmake_fixture(
            "set(ULRE_ENABLE_SHADER_PROGRAM_BUILD OFF)\n"
            "set(ULRE_ENABLE_JOLT OFF)\n"
            "add_library(ULRE.World.Physics INTERFACE)\n"
            "add_library(Demo INTERFACE)\n"
            "set_property(GLOBAL APPEND PROPERTY ULRE_DECLARED_EXAMPLE_TARGETS Demo)\n"
        )
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("OFF form must not define ULRE.World.Physics", output)

    def test_cmake_fixture_rejects_shader_build_in_off_form(self):
        result = self.configure_cmake_fixture(
            "set(ULRE_ENABLE_SHADER_PROGRAM_BUILD OFF)\n"
            "add_library(ULRE.ShaderProgramBuild INTERFACE)\n"
            "add_library(Demo INTERFACE)\n"
            "target_link_libraries(Demo INTERFACE ULRE.ShaderProgramBuild)\n"
            "set_property(GLOBAL APPEND PROPERTY ULRE_DECLARED_EXAMPLE_TARGETS Demo)\n"
        )
        output = result.stdout + result.stderr
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn("OFF form must not define ULRE.ShaderProgramBuild", output)

    def make_repo(self, cmake: str) -> Path:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        target = root / "example" / "Demo"
        target.mkdir(parents=True)
        (target / "Demo.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
        (target / "CMakeLists.txt").write_text(cmake, encoding="utf-8")
        return root

    def test_valid_declaration(self):
        root = self.make_repo(
            "ulre_example_project(Demo\n"
            "    SOURCES Demo.cpp\n"
            "    LIBS CMCore ULRE.Work\n"
            "    CAPABILITIES SHADER_PROGRAM_BUILD)\n"
        )
        self.assertEqual(check_repo(root), [])

    def test_aggregate_dependency_rejected(self):
        root = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS ULRE::Engine)\n"
        )
        self.assertTrue(any("forbidden aggregate" in e for e in check_repo(root)))

    def test_missing_libs_rejected(self):
        root = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp CAPABILITIES SHADER_PROGRAM_BUILD)\n"
        )
        self.assertTrue(any("LIBS must not be empty" in e for e in check_repo(root)))

    def test_unknown_capability_rejected(self):
        root = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS CMCore CAPABILITIES UNKNOWN)\n"
        )
        self.assertTrue(any("unknown capability" in e for e in check_repo(root)))

    def test_legacy_macro_call_rejected(self):
        root = self.make_repo(
            "CreateProject(Demo Demo.cpp)\n"
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS CMCore)\n"
        )
        self.assertTrue(any("legacy CreateProject" in e for e in check_repo(root)))

    def test_jolt_physics_requires_capability(self):
        root = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS ULRE.World.Physics)\n"
        )
        self.assertTrue(any("without JOLT capability" in e for e in check_repo(root)))
        root_with_cap = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS ULRE.World.Physics "
            "CAPABILITIES JOLT)\n"
        )
        self.assertEqual(check_repo(root_with_cap), [])

    def test_shader_program_build_requires_capability(self):
        root = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS ULRE.ShaderProgramBuild)\n"
        )
        self.assertTrue(any("without SHADER_PROGRAM_BUILD" in e for e in check_repo(root)))
        root_with_cap = self.make_repo(
            "ulre_example_project(Demo SOURCES Demo.cpp LIBS ULRE.ShaderProgramBuild "
            "CAPABILITIES SHADER_PROGRAM_BUILD)\n"
        )
        self.assertEqual(check_repo(root_with_cap), [])


if __name__ == "__main__":
    unittest.main()
