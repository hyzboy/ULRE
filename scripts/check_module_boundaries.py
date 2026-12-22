#!/usr/bin/env python3
"""Check render/scene/ECS module include boundaries from CMake manifests."""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections import defaultdict, deque
from pathlib import Path


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8-sig", errors="ignore")


def mask_comments(text: str, mask_strings: bool = False) -> str:
    """Replace comments (and optionally string/char literals) with spaces, keeping offsets/newlines."""
    out = list(text)
    i = 0
    n = len(text)
    in_string = None
    while i < n:
        c = text[i]
        if in_string is not None:
            if mask_strings and c not in ("\n", "\r"):
                out[i] = " "
            if c == "\\" and i + 1 < n:
                if mask_strings and text[i + 1] not in ("\n", "\r"):
                    out[i + 1] = " "
                i += 2
                continue
            if c == in_string:
                if mask_strings:
                    out[i] = " "
                in_string = None
            i += 1
            continue
        if c in ('"', "'"):
            in_string = c
            if mask_strings:
                out[i] = " "
            i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            out[i] = " "
            out[i + 1] = " "
            i += 2
            while i < n and text[i] not in ("\n", "\r"):
                out[i] = " "
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            out[i] = " "
            out[i + 1] = " "
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    out[i] = " "
                    out[i + 1] = " "
                    i += 2
                    break
                if text[i] not in ("\n", "\r"):
                    out[i] = " "
                i += 1
            continue
        i += 1
    return "".join(out)


MANIFEST_PATH = "cmake/module_manifests.cmake"
DECLARATION_RULES_PATH = "cmake/module_declaration_rules.json"
MANIFEST_LISTS = (
    "ULRE_WORLD_CORE_SOURCES",
    "ULRE_WORLD_CORE_HEADERS",
    "ULRE_WORLD_PHYSICS_SOURCES",
    "ULRE_WORLD_PHYSICS_HEADERS",
    "ULRE_CULL_DIAGNOSTICS_SOURCES",
    "ULRE_CULL_DIAGNOSTICS_HEADERS",
    "ULRE_ECS_CORE_SOURCES",
    "ULRE_ECS_CORE_HEADERS",
    "ULRE_ECS_RENDER_SOURCES",
    "ULRE_ECS_RENDER_HEADERS",
    "ULRE_ECS_RENDER_VULKAN_SOURCES",
    "ULRE_ECS_RENDER_VULKAN_HEADERS",
    "ULRE_SCENE_CORE_FILES",
    "ULRE_SCENE_ASSET_FILES",
    "ULRE_SCENE_VULKAN_FILES",
    "ULRE_SHADER_RUNTIME_CONTRACT_FILES",
    "ULRE_SHADER_COMPILER_FILES",
    "ULRE_SHADER_MATERIAL_DATA_FILES",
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
            if (not (
                    path.startswith(("src/ecs/", "inc/hgl/ecs/", "src/Scene/", "inc/hgl/scene/",
                                     "src/MtlData/", "src/ShaderCompiler/", "src/ShaderRuntimeContract/",
                                     "inc/hgl/mtl/", "inc/hgl/common/"))
                    or path == "inc/hgl/ShaderCompilerAPI.h")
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
        ("src/ecs/render", SOURCE_SUFFIXES),
        ("src/ecs/support", SOURCE_SUFFIXES),
        ("src/ecs/systems", SOURCE_SUFFIXES),
        ("src/Scene", SOURCE_SUFFIXES),
        ("src/MtlData", SOURCE_SUFFIXES),
        ("src/ShaderCompiler", SOURCE_SUFFIXES),
        ("src/ShaderRuntimeContract", SOURCE_SUFFIXES),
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
    for name in _inc_re.findall(mask_comments(read(path))):
        resolved = resolve_include(repo, path, name.replace("\\", "/"))
        if resolved is not None:
            resolved_list.append(resolved)
    _direct_includes[path] = resolved_list
    return resolved_list


BASELINE_PATH = "cmake/module_boundaries_baseline.json"


def forbidden_sdk_includes(repo: Path, start: Path,
                           include_prefixes: list[str]) -> list[tuple[list[str], str, int]]:
    """Return (repository include chain, forbidden header name, line) for direct and transitive includes."""
    root = start.resolve()
    root_name = repo_relative(repo, root) or str(root)
    queue = deque([(root, [root_name])])
    seen = {root}
    results: list[tuple[list[str], str, int]] = []
    while queue:
        node, chain = queue.popleft()
        text = read(node)
        masked = mask_comments(text)
        for match in _inc_re.finditer(masked):
            name = match.group(1).replace("\\", "/")
            if any(name.startswith(prefix) for prefix in include_prefixes):
                line = text.count("\n", 0, match.start()) + 1
                results.append((chain, name, line))
                continue
            resolved = resolve_include(repo, node, name)
            if resolved is not None and resolved.resolve() not in seen:
                seen.add(resolved.resolve())
                queue.append((resolved.resolve(),
                              chain + [repo_relative(repo, resolved) or str(resolved)]))
    return results


def load_declaration_rules(repo: Path) -> list[dict]:
    path = repo / DECLARATION_RULES_PATH
    if not path.is_file():
        return []
    try:
        data = json.loads(read(path))
    except ValueError as error:
        raise RuntimeError(f"invalid declaration-rules config: {error}") from error
    if data.get("version") != 1 or not isinstance(data.get("rules"), list):
        raise RuntimeError(f"invalid declaration-rules config: {DECLARATION_RULES_PATH}")
    return data["rules"]


def check_declaration_rules(repo: Path, manifests: dict[str, list[str]], rules: list[dict]) -> list[str]:
    errors: list[str] = []
    for rule in rules:
        target = rule.get("target", "<unnamed>")
        paths: set[str] = set()
        for manifest_name in rule.get("manifest_lists", []):
            if manifest_name not in manifests:
                errors.append(f"{target}: unknown manifest list {manifest_name}")
            else:
                paths.update(manifests[manifest_name])
        for pattern in rule.get("globs", []):
            paths.update(p.relative_to(repo).as_posix() for p in repo.glob(pattern) if p.is_file())
        paths.update(rule.get("files", []))

        if not paths:
            errors.append(f"{target}: declaration rule resolved to no files")

        include_prefixes = rule.get("forbid_sdk_includes", [])
        type_regexes = rule.get("forbid_type_regexes", [])
        compiled = []
        for expr in type_regexes:
            try:
                compiled.append((expr, re.compile(expr)))
            except re.error as error:
                errors.append(f"{target}: invalid forbid_type_regexes expression {expr!r}: {error}")

        for rel in sorted(paths):
            path = repo / rel
            if not path.is_file():
                errors.append(f"{target}: missing file {rel}")
                continue
            text = read(path)
            if include_prefixes:
                for chain, normalized, line in forbidden_sdk_includes(repo, path, include_prefixes):
                    location = chain[-1]
                    if len(chain) == 1:
                        errors.append(f"{target}: {location}:{line} includes forbidden SDK header {normalized}")
                    else:
                        path_text = " -> ".join(chain + [normalized])
                        errors.append(
                            f"{target}: {location}:{line} includes forbidden SDK header {normalized} "
                            f"(via {path_text})")
            if compiled:
                masked = mask_comments(text, mask_strings=True)
                for expr, regex in compiled:
                    for match in regex.finditer(masked):
                        line = masked.count("\n", 0, match.start()) + 1
                        errors.append(
                            f"{target}: {rel}:{line} declares/uses forbidden type `{match.group(0)}` (rule {expr})")
    return errors


def load_baseline(repo: Path) -> dict:
    path = repo / BASELINE_PATH
    if not path.is_file():
        return {"version": 1, "exceptions": {}}
    data = json.loads(read(path))
    if data.get("version") != 1 or not isinstance(data.get("exceptions"), dict):
        raise RuntimeError(f"invalid boundary baseline: {BASELINE_PATH}")
    return data


def repo_relative(repo: Path, path: Path) -> str | None:
    try:
        return path.resolve().relative_to(repo.resolve()).as_posix()
    except (OSError, ValueError):
        return None


def forbidden_reason(repo: Path, path: Path, forbidden: list[str], forbidden_resolved: set[Path]) -> str | None:
    rel = repo_relative(repo, path)
    if rel is None:
        return None
    if any(pattern in ("/" + rel) for pattern in forbidden):
        return rel
    if path.resolve() in forbidden_resolved:
        return rel
    return None


def find_violations(repo: Path, start: Path, forbidden: list[str],
                    forbidden_resolved: set[Path]) -> dict[str, list[str]]:
    """Return first BFS include chain for each forbidden endpoint reachable from start."""
    root = start.resolve()
    results: dict[str, list[str]] = {}
    queue = deque([(root, [root])])
    seen = {root}
    while queue:
        node, chain = queue.popleft()
        for included in direct_includes(repo, node):
            included = included.resolve()
            reason = forbidden_reason(repo, included, forbidden, forbidden_resolved)
            if reason is not None and reason not in results:
                results[reason] = [repo_relative(repo, p) or str(p) for p in chain + [included]]
            if included not in seen:
                seen.add(included)
                queue.append((included, chain + [included]))
    return results


def path_edges_to_forbidden(repo: Path, start: Path, forbidden: list[str],
                            forbidden_resolved: set[Path]) -> set[tuple[str, str]]:
    """Return include edges lying on any path from start to a forbidden file."""
    closure = include_closure(repo, start)
    adjacency = {node: [dep.resolve() for dep in direct_includes(repo, node)] for node in closure}
    reverse: dict[Path, list[Path]] = defaultdict(list)
    targets = set()
    for node, deps in adjacency.items():
        if forbidden_reason(repo, node, forbidden, forbidden_resolved) is not None and node != start.resolve():
            targets.add(node)
        for dep in deps:
            if dep in closure:
                reverse[dep].append(node)
    can_reach = set(targets)
    queue = deque(targets)
    while queue:
        node = queue.popleft()
        for parent in reverse[node]:
            if parent not in can_reach:
                can_reach.add(parent)
                queue.append(parent)
    edges = set()
    for node in can_reach:
        for dep in adjacency[node]:
            if dep in can_reach:
                edges.add((repo_relative(repo, node) or "", repo_relative(repo, dep) or ""))
    return edges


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
    try:
        baseline = load_baseline(repo)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Module boundary baseline failed: {error}", file=sys.stderr)
        return 1

    scene_core = set(manifests["ULRE_SCENE_CORE_FILES"])
    scene_assets = set(manifests["ULRE_SCENE_ASSET_FILES"])
    scene_vulkan = set(manifests["ULRE_SCENE_VULKAN_FILES"])
    world_core = (set(manifests["ULRE_WORLD_CORE_SOURCES"])
                  | set(manifests["ULRE_WORLD_CORE_HEADERS"]))
    world_physics = (set(manifests["ULRE_WORLD_PHYSICS_SOURCES"])
                     | set(manifests["ULRE_WORLD_PHYSICS_HEADERS"]))
    ecs_core = set(manifests["ULRE_ECS_CORE_SOURCES"]) | set(manifests["ULRE_ECS_CORE_HEADERS"])
    ecs_render = set(manifests["ULRE_ECS_RENDER_SOURCES"]) | set(manifests["ULRE_ECS_RENDER_HEADERS"])
    ecs_render_vulkan = (set(manifests["ULRE_ECS_RENDER_VULKAN_SOURCES"])
                         | set(manifests["ULRE_ECS_RENDER_VULKAN_HEADERS"]))

    contract_files = {
        p.relative_to(repo).as_posix()
        for p in (repo / "inc/hgl/render/contracts").rglob("*")
        if p.is_file() and p.suffix.lower() in {".h", ".hpp", ".inl"}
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

    material_data_files = set(manifests["ULRE_SHADER_MATERIAL_DATA_FILES"])
    runtime_contract_files = set(manifests["ULRE_SHADER_RUNTIME_CONTRACT_FILES"])
    compiler_files = set(manifests["ULRE_SHADER_COMPILER_FILES"])
    material_owned = material_data_files | runtime_contract_files
    program_build_headers = {
        p.relative_to(repo).as_posix()
        for p in (repo / "inc/hgl/mtl").rglob("*")
        if p.is_file() and p.suffix.lower() in {".h", ".hpp", ".inl"}
    } - material_owned
    program_build_files = program_build_headers | {
        p.relative_to(repo).as_posix()
        for p in (repo / "src/MtlShaderBuild").rglob("*")
        if p.is_file() and p.suffix.lower() in {".h", ".hpp", ".cpp", ".c", ".inl"}
    }

    cases = [
        ("ULRE.Render.Contracts", contract_files, ["hgl/render/vulkan/", "hgl/scene/", "hgl/ecs/", "src/"], set(), False),
        ("ULRE.ShaderRuntimeContract", runtime_contract_files, ["hgl/render/vulkan/", "hgl/render/diagnostics/", "hgl/scene/", "hgl/ecs/", "src/Render/", "src/Scene/", "src/ecs/"], set(), False),
        ("ULRE.ShaderCompiler", compiler_files, ["hgl/render/vulkan/", "hgl/render/diagnostics/", "hgl/scene/vulkan/", "hgl/scene/core/", "hgl/scene/ssbo/", "hgl/ecs/", "src/Render/", "src/Scene/", "src/ecs/"], set(), False),
        ("ULRE.ShaderMaterialData", material_data_files, ["hgl/render/vulkan/", "hgl/render/diagnostics/", "hgl/scene/", "hgl/ecs/", "src/Render/", "src/Scene/", "src/ecs/"], set(), False),
        ("ULRE.ShaderProgramBuild", program_build_files, ["hgl/render/vulkan/", "hgl/render/diagnostics/", "hgl/scene/vulkan/", "hgl/ecs/", "src/Render/", "src/Scene/", "src/ecs/"], set(), False),
        # Shader/material is an existing lower data layer; B1/B2 shrink the temporary baseline to zero.
        ("ULRE.Render.Vulkan", render_vulkan, ["hgl/scene/", "hgl/ecs/", "hgl/render/diagnostics/", "src/Scene/", "src/ecs/", "src/Render/DebugBridge/"], set(), False),
        ("ULRE.Render.DebugBridge", debug_bridge, ["hgl/scene/", "src/Scene/"], set(), True),
        ("ULRE.Scene.Core", scene_core, ["hgl/render/vulkan/", "hgl/ecs/", "hgl/render/diagnostics/", "src/Render/", "src/ecs/"], scene_assets | scene_vulkan, False),
        ("ULRE.Asset.Data", scene_assets, ["hgl/render/vulkan/", "hgl/ecs/", "hgl/render/diagnostics/", "src/Render/", "src/ecs/"], scene_vulkan, False),
        ("ULRE.Scene.Vulkan", scene_vulkan, ["hgl/ecs/", "hgl/render/diagnostics/", "src/ecs/", "src/Render/DebugBridge/"], set(), False),
        ("ULRE.World.Core", world_core, ["hgl/render/vulkan/", "hgl/scene/", "hgl/render/diagnostics/", "src/Render/", "src/Scene/"], world_physics, False),
        ("ULRE.World.Physics", world_physics, ["hgl/render/vulkan/", "hgl/scene/", "hgl/render/diagnostics/", "src/Render/", "src/Scene/"], set(), False),
        ("ULRE.ECS.Core", ecs_core, ["hgl/render/vulkan/", "hgl/scene/", "hgl/render/diagnostics/", "src/Render/", "src/Scene/"], world_core | world_physics, False),
        ("ULRE.ECS.Render", ecs_render, ["hgl/render/vulkan/", "hgl/render/diagnostics/", "src/Render/"], scene_vulkan | ecs_render_vulkan | world_physics, False),
        ("ULRE.ECS.Render.Vulkan", ecs_render_vulkan, ["hgl/render/diagnostics/", "src/Render/DebugBridge/"], set(), False),
    ]

    errors: list[str] = []
    for target, files, forbidden, forbidden_files, direct_only in cases:
        forbidden_resolved = {(repo / p).resolve() for p in forbidden_files}
        exception = baseline["exceptions"].get(target, {})
        allowed_roots = exception.get("roots", {})
        allowed_edges = {tuple(edge) for edge in exception.get("edges", [])}
        used_roots: set[str] = set()
        used_edges: set[tuple[str, str]] = set()
        for rel in sorted(files):
            path = repo / rel
            if not path.is_file():
                errors.append(f"{target}: missing file {rel}")
                continue
            if direct_only:
                for included in direct_includes(repo, path.resolve()):
                    reason = forbidden_reason(repo, included, forbidden, forbidden_resolved)
                    if reason is not None and reason != rel:
                        errors.append(f"{target}: {rel} includes forbidden {reason}")
                continue

            violations = find_violations(repo, path, forbidden, forbidden_resolved)
            if not violations:
                continue
            if rel in allowed_roots:
                used_roots.add(rel)
                allowed_targets = set(allowed_roots[rel])
                for target_rel, chain in sorted(violations.items()):
                    if target_rel not in allowed_targets:
                        errors.append(f"{target}: new forbidden endpoint {target_rel} via {' -> '.join(chain)}")
                edges = path_edges_to_forbidden(repo, path, forbidden, forbidden_resolved)
                used_edges |= edges
                for edge in sorted(edges):
                    if edge not in allowed_edges:
                        errors.append(f"{target}: new forbidden path edge via {edge[0]} -> {edge[1]}")
            else:
                for target_rel, chain in sorted(violations.items()):
                    errors.append(f"{target}: {rel} includes forbidden {target_rel} via {' -> '.join(chain)}")

        for rel in sorted(set(allowed_roots) - used_roots):
            errors.append(f"{target}: stale baseline root {rel}; remove it from {BASELINE_PATH}")
        for edge in sorted(allowed_edges - used_edges):
            errors.append(f"{target}: stale baseline edge {edge[0]} -> {edge[1]}; remove it from {BASELINE_PATH}")

    try:
        declaration_rules = load_declaration_rules(repo)
    except (OSError, ValueError, RuntimeError) as error:
        errors.append(f"{DECLARATION_RULES_PATH}: {error}")
    else:
        errors.extend(check_declaration_rules(repo, manifests, declaration_rules))

    if errors:
        print("Module boundary check failed:", file=sys.stderr)
        for error in errors[:100]:
            print(f"  {error}", file=sys.stderr)
        if len(errors) > 100:
            print(f"  ... and {len(errors) - 100} more", file=sys.stderr)
        return 1

    print("Module boundary check passed "
          f"(Contracts={len(contract_files)}, Render.Vulkan={len(render_vulkan)}, "
          f"Scene.Core={len(scene_core)}, Asset.Data={len(scene_assets)}, Scene.Vulkan={len(scene_vulkan)}, "
          f"World.Core={len(world_core)}, World.Physics={len(world_physics)}, "
          f"ECS.Core={len(ecs_core)}, ECS.Render={len(ecs_render)}, ECS.Render.Vulkan={len(ecs_render_vulkan)}, "
          f"ShaderRuntimeContract={len(runtime_contract_files)}, ShaderCompiler={len(compiler_files)}, "
          f"ShaderMaterialData={len(material_data_files)}, ShaderProgramBuild={len(program_build_files)}).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
