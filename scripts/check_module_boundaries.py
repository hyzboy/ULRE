#!/usr/bin/env python3
"""Check render/scene/ECS module include boundaries from CMake manifests."""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8-sig", errors="ignore")


MANIFEST_PATH = "cmake/module_manifests.cmake"
MANIFEST_LISTS = (
    "ULRE_ECS_CORE_SOURCES",
    "ULRE_ECS_CORE_HEADERS",
    "ULRE_ECS_RENDER_SOURCES",
    "ULRE_ECS_RENDER_HEADERS",
    "ULRE_ECS_RENDER_VULKAN_SOURCES",
    "ULRE_ECS_RENDER_VULKAN_HEADERS",
    "ULRE_SCENE_CORE_FILES",
    "ULRE_SCENE_ASSET_FILES",
    "ULRE_SCENE_VULKAN_FILES",
)
SOURCE_SUFFIXES = {".h", ".hpp", ".cpp", ".c", ".inl"}


def load_manifest(repo: Path) -> dict[str, list[str]]:
    text = read(repo / MANIFEST_PATH)
    lists: dict[str, list[str]] = {}
    for name in MANIFEST_LISTS:
        match = re.search(rf"(?ms)^set\({name}\s+(.*?)^\)\s*$", text)
        if not match:
            raise RuntimeError(f"missing CMake manifest list: {name}")
        lists[name] = re.findall(r'"([^"]+)"', match.group(1))
    return lists


def validate_manifest(repo: Path, lists: dict[str, list[str]]) -> list[str]:
    errors: list[str] = []
    owners: dict[str, str] = {}
    for name in MANIFEST_LISTS:
        for rel in lists.get(name, []):
            path = rel.replace("\\", "/")
            if (not path.startswith(("src/ecs/", "inc/hgl/ecs/", "src/Scene/", "inc/hgl/scene/"))
                    or ".." in path.split("/")):
                errors.append(f"{name}: invalid repository path {rel}")
            if Path(path).suffix.lower() not in SOURCE_SUFFIXES:
                errors.append(f"{name}: unsupported source suffix {rel}")
            if path in owners:
                errors.append(f"duplicate file {path} in {owners[path]} and {name}")
            else:
                owners[path] = name
            if not (repo / path).is_file():
                errors.append(f"{name}: missing file {path}")

    scan_roots = (
        ("src/ecs/components", SOURCE_SUFFIXES),
        ("src/ecs/core", SOURCE_SUFFIXES),
        ("src/ecs/support", SOURCE_SUFFIXES),
        ("src/ecs/systems", SOURCE_SUFFIXES),
        ("src/Scene", SOURCE_SUFFIXES),
        ("inc/hgl/ecs", {".h", ".hpp", ".inl"}),
        ("inc/hgl/scene", {".h", ".hpp", ".inl"}),
    )
    for scan_root, suffixes in scan_roots:
        for path in (repo / scan_root).rglob("*"):
            if not path.is_file() or path.suffix.lower() not in suffixes:
                continue
            if "InlineGeometry" in path.parts:
                continue
            rel = path.relative_to(repo).as_posix()
            if rel not in owners:
                errors.append(f"unregistered source file {rel} (assign it to exactly one manifest list)")
    return errors


def resolve_include(repo: Path, current: Path, name: str) -> Path | None:
    inc = repo / "inc"
    if name.startswith("hgl/"):
        candidates = [inc / name, repo / name]
    else:
        candidates = [current.parent / name, repo / name, inc / name]
    for candidate in candidates:
        try:
            resolved = candidate.resolve()
        except OSError:
            continue
        if resolved.is_file() and resolved.suffix.lower() in {".h", ".hpp", ".inl"}:
            return resolved
    return None


_direct_includes: dict[Path, list[Path]] = {}
_closure_cache: dict[Path, set[Path]] = {}
_inc_re = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)


def direct_includes(repo: Path, path: Path) -> list[Path]:
    cached = _direct_includes.get(path)
    if cached is not None:
        return cached
    resolved_list: list[Path] = []
    for name in _inc_re.findall(read(path)):
        resolved = resolve_include(repo, path, name.replace("\\", "/"))
        if resolved is not None:
            resolved_list.append(resolved)
    _direct_includes[path] = resolved_list
    return resolved_list


def include_closure(repo: Path, start: Path) -> set[Path]:
    start = start.resolve()
    cached = _closure_cache.get(start)
    if cached is not None:
        return cached
    seen: set[Path] = set()
    stack = [start]
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        if current.suffix.lower() not in {".h", ".hpp", ".inl", ".cpp", ".c"}:
            continue
        sub = _closure_cache.get(current)
        if sub is not None:
            seen |= sub
            continue
        stack.extend(direct_includes(repo, current))
    _closure_cache[start] = seen
    return seen


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo-root", default=str(Path(__file__).resolve().parent.parent))
    args = parser.parse_args()
    repo = Path(args.repo_root).resolve()

    try:
        manifests = load_manifest(repo)
    except (OSError, RuntimeError) as error:
        print(f"Module manifest check failed: {error}", file=sys.stderr)
        return 1
    manifest_errors = validate_manifest(repo, manifests)
    if manifest_errors:
        print("Module manifest check failed:", file=sys.stderr)
        for error in manifest_errors:
            print(f"  {error}", file=sys.stderr)
        return 1

    scene_core = set(manifests["ULRE_SCENE_CORE_FILES"])
    scene_assets = set(manifests["ULRE_SCENE_ASSET_FILES"])
    scene_vulkan = set(manifests["ULRE_SCENE_VULKAN_FILES"])
    ecs_core = set(manifests["ULRE_ECS_CORE_SOURCES"]) | set(manifests["ULRE_ECS_CORE_HEADERS"])
    ecs_render = set(manifests["ULRE_ECS_RENDER_SOURCES"]) | set(manifests["ULRE_ECS_RENDER_HEADERS"])
    ecs_render_vulkan = (set(manifests["ULRE_ECS_RENDER_VULKAN_SOURCES"])
                         | set(manifests["ULRE_ECS_RENDER_VULKAN_HEADERS"]))

    contract_files = {
        p.relative_to(repo).as_posix()
        for p in (repo / "inc/hgl/render/contracts").glob("*.h")
    }
    render_vulkan = {
        p.relative_to(repo).as_posix()
        for root in (repo / "inc/hgl/render/vulkan", repo / "src/Render/Vulkan")
        for p in root.rglob("*")
        if p.is_file() and p.suffix.lower() in {".h", ".hpp", ".cpp", ".c", ".inl"}
    }
    debug_bridge = {
        p.relative_to(repo).as_posix()
        for root in (repo / "inc/hgl/render/diagnostics", repo / "src/Render/DebugBridge")
        for p in root.rglob("*")
        if p.is_file() and p.suffix.lower() in {".h", ".hpp", ".cpp", ".c", ".inl"}
    }

    cases = [
        ("ULRE.Render.Contracts", contract_files, ["hgl/render/vulkan/", "hgl/scene/", "hgl/ecs/", "src/"], set(), False),
        # Shader/material is an existing lower data layer; enforce no direct Scene/ECS/diagnostics include.
        ("ULRE.Render.Vulkan", render_vulkan, ["hgl/scene/", "hgl/ecs/", "hgl/render/diagnostics/", "src/Scene/", "src/ecs/", "src/Render/DebugBridge/"], set(), True),
        ("ULRE.Render.DebugBridge", debug_bridge, ["hgl/scene/", "src/Scene/"], set(), True),
        ("ULRE.Scene.Core", scene_core, ["hgl/render/vulkan/", "hgl/ecs/", "hgl/render/diagnostics/", "src/Render/", "src/ecs/"], scene_assets | scene_vulkan, False),
        ("ULRE.Scene.Assets", scene_assets, ["hgl/render/vulkan/", "hgl/ecs/", "hgl/render/diagnostics/", "src/Render/", "src/ecs/"], scene_vulkan, False),
        ("ULRE.Scene.Vulkan", scene_vulkan, ["hgl/ecs/", "hgl/render/diagnostics/", "src/ecs/", "src/Render/DebugBridge/"], set(), False),
        ("ULRE.ECS.Core", ecs_core, ["hgl/render/vulkan/", "hgl/scene/", "hgl/render/diagnostics/", "src/Render/", "src/Scene/"], set(), False),
        ("ULRE.ECS.Render", ecs_render, ["hgl/render/vulkan/", "hgl/render/diagnostics/", "src/Render/"], scene_vulkan | ecs_render_vulkan, False),
        ("ULRE.ECS.Render.Vulkan", ecs_render_vulkan, ["hgl/render/diagnostics/", "src/Render/DebugBridge/"], set(), False),
    ]

    errors: list[str] = []
    for target, files, forbidden, forbidden_files, direct_only in cases:
        forbidden_resolved = {(repo / p).resolve() for p in forbidden_files}
        for rel in sorted(files):
            path = repo / rel
            if not path.is_file():
                errors.append(f"{target}: missing file {rel}")
                continue
            inspected = direct_includes(repo, path.resolve()) if direct_only else include_closure(repo, path)
            for included in inspected:
                try:
                    inc_rel = included.relative_to(repo).as_posix()
                except ValueError:
                    continue
                if inc_rel == rel:
                    continue
                if any(pattern in ("/" + inc_rel) for pattern in forbidden):
                    errors.append(f"{target}: {rel} includes forbidden {inc_rel}")
                if included in forbidden_resolved:
                    errors.append(f"{target}: {rel} includes target-isolated {inc_rel}")

    if errors:
        print("Module boundary check failed:", file=sys.stderr)
        for error in errors[:100]:
            print(f"  {error}", file=sys.stderr)
        if len(errors) > 100:
            print(f"  ... and {len(errors) - 100} more", file=sys.stderr)
        return 1

    print("Module boundary check passed "
          f"(Contracts={len(contract_files)}, Render.Vulkan={len(render_vulkan)}, "
          f"Scene.Core={len(scene_core)}, Scene.Assets={len(scene_assets)}, Scene.Vulkan={len(scene_vulkan)}, "
          f"ECS.Core={len(ecs_core)}, ECS.Render={len(ecs_render)}, ECS.Render.Vulkan={len(ecs_render_vulkan)}).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
