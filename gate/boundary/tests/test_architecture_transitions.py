#!/usr/bin/env python3
"""Fixture tests for registered temporary architecture transitions."""

from __future__ import annotations

import json
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]


class ArchitectureTransitionTests(unittest.TestCase):
    def configure(self, entries: list[dict]) -> subprocess.CompletedProcess[str]:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / "cmake").mkdir()
        (root / "cmake/architecture_transitions.json").write_text(
            json.dumps({"version": 1, "transitions": entries}), encoding="utf-8")
        (root / "inc").mkdir()
        (root / "inc/old.h").write_text("#pragma once\n#include <hgl/new.h>\n", encoding="utf-8")
        (root / "inc/new.h").write_text("#pragma once\n", encoding="utf-8")
        (root / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.28)\n"
            "project(transitioncheck LANGUAGES NONE)\n"
            f'include("{(REPO_ROOT / "cmake/architecture_transitions.cmake").as_posix()}")\n'
            "add_library(ULRE.New INTERFACE)\n"
            "add_library(ULRE.Legacy ALIAS ULRE.New)\n"
            "add_library(ULRE.Other INTERFACE)\n"
            "ulre_check_architecture_transitions()\n", encoding="utf-8")
        return subprocess.run(
            ["cmake", "-S", str(root), "-B", str(root / "build")],
            capture_output=True, text=True, encoding="utf-8", errors="replace")

    @staticmethod
    def entry(**overrides: object) -> dict:
        result = {
            "kind": "target", "legacy": "ULRE.Legacy", "replacement": "ULRE.New",
            "owner_task": "A01", "callers": ["example/Demo"], "removal_condition": "All callers use ULRE.New",
        }
        result.update(overrides)
        return result

    def test_empty_registry_passes(self):
        result = self.configure([])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_registered_alias_passes(self):
        result = self.configure([self.entry()])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_unregistered_non_alias_is_rejected(self):
        result = self.configure([self.entry(replacement="ULRE.Other")])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("must be an ALIAS", result.stdout + result.stderr)

    def test_missing_removal_condition_is_rejected(self):
        result = self.configure([self.entry(removal_condition="")])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("removal_condition", result.stdout + result.stderr)

    def test_empty_callers_are_rejected(self):
        result = self.configure([self.entry(callers=[])])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("at least one consumer", result.stdout + result.stderr)

    def test_header_forwarding_requires_include(self):
        entry = self.entry(kind="header", legacy="inc/old.h", replacement="inc/new.h",
                           replacement_include="hgl/missing.h")
        result = self.configure([entry])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("forwarding header does not include", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
