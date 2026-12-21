#!/usr/bin/env python3
"""Isolated regression tests for transitive include checks and exact baseline shrinking."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "check_module_boundaries.py"
MANIFEST_LISTS = (
    "ULRE_ECS_CORE_SOURCES", "ULRE_ECS_CORE_HEADERS",
    "ULRE_ECS_RENDER_SOURCES", "ULRE_ECS_RENDER_HEADERS",
    "ULRE_ECS_RENDER_VULKAN_SOURCES", "ULRE_ECS_RENDER_VULKAN_HEADERS",
    "ULRE_SCENE_CORE_FILES", "ULRE_SCENE_ASSET_FILES", "ULRE_SCENE_VULKAN_FILES",
)


class BoundaryFixture:
    def __init__(self, root: Path):
        self.root = root
        for directory in (
            "cmake", "src/ecs/components", "src/ecs/core", "src/ecs/support", "src/ecs/systems",
            "inc/hgl/ecs", "src/Scene", "inc/hgl/scene", "inc/hgl/render/vulkan",
            "inc/hgl/render/contracts", "inc/hgl/render/diagnostics",
            "src/Render/Vulkan", "src/Render/DebugBridge",
        ):
            (root / directory).mkdir(parents=True, exist_ok=True)
        self.files: dict[str, str] = {}
        self.scene_files: list[str] = []

    def add(self, rel: str, text: str) -> None:
        self.files[rel] = text

    def add_scene(self, rel: str) -> None:
        self.add(rel, "#pragma once\n")
        self.scene_files.append(rel)

    def write(self) -> None:
        lines = []
        for name in MANIFEST_LISTS:
            lines.append(f"set({name}")
            if name == "ULRE_SCENE_CORE_FILES":
                for rel in self.scene_files:
                    lines.append(f'    "{rel}"')
            lines.append(")")
        (self.root / "cmake/module_manifests.cmake").write_text("\n".join(lines) + "\n", encoding="utf-8")
        for rel, text in self.files.items():
            path = self.root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")

    def baseline(self, roots: dict[str, list[str]], edges: list[list[str]]) -> None:
        data = {"version": 1, "exceptions": {"ULRE.Render.Vulkan": {"roots": roots, "edges": edges}}}
        (self.root / "cmake/module_boundaries_baseline.json").write_text(json.dumps(data), encoding="utf-8")

    def run_check(self) -> subprocess.CompletedProcess[str]:
        self.write()
        return subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--repo-root", str(self.root)],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
        )


class TransitiveIncludeTests(unittest.TestCase):
    def fixture(self) -> BoundaryFixture:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        fixture = BoundaryFixture(root)
        fixture.add_scene("inc/hgl/scene/Bad.h")
        fixture.add_scene("inc/hgl/scene/Bad2.h")
        return fixture

    def test_direct_violation_reports_path(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/render/vulkan/Root.h", '#include "hgl/scene/Bad.h"\n')
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Root.h -> inc/hgl/scene/Bad.h", result.stderr)

    def test_indirect_violation_reports_full_chain(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/render/vulkan/Root.h", '#include "Mid.h"\n')
        fixture.add("inc/hgl/render/vulkan/Mid.h", '#include "hgl/scene/Bad.h"\n')
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Root.h -> inc/hgl/render/vulkan/Mid.h -> inc/hgl/scene/Bad.h", result.stderr)

    def test_exact_baseline_allows_existing_path_only(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/render/vulkan/Root.h", '#include "Mid.h"\n')
        fixture.add("inc/hgl/render/vulkan/Mid.h", '#include "hgl/scene/Bad.h"\n')
        fixture.baseline(
            {"inc/hgl/render/vulkan/Root.h": ["inc/hgl/scene/Bad.h"],
             "inc/hgl/render/vulkan/Mid.h": ["inc/hgl/scene/Bad.h"]},
            [["inc/hgl/render/vulkan/Root.h", "inc/hgl/render/vulkan/Mid.h"],
             ["inc/hgl/render/vulkan/Mid.h", "inc/hgl/scene/Bad.h"]],
        )
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_new_endpoint_rejected_against_baseline(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/render/vulkan/Root.h", '#include "Mid.h"\n#include "hgl/scene/Bad2.h"\n')
        fixture.add("inc/hgl/render/vulkan/Mid.h", '#include "hgl/scene/Bad.h"\n')
        fixture.baseline(
            {"inc/hgl/render/vulkan/Root.h": ["inc/hgl/scene/Bad.h"],
             "inc/hgl/render/vulkan/Mid.h": ["inc/hgl/scene/Bad.h"]},
            [["inc/hgl/render/vulkan/Root.h", "inc/hgl/render/vulkan/Mid.h"],
             ["inc/hgl/render/vulkan/Mid.h", "inc/hgl/scene/Bad.h"],
             ["inc/hgl/render/vulkan/Root.h", "inc/hgl/scene/Bad2.h"]],
        )
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("new forbidden endpoint inc/hgl/scene/Bad2.h", result.stderr)

    def test_new_intermediate_detour_rejected(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/render/vulkan/Root.h", '#include "Mid.h"\n#include "Detour.h"\n')
        fixture.add("inc/hgl/render/vulkan/Mid.h", '#include "hgl/scene/Bad.h"\n')
        fixture.add("inc/hgl/render/vulkan/Detour.h", '#include "Mid.h"\n')
        fixture.baseline(
            {"inc/hgl/render/vulkan/Root.h": ["inc/hgl/scene/Bad.h"],
             "inc/hgl/render/vulkan/Mid.h": ["inc/hgl/scene/Bad.h"]},
            [["inc/hgl/render/vulkan/Root.h", "inc/hgl/render/vulkan/Mid.h"],
             ["inc/hgl/render/vulkan/Mid.h", "inc/hgl/scene/Bad.h"]],
        )
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("new forbidden path edge via inc/hgl/render/vulkan/Root.h -> inc/hgl/render/vulkan/Detour.h", result.stderr)


if __name__ == "__main__":
    unittest.main()
