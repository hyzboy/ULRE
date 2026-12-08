"""资源遥测读侧工具（ulre.resource.*）的离线回归。

判定口径：读侧只做「转发 + 契约校验」，契约本体是引擎冻结的字段名清单与顺序；
取值失败原样透传，契约漂移显式报错；基线比对逐字镜像引擎的逐行语义。

重点钉住的易错点：
  · 引擎失败（valid=false）不得被补零或补字段后交给调用方求和；
  · 字段改名/删除/新增/重排、schema 版本与 hash 越界都必须被检出；
  · 行里的 kind 退化成枚举数字必须被检出（否则文本与 JSON 静默分叉）；
  · 基线首差行号 1 起、段名取自期望侧、空行保留、行数不等指向首个缺失行；
  · 检出回归是发现（valid=true / same=false），不是工具错误。
"""

import json
import os
import tempfile
import unittest

import mcp_server
import resource_telemetry as rt


READ_TOOLS = (
    "get_resource_metrics",
    "get_resource_profile",
    "get_resource_snapshot",
    "get_resource_sources",
    "audit_resource_dangling",
    "save_resource_baseline",
)


def _schema_block(name, fields, row_fields=None, kind_fields=None,
                  version=rt.SCHEMA_VERSION, schema_hash=0x0123456789ABCDEF,
                  site_fields=None, suspect_fields=None):
    block = {
        "schema": name,
        "schema_version": version,
        "schema_hash": schema_hash,
        "fields": list(fields),
    }
    if row_fields is not None:
        block["row_fields"] = list(row_fields)
    if kind_fields is not None:
        block["kind_fields"] = list(kind_fields)
    if site_fields is not None:
        block["site_fields"] = list(site_fields)
    if suspect_fields is not None:
        block["suspect_fields"] = list(suspect_fields)
    return block


def _metrics_row(kind="Buffer", **overrides):
    row = {
        "kind": kind, "live": 7, "peak": 9, "capacity": 16,
        "total_acquired": 20, "total_released": 13,
        "stale_resolve": 0, "generation_wrap": 0, "rejected": 0,
        "estimated_bytes": 4096,
        "borrowed_slots": 2, "borrow_acquired": 5, "borrow_released": 3,
        "borrow_rejected": 0, "borrow_rejected_stale": 0, "borrow_rejected_closing": 0,
        "blocked_release": 0, "deferred_released": 0, "pending_releases": 1,
        "unleased_peek": 0, "reserved_slots": 0, "registration_rejected": 0,
    }
    row.update(overrides)
    return row


def _metrics(**overrides):
    doc = {
        "valid": True, "healthy": True,
        "total_live": 7, "total_stale_resolve": 0, "total_generation_wrap": 0,
        "total_pending_releases": 1, "total_borrowed_slots": 2,
        "breach_close": 0, "publisher_rejected": 0,
        "snapshot_refresh_count": 3, "snapshot_refreshable_publishers": 2,
        "rows": [_metrics_row()],
    }
    doc.update(_schema_block("ulre.resource.metrics", rt.METRICS_TOP_FIELDS,
                             rt.METRICS_ROW_FIELDS))
    doc.update(overrides)
    return doc


def _profile_row(kind="Buffer", **overrides):
    row = {
        "kind": kind, "pressure": 3, "live": 7, "borrowed_slots": 2,
        "pending_releases": 1, "blocked_release": 0, "deferred_released": 0,
        "unleased_peek": 0,
    }
    row.update(overrides)
    return row


def _profile(**overrides):
    doc = {
        "valid": True, "healthy": True,
        "snapshot_refresh_count": 3, "snapshot_refreshable_publishers": 2,
        "kind_count": 1, "pressure_total": 3,
        "kinds": [_profile_row()],
    }
    doc.update(_schema_block("ulre.resource.profile", rt.PROFILE_TOP_FIELDS,
                             rt.PROFILE_ROW_FIELDS))
    doc.update(overrides)
    return doc


def _snapshot(**overrides):
    doc = _metrics()
    doc["canonical"] = _canonical_text()
    doc["schema"] = "ulre.resource.snapshot"
    doc["fields"] = list(rt.SNAPSHOT_TOP_FIELDS)
    doc.update(overrides)
    return doc


def _source_row(source_id=1, kind="Buffer", name="world.render", **overrides):
    row = {
        "source_id": source_id, "kind": kind, "name": name,
        "acquired": 20, "released": 13, "live": 7, "over_release": 0, "rejected": 0,
    }
    row.update(overrides)
    return row


def _kind_row(kind="Buffer", **overrides):
    row = {
        "kind": kind, "sources": 2, "acquired": 20, "released": 13,
        "live": 7, "over_release": 0, "rejected": 0,
    }
    row.update(overrides)
    return row


def _sources(**overrides):
    doc = {
        "valid": True, "healthy": True,
        "total_sources": 2, "total_live": 7, "total_over_release": 0,
        "total_rejected": 0, "ledger_rejected": 0, "has_live_leak": True,
        "kinds": [_kind_row()], "rows": [_source_row()],
    }
    doc.update(_schema_block("ulre.resource.sources", rt.SOURCES_TOP_FIELDS,
                             rt.SOURCES_ROW_FIELDS, rt.SOURCES_KIND_FIELDS))
    doc.update(overrides)
    return doc


def _suspect_row(kind="Buffer", **overrides):
    row = {
        "kind": kind, "stale_resolve": 2, "generation_wrap": 0, "live": 7,
        "borrowed_slots": 2, "pending_releases": 1,
        "blocked_release": 0, "deferred_released": 0,
    }
    row.update(overrides)
    return row


def _site_row(handle="0000000100000002", **overrides):
    row = {
        "handle": handle, "world": 1, "holder": 42,
        "site": "ecs.render.mesh", "status": "stale_generation", "kind": "Buffer",
    }
    row.update(overrides)
    return row


def _dangling(**overrides):
    # 有一条悬挂站点 ⇒ 引擎的 healthy 必为 false；读侧不做跨字段算术，
    # 但夹具本身要与引擎判据一致，免得把矛盾文档当成正常样本。
    doc = {
        "valid": True, "healthy": False,
        "scope": "ledger_counters_and_reference_snapshot",
        "limitation": "entity_component_holders_only_system_and_table_holders_not_scanned",
        "total_stale_resolve": 2, "total_generation_wrap": 0,
        "suspects": [_suspect_row()],
        "reference_publishers": 3, "reference_sites": 5,
        "reference_dangling": 1, "reference_truncated": False,
        "dangling_sites": [_site_row()],
    }
    doc.update(_schema_block("ulre.resource.dangling/3", rt.DANGLING_TOP_FIELDS,
                             site_fields=rt.DANGLING_SITE_FIELDS,
                             suspect_fields=rt.DANGLING_SUSPECT_FIELDS))
    doc.update(overrides)
    return doc


def _baseline(**overrides):
    doc = {
        "valid": True,
        "path": ".ulre-captures/resource_baseline_1.txt",
        "bytes": 128, "line_count": 8,
        "canonical": _canonical_text(),
        "error": "",
    }
    doc.update(_schema_block("ulre.resource.baseline", rt.BASELINE_TOP_FIELDS))
    doc.update(overrides)
    return doc


# ── 三段规范文本夹具（格式串逐字取自 ResourceTelemetryBaseline.h）────────────

_SNAP_TOTALS = {"total_live": 7, "stale": 0, "wrap": 0, "pending": 1, "borrowed": 2,
                "pub_rej": 0, "refresh": 3, "publishers": 2, "breach": 0}
_SNAP_ROW = {"kind": 1, "live": 7, "peak": 9, "cap": 16, "acq": 20, "rel": 13,
             "stale": 0, "wrap": 0, "rej": 0, "bytes": 4096, "borrowed": 2,
             "ba": 5, "br": 3, "brj": 0, "brj_stale": 0, "brj_closing": 0,
             "blocked": 0, "deferred": 0, "pending": 1, "peek": 0,
             "reserved": 0, "reg_rej": 0}
_PROF_TOTALS = {"pressure_total": 3, "kinds": 1}
_PROF_ROW = {"kind": 1, "pressure": 3, "live": 7, "borrowed": 2, "pending": 1,
             "blocked": 0, "deferred": 0, "peek": 0}
_SRC_TOTALS = {"total_sources": 2, "live": 7, "over_release": 0, "rejected": 0,
               "ledger_rejected": 0, "leak": 1}
_SRC_ROW = {"kind": 1, "sources": 2, "acq": 20, "rel": 13, "live": 7,
            "over": 0, "rej": 0}


def _text_line(values):
    return " ".join("%s=%d" % (key, values[key]) for key in values)


def _canonical_text(snapshot_row=None, profile_row=None, source_row=None):
    snapshot_row = _SNAP_ROW if snapshot_row is None else snapshot_row
    profile_row = _PROF_ROW if profile_row is None else profile_row
    source_row = _SRC_ROW if source_row is None else source_row
    return (
        "[snapshot]\n" + _text_line(_SNAP_TOTALS) + "\n" + _text_line(snapshot_row) + "\n"
        "[profile]\n" + _text_line(_PROF_TOTALS) + "\n" + _text_line(profile_row) + "\n"
        "[sources]\n" + _text_line(_SRC_TOTALS) + "\n" + _text_line(source_row) + "\n"
    )


def _call_tool(name, document=None, arguments=None, engine_error=None):
    """走完整 tools/call 通道；call_engine 用替身，绝不连真实管道。"""
    seen = []

    def fake_call(method, params=None):
        seen.append((method, params))
        if engine_error is not None:
            return engine_error
        return document

    original = mcp_server.call_engine
    mcp_server.call_engine = fake_call
    try:
        request = {"id": 1, "method": "tools/call",
                   "params": {"name": name, "arguments": {} if arguments is None else arguments}}
        response = mcp_server.handle(request)
    finally:
        mcp_server.call_engine = original
    value = json.loads(response["result"]["content"][0]["text"])
    return value, response["result"]["isError"], seen


class ResourceTelemetryRegistrationTest(unittest.TestCase):
    def test_resource_tools_are_registered(self):
        response = mcp_server.handle({"id": 1, "method": "tools/list"})
        tools = {tool["name"]: tool for tool in response["result"]["tools"]}
        for name in READ_TOOLS + ("compare_resource_baseline",):
            self.assertIn(name, tools)
        for name in READ_TOOLS:
            self.assertEqual(tools[name]["inputSchema"]["properties"], {})
        compare = tools["compare_resource_baseline"]["inputSchema"]
        self.assertEqual(sorted(compare["required"]), ["actual_path", "expected_path"])

    def test_read_tools_forward_without_arguments(self):
        builders = {
            "get_resource_metrics": _metrics,
            "get_resource_profile": _profile,
            "get_resource_snapshot": _snapshot,
            "get_resource_sources": _sources,
            "audit_resource_dangling": _dangling,
            "save_resource_baseline": _baseline,
        }
        for name in READ_TOOLS:
            document = builders[name]()
            value, is_error, seen = _call_tool(name, document)
            self.assertFalse(is_error, name)
            self.assertEqual(value, document, name)
            self.assertEqual(seen, [(name, None)], name)

    def test_read_tools_reject_arguments_without_calling_engine(self):
        for name in READ_TOOLS:
            value, is_error, seen = _call_tool(name, _metrics(), {"world_id": 1})
            self.assertTrue(is_error, name)
            self.assertEqual(value["error"], "unexpected_arguments", name)
            self.assertEqual(seen, [], name)


class ResourceContractDriftTest(unittest.TestCase):
    def _drift(self, document, tool="get_resource_metrics"):
        value, is_error, _ = _call_tool(tool, document)
        self.assertTrue(is_error)
        self.assertEqual(value["error"], "resource_schema_drift")
        self.assertGreaterEqual(value["violation_count"], 1)
        return value["violations"]

    def test_engine_failure_is_passed_through_unchanged(self):
        failure = {"valid": False, "error": "bridge_unavailable"}
        value, is_error, _ = _call_tool("get_resource_metrics", failure)
        self.assertTrue(is_error)
        self.assertEqual(value, failure)
        self.assertNotIn("total_live", value)

    def test_missing_valid_is_drift_not_success(self):
        document = _metrics()
        del document["valid"]
        self.assertIn("missing:valid", self._drift(document))

    def test_non_bool_valid_is_drift(self):
        self.assertIn("valid:not_bool", self._drift(_metrics(valid=1)))

    def test_renamed_top_field_is_drift(self):
        document = _metrics()
        document["total_borrowed"] = document.pop("total_borrowed_slots")
        violations = self._drift(document)
        self.assertIn("missing:total_borrowed_slots", violations)
        self.assertIn("unexpected:total_borrowed", violations)

    def test_added_top_field_is_drift(self):
        self.assertIn("unexpected:total_new_counter",
                      self._drift(_metrics(total_new_counter=0)))

    def test_reordered_field_list_is_drift(self):
        document = _metrics()
        document["fields"] = list(reversed(rt.METRICS_TOP_FIELDS))
        self.assertIn("field_list_drift:fields", self._drift(document))

    def test_missing_row_field_list_is_drift(self):
        document = _metrics()
        del document["row_fields"]
        self.assertIn("field_list_drift:row_fields", self._drift(document))

    def test_schema_name_version_and_hash_are_checked(self):
        self.assertIn("schema_name:'ulre.resource.metrics/2'",
                      self._drift(_metrics(schema="ulre.resource.metrics/2")))
        self.assertIn("schema_version:2", self._drift(_metrics(schema_version=2)))
        self.assertIn("schema_version:True", self._drift(_metrics(schema_version=True)))
        self.assertIn("schema_hash:%d" % (1 << 64),
                      self._drift(_metrics(schema_hash=1 << 64)))
        self.assertIn("schema_hash:-1", self._drift(_metrics(schema_hash=-1)))

    def test_numeric_kind_is_drift(self):
        self.assertIn("rows[0].kind:not_text",
                      self._drift(_metrics(rows=[_metrics_row(kind=1)])))
        for kind in ("1", ""):
            document = _metrics(rows=[_metrics_row(kind=kind)])
            self.assertIn("rows[0].kind:not_kind_name", self._drift(document))

    def test_row_key_set_is_checked(self):
        row = _metrics_row()
        del row["reserved_slots"]
        row["extra"] = 0
        violations = self._drift(_metrics(rows=[row]))
        self.assertIn("rows[0].missing:reserved_slots", violations)
        self.assertIn("rows[0].unexpected:extra", violations)

    def test_counter_types_are_checked(self):
        self.assertIn("top.total_live:not_count", self._drift(_metrics(total_live=-1)))
        self.assertIn("top.total_live:not_count", self._drift(_metrics(total_live=True)))
        self.assertIn("top.healthy:not_bool", self._drift(_metrics(healthy=1)))
        self.assertIn("rows[0].live:not_count",
                      self._drift(_metrics(rows=[_metrics_row(live="7")])) )

    def test_rows_must_be_an_array(self):
        self.assertIn("rows:not_array", self._drift(_metrics(rows={})))

    def test_row_limit_is_enforced(self):
        original = rt.MAX_ROWS
        rt.MAX_ROWS = 1
        try:
            violations = self._drift(_metrics(rows=[_metrics_row(), _metrics_row(kind="Texture")]))
        finally:
            rt.MAX_ROWS = original
        self.assertIn("rows:too_many_rows:2", violations)

    def test_profile_uses_kinds_array(self):
        value, is_error, _ = _call_tool("get_resource_profile", _profile())
        self.assertFalse(is_error)
        document = _profile(kinds=[_profile_row(kind="Texture", pressure=9)])
        value, is_error, _ = _call_tool("get_resource_profile", document)
        self.assertFalse(is_error)
        self.assertIn("kinds[0].kind:not_text",
                      self._drift(_profile(kinds=[_profile_row(kind=2)]),
                                  "get_resource_profile"))
        self.assertIn("kinds[0].kind:not_kind_name",
                      self._drift(_profile(kinds=[_profile_row(kind="2")]),
                                  "get_resource_profile"))

    def test_snapshot_requires_canonical_and_reuses_metric_rows(self):
        value, is_error, _ = _call_tool("get_resource_snapshot", _snapshot())
        self.assertFalse(is_error)
        document = _snapshot()
        del document["canonical"]
        self.assertIn("missing:canonical", self._drift(document, "get_resource_snapshot"))
        self.assertIn("rows[0].missing:reserved_slots",
                      self._drift(_snapshot(rows=[{"kind": "Buffer"}]),
                                  "get_resource_snapshot"))

    def test_sources_validates_three_field_lists(self):
        value, is_error, _ = _call_tool("get_resource_sources", _sources())
        self.assertFalse(is_error)
        document = _sources()
        document["kind_fields"] = list(reversed(rt.SOURCES_KIND_FIELDS))
        self.assertIn("field_list_drift:kind_fields", self._drift(document, "get_resource_sources"))
        self.assertIn("rows[0].source_id:not_count",
                      self._drift(_sources(rows=[_source_row(source_id="1")]),
                                  "get_resource_sources"))
        self.assertIn("kinds[0].sources:not_count",
                      self._drift(_sources(kinds=[_kind_row(sources=-1)]),
                                  "get_resource_sources"))
        self.assertIn("top.has_live_leak:not_bool",
                      self._drift(_sources(has_live_leak=1), "get_resource_sources"))

    def test_baseline_has_no_row_lists_and_allows_write_failure(self):
        value, is_error, _ = _call_tool("save_resource_baseline", _baseline())
        self.assertFalse(is_error)
        self.assertIn("unexpected:row_fields",
                      self._drift(_baseline(row_fields=[]), "save_resource_baseline"))
        failure = _baseline(valid=False, error="baseline_write_failed", path="", bytes=0,
                            line_count=0, canonical="")
        value, is_error, _ = _call_tool("save_resource_baseline", failure)
        self.assertTrue(is_error)
        self.assertEqual(value, failure)

    def test_non_object_document_is_rejected(self):
        value, is_error, _ = _call_tool("get_resource_metrics", [])
        self.assertTrue(is_error)
        self.assertEqual(value["error"], "resource_document_not_object")


class ResourceDanglingAuditContractTest(unittest.TestCase):
    """审计文档的两份行契约与 major 后缀 schema 名（rh9-audit 把 /2 升到 /3）。"""

    def _drift(self, document):
        value, is_error, _ = _call_tool("audit_resource_dangling", document)
        self.assertTrue(is_error)
        self.assertEqual(value["error"], "resource_schema_drift")
        self.assertGreaterEqual(value["violation_count"], 1)
        return value["violations"]

    def test_clean_and_unhealthy_documents_are_both_accepted(self):
        clean = _dangling(healthy=True, suspects=[], dangling_sites=[],
                          reference_dangling=0, total_stale_resolve=0)
        for document in (clean, _dangling()):
            value, is_error, seen = _call_tool("audit_resource_dangling", document)
            self.assertFalse(is_error)
            self.assertEqual(value, document)
            self.assertEqual(seen, [("audit_resource_dangling", None)])

    def test_major_suffix_is_part_of_the_name_not_the_version(self):
        self.assertEqual(rt.CONTRACTS["audit_resource_dangling"]["schema"],
                         "ulre.resource.dangling/3")
        self.assertIn("schema_name:'ulre.resource.dangling'",
                      self._drift(_dangling(schema="ulre.resource.dangling")))
        self.assertIn("schema_name:'ulre.resource.dangling/2'",
                      self._drift(_dangling(schema="ulre.resource.dangling/2")))
        self.assertIn("schema_version:3", self._drift(_dangling(schema_version=3)))

    def test_three_field_lists_are_checked_and_row_lists_are_rejected(self):
        for key, fields in (("fields", rt.DANGLING_TOP_FIELDS),
                            ("site_fields", rt.DANGLING_SITE_FIELDS),
                            ("suspect_fields", rt.DANGLING_SUSPECT_FIELDS)):
            document = _dangling()
            document[key] = list(reversed(fields))
            self.assertIn("field_list_drift:%s" % key, self._drift(document))
            document = _dangling()
            del document[key]
            self.assertIn("field_list_drift:%s" % key, self._drift(document))
        self.assertIn("unexpected:row_fields", self._drift(_dangling(row_fields=[])))
        self.assertIn("unexpected:kind_fields", self._drift(_dangling(kind_fields=[])))

    def test_site_rows_are_checked(self):
        self.assertIn("dangling_sites[0].handle:not_text",
                      self._drift(_dangling(dangling_sites=[_site_row(handle=1)])))
        self.assertIn("dangling_sites[0].world:not_count",
                      self._drift(_dangling(dangling_sites=[_site_row(world="1")])))
        self.assertIn("dangling_sites[0].holder:not_count",
                      self._drift(_dangling(dangling_sites=[_site_row(holder=True)])))
        self.assertIn("dangling_sites[0].status:not_text",
                      self._drift(_dangling(dangling_sites=[_site_row(status=3)])))
        self.assertIn("dangling_sites[0].kind:not_kind_name",
                      self._drift(_dangling(dangling_sites=[_site_row(kind="3")])))
        row = _site_row()
        del row["site"]
        row["extra"] = 0
        violations = self._drift(_dangling(dangling_sites=[row]))
        self.assertIn("dangling_sites[0].missing:site", violations)
        self.assertIn("dangling_sites[0].unexpected:extra", violations)

    def test_suspect_rows_are_checked(self):
        self.assertIn("suspects[0].kind:not_kind_name",
                      self._drift(_dangling(suspects=[_suspect_row(kind="")])) )
        self.assertIn("suspects[0].live:not_count",
                      self._drift(_dangling(suspects=[_suspect_row(live=-1)])))
        self.assertIn("suspects[0].missing:deferred_released",
                      self._drift(_dangling(suspects=[{"kind": "Buffer"}])))

    def test_top_types_and_both_arrays_are_checked(self):
        self.assertIn("top.reference_truncated:not_bool",
                      self._drift(_dangling(reference_truncated=0)))
        self.assertIn("top.scope:not_text", self._drift(_dangling(scope=1)))
        self.assertIn("top.limitation:not_text", self._drift(_dangling(limitation=None)))
        self.assertIn("top.reference_dangling:not_count",
                      self._drift(_dangling(reference_dangling=-1)))
        self.assertIn("suspects:not_array", self._drift(_dangling(suspects={})))
        self.assertIn("dangling_sites:not_array", self._drift(_dangling(dangling_sites=1)))

    def test_engine_failure_and_row_limit(self):
        failure = {"valid": False, "error": "bridge_unavailable"}
        value, is_error, _ = _call_tool("audit_resource_dangling", failure)
        self.assertTrue(is_error)
        self.assertEqual(value, failure)
        original = rt.MAX_ROWS
        rt.MAX_ROWS = 1
        try:
            violations = self._drift(_dangling(suspects=[_suspect_row(),
                                                         _suspect_row(kind="Texture")]))
        finally:
            rt.MAX_ROWS = original
        self.assertIn("suspects:too_many_rows:2", violations)


class CanonicalTextTest(unittest.TestCase):
    def test_split_lines_keeps_empty_lines_and_trailing_fragment(self):
        self.assertEqual(rt.split_lines(""), [])
        self.assertEqual(rt.split_lines("a\n"), ["a"])
        self.assertEqual(rt.split_lines("a\n\n"), ["a", ""])
        self.assertEqual(rt.split_lines("a\nb"), ["a", "b"])
        self.assertEqual(rt.split_lines("\n"), [""])

    def test_parse_canonical_reads_all_three_sections(self):
        parsed = rt.parse_canonical(_canonical_text())
        self.assertTrue(parsed["valid"])
        self.assertEqual(parsed["line_count"], 9)
        self.assertEqual(list(parsed["sections"]), list(rt.CANONICAL_SECTIONS))
        snapshot = parsed["sections"]["[snapshot]"]
        self.assertEqual(snapshot["totals"]["total_live"], 7)
        self.assertEqual(snapshot["rows"][0]["reg_rej"], 0)
        self.assertEqual(parsed["sections"]["[profile]"]["rows"][0]["pressure"], 3)
        self.assertEqual(parsed["sections"]["[sources]"]["totals"]["leak"], 1)

    def test_parse_canonical_rejects_blank_line(self):
        text = _canonical_text().replace("[profile]\n", "\n[profile]\n", 1)
        parsed = rt.parse_canonical(text)
        self.assertFalse(parsed["valid"])
        self.assertEqual(parsed["error"], "canonical_blank_line")
        self.assertEqual(parsed["line"], 4)
        # 段名后紧跟空行时 totals 尚未读到，按缺 totals 报错而非空行。
        after_header = _canonical_text().replace("[profile]\n", "[profile]\n\n", 1)
        self.assertEqual(rt.parse_canonical(after_header)["error"], "canonical_bad_totals")

    def test_parse_canonical_rejects_field_reorder_and_non_numeric(self):
        row = dict(_SNAP_ROW)
        reordered = " ".join("%s=%d" % (key, row[key]) for key in reversed(list(row)))
        text = _canonical_text().replace(_text_line(_SNAP_ROW), reordered, 1)
        self.assertEqual(rt.parse_canonical(text)["error"], "canonical_bad_row")
        text = _canonical_text().replace("live=7 peak=9", "live=seven peak=9", 1)
        self.assertEqual(rt.parse_canonical(text)["error"], "canonical_bad_row")

    def test_parse_canonical_rejects_missing_or_reordered_sections(self):
        text = _canonical_text().split("[sources]")[0]
        self.assertEqual(rt.parse_canonical(text)["error"], "canonical_section_order")
        self.assertEqual(rt.parse_canonical("")["error"], "canonical_empty")
        self.assertEqual(rt.parse_canonical("total_live=7\n")["error"],
                         "canonical_missing_section")
        duplicated = _canonical_text() + "[snapshot]\n" + _text_line(_SNAP_TOTALS) + "\n"
        self.assertEqual(rt.parse_canonical(duplicated)["error"],
                         "canonical_duplicate_section")

    def test_parse_canonical_rejects_truncated_section(self):
        self.assertEqual(rt.parse_canonical("[snapshot]\n")["error"],
                         "canonical_missing_totals")


class BaselineCompareTest(unittest.TestCase):
    def test_identical_text_is_same(self):
        diff = rt.compare_baseline(_canonical_text(), _canonical_text())
        self.assertTrue(diff["same"])
        self.assertEqual(diff["line"], 0)
        self.assertEqual(diff["expected_lines"], 9)
        self.assertEqual(diff["changed_fields"], [])

    def test_first_difference_is_one_based_and_section_from_expected(self):
        expected = _canonical_text()
        actual = _canonical_text(snapshot_row=dict(_SNAP_ROW, live=8))
        diff = rt.compare_baseline(expected, actual)
        self.assertFalse(diff["same"])
        self.assertEqual(diff["line"], 3)
        self.assertEqual(diff["section"], "[snapshot]")
        self.assertEqual(diff["changed_fields"],
                         [{"field": "live", "expected": "7", "actual": "8"}])

    def test_section_header_difference_reports_expected_side_section(self):
        # 引擎在比较之前先用期望侧行更新 section，故段名行本身出错时
        # 报告的是期望侧的新段名，而不是上一段。
        expected = _canonical_text()
        actual = expected.replace("[profile]", "[profiles]", 1)
        diff = rt.compare_baseline(expected, actual)
        self.assertFalse(diff["same"])
        self.assertEqual(diff["line"], 4)
        self.assertEqual(diff["section"], "[profile]")
        self.assertEqual(diff["changed_fields"], [])

    def test_unequal_line_counts_point_at_first_missing_line(self):
        expected = _canonical_text()
        actual = expected.replace(_text_line(_SRC_ROW) + "\n", "", 1)
        diff = rt.compare_baseline(expected, actual)
        self.assertFalse(diff["same"])
        self.assertEqual(diff["line"], 9)
        self.assertEqual(diff["expected_lines"], 9)
        self.assertEqual(diff["actual_lines"], 8)
        self.assertEqual(diff["actual"], "")
        self.assertEqual(diff["expected"], _text_line(_SRC_ROW))

    def test_empty_line_difference_is_not_ignored(self):
        expected = _canonical_text()
        actual = expected.replace("[profile]\n", "[profile]\n\n", 1)
        diff = rt.compare_baseline(expected, actual)
        self.assertFalse(diff["same"])
        self.assertEqual(diff["line"], 5)
        self.assertEqual(diff["expected"], _text_line(_PROF_TOTALS))
        self.assertEqual(diff["actual"], "")

    def test_compare_files_reports_regression_as_a_finding(self):
        with tempfile.TemporaryDirectory(prefix="ulre_mcp_") as folder:
            expected_path = os.path.join(folder, "expected.txt")
            actual_path = os.path.join(folder, "actual.txt")
            with open(expected_path, "w", encoding="utf-8", newline="") as stream:
                stream.write(_canonical_text())
            with open(actual_path, "w", encoding="utf-8", newline="") as stream:
                stream.write(_canonical_text(profile_row=dict(_PROF_ROW, pressure=9)))
            value, is_error, seen = _call_tool(
                "compare_resource_baseline", None,
                {"expected_path": expected_path, "actual_path": actual_path})
            self.assertFalse(is_error)
            self.assertTrue(value["valid"])
            self.assertFalse(value["same"])
            self.assertEqual(value["line"], 6)
            self.assertEqual(value["section"], "[profile]")
            self.assertEqual(seen, [])

            with open(actual_path, "w", encoding="utf-8", newline="") as stream:
                stream.write(_canonical_text())
            value, is_error, _ = _call_tool(
                "compare_resource_baseline", None,
                {"expected_path": expected_path, "actual_path": actual_path})
            self.assertFalse(is_error)
            self.assertTrue(value["same"])
            self.assertEqual(value["expected_bytes"], value["actual_bytes"])

    def test_missing_paths_are_explicit_errors(self):
        with tempfile.TemporaryDirectory(prefix="ulre_mcp_") as folder:
            missing = os.path.join(folder, "absent.txt")
            value, is_error, _ = _call_tool(
                "compare_resource_baseline", None,
                {"expected_path": missing, "actual_path": missing})
            self.assertTrue(is_error)
            self.assertEqual(value["error"], "baseline_read_failed")

    def test_oversized_baseline_is_rejected_not_truncated(self):
        with tempfile.TemporaryDirectory(prefix="ulre_mcp_") as folder:
            path = os.path.join(folder, "big.txt")
            with open(path, "w", encoding="utf-8", newline="") as stream:
                stream.write(_canonical_text())
            original = rt.MAX_BASELINE_BYTES
            rt.MAX_BASELINE_BYTES = 8
            try:
                value, is_error, _ = _call_tool(
                    "compare_resource_baseline", None,
                    {"expected_path": path, "actual_path": path})
            finally:
                rt.MAX_BASELINE_BYTES = original
            self.assertTrue(is_error)
            self.assertEqual(value["error"], "baseline_too_large")

    def test_compare_requires_both_paths(self):
        value, is_error, _ = _call_tool("compare_resource_baseline", None, {})
        self.assertTrue(is_error)
        self.assertIn("expected_path", value["error"])


if __name__ == "__main__":
    unittest.main()