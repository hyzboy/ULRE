"""资源遥测读侧（ulre.resource.*）的契约校验与离线基线回归。

不依赖运行中的引擎即可复用：契约表与规范文本解析是纯函数，基线比对只读已落盘的
文本文件。在线部分只做「转发 + 读侧校验」，不新增任何写盘面（基线路径由引擎固定）。

判定口径（与引擎侧逐字对齐，权威来源见下）：
  · 字段名清单与顺序：src/Render/Vulkan/ResourceTelemetryJson.cpp 的 k*Fields[]；
  · schema 名与版本：inc/hgl/render/vulkan/ResourceTelemetryJson.h；
  · 三段规范文本格式与逐行比对：inc/hgl/core/ResourceTelemetryBaseline.h。

重点钉住的易错点：
  1. **取值失败不得被当成计数 0**。引擎/桥返回 valid=false 时原样透传，绝不补字段；
     契约漂移时返回 valid=false + 违规明细，而不是把缺字段的文档交给调用方求和。
  2. **字段清单是契约本体**。响应自描述的 fields/row_fields/kind_fields 必须与冻结
     清单逐项同序相等；文档实际键集必须与清单一致（缺字段与多字段都算漂移）。
  3. **kind 是文本名不是数字**。行里的 kind 必须是非空字符串且不是纯数字串，
     否则说明引擎退回了枚举值序列化，基线文本与 JSON 会静默分叉。
  4. **行号 1 起、保留空行、段名取自期望侧**。与 CompareResourceTelemetryBaseline
     完全一致，否则同一处差异在两侧工具里会报出不同行号。
"""

import os

# 协议版本（kResourceProtocolSchemaVersion）。追加可选字段走 minor（此值 +1），
# 改名/删除/改语义走 major（换 schema 名）。读侧只认当前版本。
SCHEMA_VERSION = 1

# 单份基线文本的读取上限；超限显式报错，绝不静默截断后宣称相等。
MAX_BASELINE_BYTES = 4 * 1024 * 1024
# 单个行数组的校验上限（来源账本每个登记来源一行，可能远多于资源大类数）。
MAX_ROWS = 65536
# 响应里最多列出的违规/差异条目数（计数字段仍为真实总数）。
MAX_DETAILS = 64

UINT64_LIMIT = 1 << 64

# ── 冻结字段清单（顺序即引擎输出顺序，不得重排）──────────────────────────────

METRICS_TOP_FIELDS = [
    "valid", "healthy",
    "total_live", "total_stale_resolve", "total_generation_wrap",
    "total_pending_releases", "total_borrowed_slots",
    "breach_close", "publisher_rejected",
    "snapshot_refresh_count", "snapshot_refreshable_publishers",
    "rows",
]

METRICS_ROW_FIELDS = [
    "kind", "live", "peak", "capacity",
    "total_acquired", "total_released",
    "stale_resolve", "generation_wrap", "rejected", "estimated_bytes",
    "borrowed_slots", "borrow_acquired", "borrow_released",
    "borrow_rejected", "borrow_rejected_stale", "borrow_rejected_closing",
    "blocked_release", "deferred_released", "pending_releases",
    "unleased_peek", "reserved_slots", "registration_rejected",
]

PROFILE_TOP_FIELDS = [
    "valid", "healthy",
    "snapshot_refresh_count", "snapshot_refreshable_publishers",
    "kind_count", "pressure_total",
    "kinds",
]

PROFILE_ROW_FIELDS = [
    "kind", "pressure", "live", "borrowed_slots", "pending_releases",
    "blocked_release", "deferred_released", "unleased_peek",
]

# snapshot 只比 metrics 多一个 canonical，且插在 rows 之前；行契约复用同一份清单。
SNAPSHOT_TOP_FIELDS = METRICS_TOP_FIELDS[:-1] + ["canonical", "rows"]

SOURCES_TOP_FIELDS = [
    "valid", "healthy",
    "total_sources", "total_live", "total_over_release",
    "total_rejected", "ledger_rejected", "has_live_leak",
    "kinds", "rows",
]

SOURCES_ROW_FIELDS = [
    "source_id", "kind", "name",
    "acquired", "released", "live", "over_release", "rejected",
]

SOURCES_KIND_FIELDS = [
    "kind", "sources", "acquired", "released", "live", "over_release", "rejected",
]

DANGLING_TOP_FIELDS = [
    "valid", "healthy", "scope", "limitation",
    "total_stale_resolve", "total_generation_wrap",
    "suspects",
    "reference_publishers", "reference_sites",
    "reference_dangling", "reference_truncated",
    "dangling_sites",
]

DANGLING_SITE_FIELDS = [
    "handle", "world", "holder", "site", "status", "kind",
]

DANGLING_SUSPECT_FIELDS = [
    "kind", "stale_resolve", "generation_wrap", "live",
    "borrowed_slots", "pending_releases", "blocked_release", "deferred_released",
]

BASELINE_TOP_FIELDS = ["valid", "path", "bytes", "line_count", "canonical", "error"]

# 自描述清单的槽位顺序即引擎发射顺序。契约未使用的槽位取 None：
# 文档里出现该键就是漂移，而不是「可选字段」。
FIELD_LIST_KEYS = ("fields", "row_fields", "kind_fields", "site_fields", "suspect_fields")

# 契约表：arrays 把文档里的行数组键映射到校验它的那份字段清单。
CONTRACTS = {
    "get_resource_metrics": {
        "schema": "ulre.resource.metrics",
        "fields": METRICS_TOP_FIELDS,
        "row_fields": METRICS_ROW_FIELDS,
        "kind_fields": None,
        "arrays": {"rows": "row_fields"},
    },
    "get_resource_profile": {
        "schema": "ulre.resource.profile",
        "fields": PROFILE_TOP_FIELDS,
        "row_fields": PROFILE_ROW_FIELDS,
        "kind_fields": None,
        "arrays": {"kinds": "row_fields"},
    },
    "get_resource_snapshot": {
        "schema": "ulre.resource.snapshot",
        "fields": SNAPSHOT_TOP_FIELDS,
        "row_fields": METRICS_ROW_FIELDS,
        "kind_fields": None,
        "arrays": {"rows": "row_fields"},
    },
    "get_resource_sources": {
        "schema": "ulre.resource.sources",
        "fields": SOURCES_TOP_FIELDS,
        "row_fields": SOURCES_ROW_FIELDS,
        "kind_fields": SOURCES_KIND_FIELDS,
        "arrays": {"rows": "row_fields", "kinds": "kind_fields"},
    },
    # 审计文档有两份行契约（suspects / dangling_sites），且 schema 名带 major 后缀 /3；
    # schema_version 仍是协议版本 1，与其余五条读侧工具同值。
    "audit_resource_dangling": {
        "schema": "ulre.resource.dangling/3",
        "fields": DANGLING_TOP_FIELDS,
        "row_fields": None,
        "kind_fields": None,
        "site_fields": DANGLING_SITE_FIELDS,
        "suspect_fields": DANGLING_SUSPECT_FIELDS,
        "arrays": {"suspects": "suspect_fields", "dangling_sites": "site_fields"},
    },
    "save_resource_baseline": {
        "schema": "ulre.resource.baseline",
        "fields": BASELINE_TOP_FIELDS,
        "row_fields": None,
        "kind_fields": None,
        "arrays": {},
    },
}

RESOURCE_READ_TOOLS = tuple(CONTRACTS)

_BOOL_FIELDS = frozenset(("valid", "healthy", "has_live_leak", "reference_truncated"))
_TEXT_FIELDS = frozenset(("kind", "name", "canonical", "path", "error",
                          "scope", "limitation", "handle", "site", "status"))

# ── 三段规范文本（逐字节冻结于 ResourceTelemetryBaseline.h）──────────────────

SNAPSHOT_SECTION = "[snapshot]"
PROFILE_SECTION = "[profile]"
SOURCE_SECTION = "[sources]"
CANONICAL_SECTIONS = (SNAPSHOT_SECTION, PROFILE_SECTION, SOURCE_SECTION)

SNAPSHOT_TOTAL_KEYS = (
    "total_live", "stale", "wrap", "pending", "borrowed",
    "pub_rej", "refresh", "publishers", "breach",
)
SNAPSHOT_ROW_KEYS = (
    "kind", "live", "peak", "cap", "acq", "rel", "stale", "wrap", "rej", "bytes",
    "borrowed", "ba", "br", "brj", "brj_stale", "brj_closing",
    "blocked", "deferred", "pending", "peek", "reserved", "reg_rej",
)
PROFILE_TOTAL_KEYS = ("pressure_total", "kinds")
PROFILE_ROW_KEYS = (
    "kind", "pressure", "live", "borrowed", "pending", "blocked", "deferred", "peek",
)
SOURCE_TOTAL_KEYS = (
    "total_sources", "live", "over_release", "rejected", "ledger_rejected", "leak",
)
SOURCE_ROW_KEYS = ("kind", "sources", "acq", "rel", "live", "over", "rej")

_SECTION_KEYS = {
    SNAPSHOT_SECTION: (SNAPSHOT_TOTAL_KEYS, SNAPSHOT_ROW_KEYS),
    PROFILE_SECTION: (PROFILE_TOTAL_KEYS, PROFILE_ROW_KEYS),
    SOURCE_SECTION: (SOURCE_TOTAL_KEYS, SOURCE_ROW_KEYS),
}


def _error(code, **extra):
    out = {"valid": False, "error": code}
    out.update(extra)
    return out


def _is_count(value):
    """非负整数（bool 不算整数：True 会被静默当成 1）。"""
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _is_kind_name(value):
    """kind 必须是文本名：非空字符串，且不是纯数字串（枚举值序列化退化）。"""
    return isinstance(value, str) and value != "" and not value.isdigit()


def _schema_block_keys(contract):
    keys = ["schema", "schema_version", "schema_hash"]
    for key in FIELD_LIST_KEYS:
        if contract.get(key) is not None:
            keys.append(key)
    return keys


def _check_value(where, name, value, violations):
    if name in _BOOL_FIELDS:
        if not isinstance(value, bool):
            violations.append("%s.%s:not_bool" % (where, name))
    elif name in _TEXT_FIELDS:
        if not isinstance(value, str):
            violations.append("%s.%s:not_text" % (where, name))
        elif name == "kind" and not _is_kind_name(value):
            violations.append("%s.kind:not_kind_name" % where)
    elif not _is_count(value):
        violations.append("%s.%s:not_count" % (where, name))


def _check_object(where, obj, fields, violations):
    """键集必须与清单完全一致：缺字段与多字段都是契约漂移。"""
    for name in fields:
        if name not in obj:
            violations.append("%s.missing:%s" % (where, name))
    allowed = set(fields)
    for name in sorted(obj):
        if name not in allowed:
            violations.append("%s.unexpected:%s" % (where, name))
    for name in fields:
        if name in obj:
            _check_value(where, name, obj[name], violations)


def validate_document(tool_name, document):
    """校验一份资源遥测文档；通过则原样返回，漂移则返回 valid=false + 明细。

    引擎/桥自身的失败（valid 不为 true）原样透传：读侧不补字段、不造计数。
    """
    contract = CONTRACTS.get(tool_name)
    if contract is None:
        return _error("unknown_resource_tool", tool=tool_name)
    if not isinstance(document, dict):
        return _error("resource_document_not_object", tool=tool_name)
    if "valid" not in document:
        return _error("resource_schema_drift", tool=tool_name,
                      violations=["missing:valid"], violation_count=1)
    if not isinstance(document["valid"], bool):
        return _error("resource_schema_drift", tool=tool_name,
                      violations=["valid:not_bool"], violation_count=1)
    if document["valid"] is not True:
        return document

    violations = []

    if document.get("schema") != contract["schema"]:
        violations.append("schema_name:%r" % (document.get("schema"),))
    version = document.get("schema_version")
    if isinstance(version, bool) or not isinstance(version, int) or version != SCHEMA_VERSION:
        violations.append("schema_version:%r" % (version,))
    schema_hash = document.get("schema_hash")
    if isinstance(schema_hash, bool) or not isinstance(schema_hash, int) \
            or not 0 <= schema_hash < UINT64_LIMIT:
        violations.append("schema_hash:%r" % (schema_hash,))

    for key in FIELD_LIST_KEYS:
        expected = contract.get(key)
        if expected is None:
            if key in document:
                violations.append("unexpected:%s" % key)
            continue
        if document.get(key) != expected:
            violations.append("field_list_drift:%s" % key)

    allowed = set(contract["fields"]) | set(_schema_block_keys(contract))
    for name in contract["fields"]:
        if name not in document:
            violations.append("missing:%s" % name)
    for name in sorted(document):
        if name not in allowed:
            violations.append("unexpected:%s" % name)

    array_keys = set(contract["arrays"])
    for name in contract["fields"]:
        if name in document and name not in array_keys:
            _check_value("top", name, document[name], violations)

    for key, list_name in contract["arrays"].items():
        rows = document.get(key)
        if not isinstance(rows, list):
            violations.append("%s:not_array" % key)
            continue
        if len(rows) > MAX_ROWS:
            violations.append("%s:too_many_rows:%d" % (key, len(rows)))
            continue
        row_fields = contract[list_name]
        for index, row in enumerate(rows):
            if len(violations) >= MAX_DETAILS:
                break
            if not isinstance(row, dict):
                violations.append("%s[%d]:not_object" % (key, index))
                continue
            _check_object("%s[%d]" % (key, index), row, row_fields, violations)

    if violations:
        return _error("resource_schema_drift", tool=tool_name,
                      schema=document.get("schema"),
                      violation_count=len(violations),
                      violations=violations[:MAX_DETAILS])
    return document


def read_resource(tool_name, arguments, call_engine):
    """无参读侧工具的统一入口：拒绝多余参数，转发后做契约校验。"""
    if tool_name not in CONTRACTS:
        return _error("unknown_resource_tool", tool=tool_name)
    if arguments:
        return _error("unexpected_arguments", tool=tool_name,
                      arguments=sorted(arguments) if isinstance(arguments, dict) else None)
    return validate_document(tool_name, call_engine(tool_name))


# ── 规范文本解析 ─────────────────────────────────────────────────────────────


def split_lines(text):
    """按换行拆行，保留空行；末尾无换行时最后一段仍算一行（与引擎一致）。"""
    lines = []
    start = 0
    for index, char in enumerate(text):
        if char == "\n":
            lines.append(text[start:index])
            start = index + 1
    if start < len(text):
        lines.append(text[start:])
    return lines


def _parse_fields(line):
    """把 `k=v k=v` 行解析成有序字典；任一枚举不合规则返回 None。"""
    if not line:
        return None
    out = {}
    for token in line.split(" "):
        key, sep, value = token.partition("=")
        if not sep or not key or key in out or not value.isdigit():
            return None
        out[key] = value
    return out


def _parse_line(section, line, keys, where):
    values = _parse_fields(line)
    if values is None:
        return None, "%s:malformed" % where
    if tuple(values) != keys:
        return None, "%s:field_order" % where
    return {key: int(values[key]) for key in keys}, None


def parse_canonical(text):
    """解析三段规范文本；段名必须按冻结顺序各出现一次，行格式逐字段校验。"""
    if not isinstance(text, str):
        return _error("canonical_not_text")
    lines = split_lines(text)
    sections = {}
    section = None
    totals_seen = False
    rows = []
    index = 0

    while index < len(lines):
        line = lines[index]
        if line in CANONICAL_SECTIONS:
            if line in sections:
                return _error("canonical_duplicate_section", section=line, line=index + 1)
            if section is not None:
                sections[section] = {"totals": totals, "rows": rows}
            section = line
            totals_seen = False
            rows = []
            index += 1
            if index >= len(lines):
                return _error("canonical_missing_totals", section=section, line=index + 1)
            totals, problem = _parse_line(section, lines[index],
                                          _SECTION_KEYS[section][0],
                                          "%s.totals" % section)
            if problem:
                return _error("canonical_bad_totals", section=section,
                              line=index + 1, detail=problem)
            totals_seen = True
            index += 1
            continue

        if section is None:
            return _error("canonical_missing_section", line=index + 1)
        if not line:
            return _error("canonical_blank_line", section=section, line=index + 1)
        row, problem = _parse_line(section, line, _SECTION_KEYS[section][1],
                                   "%s.row" % section)
        if problem:
            return _error("canonical_bad_row", section=section,
                          line=index + 1, detail=problem)
        rows.append(row)
        index += 1

    if section is None:
        return _error("canonical_empty")
    sections[section] = {"totals": totals, "rows": rows}

    if tuple(sections) != CANONICAL_SECTIONS:
        return _error("canonical_section_order", sections=list(sections))
    if not totals_seen:
        return _error("canonical_missing_totals", section=section)

    return {"valid": True, "line_count": len(lines), "sections": sections}


# ── 离线基线回归 ─────────────────────────────────────────────────────────────


def _changed_fields(section, expected, actual):
    """两侧行都能解析时，给出逐字段差异；否则留空（差异仍由行号定位）。"""
    if section not in _SECTION_KEYS or expected in CANONICAL_SECTIONS \
            or actual in CANONICAL_SECTIONS:
        return []
    left = _parse_fields(expected)
    right = _parse_fields(actual)
    if left is None or right is None:
        return []
    changes = []
    for key in left:
        if key not in right:
            changes.append({"field": key, "expected": left[key], "actual": None})
        elif left[key] != right[key]:
            changes.append({"field": key, "expected": left[key], "actual": right[key]})
    for key in right:
        if key not in left:
            changes.append({"field": key, "expected": None, "actual": right[key]})
    return changes[:MAX_DETAILS]


def compare_baseline(expected, actual):
    """逐行比对两份基线文本，语义与 CompareResourceTelemetryBaseline 一致。

    `line` 为 1 起行号；行数不同时指向首个缺失行，缺失侧字符串留空。
    `same` 为真时其余差异字段无意义。额外给出 changed_fields 便于定位到字段。
    """
    left = split_lines(expected)
    right = split_lines(actual)
    diff = {
        "same": True,
        "line": 0,
        "section": "",
        "expected": "",
        "actual": "",
        "expected_lines": len(left),
        "actual_lines": len(right),
        "changed_fields": [],
    }
    common = min(len(left), len(right))
    section = ""

    for index in range(common):
        if left[index] in CANONICAL_SECTIONS:
            section = left[index]
        if left[index] != right[index]:
            diff["same"] = False
            diff["line"] = index + 1
            diff["section"] = section
            diff["expected"] = left[index]
            diff["actual"] = right[index]
            diff["changed_fields"] = _changed_fields(section, left[index], right[index])
            return diff

    if len(left) != len(right):
        diff["same"] = False
        diff["line"] = common + 1
        diff["section"] = section
        if common < len(left):
            diff["expected"] = left[common]
        if common < len(right):
            diff["actual"] = right[common]
        diff["changed_fields"] = _changed_fields(section, diff["expected"], diff["actual"])

    return diff


def load_baseline(path):
    """只读载入一份已落盘的基线文本；不翻译换行，保持与引擎写出的字节一致。"""
    if not isinstance(path, str) or not path:
        return _error("invalid_baseline_path")
    try:
        size = os.path.getsize(path)
    except OSError as exc:
        return _error("baseline_read_failed", path=path, detail=str(exc))
    if size > MAX_BASELINE_BYTES:
        return _error("baseline_too_large", path=path, bytes=size, limit=MAX_BASELINE_BYTES)
    try:
        with open(path, "r", encoding="utf-8", newline="") as stream:
            text = stream.read()
    except (OSError, UnicodeDecodeError, ValueError) as exc:
        return _error("baseline_read_failed", path=path, detail=str(exc))
    return {
        "valid": True,
        "path": path,
        "bytes": size,
        "line_count": len(split_lines(text)),
        "text": text,
    }


def compare_resource_baseline(expected_path, actual_path):
    """比对两份基线文件。比对成功即 valid=true，回归结论由 same 表达。"""
    left = load_baseline(expected_path)
    if not left["valid"]:
        return left
    right = load_baseline(actual_path)
    if not right["valid"]:
        return right
    diff = compare_baseline(left["text"], right["text"])
    diff["valid"] = True
    diff["expected_path"] = expected_path
    diff["actual_path"] = actual_path
    diff["expected_bytes"] = left["bytes"]
    diff["actual_bytes"] = right["bytes"]
    return diff