#!/usr/bin/env python3
"""Validate explicit example dependency declarations and capability annotations."""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

SUPPORTED_CAPABILITIES = {"SHADER_PROGRAM_BUILD", "DEBUG_BRIDGE", "DEBUG_VIEW", "PROFILING", "JOLT"}
FORBIDDEN_LIBS = re.compile(r"^(ULRE::(Runtime|Engine)|ULRE_(Runtime|Engine)|ULRE\.(Runtime|Engine))$")
PROJECT_CALL = re.compile(r"ulre_example_project\s*\(([^)]*)\)", re.S)


def _uncommented(text: str) -> str:
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def _parse_call(arguments: str) -> dict[str, list[str]]:
    tokens = arguments.split()
    sections: dict[str, list[str]] = {"SOURCES": [], "LIBS": [], "CAPABILITIES": []}
    current = None
    for token in tokens[1:]:
        if token in sections:
            current = token
        elif current is None:
            return {"ERROR": [f"unexpected token before section: {token}"]}
        elif token in {"SOURCES", "LIBS", "CAPABILITIES"}:
            current = token
        else:
            sections[current].append(token)
    return sections


def check_repo(repo: Path) -> list[str]:
    errors: list[str] = []
    example = repo / "example"
    if not example.is_dir():
        return ["missing example directory"]

    seen: set[str] = set()
    for cmake_file in sorted(example.rglob("CMakeLists.txt")):
        raw = cmake_file.read_text(encoding="utf-8-sig", errors="replace")
        for lineno, line in enumerate(raw.splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("CreateProject("):
                errors.append(f"{cmake_file.relative_to(repo)}:{lineno}: legacy CreateProject is forbidden")

        text = _uncommented(raw)
        for match in PROJECT_CALL.finditer(text):
            line_start = text.rfind("\n", 0, match.start()) + 1
            line_prefix = text[line_start:match.start()]
            if "message(" in line_prefix or "function(" in line_prefix or "macro(" in line_prefix:
                continue
            block = match.group(0)
            name_match = re.match(r"ulre_example_project\s*\(\s*([^\s)]+)", block)
            if not name_match:
                errors.append(f"{cmake_file.relative_to(repo)}: malformed ulre_example_project call")
                continue
            name = name_match.group(1)
            if name.startswith("$") or "{" in name:
                continue
            if name in seen:
                errors.append(f"{cmake_file.relative_to(repo)}: duplicate example target {name}")
            seen.add(name)
            sections = _parse_call(match.group(1))
            if "ERROR" in sections:
                errors.extend(f"{cmake_file.relative_to(repo)} ({name}): {msg}" for msg in sections["ERROR"])
                continue
            if not sections["SOURCES"]:
                errors.append(f"{cmake_file.relative_to(repo)} ({name}): SOURCES must not be empty")
            if not sections["LIBS"]:
                errors.append(f"{cmake_file.relative_to(repo)} ({name}): LIBS must not be empty")
            for lib in sections["LIBS"]:
                if FORBIDDEN_LIBS.match(lib):
                    errors.append(f"{cmake_file.relative_to(repo)} ({name}): forbidden aggregate dependency {lib}")
                if lib == "ULRE.ShaderProgramBuild" and "SHADER_PROGRAM_BUILD" not in sections["CAPABILITIES"]:
                    errors.append(
                        f"{cmake_file.relative_to(repo)} ({name}): links ULRE.ShaderProgramBuild without "
                        "SHADER_PROGRAM_BUILD capability"
                    )
                if lib == "ULRE.World.Physics" and "JOLT" not in sections["CAPABILITIES"]:
                    errors.append(
                        f"{cmake_file.relative_to(repo)} ({name}): links ULRE.World.Physics without "
                        "JOLT capability"
                    )
            for cap in sections["CAPABILITIES"]:
                if cap not in SUPPORTED_CAPABILITIES:
                    errors.append(f"{cmake_file.relative_to(repo)} ({name}): unknown capability {cap}")
            if len(sections["CAPABILITIES"]) != len(set(sections["CAPABILITIES"])):
                errors.append(f"{cmake_file.relative_to(repo)} ({name}): duplicate capability")
            for source in sections["SOURCES"]:
                if any(marker in source for marker in ("${", "$<", "'", '"')):
                    continue
                source_path = (cmake_file.parent / source).resolve()
                if not source_path.exists():
                    errors.append(f"{cmake_file.relative_to(repo)} ({name}): missing source {source}")
    if not seen:
        errors.append("no explicit example targets found")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    errors = check_repo(args.repo_root.resolve())
    if errors:
        print("Example dependency check failed:")
        for error in errors:
            print(f"  - {error}")
        return 1
    print("Example dependency check passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
