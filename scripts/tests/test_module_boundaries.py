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
    "ULRE_WORLD_CORE_SOURCES", "ULRE_WORLD_CORE_HEADERS",
    "ULRE_WORLD_PHYSICS_SOURCES", "ULRE_WORLD_PHYSICS_HEADERS",
    "ULRE_CULL_DIAGNOSTICS_SOURCES", "ULRE_CULL_DIAGNOSTICS_HEADERS",
    "ULRE_ECS_CORE_SOURCES", "ULRE_ECS_CORE_HEADERS",
    "ULRE_ECS_RENDER_SOURCES", "ULRE_ECS_RENDER_HEADERS",
    "ULRE_ECS_RENDER_VULKAN_SOURCES", "ULRE_ECS_RENDER_VULKAN_HEADERS",
    "ULRE_SCENE_CORE_FILES", "ULRE_SCENE_ASSET_FILES", "ULRE_SCENE_VULKAN_FILES",
    "ULRE_SHADER_RUNTIME_CONTRACT_FILES", "ULRE_SHADER_COMPILER_FILES",
    "ULRE_SHADER_MATERIAL_DATA_FILES",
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
        self.core_headers: list[str] = []
        self.material_files: list[str] = []

    def add(self, rel: str, text: str) -> None:
        self.files[rel] = text

    def add_scene(self, rel: str) -> None:
        self.add(rel, "#pragma once\n")
        self.scene_files.append(rel)

    def add_core_header(self, rel: str, text: str) -> None:
        self.add(rel, text)
        self.core_headers.append(rel)

    def add_material(self, rel: str, text: str) -> None:
        self.add(rel, text)
        self.material_files.append(rel)

    def write(self) -> None:
        lines = []
        for name in MANIFEST_LISTS:
            lines.append(f"set({name}")
            if name == "ULRE_SCENE_CORE_FILES":
                for rel in self.scene_files:
                    lines.append(f'    "{rel}"')
            if name == "ULRE_ECS_CORE_HEADERS":
                for rel in self.core_headers:
                    lines.append(f'    "{rel}"')
            if name == "ULRE_SHADER_MATERIAL_DATA_FILES":
                for rel in self.material_files:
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

    def declaration_rules(self, rules: list[dict]) -> None:
        path = self.root / "cmake/module_declaration_rules.json"
        path.write_text(json.dumps({"version": 1, "rules": rules}), encoding="utf-8")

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

    def test_nested_contract_header_checked(self):
        fixture = self.fixture()
        fixture.add(
            "inc/hgl/render/contracts/nested/Bad.h",
            '#include "hgl/scene/Bad.h"\n',
        )
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("inc/hgl/render/contracts/nested/Bad.h", result.stderr)


class DeclarationRuleTests(unittest.TestCase):
    def fixture(self) -> BoundaryFixture:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        fixture = BoundaryFixture(root)
        fixture.add_scene("inc/hgl/scene/Bad.h")
        return fixture

    def test_forward_declaration_rule_rejects_vulkan_type(self):
        fixture = self.fixture()
        fixture.add_core_header(
            "inc/hgl/ecs/core/nested/Bad.h",
            "namespace hgl::render::vulkan { class RenderCmdBuffer; }\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ECS.Core",
            "manifest_lists": ["ULRE_ECS_CORE_HEADERS"],
            "forbid_type_regexes": [r"hgl::render::vulkan", r"\bVk[A-Z]\w*\b"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("inc/hgl/ecs/core/nested/Bad.h:1", result.stderr)
        self.assertIn("hgl::render::vulkan", result.stderr)

    def test_declaration_rule_ignores_comments_and_strings(self):
        fixture = self.fixture()
        fixture.add_core_header(
            "inc/hgl/ecs/core/Ok.h",
            "// class RenderCmdBuffer; VkDevice\nconst char *name = \"VkDevice\";\n/* hgl::render::vulkan::Texture */\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ECS.Core",
            "manifest_lists": ["ULRE_ECS_CORE_HEADERS"],
            "forbid_type_regexes": [r"hgl::render::vulkan::\w+", r"\bVk[A-Z]\w*\b"],
        }])
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_sdk_include_rule_rejects_vulkan_header(self):
        fixture = self.fixture()
        fixture.add_core_header(
            "inc/hgl/ecs/core/nested/Sdk.h",
            "#include <vulkan/vulkan.h>\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ECS.Core",
            "globs": ["inc/hgl/ecs/**/*.h"],
            "forbid_sdk_includes": ["vulkan/"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("Sdk.h:1", result.stderr)
        self.assertIn("forbidden SDK header vulkan/vulkan.h", result.stderr)

    def test_sdk_include_rule_ignores_commented_include(self):
        fixture = self.fixture()
        fixture.add_core_header(
            "inc/hgl/ecs/core/Commented.h",
            "// #include <vulkan/vulkan.h>\n/* #include <vulkan/vulkan.h> */\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ECS.Core",
            "manifest_lists": ["ULRE_ECS_CORE_HEADERS"],
            "forbid_sdk_includes": ["vulkan/"],
        }])
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_core_semantic_phase_and_group_rule_rejects_declarations(self):
        fixture = self.fixture()
        fixture.add_core_header(
            "inc/hgl/ecs/core/nested/BadSemantic.h",
            "enum class ExecutionPhase { TickInput };\nusing Group = SystemGroupID;\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ECS.Core",
            "manifest_lists": ["ULRE_ECS_CORE_HEADERS"],
            "forbid_type_regexes": [r"\bExecutionPhase\b", r"\bSystemGroupID\b"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("ExecutionPhase", result.stderr)
        self.assertIn("SystemGroupID", result.stderr)

    def test_core_semantic_include_rule_rejects_render_phase_header(self):
        fixture = self.fixture()
        fixture.add_core_header(
            "inc/hgl/ecs/core/nested/BadInclude.h",
            "#include <hgl/ecs/render/SystemPhases.h>\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ECS.Core",
            "manifest_lists": ["ULRE_ECS_CORE_HEADERS"],
            "forbid_sdk_includes": ["hgl/ecs/render/"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("forbidden SDK header hgl/ecs/render/SystemPhases.h", result.stderr)


class WorldAssemblyPublicHeaderRuleTests(unittest.TestCase):
    def fixture(self) -> BoundaryFixture:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        fixture = BoundaryFixture(root)
        fixture.add_scene("inc/hgl/scene/vulkan/GraphicsContext.h")
        return fixture

    def test_public_header_glob_rejects_scene_implementation_include(self):
        fixture = self.fixture()
        fixture.add(
            "inc/hgl/world/assembly/OffscreenWorld.h",
            "#include <hgl/scene/vulkan/GraphicsContext.h>\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.WorldAssembly.PublicHeaders",
            "globs": ["inc/hgl/world/assembly/**/*.h"],
            "forbid_sdk_includes": ["hgl/scene/"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("ULRE.WorldAssembly.PublicHeaders", result.stderr)
        self.assertIn("forbidden SDK header hgl/scene/vulkan/GraphicsContext.h", result.stderr)

    def test_public_header_glob_accepts_forward_declaration(self):
        fixture = self.fixture()
        fixture.add(
            "inc/hgl/world/assembly/OffscreenWorld.h",
            "namespace hgl::scene { class GraphicsContext; }\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.WorldAssembly.PublicHeaders",
            "globs": ["inc/hgl/world/assembly/**/*.h"],
            "forbid_sdk_includes": ["hgl/scene/"],
        }])
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)


class MaterialBoundaryTests(unittest.TestCase):
    def fixture(self) -> BoundaryFixture:
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        fixture = BoundaryFixture(root)
        fixture.add_scene("inc/hgl/scene/Bad.h")
        return fixture

    def test_material_indirect_scene_include_rejected(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/mtl/Indirect.h", '#include "hgl/scene/Bad.h"\n')
        fixture.add_material("inc/hgl/mtl/MaterialBad.h", '#include "Indirect.h"\n')
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "inc/hgl/mtl/MaterialBad.h -> inc/hgl/mtl/Indirect.h -> inc/hgl/scene/Bad.h",
            result.stderr,
        )

    def test_material_neutral_contract_include_passes(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/render/contracts/GlobalSSBOType.h", "#pragma once\nnamespace hgl::render { enum class GlobalSSBOType : unsigned char { PBRSurface = 1 }; }\n")
        fixture.add_material(
            "inc/hgl/mtl/Neutral.h",
            '#include <hgl/render/contracts/GlobalSSBOType.h>\nnamespace hgl::mtl { struct Neutral { hgl::render::GlobalSSBOType type; }; }\n',
        )
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_material_forward_declaration_rule_rejects_vulkan_type(self):
        fixture = self.fixture()
        fixture.add_material(
            "inc/hgl/mtl/BadForward.h",
            "namespace hgl::render::vulkan { class PhysicalDevice; }\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ShaderMaterialData",
            "manifest_lists": ["ULRE_SHADER_MATERIAL_DATA_FILES"],
            "forbid_type_regexes": [r"hgl::render::vulkan", r"\bVk[A-Z]\w*\b"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("inc/hgl/mtl/BadForward.h:1", result.stderr)
        self.assertIn("hgl::render::vulkan", result.stderr)

    def test_material_forward_declaration_rule_accepts_neutral_type(self):
        fixture = self.fixture()
        fixture.add_material(
            "inc/hgl/mtl/NeutralForward.h",
            "namespace hgl::mtl { struct MaterialRecipe; }\n",
        )
        fixture.declaration_rules([{
            "target": "ULRE.ShaderMaterialData",
            "manifest_lists": ["ULRE_SHADER_MATERIAL_DATA_FILES"],
            "forbid_type_regexes": [r"hgl::render::vulkan", r"\bVk[A-Z]\w*\b"],
        }])
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_material_indirect_sdk_include_rejected(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/mtl/SdkLeak.h", "#include <vulkan/vulkan.h>\n")
        fixture.add_material("inc/hgl/mtl/BadSdk.h", '#include "SdkLeak.h"\n')
        fixture.declaration_rules([{
            "target": "ULRE.ShaderMaterialData",
            "manifest_lists": ["ULRE_SHADER_MATERIAL_DATA_FILES"],
            "forbid_sdk_includes": ["vulkan/"],
        }])
        result = fixture.run_check()
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("forbidden SDK header vulkan/vulkan.h", result.stderr)
        self.assertIn("inc/hgl/mtl/BadSdk.h -> inc/hgl/mtl/SdkLeak.h -> vulkan/vulkan.h", result.stderr)

    def test_material_indirect_neutral_include_is_not_flagged_as_sdk(self):
        fixture = self.fixture()
        fixture.add("inc/hgl/mtl/NeutralMid.h", "#include <hgl/render/contracts/GlobalSSBOType.h>\n")
        fixture.add("inc/hgl/render/contracts/GlobalSSBOType.h", "#pragma once\n")
        fixture.add_material("inc/hgl/mtl/OkSdk.h", '#include "NeutralMid.h"\n')
        fixture.declaration_rules([{
            "target": "ULRE.ShaderMaterialData",
            "manifest_lists": ["ULRE_SHADER_MATERIAL_DATA_FILES"],
            "forbid_sdk_includes": ["vulkan/"],
        }])
        result = fixture.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
