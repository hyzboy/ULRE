#!/usr/bin/env python3
"""Regression tests for the shared Render/Scene/ECS file-ownership manifest."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check_module_boundaries as boundaries


class ManifestValidationTests(unittest.TestCase):
    def make_repo(self, lists: dict[str, list[str]], disk_files: tuple[str, ...] = ()) -> Path:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for scan_root in (
            "src/ecs/components", "src/ecs/core", "src/ecs/support", "src/ecs/systems",
            "inc/hgl/ecs", "src/Scene", "inc/hgl/scene", "cmake",
        ):
            (root / scan_root).mkdir(parents=True, exist_ok=True)
        lines = []
        for name in boundaries.MANIFEST_LISTS:
            lines.append(f"set({name}")
            for rel in lists.get(name, []):
                lines.append(f'    "{rel}"')
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / rel).write_text("// fixture\n", encoding="utf-8")
            lines.append(")")
        (root / boundaries.MANIFEST_PATH).write_text("\n".join(lines) + "\n", encoding="utf-8")
        for rel in disk_files:
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_text("// fixture\n", encoding="utf-8")
        return root

    def test_valid_manifest_and_parser(self):
        root = self.make_repo({
            "ULRE_ECS_CORE_SOURCES": ["src/ecs/core/Foo.cpp"],
            "ULRE_SCENE_VULKAN_FILES": [
                "src/Scene/font/FontDataSourceWin.h",
                "src/Scene/font/FontDataSourceFreeType.h",
            ],
        })
        lists = boundaries.load_manifest(root)
        self.assertEqual(lists["ULRE_ECS_CORE_SOURCES"], ["src/ecs/core/Foo.cpp"])
        self.assertEqual(boundaries.validate_manifest(root, lists), [])

    def test_missing_listed_file(self):
        root = self.make_repo({})
        lists = boundaries.load_manifest(root)
        lists["ULRE_ECS_CORE_SOURCES"] = ["src/ecs/core/Missing.cpp"]
        errors = boundaries.validate_manifest(root, lists)
        self.assertTrue(any("missing file" in error for error in errors), errors)

    def test_unregistered_disk_file(self):
        root = self.make_repo({}, ("src/Scene/unowned.cpp", "inc/hgl/scene/unowned.h"))
        lists = boundaries.load_manifest(root)
        errors = boundaries.validate_manifest(root, lists)
        self.assertTrue(any("src/Scene/unowned.cpp" in error for error in errors), errors)
        self.assertTrue(any("inc/hgl/scene/unowned.h" in error for error in errors), errors)

    def test_duplicate_within_and_across_lists(self):
        root = self.make_repo({
            "ULRE_ECS_CORE_SOURCES": ["src/ecs/core/Dup.cpp", "src/ecs/core/Dup.cpp"],
            "ULRE_ECS_RENDER_SOURCES": ["src/ecs/core/Dup.cpp"],
        })
        lists = boundaries.load_manifest(root)
        errors = boundaries.validate_manifest(root, lists)
        self.assertEqual(sum("duplicate file src/ecs/core/Dup.cpp" in error for error in errors), 2, errors)


if __name__ == "__main__":
    unittest.main()
