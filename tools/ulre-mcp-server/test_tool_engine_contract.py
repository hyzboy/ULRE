"""工具读侧与引擎协议的一致性契约（rh10-tool-contract）。

与 test_resource_telemetry.py 的分工：那份测「给定一份文档，读侧判定对不对」，
本份测「读侧手里的那份契约，还是不是引擎正在发射的那一份」。前者用夹具，后者
直接读引擎源码与协议文档，**不启动引擎、不连命名管道**，因此在没有设备的台架上
也能跑。

三处事实必须同时相等，任一处单独改动都要让测试失败：
  · 引擎：src/Render/Vulkan/ResourceTelemetryJson.cpp 的 k*Fields[] 与实际发射的键；
  · 工具：resource_telemetry.CONTRACTS 与 mcp_server.TOOLS 的声明；
  · 文档：doc/resource-handle-tool-contract.md 的映射表（人读的那一份）。

刻意的失败方式：源文件缺失、清单名找不到、函数体解析不出来一律断言失败，
绝不「解析不到就跳过」—— 那会让契约测试在重构后静默变成空测试。末尾的变异用例
把协议改坏一处（内存文本，不碰仓库文件），要求对应用例确实失败，以证明这些比对
不是恒真。
"""

import re
import unittest
from pathlib import Path

import mcp_server
import resource_telemetry as rt


ROOT = Path(__file__).resolve().parents[2]

ENGINE_JSON_CPP = ROOT / "src" / "Vulkan" / "ResourceTelemetryJson.cpp"
ENGINE_JSON_H = ROOT / "inc" / "hgl" / "vk" / "ResourceTelemetryJson.h"
ENGINE_BRIDGE_CPP = ROOT / "src" / "Vulkan" / "DebugBridgeServer.cpp"
ENGINE_BASELINE_H = ROOT / "inc" / "hgl" / "core" / "ResourceTelemetryBaseline.h"
CONTRACT_DOC = ROOT / "doc" / "resource-handle-tool-contract.md"

SCHEMA_BLOCK_KEYS = ("schema", "schema_version", "schema_hash")

# 文档映射表里「没有行数组」的写法（基线文档只有顶层标量）。
NO_ARRAYS = "-"


def read_source(path):
    """读源码；文件不在就失败，而不是返回空串让后续断言全部 vacuously 通过。"""
    if not path.is_file():
        raise AssertionError("missing contract source: %s" % path)
    return path.read_text(encoding="utf-8-sig")


def _skip_literal_and_comment(text, i):
    """返回跳过字符串/字符/注释后的新下标；不在这些结构里则原样返回。"""
    ch = text[i]

    # 字符字面量只认 'x' / '\x' 两种形状：C++ 的数字分隔符（1'000）不是字面量。
    if ch == "'" and not re.match(r"'(?:\\.|[^'\\])'", text[i:]):
        return i

    if ch == '"' or ch == "'":
        quote = ch
        i += 1
        while i < len(text):
            if text[i] == "\\":
                i += 2
                continue
            if text[i] == quote:
                return i + 1
            i += 1
        raise AssertionError("unterminated literal in contract source")

    if text.startswith("//", i):
        end = text.find("\n", i)
        return len(text) if end < 0 else end

    if text.startswith("/*", i):
        end = text.find("*/", i + 2)
        if end < 0:
            raise AssertionError("unterminated comment in contract source")
        return end + 2

    return i


def _balanced(text, start):
    """从 start 处的 '{' 起取到配对 '}'（含）之间的文本，跳过字面量与注释。"""
    if text[start] != "{":
        raise AssertionError("expected '{' at offset %d" % start)

    depth = 0
    i = start

    while i < len(text):
        skipped = _skip_literal_and_comment(text, i)
        if skipped != i:
            i = skipped
            continue

        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
        i += 1

    raise AssertionError("unbalanced braces in contract source")


def function_body(text, signature):
    """取函数体。签名必须唯一命中，否则说明源码结构变了，测试要跟着改。"""
    hits = [m.end() for m in re.finditer(re.escape(signature), text)]
    if len(hits) != 1:
        raise AssertionError("signature %r matched %d times" % (signature, len(hits)))

    brace = text.index("{", hits[0])
    return _balanced(text, brace)


def field_list(text, name):
    """取 `static const char *const kXxx[] = {...};` 的字段名，顺序即声明顺序。"""
    pattern = r"static const char \*const " + re.escape(name) + r"\[\]\s*=\s*\{"
    hits = list(re.finditer(pattern, text))
    if len(hits) != 1:
        raise AssertionError("field list %r matched %d times" % (name, len(hits)))

    body = _balanced(text, hits[0].end() - 1)
    names = re.findall(r'"([^"]*)"', body)
    if not names:
        raise AssertionError("field list %r is empty" % name)
    return names


def _object_keys(literal):
    return re.findall(r'\{"([A-Za-z_0-9]+)"\s*,', literal)


def document_literal(body):
    marker = "const nlohmann::json document{"
    at = body.find(marker)
    if at < 0:
        raise AssertionError("no document literal in builder body")
    return _balanced(body, at + len(marker) - 1)


def emitted_keys(literal):
    return _object_keys(literal)


def array_variables(body):
    """builder 里哪些局部变量是行数组（含复用 MakeTelemetryRows 的那一份）。"""
    names = set(re.findall(r"nlohmann::json (\w+)\s*=\s*nlohmann::json::array\(\)", body))
    names.update(re.findall(r"const nlohmann::json (\w+)\s*=\s*MakeTelemetryRows", body))
    return names


def emitted_array_keys(literal, variables):
    """顶层里取值是行数组变量的键 —— 与契约 arrays 的键集必须一致。"""
    pairs = re.findall(r'\{"([A-Za-z_0-9]+)"\s*,\s*([A-Za-z_][A-Za-z_0-9]*)\s*\}', literal)
    return [key for key, value in pairs if value in variables]


def row_literal(body, variable):
    marker = variable + ".push_back("
    at = body.find(marker)
    if at < 0:
        raise AssertionError("no push_back for %r" % variable)
    brace = body.index("{", at + len(marker))
    return _balanced(body, brace)


def field_list_slots(literal):
    """自描述清单槽位 → 引擎常量名（发射顺序由清单槽位顺序决定）。"""
    pairs = re.findall(r'\{"([a-z_]+)"\s*,\s*MakeFieldNameArray\((\w+)\s*,', literal)
    return dict(pairs)


def schema_constants(text):
    return dict(re.findall(r'constexpr const char \*(\w+)\s*=\s*"([^"]*)"\s*;', text))


def bridge_aliases(text):
    pattern = (r'method=="([a-z_.]+)"\s*\|\|\s*method=="([a-z_]+)"\)\s*'
               r"result=debug_bridge::DebugJsonFromText\((\w+)\(\)\)")
    return {tool: (dotted, builder) for dotted, tool, builder in re.findall(pattern, text)}


def format_keys(body):
    """从 Sprintf 格式串里按出现顺序取 `name=` 的键名（规范文本的列序）。"""
    literals = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
    keys = []
    for literal in literals:
        keys.extend(re.findall(r"([A-Za-z_][A-Za-z_0-9]*)=", literal))
    if not keys:
        raise AssertionError("no canonical keys found in builder body")
    return keys


def doc_rows():
    """解析协议文档的映射表。列序冻结：工具 / method / 构造函数 / schema 常量 /
    顶层清单常量 / 行数组映射。"""
    rows = {}
    for line in read_source(CONTRACT_DOC).splitlines():
        if not line.startswith("| "):
            continue
        cells = [c.strip().strip("`") for c in line.strip().strip("|").split("|")]
        if len(cells) != 6 or cells[0] not in rt.CONTRACTS:
            continue
        tool, dotted, builder, schema_const, top_const, arrays = cells
        mapping = {}
        if arrays != NO_ARRAYS:
            for item in arrays.split(";"):
                key, _, const = item.strip().partition("=")
                mapping[key.strip()] = const.strip()
        rows[tool] = {
            "dotted": dotted, "builder": builder, "schema_const": schema_const,
            "top_const": top_const, "arrays": mapping,
        }
    if not rows:
        raise AssertionError("no mapping rows parsed from contract doc")
    return rows


class ToolEngineContractTest(unittest.TestCase):
    """文档 / 引擎 / 工具三方一致性。每个用例都读真实源码，无夹具替代。"""

    @classmethod
    def setUpClass(cls):
        cls.cpp = read_source(ENGINE_JSON_CPP)
        cls.header = read_source(ENGINE_JSON_H)
        cls.bridge = read_source(ENGINE_BRIDGE_CPP)
        cls.baseline = read_source(ENGINE_BASELINE_H)
        cls.doc = doc_rows()

    def _builder_body(self, tool):
        return function_body(self.cpp, "AnsiString %s()" % self.doc[tool]["builder"])

    # ── 覆盖面 ────────────────────────────────────────────────────────────

    def test_doc_table_covers_every_read_tool(self):
        self.assertEqual(set(self.doc), set(rt.CONTRACTS))
        self.assertEqual(set(rt.RESOURCE_READ_TOOLS), set(rt.CONTRACTS))

    def test_mcp_read_tools_are_parameterless(self):
        declared = {t["name"]: t for t in mcp_server.TOOLS}
        for tool in rt.RESOURCE_READ_TOOLS:
            self.assertIn(tool, declared)
            self.assertEqual(declared[tool]["inputSchema"],
                             {"type": "object", "properties": {}})

    # ── 名字与版本 ────────────────────────────────────────────────────────

    def test_bridge_dispatches_both_aliases_to_declared_builder(self):
        aliases = bridge_aliases(self.bridge)
        for tool, row in self.doc.items():
            self.assertIn(tool, aliases)
            dotted, builder = aliases[tool]
            self.assertEqual(dotted, row["dotted"])
            self.assertEqual(builder, row["builder"])

    def test_schema_names_match_engine_header(self):
        schemas = schema_constants(self.header)
        for tool, row in self.doc.items():
            self.assertIn(row["schema_const"], schemas)
            self.assertEqual(schemas[row["schema_const"]], rt.CONTRACTS[tool]["schema"])

    def test_protocol_version_matches_engine_header(self):
        hit = re.search(r"constexpr uint32\s+kResourceProtocolSchemaVersion\s*=\s*(\d+)\s*;",
                        self.header)
        self.assertIsNotNone(hit)
        self.assertEqual(int(hit.group(1)), rt.SCHEMA_VERSION)

    # ── 字段清单 ──────────────────────────────────────────────────────────

    def test_top_field_lists_match_engine_literals(self):
        for tool, row in self.doc.items():
            self.assertEqual(field_list(self.cpp, row["top_const"]),
                             rt.CONTRACTS[tool]["fields"], tool)

    def test_row_field_lists_match_engine_literals(self):
        for tool, row in self.doc.items():
            contract = rt.CONTRACTS[tool]
            self.assertEqual(set(row["arrays"]), set(contract["arrays"]), tool)
            for key, const in row["arrays"].items():
                slot = contract["arrays"][key]
                self.assertEqual(field_list(self.cpp, const), contract[slot], "%s:%s" % (tool, key))

    def test_field_list_slot_arguments_match_doc(self):
        for tool, row in self.doc.items():
            slots = field_list_slots(document_literal(self._builder_body(tool)))
            expected = {"fields": row["top_const"]}
            for key, const in row["arrays"].items():
                expected[rt.CONTRACTS[tool]["arrays"][key]] = const
            self.assertEqual(slots, expected, tool)

    # ── 实际发射的键 ──────────────────────────────────────────────────────

    def test_emitted_top_keys_match_declared_fields(self):
        for tool in self.doc:
            keys = emitted_keys(document_literal(self._builder_body(tool)))
            self.assertEqual(keys[:len(rt.CONTRACTS[tool]["fields"])],
                             rt.CONTRACTS[tool]["fields"], tool)

    def test_emitted_schema_block_matches_slot_order(self):
        for tool, contract in rt.CONTRACTS.items():
            keys = emitted_keys(document_literal(self._builder_body(tool)))
            tail = keys[len(contract["fields"]):]
            expected = list(SCHEMA_BLOCK_KEYS) + [k for k in rt.FIELD_LIST_KEYS
                                                  if contract.get(k) is not None]
            self.assertEqual(tail, expected, tool)

    def test_emitted_arrays_match_contract_arrays(self):
        for tool, contract in rt.CONTRACTS.items():
            body = self._builder_body(tool)
            keys = emitted_array_keys(document_literal(body), array_variables(body))
            self.assertEqual(set(keys), set(contract["arrays"]), tool)

    def test_emitted_row_keys_match_row_lists(self):
        shared = function_body(self.cpp, "static nlohmann::json MakeTelemetryRows(")
        for tool, contract in rt.CONTRACTS.items():
            body = self._builder_body(tool)
            for key, slot in contract["arrays"].items():
                literal = (row_literal(shared, "rows") if "MakeTelemetryRows" in body
                           and key == "rows" else row_literal(body, key))
                self.assertEqual(_object_keys(literal), contract[slot], "%s:%s" % (tool, key))

    # ── 规范文本 ──────────────────────────────────────────────────────────

    def test_canonical_section_names_match_engine(self):
        constants = dict(re.findall(
            r'static const char \*const (\w+)\s*=\s*"(\[[a-z]+\])"\s*;', self.baseline))
        self.assertEqual(constants["kResourceBaselineSnapshotSection"], rt.SNAPSHOT_SECTION)
        self.assertEqual(constants["kResourceBaselineProfileSection"], rt.PROFILE_SECTION)
        self.assertEqual(constants["kResourceBaselineSourceSection"], rt.SOURCE_SECTION)
        self.assertEqual(rt.CANONICAL_SECTIONS,
                         (rt.SNAPSHOT_SECTION, rt.PROFILE_SECTION, rt.SOURCE_SECTION))

    def test_canonical_keys_match_engine_formats(self):
        # 首行总数在前、行文本在后；快照的行文本由独立函数拼，故只含总数键。
        cases = (
            ("BuildResourceSnapshotRowText", rt.SNAPSHOT_ROW_KEYS),
            ("BuildResourceSnapshotCanonicalText", rt.SNAPSHOT_TOTAL_KEYS),
            ("BuildResourceProfileCanonicalText", rt.PROFILE_TOTAL_KEYS + rt.PROFILE_ROW_KEYS),
            ("BuildResourceSourceCanonicalText", rt.SOURCE_TOTAL_KEYS + rt.SOURCE_ROW_KEYS),
        )
        for name, expected in cases:
            body = function_body(self.baseline, "inline AnsiString %s(" % name)
            self.assertEqual(tuple(format_keys(body)), expected, name)

    # ── 变异检查：证明上面的比对不是恒真 ──────────────────────────────────
    # 逐个把协议改坏一处，要求对应用例确实失败。改的是内存里的源码文本，
    # 不碰仓库文件，用完立即还原。

    def _expect_drift_detected(self, attr, old, new, check):
        """把 attr 这份源码文本里的 old 改坏一处，要求 check 确实失败。"""
        cls = type(self)
        original = getattr(cls, attr)
        self.assertGreaterEqual(original.count(old), 1, "mutation anchor: " + old)
        try:
            setattr(cls, attr, original.replace(old, new, 1))
            with self.assertRaises(AssertionError):
                check()
        finally:
            setattr(cls, attr, original)

    def test_unregistered_top_key_is_detected(self):
        self._expect_drift_detected(
            "cpp",
            '{"total_live", snapshot.total_live},',
            '{"total_live_x", snapshot.total_live},',
            self.test_emitted_top_keys_match_declared_fields,
        )

    def test_renamed_row_key_is_detected(self):
        self._expect_drift_detected(
            "cpp",
            '{"kind", GetResourceKindName(row.kind)},',
            '{"kind_name", GetResourceKindName(row.kind)},',
            self.test_emitted_row_keys_match_row_lists,
        )

    def test_wrong_bridge_builder_is_detected(self):
        self._expect_drift_detected(
            "bridge",
            "BuildResourceSourcesJSON());",
            "BuildResourceMetricsJSON());",
            self.test_bridge_dispatches_both_aliases_to_declared_builder,
        )

    def test_swapped_canonical_columns_are_detected(self):
        self._expect_drift_detected(
            "baseline",
            '"kind=%d sources=%u acq=%llu rel=%llu',
            '"kind=%d acq=%llu sources=%u rel=%llu',
            self.test_canonical_keys_match_engine_formats,
        )

    def test_schema_name_drift_is_detected(self):
        self._expect_drift_detected(
            "header",
            '"ulre.resource.snapshot"',
            '"ulre.resource.snapshot/2"',
            self.test_schema_names_match_engine_header,
        )

    # ── 失败方式（解析器不得静默放行）────────────────────────────────────

    def test_missing_engine_source_fails_closed(self):
        with self.assertRaises(AssertionError):
            read_source(ROOT / "src" / "Vulkan" / "NoSuchContractSource.cpp")

    def test_unknown_field_list_fails_closed(self):
        with self.assertRaises(AssertionError):
            field_list(self.cpp, "kNoSuchFieldList")

    def test_unknown_builder_fails_closed(self):
        with self.assertRaises(AssertionError):
            function_body(self.cpp, "AnsiString BuildNoSuchResourceJSON()")


if __name__ == "__main__":
    unittest.main()