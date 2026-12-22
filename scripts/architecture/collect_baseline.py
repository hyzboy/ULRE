#!/usr/bin/env python3
"""Capture the CMake target graph and build switches used by architecture baselines."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
from pathlib import Path


def configure(repo: Path, build: Path, cmake_args: list[str]) -> None:
    query_dir = build / ".cmake" / "api" / "v1" / "query"
    query_dir.mkdir(parents=True, exist_ok=True)
    (query_dir / "codemodel-v2").touch()
    command = ["cmake", "-S", str(repo), "-B", str(build), "-G", "Visual Studio 18 2026", "-A", "x64"]
    vcpkg_root = os.environ.get("VCPKG_ROOT")
    if vcpkg_root:
        toolchain = Path(vcpkg_root) / "scripts" / "buildsystems" / "vcpkg.cmake"
        if toolchain.is_file():
            command.append(f"-DCMAKE_TOOLCHAIN_FILE={toolchain.as_posix()}")
    subprocess.run(command + cmake_args, check=True)


def collect(repo: Path, build: Path) -> dict:
    reply = build / ".cmake" / "api" / "v1" / "reply"
    indices = sorted(reply.glob("index-*.json"))
    if not indices:
        raise RuntimeError(f"no CMake file API reply under {reply}; run with --configure")
    index = json.loads(indices[-1].read_text(encoding="utf-8"))
    config_file = next(item["jsonFile"] for item in index["objects"]
                       if item["kind"] == "codemodel")
    config = json.loads((reply / config_file).read_text(encoding="utf-8"))
    cache = {}
    for line in (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="ignore").splitlines():
        if not line or line.startswith(("#", "//")) or "=" not in line or ":" not in line:
            continue
        key_type, value = line.split("=", 1)
        key, kind = key_type.split(":", 1)
        if kind in ("BOOL", "STRING", "FILEPATH") and (key.startswith("ULRE_") or key == "CMAKE_BUILD_TYPE"):
            cache[key] = value

    configuration = config["configurations"][0]
    ids = {target["id"]: target["name"] for target in configuration["targets"]}
    targets = {}
    for target in configuration["targets"]:
        info = json.loads((reply / target["jsonFile"]).read_text(encoding="utf-8"))
        if info.get("type") not in ("STATIC_LIBRARY", "SHARED_LIBRARY", "MODULE_LIBRARY",
                                    "EXECUTABLE", "INTERFACE_LIBRARY", "OBJECT_LIBRARY"):
            continue
        name = info["name"]
        if not (name.startswith("ULRE") or name in ("TestECSCoreBoundary", "TestHeadlessGameplayWorld")):
            continue
        includes = sorted({entry if isinstance(entry, str) else entry["path"]
                           for group in info.get("compileGroups", [])
                           for entry in group.get("includes", [])})
        targets[name] = {
            "type": info["type"],
            "artifacts": [artifact.get("path") for artifact in info.get("artifacts", [])],
            "dependencies": sorted(ids.get(dep["id"], dep["id"]) for dep in info.get("dependencies", [])),
            "sources": sorted(source["path"] for source in info.get("sources", [])),
            "include_directories": includes,
        }
    return {
        "repository": repo.resolve().as_posix(),
        "configuration": cache,
        "targets": dict(sorted(targets.items())),
    }


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--configure", action="store_true")
    parser.add_argument("--cmake-arg", action="append", default=[])
    args = parser.parse_args()
    repo = args.repo_root.resolve()
    build = args.build_dir.resolve()
    if args.configure:
        configure(repo, build, args.cmake_arg)
    data = collect(repo, build)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
