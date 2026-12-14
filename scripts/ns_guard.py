#!/usr/bin/env python3
"""Namespace qualification guard for ULRE C3/C4.

The tool classifies candidate identifiers before any rewrite:
  * generated  - `*.gen.h`; never edited directly
  * annotation - inside `HGL_PROPERTY(...)`; reflection metadata, never edited
  * comment    - C/C++ comments
  * literal    - string/char/raw-string literals
  * macro      - preprocessor directive/continuation lines and uppercase macro calls
  * enum       - enum body spans
  * cpp        - ordinary hand-written C++ tokens

Only `cpp` tokens are candidates for automated qualification.  The symbol table
tracks namespaces (including nested `namespace VAN`), classes/structs/enums,
type aliases, free functions, constants, and using-declarations by their real
namespace.

Run:
  python scripts/ns_guard.py --report
  python scripts/ns_guard.py --self-test
"""

from __future__ import annotations

import argparse
import collections
import json
import os
import re
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

SOURCE_EXTS = (".h", ".hpp", ".cpp")
SKIP_DIRS = (
    "src/Tools/TexConv", "src/Tools/GLTFConvert", "src/Tools/GLSLCompiler",
    "src/Tools/HeightmapCompress", "src/Tools/MiniPack", "build", "build-bridge",
    "build-profile", "out", ".git", "scripts/ci/evidence", "CMCore", "CMMath",
    "CMAudio", "CMQT", "res", "3rdpty", "CMAssetsManage", "CMGUI", "CMCoreType",
    "CMUtil", "CM2D", "CMScript", "CMCMakeModule", "CMHash",
)

DOMAINS = {
    "scene": {
        "dirs": ("inc/hgl/scene", "src/Scene"),
        "sources": ("vk", "graph"),
    },
    "mtl": {
        "dirs": ("inc/hgl/mtl", "src/MtlData", "src/MtlShaderBuild"),
        "sources": ("scene", "graph", "vk"),
    },
    "world": {
        "dirs": ("inc/hgl/world", "src/WorldAssembly"),
        "sources": ("scene", "graph", "vk"),
    },
    "app": {
        "dirs": ("inc/hgl/app", "src/App"),
        "sources": ("scene", "graph", "vk"),
    },
    "ecs": {
        "dirs": ("inc/hgl/ecs", "src/ecs"),
        "sources": ("vk", "scene", "graph"),
    },
}

# Namespace -> declaration directories.  CMMath contributes CameraInfo, which
# belongs to hgl::graph even though its header lives in the CMMath submodule.
SOURCE_DIRS = {
    "vk": ("inc/hgl/vk",),
    "graph": ("inc/hgl/graph", "inc/hgl/common", "inc/hgl/ShaderCompilerAPI.h",
              "CMMath/inc/hgl/graph"),
    "scene": ("inc/hgl/scene",),
    "mtl": ("inc/hgl/mtl",),
    "ecs": ("inc/hgl/ecs",),
    "world": ("inc/hgl/world",),
    "app": ("inc/hgl/app",),
    "hgl": ("inc/hgl/core", "inc/hgl/common", "inc/hgl"),
}

OWN_NAMESPACES = {
    "scene": ("hgl::scene",),
    "mtl": ("hgl::mtl", "hgl::asset"),
    "ecs": ("hgl::ecs",),
    "world": ("hgl::world",),
    "app": ("hgl::app",),
}

BRIDGE_FILES = {
    "MtlIncludes.h", "SceneIncludes.h", "VkFwd.h", "VkFwd.h",
    "VkContractAliases.h", "WorldIncludes.h", "AppIncludes.h",
}

MACRO_ANNOTATIONS = {
    "HGL_ASSET_STRUCT", "HGL_ASSET_CLASS", "HGL_PROPERTY", "HGL_API",
    "HGL_EXPORT",
}

KEYWORDS = {
    "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor",
    "bool", "break", "case", "catch", "char", "class", "compl", "concept",
    "const", "consteval", "constexpr", "constinit", "const_cast", "continue",
    "co_await", "co_return", "co_yield", "decltype", "default", "delete", "do",
    "double", "dynamic_cast", "else", "enum", "explicit", "export", "extern",
    "false", "float", "for", "friend", "goto", "if", "inline", "int", "long",
    "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr",
    "operator", "or", "or_eq", "private", "protected", "public", "register",
    "reinterpret_cast", "requires", "return", "short", "signed", "sizeof",
    "static", "static_assert", "static_cast", "struct", "switch", "template",
    "this", "thread_local", "throw", "true", "try", "typedef", "typeid",
    "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
    "wchar_t", "while", "xor", "xor_eq",
}


def excluded(path: str) -> bool:
    rel = os.path.relpath(path, ROOT).replace("/", "\\").lower()
    for part in SKIP_DIRS:
        p = part.replace("/", "\\").lower()
        if rel == p or rel.startswith(p + "\\"):
            return True
    return False


def is_generated(path: str) -> bool:
    return os.path.basename(path).endswith(".gen.h")


def iter_files(base_rel: str):
    base = os.path.join(ROOT, base_rel)
    if os.path.isfile(base):
        if base.endswith(SOURCE_EXTS):
            yield base
        return
    if not os.path.isdir(base):
        return
    for dp, dns, fns in os.walk(base):
        if excluded(dp):
            dns[:] = []
            continue
        dns[:] = [d for d in dns if not excluded(os.path.join(dp, d))]
        for fn in sorted(fns):
            if fn.endswith(SOURCE_EXTS):
                yield os.path.join(dp, fn)


# ---------------------------------------------------------------------------
# Lexical masking
# ---------------------------------------------------------------------------

def lex_masks(text: str):
    """Return (code, spans).

    code preserves offsets/newlines, with comments and string/char literal
    contents replaced by spaces.  spans is list of (start, end, kind):
    comment / literal.
    """
    out = list(text)
    spans = []
    i = 0
    n = len(text)

    def blank(a: int, b: int) -> None:
        for k in range(a, min(b, n)):
            if out[k] not in ("\r", "\n"):
                out[k] = " "

    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            if j < 0:
                j = n
            blank(i, j)
            spans.append((i, j, "comment"))
            i = j
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            blank(i, j)
            spans.append((i, j, "comment"))
            i = j
            continue
        if c == "R" and i + 1 < n and text[i + 1] == '"':
            # Raw string: R"delim(...)delim"
            open_paren = text.find("(", i + 2)
            if open_paren >= 0:
                delim = text[i + 2:open_paren]
                closing = ")" + delim + '"'
                j = text.find(closing, open_paren + 1)
                j = n if j < 0 else j + len(closing)
                blank(i, j)
                spans.append((i, j, "literal"))
                i = j
                continue
        if c == '"':
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == '"' or text[j] == "\n":
                    break
                j += 1
            j = min(n, j + 1)
            blank(i, j)
            spans.append((i, j, "literal"))
            i = j
            continue
        if c == "'":
            # Char literal; avoid confusing with apostrophes in comments (already handled).
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == "'" or text[j] == "\n":
                    break
                j += 1
            j = min(n, j + 1)
            blank(i, j)
            spans.append((i, j, "literal"))
            i = j
            continue
        i += 1
    return "".join(out), spans


def line_starts(text: str):
    starts = [0]
    for i, c in enumerate(text):
        if c == "\n":
            starts.append(i + 1)
    return starts


def offset_to_line(starts, pos: int) -> int:
    lo, hi = 0, len(starts) - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        if starts[mid] <= pos:
            lo = mid + 1
        else:
            hi = mid - 1
    return hi + 1  # 1-based


def balanced_spans(code: str, trigger: re.Pattern, open_ch="(", close_ch=")"):
    spans = []
    for m in trigger.finditer(code):
        open_at = m.end()
        while open_at < len(code) and code[open_at] in " \t\r\n":
            open_at += 1
        if open_at >= len(code) or code[open_at] != open_ch:
            continue
        depth = 0
        i = open_at
        while i < len(code):
            if code[i] == open_ch:
                depth += 1
            elif code[i] == close_ch:
                depth -= 1
                if depth == 0:
                    spans.append((m.start(), i + 1))
                    break
            i += 1
    return spans


ANNOTATION_TRIGGER = re.compile(r"\bHGL_PROPERTY\b")
MACRO_CALL_TRIGGER = re.compile(r"\b[A-Z][A-Z0-9_]{2,}\b")
ENUM_TRIGGER = re.compile(r"\benum\b\s*(?:class|struct)?\s*[A-Za-z_]\w*\s*(?::[^{;]+)?\{")
NAMESPACE_TRIGGER = re.compile(r"\bnamespace\b\s*([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*)\s*\{")


def preprocessor_spans(code: str):
    spans = []
    lines = code.splitlines(keepends=True)
    pos = 0
    i = 0
    while i < len(lines):
        start = pos
        line = lines[i]
        pos += len(line)
        if line.lstrip("\ufeff \t").startswith("#"):
            while line.rstrip("\r\n").endswith("\\") and i + 1 < len(lines):
                i += 1
                line = lines[i]
                pos += len(line)
            spans.append((start, pos))
        i += 1
    return spans


def enum_spans(code: str):
    spans = []
    for m in ENUM_TRIGGER.finditer(code):
        brace = code.find("{", m.start(), m.end())
        if brace < 0:
            continue
        depth = 0
        i = brace
        while i < len(code):
            if code[i] == "{":
                depth += 1
            elif code[i] == "}":
                depth -= 1
                if depth == 0:
                    spans.append((brace, i + 1))
                    break
            i += 1
    return spans


def classify_spans(text: str):
    """Return spans per class, in priority order."""
    code, lex_spans = lex_masks(text)
    pre = preprocessor_spans(code)
    annotation = balanced_spans(code, ANNOTATION_TRIGGER)
    macro_calls = balanced_spans(code, MACRO_CALL_TRIGGER)
    enums = enum_spans(code)
    ns = []
    for m in NAMESPACE_TRIGGER.finditer(code):
        brace = code.find("{", m.start(), m.end())
        if brace >= 0:
            # Only the namespace declaration header (`namespace a::b {`) is
            # non-code metadata; tokens inside the body remain ordinary C++.
            ns.append((m.start(), brace + 1))
    return code, {
        "comment": [(a, b) for a, b, k in lex_spans if k == "comment"],
        "literal": [(a, b) for a, b, k in lex_spans if k == "literal"],
        "macro": pre + macro_calls,
        "annotation": annotation,
        "enum": enums,
        "namespace": ns,
    }


def span_kind(spans, pos: int) -> str | None:
    # Priority: annotation > comment/literal > macro > enum/namespace > cpp.
    for kind in ("annotation", "comment", "literal", "macro", "enum", "namespace"):
        for a, b in spans.get(kind, ()):
            if a <= pos < b:
                return kind
    return None


# ---------------------------------------------------------------------------
# Symbol table
# ---------------------------------------------------------------------------

TOKEN_RE = re.compile(r"[A-Za-z_]\w*|::|[{}();=,\[\]<>*&~.]")


def tokenize(code: str):
    """Yield (token, start, end) from comment/string-cleaned code."""
    # Blank preprocessor directives so macro pseudo-declarations do not pollute.
    out = list(code)
    for a, b in preprocessor_spans(code):
        for k in range(a, b):
            if out[k] not in ("\r", "\n"):
                out[k] = " "
    clean = "".join(out)
    return [(m.group(0), m.start(), m.end()) for m in TOKEN_RE.finditer(clean)]


def skip_attributes(tokens, i):
    """Advance past [[...]] and HGL annotation/API macros."""
    while i < len(tokens):
        t = tokens[i][0]
        if t == "[" and i + 1 < len(tokens) and tokens[i + 1][0] == "[":
            depth = 0
            while i < len(tokens):
                if tokens[i][0] == "[":
                    depth += 1
                elif tokens[i][0] == "]":
                    depth -= 1
                    if depth == 0:
                        i += 1
                        if i < len(tokens) and tokens[i][0] == "]":
                            i += 1
                        break
                i += 1
            continue
        if t in MACRO_ANNOTATIONS or re.match(r"^[A-Z][A-Z0-9_]{2,}$", t):
            i += 1
            # Optional macro call arguments: HGL_API(...)
            if i < len(tokens) and tokens[i][0] == "(":
                depth = 0
                while i < len(tokens):
                    if tokens[i][0] == "(":
                        depth += 1
                    elif tokens[i][0] == ")":
                        depth -= 1
                        if depth == 0:
                            i += 1
                            break
                    i += 1
            continue
        if t == "alignas" and i + 1 < len(tokens) and tokens[i + 1][0] == "(":
            i += 2
            depth = 1
            while i < len(tokens) and depth:
                if tokens[i][0] == "(":
                    depth += 1
                elif tokens[i][0] == ")":
                    depth -= 1
                i += 1
            continue
        break
    return i


class Frame:
    __slots__ = ("kind", "ns_parts", "type_name")

    def __init__(self, kind, ns_parts=(), type_name=None):
        self.kind = kind
        self.ns_parts = tuple(ns_parts)
        self.type_name = type_name


def scope_is_namespace(frames) -> bool:
    return all(f.kind == "namespace" for f in frames)


def current_namespace(frames) -> str:
    parts = []
    for f in frames:
        if f.kind == "namespace":
            parts.extend(f.ns_parts)
    return "::".join(parts)


def collect_symbols_from_text(text: str, include_imports: bool = True):
    """Return dict[namespace] -> set(names) declared/imported in this TU.

    include_imports=False excludes `using other::Name;` re-exports, keeping
    only real declarations (classes, enums, aliases, functions, constants).
    """
    code, spans = classify_spans(text)
    tokens = tokenize(code)
    decls = collections.defaultdict(set)

    frames = []
    pending = None  # (kind, ns_parts, type_name)
    i = 0
    n = len(tokens)
    paren_depth = 0

    def add(ns: str, name: str):
        if name and name not in KEYWORDS:
            decls[ns].add(name)

    while i < n:
        tok = tokens[i][0]
        ns = current_namespace(frames)
        at_ns = scope_is_namespace(frames) and paren_depth == 0

        if tok == "(":
            paren_depth += 1
            i += 1
            continue
        if tok == ")":
            if paren_depth > 0:
                paren_depth -= 1
            i += 1
            continue

        if tok == "namespace":
            # namespace alias: namespace x = ...
            j = i + 1
            if j < n and tokens[j][0] == "=":
                i = j + 1
                continue
            names = []
            while j < n and tokens[j][0] not in ("{", ";", "="):
                if re.match(r"^[A-Za-z_]\w*$", tokens[j][0]):
                    names.append(tokens[j][0])
                j += 1
            if j < n and tokens[j][0] == "{" and names:
                pending = Frame("namespace", names)
                # Namespace declaration name is not a type symbol; record
                # sub-namespace as a symbol in its parent for qualified lookup.
                for nm in names[:-1]:
                    add(ns, nm)
                    ns = ns + "::" + nm if ns else nm
                add(ns, names[-1])
            i = j
            continue

        if tok in ("class", "struct", "union", "enum") and at_ns:
            j = i + 1
            if tok == "enum" and j < n and tokens[j][0] in ("class", "struct"):
                j += 1
            j = skip_attributes(tokens, j)
            if j < n and re.match(r"^[A-Za-z_]\w*$", tokens[j][0]) and tokens[j][0] not in KEYWORDS:
                name = tokens[j][0]
                add(ns, name)
                # Look ahead to see if this declaration opens a body.
                k = j + 1
                # enum underlying type / class final / base clauses
                while k < n and tokens[k][0] not in ("{", ";"):
                    k += 1
                if k < n and tokens[k][0] == "{":
                    pending = Frame("type", (), name)
                i = j + 1
                continue

        if tok == "using" and at_ns:
            j = i + 1
            if j < n and tokens[j][0] == "namespace":
                i = j + 1
                continue
            if j < n and re.match(r"^[A-Za-z_]\w*$", tokens[j][0]):
                name = tokens[j][0]
                k = j + 1
                if k < n and tokens[k][0] == "=":
                    add(ns, name)
                elif k < n and tokens[k][0] == ";":
                    # using some::Type; imports Type into the current namespace.
                    if include_imports:
                        add(ns, name)
                else:
                    # using a::b::Type; -> imported name is the final identifier.
                    last_ident = None
                    q = j
                    while q < n and tokens[q][0] != ";":
                        if re.match(r"^[A-Za-z_]\w*$", tokens[q][0]):
                            last_ident = tokens[q][0]
                        q += 1
                    if last_ident and include_imports:
                        add(ns, last_ident)
            i += 1
            continue

        if tok == "typedef" and at_ns:
            j = i + 1
            last_ident = None
            while j < n and tokens[j][0] != ";":
                if re.match(r"^[A-Za-z_]\w*$", tokens[j][0]):
                    last_ident = tokens[j][0]
                j += 1
            if last_ident:
                add(ns, last_ident)
            i = j + 1
            continue

        if at_ns and re.match(r"^[A-Za-z_]\w*$", tok) and tok not in KEYWORDS:
            # Qualified out-of-line definitions (Class::Method) are members, not
            # namespace-scope symbols.
            if i > 0 and tokens[i - 1][0] in ("::", ".", "->"):
                i += 1
                continue
            # free function: Name (
            if i + 1 < n and tokens[i + 1][0] == "(":
                # Exclude macro call / control keyword in namespace scope.
                add(ns, tok)
                i += 1
                continue
            # constant / variable: look for Name = or Name [ before ;/{}
            if i + 1 < n and tokens[i + 1][0] in ("=", "["):
                # Avoid function parameter-like tokens: at namespace scope this is declaration.
                add(ns, tok)
                i += 1
                continue

        if tok == "{":
            if pending is not None:
                frames.append(pending)
                pending = None
            else:
                frames.append(Frame("other"))
            i += 1
            continue

        if tok == "}":
            if frames:
                frames.pop()
            i += 1
            continue

        i += 1

    return decls


def collect_symbols(source_dirs, include_imports: bool = True):
    table = collections.defaultdict(set)
    for rd in source_dirs:
        for path in iter_files(rd):
            # Generated headers are never edited, but their declarations are part
            # of the symbol ledger so hand-written references can be classified.
            text = open(path, encoding="utf-8", errors="ignore").read()
            found = collect_symbols_from_text(text, include_imports)
            for ns, names in found.items():
                table[ns].update(names)
    return table


def collect_global_symbols(include_imports: bool = True):
    """Global engine symbol ledger, keyed by actual declared namespace.

    Several headers declare a type in another domain's namespace (e.g.
    inc/hgl/mtl/ShaderCompilerSPVData.h declares hgl::graph::SPVData), so
    directory-local tables are not reliable for ownership checks.
    """
    table = collections.defaultdict(set)
    for rd in ("inc/hgl",):
        for path in iter_files(rd):
            text = open(path, encoding="utf-8", errors="ignore").read()
            found = collect_symbols_from_text(text, include_imports)
            for ns, names in found.items():
                table[ns].update(names)
    table["hgl::graph"].add("CameraInfo")  # CMMath submodule source of truth
    return table


def names_in(table, prefixes, include_root: bool = False):
    out = set()
    for ns, names in table.items():
        if include_root and ns in ("", "hgl"):
            out |= names
            continue
        for pfx in prefixes:
            if ns == pfx or ns.startswith(pfx + "::"):
                out |= names
                break
    return out


# ---------------------------------------------------------------------------
# Reporting
# ---------------------------------------------------------------------------

def scan_domain(domain: str, symbol_table):
    cfg = DOMAINS[domain]
    own = set()
    for pfx in OWN_NAMESPACES[domain]:
        own |= names_in(symbol_table, (pfx,), include_root=False)
    own = {n for n in own if re.match(r"^[A-Za-z_]\w*$", n)}

    source_map = []
    all_ns_names = collections.defaultdict(set)
    for src in ("vk", "graph", "scene"):
        names = set(names_in(symbol_table, ("hgl::" + src,), include_root=False))
        # Keep type/function/constant style names only (HGL public names are
        # PascalCase). This removes primitive aliases and local variable noise.
        names = {n for n in names
                 if re.match(r"^[A-Z]", n) and len(n) >= 3 and n not in own}
        for nm in names:
            all_ns_names[nm].add("hgl::" + src)
        if src in cfg["sources"]:
            source_map.append((src, names))

    stats = collections.Counter()
    examples = collections.defaultdict(list)
    conflict = collections.Counter()
    category_files = collections.Counter()

    for rd in cfg["dirs"]:
        for path in iter_files(rd):
            rel = os.path.relpath(path, ROOT).replace("\\", "/")
            text = open(path, encoding="utf-8", errors="ignore").read()
            code, spans = classify_spans(text)
            starts = line_starts(text)

            # Count generated files as a single class for reporting, using raw
            # text so references inside strings/annotations are still reported.
            if is_generated(path):
                for src, names in source_map:
                    if not names:
                        continue
                    pat = make_token_re(names)
                    for m in pat.finditer(text):
                        stats["generated"] += 1
                        if len(examples["generated"]) < 20:
                            examples["generated"].append((rel, offset_to_line(starts, m.start()), m.group(1)))
                continue

            for src, names in source_map:
                if not names:
                    continue
                pat = make_token_re(names)
                for m in pat.finditer(text):
                    pos = m.start()
                    kind = span_kind(spans, pos) or "cpp"
                    if kind == "namespace":
                        kind = "cpp"
                    if kind == "cpp":
                        # skip declaration introducers
                        pre = code[max(0, pos - 32):pos]
                        if re.search(r"(?:namespace|using|class|struct|enum|union|typedef)\s+$", pre):
                            continue
                    stats[kind] += 1
                    category_files[(kind, rel)] += 1
                    if len(examples[kind]) < 40:
                        examples[kind].append((rel, offset_to_line(starts, pos), m.group(1)))
                    if kind == "cpp" and len(all_ns_names[m.group(1)]) > 1:
                        conflict[m.group(1)] += 1

    return {
        "domain": domain,
        "stats": dict(stats),
        "conflicts": dict(conflict.most_common(60)),
        "examples": {k: v[:20] for k, v in examples.items()},
        "files": len(category_files),
    }


def make_token_re(names):
    alt = "|".join(sorted((re.escape(n) for n in names), key=len, reverse=True))
    return re.compile(r"(?<![\w])(?<!::)(?<!\.)(?<!->)\b(" + alt + r")\b")


def self_test():
    """Regression checks for the classifier and symbol table."""
    failures = []

    def check(name, cond):
        if not cond:
            failures.append(name)
            print(f"FAIL: {name}")
        else:
            print(f"PASS: {name}")

    # 1) generated paths are recognized and never rewritten policy-wise
    check("generated path", is_generated("inc/hgl/asset/generated/FooMeta.gen.h"))
    check("generated path cpp", not is_generated("inc/hgl/asset/Foo.cpp"))

    # 2) HGL_PROPERTY span is annotation, including multi-line + string args
    src = '''
    struct X {
        HGL_PROPERTY(EditAnywhere, Category = "Format",
                     Tooltip = "Texture2D (Graph) Range")
        VertexNormalFormat normal = VertexNormalFormat::V2UN8;
        void Use(Texture2D *p);
    };
    '''
    code, spans = classify_spans(src)
    pos_prop = src.find("Texture2D", src.find("Tooltip"))
    check("HGL_PROPERTY string is annotation/literal not cpp",
          span_kind(spans, pos_prop) in ("annotation", "literal"))
    pos_use = src.find("Texture2D", src.find("void Use"))
    check("real field/param after property is cpp",
          span_kind(spans, pos_use) in (None, "cpp"))

    # 3) string literal is literal, not cpp
    src2 = 'void f(){ const char *s = "Texture2D graph::X"; Texture2D *t=nullptr; }'
    code2, spans2 = classify_spans(src2)
    pos_str = src2.find("Texture2D")
    pos_type = src2.rfind("Texture2D")
    check("string literal classified literal", span_kind(spans2, pos_str) == "literal")
    check("type token classified cpp", span_kind(spans2, pos_type) in (None, "cpp"))

    # 4) enum body + ENUM_CLASS_RANGE is enum/macro, not cpp
    src3 = 'enum class E { A, B }; void f(){ ENUM_CLASS_RANGE(A, Texture2D); }'
    code3, spans3 = classify_spans(src3)
    pos_enum = src3.find("Texture2D")
    check("ENUM_CLASS_RANGE classified macro", span_kind(spans3, pos_enum) == "macro")
    src3b = 'enum class E { Texture2D = 1 };'
    code3b, spans3b = classify_spans(src3b)
    pos_enum2 = src3b.find("Texture2D")
    check("enum member classified enum", span_kind(spans3b, pos_enum2) == "enum")

    # 5) comment/macro define classified
    src4 = '// Texture2D in comment\n#define MAKE(x) Texture2D x\n'
    code4, spans4 = classify_spans(src4)
    pos_c = src4.find("Texture2D")
    pos_m = src4.find("Texture2D", pos_c + 1)
    check("comment classified comment", span_kind(spans4, pos_c) == "comment")
    check("macro definition classified macro", span_kind(spans4, pos_m) == "macro")

    # 6) nested namespace VAN and function/constant symbols in graph
    graph_text = '''
    namespace hgl::graph {
        namespace VAN { constexpr int Position = 1; }
        struct CameraInfo;
        struct TextureType {};
        constexpr uint64_t kDelay = 3;
        inline const char *Name(int v);
    }
    '''
    syms = collect_symbols_from_text(graph_text)
    gnames = names_in(syms, ("hgl::graph",), include_root=False)
    check("nested namespace VAN symbol collected", "VAN" in gnames or "Position" in gnames)
    check("CameraInfo collected in graph", "CameraInfo" in gnames)
    check("constant collected", "kDelay" in gnames)
    check("function collected", "Name" in gnames)

    # 7) HGL_ASSET_STRUCT annotation doesn't steal struct name
    src5 = 'namespace hgl::scene { struct HGL_ASSET_STRUCT GeometrySpec { int x; }; }'
    syms5 = collect_symbols_from_text(src5)
    check("HGL_ASSET_STRUCT skipped in symbol name",
          "GeometrySpec" in names_in(syms5, ("hgl::scene",)))

    if failures:
        print(f"\n{len(failures)} self-test(s) failed")
        return 1
    print("\nAll self-tests passed")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--report", action="store_true")
    ap.add_argument("--json", default="")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    if args.report:
        global_table = collect_global_symbols()
        total = sum(len(v) for v in global_table.values())
        print(f"symbols global: {total:6d} names across {len(global_table)} namespaces")
        reports = []
        for domain in DOMAINS:
            r = scan_domain(domain, global_table)
            reports.append(r)
            print(f"\n== {domain} ==")
            for k in sorted(r["stats"]):
                print(f"  {k:12s} {r['stats'][k]:6d}")
            if r["conflicts"]:
                print("  conflicts:", ", ".join(f"{k}={v}" for k, v in list(r["conflicts"].items())[:12]))
        if args.json:
            with open(args.json, "w", encoding="utf-8") as f:
                json.dump(reports, f, ensure_ascii=False, indent=1)
        return 0

    ap.print_help()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

