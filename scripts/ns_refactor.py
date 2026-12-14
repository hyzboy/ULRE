#!/usr/bin/env python3
"""Phase A1 namespace migration: Vulkan backend -> hgl::vk.

Design (temporary, removed in Phase B):
  * Vulkan headers/sources declare `hgl::vk` instead of `hgl::graph`.
  * `inc/hgl/vk/VkFwd.h` holds forward declarations of all Vulkan types.
  * `inc/hgl/vk/VkCompat.h` (included at the end of every Vulkan public header)
    re-exposes `hgl::vk` names inside `hgl::graph` / `hgl::ecs` / ... so the
    existing unqualified references keep compiling, and pulls the still
    upper-layer types (ShaderStage, AssetAdmissionGate, ...) into `hgl::vk`.

Run: python scripts/ns_refactor.py a1 [--apply]

NOTE: this first-pass transformer is *not* the whole story. The following
post-steps were applied by hand after --apply and must be repeated (in order)
when re-running on a clean tree:

  1. In Vulkan headers/sources, qualify bare `mtl::X` -> `::hgl::graph::mtl::X`
     and `using namespace mtl;` -> `using namespace ::hgl::graph::mtl;`.
  2. Normalise `::::` / `hgl::hgl::` artefacts and strip stray UTF-8 BOM bytes
     that end up in the middle of a line.
  3. Remove `template<...> class StructView;` (and friends) forward
     declarations from non-Vulkan headers — they shadow `hgl::vk` templates.
  4. Qualify `friend class FooManager;` inside Vulkan classes to
     `friend class ::hgl::graph::FooManager;`, and `XxxTestAccess` to
     `::hgl::graph::XxxTestAccess`.
  5. VkFwd.h also needs a `namespace hgl::graph` block with SceneGraph
     forward declarations (CameraInfo, managers, Geometry*, TextureManager,
     VertexDataManager, ...) plus the matching `using` lines in `hgl::vk`.
  6. Hand-written files: `inc/hgl/vk/Texture/GenMipmaps.h`,
     `VkCompat.h`, `VkCompatGraphTypes.h` (do not add SceneGraph entity types
     there — they collide with `hgl::ecs` under a using-directive).
  7. Keep `GetShaderStageName` / `GenerateMipmaps` declarations aligned with
     wherever their definitions ended up (see plan.md §3).
  8. Source-text contract tests (e.g. TestBufferHandleLifecycle) hard-code
     namespace footers — update `}//namespace hgl::graph` needles.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from dataclasses import dataclass, field

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
SKIP_PREFIXES = ("src/Tools/TexConv/", "src/Tools/GLTFConvert/")
SOURCE_EXTS = (".h", ".hpp", ".cpp", ".inl")

VK_DIRS = ("inc/hgl/vk/", "src/Vulkan/")

# Names that stay in hgl::graph (SceneGraph / contract layer) and are only
# forward-declared or aliased from the Vulkan tree.
GRAPH_OWNED = {
    "AssetAdmissionGate",
    "CameraInfo",
    "CopyBufferToImageInfo",
    "Geometry",
    "GeometryData",
    "GeometryDataBuffer",
    "GeometryDrawRange",
    "GeometryVertexFormat",
    "ShaderBufferDesc",
    "TextureManager",
    "VertexDataManager",
    "ViewportInfo",
    "EnvironmentProfile",
    "EnvProfileID",
    "kEnvProfileDefault",
    "kEnvProfileInvalid",
}

MARK = "// TEMPORARY A-phase namespace bridge"


def git_files(*paths: str) -> list[str]:
    out = subprocess.run(
        ["git", "ls-files", *paths], cwd=ROOT, capture_output=True, text=True, check=True
    ).stdout.splitlines()
    return [p for p in out if p.endswith(SOURCE_EXTS) and not p.startswith(SKIP_PREFIXES)]


def read(path: str) -> str:
    with open(path, encoding="utf-8", errors="ignore", newline="") as f:
        return f.read()


def write(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    text = re.sub(r'"(?:\\.|[^"\\])*"', '""', text)
    text = re.sub(r"'(?:\\.|[^'\\])*'", "''", text)
    return text


@dataclass
class Decls:
    kinds: dict[str, str] = field(default_factory=dict)       # name -> class/struct/enum
    templates: set[str] = field(default_factory=set)
    aliases: set[str] = field(default_factory=set)            # using X = ...
    files: dict[str, list[str]] = field(default_factory=dict)

    @property
    def class_struct(self) -> set[str]:
        return {n for n, k in self.kinds.items() if k in ("class", "struct") and n not in self.templates}

    @property
    def all(self) -> set[str]:
        return set(self.kinds) | self.aliases


def scan_decls() -> Decls:
    d = Decls()
    token = re.compile(
        r"namespace\s+([A-Za-z_][A-Za-z0-9_:]*)\s*\{"
        r"|template\s*<[^>]*>\s*(?:class|struct)\s+([A-Za-z_][A-Za-z0-9_]*)"
        r"|\b(class|struct|enum\s+class|enum)\s+([A-Za-z_][A-Za-z0-9_]*)"
        r"|\busing\s+([A-Za-z_][A-Za-z0-9_]*)\s*="
        r"|\{|\}"
    )
    for path in git_files("inc/hgl/vk"):
        text = strip_comments(read(os.path.join(ROOT, path)))
        depth = 0
        st: list[str] = []
        sd: list[int] = []
        for m in token.finditer(text):
            if m.group(1):
                for part in m.group(1).split("::"):
                    st.append(part)
                    sd.append(depth)
                    depth += 1
            elif m.group(2):
                if st[-2:] == ["hgl", "graph"] and depth == sd[-1] + 1:
                    d.templates.add(m.group(2))
                    d.kinds.setdefault(m.group(2), "class")
            elif m.group(4):
                if st[-2:] == ["hgl", "graph"] and depth == sd[-1] + 1:
                    kind = m.group(3).replace("enum class", "enum").strip()
                    d.kinds.setdefault(m.group(4), kind)
                    d.files.setdefault(m.group(4), []).append(path)
            elif m.group(5):
                if st[-2:] == ["hgl", "graph"] and depth == sd[-1] + 1:
                    d.aliases.add(m.group(5))
            elif m.group(0) == "{":
                depth += 1
            elif m.group(0) == "}":
                depth -= 1
                while sd and depth == sd[-1]:
                    st.pop()
                    sd.pop()
    return d


# ---------------------------------------------------------------------------
# Phase B helpers
# ---------------------------------------------------------------------------

# Trees whose own `mtl::` references stay unqualified after the B1 rename.
B_MTL_TREES = ("inc/hgl/mtl/", "src/MtlData/", "src/MtlShaderBuild/")

# Forward-declaration-only `namespace mtl` blocks nested inside another namespace.
FWD_MTL = re.compile(
    r"^([ \t]*)namespace[ \t]+(mtl(?:::(?:contract|detail)\b)?)[ \t]*\r?\n?[ \t]*\{\r?\n"
    r"((?:[ \t]*(?:class|struct|enum\s+class|enum)[ \t]+\w+[ \t]*;[ \t]*\r?\n)+)"
    r"[ \t]*\}[ \t]*(?://namespace[^\r\n]*)?\r?\n",
    re.M,
)
FWD_MTL_INLINE = re.compile(
    r"^([ \t]*)namespace[ \t]+(mtl(?:::(?:contract|detail)\b)?)[ \t]*\{[ \t]*"
    r"((?:(?:class|struct|enum\s+class|enum)[ \t]+\w+[ \t]*;[ \t]*)+)"
    r"\}[ \t]*(?://namespace[^\r\n]*)?\r?\n",
    re.M,
)

BARE_MTL = re.compile(r"(?<![\w:])mtl::")


def all_files(*paths: str) -> list[str]:
    """Walk the given roots (tracked *and* untracked files alike)."""
    out: list[str] = []
    for root in paths:
        base = os.path.join(ROOT, root)
        if os.path.isfile(base):
            out.append(root.replace("\\", "/"))
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in (".git", "build", "out", "node_modules")]
            for fn in filenames:
                if not fn.endswith(SOURCE_EXTS):
                    continue
                rel = os.path.relpath(os.path.join(dirpath, fn), ROOT).replace("\\", "/")
                out.append(rel)
    return sorted(p for p in set(out) if not p.startswith(SKIP_PREFIXES))


def insert_after_includes(text: str, block: str) -> str:
    lines = text.splitlines(keepends=True)
    last = max((i for i, l in enumerate(lines) if l.lstrip().startswith("#include")), default=-1)
    if last < 0:
        return block + text
    lines.insert(last + 1, "\n" + block)
    return "".join(lines)


def hoist_fwd_mtl(text: str) -> tuple[str, list[str]]:
    """Move fwd-decl-only `namespace mtl{}` blocks out to `namespace hgl::mtl{}`."""
    hoisted: list[str] = []

    def take(suffix: str, decls: str) -> None:
        body = "".join(
            "    " + d.strip() + "\n" for d in decls.splitlines() if d.strip()
        )
        hoisted.append(f"namespace hgl::{suffix}\n{{\n{body}}}\n")

    for pat in (FWD_MTL, FWD_MTL_INLINE):
        while True:
            m = pat.search(text)
            if not m:
                break
            take(m.group(2), m.group(3))
            text = text[: m.start()] + text[m.end():]

    if hoisted:
        text = insert_after_includes(text, "".join(hoisted))
    return text, hoisted


def b1_text(text: str) -> str:
    text = text.replace(
        "namespace hgl{namespace graph{namespace mtl{", "namespace hgl{namespace mtl{"
    )
    text = text.replace("}}}//namespace hgl::graph::mtl", "}}//namespace hgl::mtl")
    text = re.sub(
        r"namespace[ \t]+graph[ \t]*\{[ \t]*\r?\n?[ \t]*namespace[ \t]+mtl[ \t]*\{",
        "namespace hgl{ namespace mtl{",
        text,
    )
    text = re.sub(r"namespace[ \t]+hgl::graph::mtl\b", "namespace hgl::mtl", text)
    text = re.sub(r"namespace[ \t]+graph::mtl\b", "namespace hgl::mtl", text)
    text = re.sub(r"\bhgl::graph::mtl\b", "hgl::mtl", text)
    text = re.sub(r"(?<![\w:])::graph::mtl\b", "::hgl::mtl", text)
    text = re.sub(r"(?<![\w:])graph::mtl\b", "mtl", text)
    return text


SCENE_TREES = ("inc/hgl/scene/", "src/Scene/", "src/Scene/InlineGeometry/")
CONTRACT_TREES = ("inc/hgl/common/", "inc/hgl/graph/")

SCENE_SUBNAMESPACES = (
    "asset", "camera", "core", "data", "detail", "font", "generated", "geo",
    "mesh", "module", "render", "sky", "ssbo", "texture", "tile", "transform",
    "ubo", "inline_geometry",
)

# Declared outside the scanned trees but belong to the graphics contract layer.
CONTRACT_EXTRA = {"CameraInfo", "ViewportInfo", "HGL_UBO_BDA", "EnvironmentProfile"}

DECL_PAT = re.compile(
    r"\b(?:class|struct|enum\s+class|enum|union)\s+(?:[A-Z_][A-Z0-9_]*\s+)?([A-Za-z_]\w*)"
    r"|^\s*using\s+([A-Za-z_]\w*)\s*=",
    re.M,
)


def collect_names(prefixes: tuple[str, ...]) -> set[str]:
    names: set[str] = set()
    for path in all_files("inc", "src"):
        if not path.startswith(prefixes):
            continue
        text = strip_comments(read(os.path.join(ROOT, path)))
        for m in DECL_PAT.finditer(text):
            n = m.group(1) or m.group(2)
            if n:
                names.add(n)
    return names


def b2_text(text: str, name_alt: str, scene_file: bool) -> str:
    if scene_file:
        text = re.sub(r"namespace[ \t]+hgl::graph\b", "namespace hgl::scene", text)
        text = re.sub(
            r"namespace[ \t]+hgl[ \t]*\r?\n?[ \t]*\{[ \t]*\r?\n[ \t]*namespace[ \t]+graph\b",
            "namespace hgl\n{\n    namespace scene",
            text,
        )
        text = re.sub(r"namespace[ \t]+graph\b", "namespace scene", text)
        text = text.replace("}//namespace hgl::graph", "}//namespace hgl::scene")
        text = text.replace("}//namespace graph", "}//namespace scene")
    text = re.sub(r"\bhgl::graph::(" + name_alt + r")\b", r"hgl::scene::\1", text)
    text = re.sub(r"(?<![\w:])graph::(" + name_alt + r")\b", r"scene::\1", text)
    sub = "|".join(SCENE_SUBNAMESPACES)
    text = re.sub(r"\bhgl::graph::(" + sub + r")\b", r"hgl::scene::\1", text)
    text = re.sub(r"(?<![\w:])graph::(" + sub + r")\b", r"scene::\1", text)
    text = text.replace("using namespace hgl::graph;", "using namespace hgl::scene;")
    text = text.replace("using namespace ::hgl::graph;", "using namespace ::hgl::scene;")
    return text


SCENE_COMPAT = """#pragma once

// TEMPORARY Phase-B bridge (B2: hgl::graph -> hgl::scene). Removed in B6.
//
// 场景图原来是 hgl::graph，靠自身命名空间看到契约层（hgl::graph 中的
// common GPU 描述类型 + CMMath CameraInfo）、hgl::graphics 契约与 hgl::vk 后端。
// 剥离到 hgl::scene 后这层“隐式父命名空间可见性”消失，这里显式补回。
//
// 只做单向注入：不允许任何 namespace 反向 using hgl::scene。

#include<hgl/mtl/MtlCompat.h>
#include<hgl/graph/contracts/ViewportInfo.h>

namespace hgl::graph {}   // 契约层（common GPU 类型 + CameraInfo）已存在时为空操作

namespace hgl::scene
{
    using namespace ::hgl::graph;
    using namespace ::hgl::graphics;
    using namespace ::hgl::mtl;
    using namespace ::hgl::vk;
}
"""


def phase_b2(apply: bool) -> int:
    scene_names = collect_names(SCENE_TREES)
    contract_names = collect_names(CONTRACT_TREES) | CONTRACT_EXTRA
    scene_only = scene_names - contract_names
    print(f"[b2] scene names: {len(scene_names)}  contract: {len(contract_names)}  "
          f"kept-in-graph: {sorted(scene_names & contract_names)}")
    alt = "|".join(sorted(map(re.escape, scene_only), key=len, reverse=True))

    changed = 0
    for path in all_files("inc", "src", "example"):
        p = os.path.join(ROOT, path)
        old = read(p)
        new = b2_text(old, alt, path.startswith(SCENE_TREES))
        if new != old:
            if apply:
                write(p, new)
            changed += 1
    print(f"[b2] rewritten files: {changed}{'' if apply else '  [DRY RUN]'}")

    if apply:
        write(os.path.join(ROOT, "inc/hgl/scene/SceneCompat.h"), SCENE_COMPAT)
        inc = "#include<hgl/scene/SceneCompat.h>"
        n = 0
        for path in all_files("inc/hgl/scene"):
            if path.endswith("SceneCompat.h"):
                continue
            p = os.path.join(ROOT, path)
            t = read(p)
            if inc in t:
                continue
            m = re.search(r"#pragma once[^\n]*\n", t)
            if not m:
                continue
            write(p, t[: m.end()] + "\n" + inc + "\n" + t[m.end():])
            n += 1
        print(f"[b2] SceneCompat.h injected into {n} headers")
    return 0


def phase_b1(apply: bool) -> int:
    files = all_files("inc", "src", "example", "tests")
    changed = 0
    hoisted_files = 0
    bare_files = 0
    bare_hits = 0
    for path in files:
        p = os.path.join(ROOT, path)
        old = read(p)
        new = old

        new, hoisted = hoist_fwd_mtl(new)
        if hoisted:
            hoisted_files += 1

        new = b1_text(new)

        if not path.startswith(B_MTL_TREES) and not re.search(
            r"namespace[ \t]+mtl[ \t]*=", new
        ):
            hits = len(BARE_MTL.findall(new))
            if hits:
                new = BARE_MTL.sub("::hgl::mtl::", new)
                bare_files += 1
                bare_hits += hits

        if new != old:
            if apply:
                write(p, new)
            changed += 1
    print(f"[b1] rewritten files: {changed} (fwd-decl hoists: {hoisted_files}, "
          f"bare mtl:: qualified: {bare_hits} in {bare_files} files)"
          f"{'' if apply else '  [DRY RUN]'}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("phase", choices=["a1", "b1", "b2", "b3"])
    ap.add_argument("--apply", action="store_true")
    args = ap.parse_args()
    apply = args.apply

    if args.phase == "b1":
        return phase_b1(apply)
    if args.phase == "b2":
        return phase_b2(apply)

    decls = scan_decls()
    vk_names = sorted(decls.all - GRAPH_OWNED, key=len, reverse=True)
    print(f"Vulkan names: {len(decls.all)} (class/struct={len(decls.class_struct)}, "
          f"templates={len(decls.templates)}, aliases={len(decls.aliases)})")
    if len(decls.all) < 150:
        print("ERROR: declaration scan looks incomplete; aborting.")
        return 1

    changed = 0
    for path in git_files("inc", "src"):
        p = os.path.join(ROOT, path)
        old = read(p)
        new = old
        if path.startswith(VK_DIRS):
            new = re.sub(r"namespace\s+hgl::graph::debug_bridge\b", "namespace hgl::vk::debug_bridge", new)
            new = re.sub(r"namespace\s+hgl::graph(?!::)", "namespace hgl::vk", new)
            new = re.sub(r"namespace\s+graph\b(?!::)", "namespace vk", new)
            new = new.replace("}//namespace hgl::graph", "}//namespace hgl::vk")
            # `mtl::X` inside the Vulkan tree means hgl::graph::mtl.
            new = new.replace("hgl::graph::mtl::", "\x00M\x00")
            new = re.sub(r"(?<![\w:])(?:::)?mtl::", "::hgl::graph::mtl::", new)
            new = new.replace("\x00M\x00", "::hgl::graph::mtl::")
            # Graph-owned names referenced from the Vulkan tree.
            for name in sorted(GRAPH_OWNED, key=len, reverse=True):
                new = re.sub(rf"(?<!::)\bhgl::graph::{name}\b", f"::hgl::graph::{name}", new)
            if new != old and "#include<hgl/vk/VkCompatGraphTypes.h>" not in old:
                lines = new.splitlines(keepends=True)
                last = max((i for i, l in enumerate(lines) if l.lstrip().startswith("#include")), default=-1)
                if last >= 0:
                    lines.insert(last + 1, "#include<hgl/vk/VkCompatGraphTypes.h>\n")
                else:
                    lines.insert(0, "#include<hgl/vk/VkCompatGraphTypes.h>\n")
                new = "".join(lines)
        else:
            new = re.sub(
                r"\bhgl::graph::(" + "|".join(map(re.escape, vk_names)) + r")\b",
                r"hgl::vk::\1", new)
            new = re.sub(
                r"\bgraph::(" + "|".join(map(re.escape, vk_names)) + r")\b",
                r"vk::\1", new)
            new = new.replace("hgl::graph::debug_bridge", "hgl::vk::debug_bridge")
            new = new.replace("graph::debug_bridge", "vk::debug_bridge")
        if new != old:
            if apply:
                write(p, new)
            changed += 1
    print(f"namespace/qualified rewrites: {changed} file(s){'' if apply else ' (dry run)'}")

    # Forward declarations of Vulkan types outside the tree.
    fwd_pat = re.compile(r"^(\s*)(?:class|struct)\s+([A-Z][A-Za-z0-9_]*)\s*;\s*$", re.M)
    cs = decls.class_struct - GRAPH_OWNED
    fwd_changed = 0
    for path in git_files("inc", "src"):
        if path.startswith(VK_DIRS):
            continue
        p = os.path.join(ROOT, path)
        old = read(p)
        hits = [m for m in fwd_pat.finditer(old) if m.group(2) in cs]
        if not hits:
            continue
        new = fwd_pat.sub(lambda m: "" if m.group(2) in cs else m.group(0), old)
        if "#include <hgl/vk/VkFwd.h>" not in new and '#include<hgl/vk/VkFwd.h>' not in new:
            lines = new.splitlines(keepends=True)
            last = max((i for i, l in enumerate(lines) if l.lstrip().startswith("#include")), default=-1)
            if last >= 0:
                lines.insert(last + 1, "#include <hgl/vk/VkFwd.h>\n")
            else:
                lines.insert(0, "#include <hgl/vk/VkFwd.h>\n")
            new = "".join(lines)
        if apply:
            write(p, new)
        fwd_changed += 1
    print(f"forward-declaration cleanups: {fwd_changed} file(s)")

    if apply:
        # VkCompatGraphTypes.h -- included at the top of Vulkan headers.
        graph_types = [
            "#pragma once",
            "",
            f"{MARK} (Phase A only, removed in Phase B).",
            "// 仍留在 hgl::graph 的上层类型在 Vulkan 后端以非限定名使用。",
            "",
            "#include<hgl/graph/contracts/DescriptorSetTypeDef.h>",
            "#include<hgl/graph/contracts/PrimitiveType.h>",
            "#include<hgl/common/RenderTargetOutputConfig.h>",
            "#include<hgl/graph/contracts/ShaderStageDef.h>",
            "#include<hgl/graph/contracts/TextureSamplerTypeDef.h>",
            "#include<hgl/graph/contracts/VertexAttribDef.h>",
            "#include<hgl/graph/contracts/EnvironmentProfile.h>",
            "#include<hgl/graph/contracts/ShaderBufferContract.h>",
            "#include<hgl/graph/contracts/ViewportInfo.h>",
            "#include<hgl/scene/core/AssetAdmissionGate.h>",
            "",
            "namespace hgl::graph",
            "{",
            "    class BufferManager;",
            "    struct CameraInfo;",
            "    class EnvironmentManager;",
            "    class Geometry;",
            "    class GeometryData;",
            "    class GeometryManager;",
            "    class RenderPassManager;",
            "    class RenderTargetManager;",
            "    class SamplerManager;",
            "    class ShaderProgramManager;",
            "    class SwapchainModule;",
            "    class TextureManager;",
            "    class VertexDataManager;",
            "    struct CopyBufferToImageInfo;",
            "    struct GeometryDataBuffer;",
            "    struct GeometryDrawRange;",
            "}",
            "",
            "namespace hgl::vk",
            "{",
            "    using hgl::graph::AssetAdmissionGate;",
            "    using hgl::graph::DESCRIPTOR_SET_TYPE_COUNT;",
            "    using hgl::graph::DescriptorSetType;",
            "    using hgl::graph::EnvProfileID;",
            "    using hgl::graph::kEnvProfileDefault;",
            "    using hgl::graph::kEnvProfileInvalid;",
            "    using hgl::graph::PrimitiveType;",
            "    using hgl::graph::RenderTargetOutputConfig;",
            "    using hgl::graph::SamplerType;",
            "    using hgl::graph::ShaderBufferDesc;",
            "    using hgl::graph::ShaderStage;",
            "    using hgl::graph::TextureType;",
            "    using hgl::graph::VABaseType;",
            "    using hgl::graph::VAType;",
            "    using hgl::graph::VertexAttribBaseType;",
            "    using hgl::graph::VertexAttribType;",
            "    using hgl::graph::VertexSemantic;",
            "    using hgl::graph::ViewportInfo;",
            "}",
            "",
        ]
        write(os.path.join(ROOT, "inc/hgl/vk/VkCompatGraphTypes.h"), "\n".join(graph_types))

        # VkFwd.h
        lines = ["#pragma once", "", f"{MARK} (Phase A only).", ""]
        lines += ["namespace hgl::graph", "{"]
        for name in ("CameraInfo", "CopyBufferToImageInfo", "Geometry",
                     "GeometryData", "GeometryDataBuffer", "GeometryDrawRange",
                     "GeometryVertexFormat", "TextureManager", "VertexDataManager"):
            kind = "struct" if name in ("CameraInfo", "CopyBufferToImageInfo",
                                        "GeometryDataBuffer", "GeometryDrawRange") else "class"
            lines.append(f"    {kind} {name};")
        lines += ["}", ""]
        lines += ["namespace hgl::vk", "{"]
        lines += [
            "    using ::hgl::graph::GeometryVertexFormat;",
            "    using ::hgl::graph::TextureManager;",
            "    using ::hgl::graph::VertexDataManager;",
            "",
            "    template<typename T> class StructView;",
            "    template<typename T> class ArrayView;",
            "    template<typename T> class IndirectCommandBuffer;",
            "    template<typename DataAccessType> class TypedArrayView;",
            "    template<typename Tag, typename Payload> class ResourceControlStore;",
            "    template<typename Tag, typename Payload> class ResourceRetirementRing;",
            "    template<typename T, int C> class VertexAttribDataAccess;",
            "",
        ]
        for name in sorted(cs):
            lines.append(f"    {decls.kinds[name]} {name};")
        lines += ["}", ""]
        for ns in ("hgl::graph", "hgl::graph::mtl", "hgl::ecs", "hgl::app", "hgl::world", "hgl::gui"):
            lines += [f"namespace {ns}", "{", "    using namespace ::hgl::vk;", "}", ""]
        write(os.path.join(ROOT, "inc/hgl/vk/VkFwd.h"), "\n".join(lines))

        # VkCompat.h
        compat = [
            "#pragma once",
            "",
            f"{MARK} (Phase A only, removed in Phase B).",
            "// 把 hgl::vk 的类型以 using-directive 暴露回 hgl::graph / hgl::ecs 等，",
            "// 让尚未迁移的代码继续以原写法访问。",
            "",
        ]
        for ns in ("hgl::graph", "hgl::graph::mtl", "hgl::ecs", "hgl::app", "hgl::world", "hgl::gui"):
            compat += [f"namespace {ns}", "{", "    using namespace ::hgl::vk;", "}"]
        compat.append("")
        write(os.path.join(ROOT, "inc/hgl/vk/VkCompat.h"), "\n".join(compat))

        # Append the compat include at the end of every Vulkan public header.
        for path in git_files("inc/hgl/vk"):
            p = os.path.join(ROOT, path)
            text = read(p)
            inc = "#include<hgl/vk/VkCompat.h>"
            if inc in text:
                continue
            write(p, text.rstrip() + "\n\n" + inc + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
