"""S6：get_sync_trace 的 MCP 层——透传、分页与离线审计。

判定口径跟 `audit_sync_trace` 一致：只有证据齐全才 PASS，明确冲突才 FAIL，
其余一律 UNKNOWN。这里重点钉住三件容易写错的事：

  1. "查不到"必须是 UNKNOWN，不能变成 PASS 或 FAIL；
  2. 分页必须有界（页数 + 事件数），超限即 UNKNOWN；
  3. 同一资源出现两个代际、layout 链断开、dst 为空，都是 FAIL 而不是"忽略"。
"""
import unittest

import mcp_server


def _stage_mask(bit):
    return {"hex": "0x%016x" % bit, "names": ["COMPUTE_SHADER"]}


def _use(event_id="1", resource_id="10", generation="1", read_write="read",
         pass_id=0, offset="0", size="64", whole_size=False,
         declaration_source="declared", stage_bit=1 << 1, access_bit=1 << 1):
    return {
        "entry": "use",
        "event_id": event_id,
        "order": event_id,
        "pass_id": pass_id,
        "pass_name": "MainEarlyCull",
        "resource_id": resource_id,
        "generation": generation,
        "resource_kind": 1,
        "stage": _stage_mask(stage_bit),
        "access": {"hex": "0x%016x" % access_bit, "names": ["SHADER_READ"]},
        "read_write": read_write,
        "declaration_source": declaration_source,
        "identity_unknown": False,
        "offset": offset,
        "size": size,
        "whole_size": whole_size,
        "layout": None,
    }


def _barrier(event_id="2", resource_kind=1, src_stage=1 << 1, dst_stage=1 << 1,
             src_access=1 << 1, dst_access=1 << 1, old_layout=None, new_layout=None,
             origin="automatic", native_handle="100",
             resource_id="10", generation="1",
             src_queue_family=0, dst_queue_family=0,
             whole_size=False, offset="0", size="64",
             pnext_unsupported=False, truncated=False, identity_unknown=False,
             aspect_mask=1, base_mip=0, level_count=1,
             base_layer=0, layer_count=1, pass_id=0):
    is_image = resource_kind == 2
    return {
        "entry": "barrier",
        "event_id": event_id,
        "pass_id": pass_id,
        "pass_name": "MainEarlyCull",
        "resource_kind": resource_kind,
        "native_handle": native_handle,
        "resource_id": resource_id,
        "generation": generation,
        "src_queue_family": src_queue_family,
        "dst_queue_family": dst_queue_family,
        "src_stage": {"hex": "0x%016x" % src_stage, "names": []},
        "dst_stage": {"hex": "0x%016x" % dst_stage, "names": []},
        "src_access": {"hex": "0x%016x" % src_access, "names": []},
        "dst_access": {"hex": "0x%016x" % dst_access, "names": []},
        "origin": origin,
        "identity_unknown": identity_unknown,
        "pnext_unsupported": pnext_unsupported,
        "truncated": truncated,
        "dependency_reasons": [] if origin == "automatic" else ["reason_unknown"],
        "offset": None if is_image else offset,
        "size": None if is_image else size,
        "whole_size": False if is_image else whole_size,
        "old_layout": old_layout,
        "new_layout": new_layout,
        "aspect_mask": aspect_mask if is_image else None,
        "base_mip": base_mip if is_image else None,
        "level_count": level_count if is_image else None,
        "base_layer": base_layer if is_image else None,
        "layer_count": layer_count if is_image else None,
    }


def _use_image(event_id="1", resource_id="10", generation="1", layout=8,
               pass_id=0, aspect_mask=1, base_mip=0, level_count=1,
               base_layer=0, layer_count=1, identity_unknown=False,
               declaration_source="declared"):
    return {
        "entry": "use",
        "event_id": event_id,
        "order": event_id,
        "pass_id": pass_id,
        "pass_name": "MainEarlyCull",
        "resource_id": resource_id,
        "generation": generation,
        "resource_kind": 2,
        "stage": _stage_mask(1 << 1),
        "access": {"hex": "0x%016x" % (1 << 1), "names": ["SHADER_READ"]},
        "read_write": "read",
        "declaration_source": declaration_source,
        "identity_unknown": identity_unknown,
        "aspect_mask": aspect_mask,
        "base_mip": base_mip,
        "level_count": level_count,
        "base_layer": base_layer,
        "layer_count": layer_count,
        "layout": layout,
    }


def _meta(**overrides):
    meta = {
        "valid": True,
        "schema_version": 3,
        "capture_id": "7",
        "world_id": "1",
        "frame_serial": 100,
        "record_status": "recorded",
        "submit_status": "submitted",
        "gpu_completion": "unknown",
        "coverage": {"names": ["wrapper", "declared_use", "boundary"], "missing": []},
        "dropped_event_count": 0,
        "dropped_use_count": 0,
        "use_count": 1,
        "event_count": 1,
        "boundary_count": 3,
        "boundaries": [
            {"kind": "acquire", "success": True, "sequence": "1"},
            {"kind": "submit", "success": True, "sequence": "2"},
            {"kind": "present", "success": True, "sequence": "3"},
        ],
        "events": [],
        "next_cursor": None,
    }
    meta.update(overrides)
    return meta


class SyncTraceMCPTests(unittest.TestCase):
    def test_tools_are_registered(self):
        response = mcp_server.handle({"id": 1, "method": "tools/list"})
        names = {tool["name"] for tool in response["result"]["tools"]}
        self.assertIn("inspect_sync_trace", names)
        self.assertIn("audit_sync_trace", names)

    def test_inspect_schema_exposes_paging_inputs(self):
        response = mcp_server.handle({"id": 1, "method": "tools/list"})
        tools = {tool["name"]: tool for tool in response["result"]["tools"]}
        properties = tools["inspect_sync_trace"]["inputSchema"]["properties"]
        for key in ("world_id", "frame_serial", "capture_id", "cursor", "limit"):
            self.assertIn(key, properties)
        self.assertEqual(properties["limit"]["maximum"], 256)

    # ── 审计规则 ──────────────────────────────────────────────────────

    def test_clean_capture_is_unknown_not_pass(self):
        """提交成功不等于 GPU 执行过：整体不能报 PASS。"""
        result = mcp_server.audit_sync_trace_entries(
            _meta(), [_use(), _barrier()])

        self.assertTrue(result["valid"])
        self.assertEqual(result["status"], "UNKNOWN")

        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["declared_use_present"]["status"], "PASS")
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")
        self.assertEqual(by_rule["generation_consistency"]["status"], "PASS")
        self.assertEqual(by_rule["boundary_order"]["status"], "PASS")
        self.assertEqual(by_rule["submit_state"]["status"], "UNKNOWN")

    def test_submit_failure_is_fail(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(submit_status="failed"), [_use(), _barrier()])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["submit_state"]["status"], "FAIL")
        self.assertEqual(result["status"], "FAIL")

    def test_manual_barrier_reason_is_unknown(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(), [_use(), _barrier(origin="manual")])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["manual_barrier_reasons"]["status"], "UNKNOWN")
        self.assertEqual(result["status"], "UNKNOWN")

    def test_dropped_events_degrade_to_unknown(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(dropped_event_count=3), [_use(), _barrier()])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["capture_completeness"]["status"], "UNKNOWN")

    def test_missing_declared_use_is_unknown(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(coverage={"names": ["wrapper"], "missing": ["no_declared_use"]}),
            [_barrier()])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["declared_use_present"]["status"], "UNKNOWN")
        self.assertEqual(result["status"], "UNKNOWN")

    def test_empty_destination_stage_is_fail(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(), [_use(), _barrier(dst_stage=0)])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["dependency_direction"]["status"], "FAIL")
        self.assertEqual(result["status"], "FAIL")

    def test_layout_chain_breakage_is_fail(self):
        first = _barrier("2", resource_kind=2, old_layout=0, new_layout=8)
        second = _barrier("3", resource_kind=2, old_layout=5, new_layout=4)
        result = mcp_server.audit_sync_trace_entries(_meta(), [_use(), first, second])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["layout_continuity"]["status"], "FAIL")
        self.assertEqual(result["status"], "FAIL")

    def test_layout_chain_with_undefined_restart_passes(self):
        first = _barrier("2", resource_kind=2, old_layout=0, new_layout=8)
        second = _barrier("3", resource_kind=2, old_layout=8, new_layout=4)
        result = mcp_server.audit_sync_trace_entries(_meta(), [_use(), first, second])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["layout_continuity"]["status"], "PASS")

    def test_duplicate_generation_is_fail(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(),
            [_use("1", "10", "1"), _use("4", "10", "2"), _barrier()])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["generation_consistency"]["status"], "FAIL")

    def test_missing_boundaries_is_unknown(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(boundaries=[], boundary_count=0), [_use(), _barrier()])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["boundary_order"]["status"], "UNKNOWN")

    def test_out_of_order_boundaries_is_fail(self):
        result = mcp_server.audit_sync_trace_entries(
            _meta(boundaries=[
                {"kind": "present", "success": True, "sequence": "3"},
                {"kind": "acquire", "success": True, "sequence": "1"},
            ]), [_use(), _barrier()])
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["boundary_order"]["status"], "FAIL")

    # ── Bridge 兼容与错误映射 ────────────────────────────────────────

    def test_method_not_found_maps_to_unknown(self):
        mapped = mcp_server._sync_trace_bridge_result_error(
            {"valid": False, "error": "ULRE bridge RPC error",
             "detail": {"code": -32601}})
        self.assertTrue(mapped["valid"])
        self.assertEqual(mapped["status"], "UNKNOWN")
        self.assertEqual(mapped["reason"], "bridge_method_unavailable")

    def test_disabled_and_expired_map_to_unknown(self):
        for status, reason in (("disabled", "sync_trace_channel_disabled"),
                               ("capture_expired", "capture_expired")):
            mapped = mcp_server._sync_trace_bridge_result_error(
                {"valid": False, "status": status})
            self.assertEqual(mapped["status"], "UNKNOWN")
            self.assertEqual(mapped["reason"], reason)

    def test_invalid_argument_stays_an_error(self):
        mapped = mcp_server._sync_trace_bridge_result_error(
            {"valid": False, "status": "invalid_argument", "reason": "invalid_limit"})
        self.assertFalse(mapped["valid"])
        self.assertEqual(mapped["error"], "invalid_limit")

    # ── 分页有界 ─────────────────────────────────────────────────────

    def test_unsupported_schema_is_unknown(self):
        original = mcp_server.call_engine
        try:
            mcp_server.call_engine = lambda method, params=None: _meta(schema_version=99)
            meta, entries, error = mcp_server.fetch_sync_trace_pages({})
        finally:
            mcp_server.call_engine = original

        self.assertIsNone(meta)
        self.assertEqual(error["status"], "UNKNOWN")
        self.assertEqual(error["reason"], "unsupported_schema")

    def test_page_limit_reached_is_unknown(self):
        original = mcp_server.call_engine

        def endless(method, params=None):
            page = _meta()
            page["events"] = []
            offset = mcp_server._cursor_offset((params or {}).get("cursor", "7:0"))
            page["next_cursor"] = "7:%d" % (offset + 1)
            return page

        try:
            mcp_server.call_engine = endless
            meta, entries, error = mcp_server.fetch_sync_trace_pages({}, max_pages=3)
        finally:
            mcp_server.call_engine = original

        self.assertEqual(error["status"], "UNKNOWN")
        self.assertEqual(error["reason"], "page_limit_reached")

    def test_event_limit_reached_is_unknown(self):
        original = mcp_server.call_engine
        original_limit = mcp_server.SYNC_TRACE_MAX_AUDIT_EVENTS

        def flooding(method, params=None):
            page = _meta()
            page["events"] = [_use(str(i), str(i), "1") for i in range(4)]
            offset = mcp_server._cursor_offset((params or {}).get("cursor", "7:0"))
            page["next_cursor"] = "7:%d" % (offset + 4)
            return page

        try:
            mcp_server.call_engine = flooding
            mcp_server.SYNC_TRACE_MAX_AUDIT_EVENTS = 5
            meta, entries, error = mcp_server.fetch_sync_trace_pages({}, max_pages=8)
        finally:
            mcp_server.call_engine = original
            mcp_server.SYNC_TRACE_MAX_AUDIT_EVENTS = original_limit

        self.assertEqual(error["status"], "UNKNOWN")
        self.assertEqual(error["reason"], "event_limit_reached")

    def test_capture_id_selects_first_page_directly(self):
        """新协议（R6）：capture_id 单独出现即请求该 capture 首页。"""
        original = mcp_server.call_engine
        seen = []

        def capture_call(method, params=None):
            seen.append(dict(params or {}))
            page = _meta()
            page["capture_id"] = "42"
            page["events"] = []
            page["next_cursor"] = None
            return page

        try:
            mcp_server.call_engine = capture_call
            meta, entries, error = mcp_server.fetch_sync_trace_pages(
                {"capture_id": 42})
        finally:
            mcp_server.call_engine = original

        self.assertIsNone(error)
        self.assertEqual(seen[0], {"capture_id": 42})
        self.assertEqual(str(meta["capture_id"]), "42")

    def test_capture_id_with_selectors_rejected_locally(self):
        """capture_id 与 world/frame 同现是歧义组合：本地直接拒绝。"""
        original = mcp_server.call_engine
        called = []
        try:
            mcp_server.call_engine = lambda method, params=None: (
                called.append(1) or _meta())
            meta, entries, error = mcp_server.fetch_sync_trace_pages(
                {"capture_id": 42, "world_id": 1})
        finally:
            mcp_server.call_engine = original

        self.assertFalse(error["valid"])
        self.assertEqual(error["error"], "capture_id_conflicts_with_selectors")
        self.assertEqual(called, [])

    def test_requested_capture_mismatch_is_unknown_not_substituted(self):
        """按 ID 首页请求返回了别的 capture：协议违例，绝不拿最新帧顶替。"""
        original = mcp_server.call_engine
        try:
            mcp_server.call_engine = lambda method, params=None: _meta(capture_id="7")
            meta, entries, error = mcp_server.fetch_sync_trace_pages({"capture_id": 99})
        finally:
            mcp_server.call_engine = original

        self.assertIsNone(meta)
        self.assertEqual(error["status"], "UNKNOWN")
        self.assertEqual(error["reason"], "capture_id_mismatch")

    def test_legacy_bridge_falls_back_without_false_expired(self):
        """旧 Bridge 拒绝单独 capture_id：退回选择器路径；ID 对不上时报
        能力缺失而不是 capture_expired（历史中仍存在的旧 capture 会被误判）。"""
        original = mcp_server.call_engine
        seen = []

        def legacy(method, params=None):
            seen.append(dict(params or {}))
            if "capture_id" in (params or {}) and "cursor" not in (params or {}):
                return {"valid": False, "status": "invalid_argument",
                        "reason": "capture_id_requires_cursor"}
            return _meta(capture_id="7")

        try:
            mcp_server.call_engine = legacy
            meta, entries, error = mcp_server.fetch_sync_trace_pages(
                {"capture_id": 99})
        finally:
            mcp_server.call_engine = original

        self.assertEqual(len(seen), 2)
        self.assertEqual(seen[1], {})
        self.assertEqual(error["reason"], "capture_id_first_page_unsupported")

    def test_capture_id_changed_mid_page_is_unknown(self):
        original = mcp_server.call_engine
        calls = {"n": 0}

        def drifting(method, params=None):
            calls["n"] += 1
            page = _meta()
            page["events"] = []
            if calls["n"] == 1:
                page["next_cursor"] = "7:1"
            else:
                page["capture_id"] = "8"      # 服务端翻页时偷换 capture
                page["next_cursor"] = None
            return page

        try:
            mcp_server.call_engine = drifting
            meta, entries, error = mcp_server.fetch_sync_trace_pages({})
        finally:
            mcp_server.call_engine = original

        self.assertEqual(error["status"], "UNKNOWN")
        self.assertEqual(error["reason"], "capture_id_changed_mid_page")

    def test_cursor_no_progress_is_unknown(self):
        original = mcp_server.call_engine

        def stalled(method, params=None):
            page = _meta()
            page["events"] = []
            page["next_cursor"] = "7:1"       # 永远停在同一 offset
            return page

        try:
            mcp_server.call_engine = stalled
            meta, entries, error = mcp_server.fetch_sync_trace_pages({}, max_pages=8)
        finally:
            mcp_server.call_engine = original

        self.assertEqual(error["status"], "UNKNOWN")
        self.assertEqual(error["reason"], "cursor_no_progress")

    def test_paging_accumulates_until_cursor_is_null(self):
        original = mcp_server.call_engine
        calls = {"n": 0}

        def two_pages(method, params=None):
            page = _meta()
            calls["n"] += 1
            if calls["n"] == 1:
                page["events"] = [_use("1", "10", "1")]
                page["next_cursor"] = "7:1"
            else:
                page["events"] = [_barrier("2")]
                page["next_cursor"] = None
            return page

        try:
            mcp_server.call_engine = two_pages
            meta, entries, error = mcp_server.fetch_sync_trace_pages({})
        finally:
            mcp_server.call_engine = original

        self.assertIsNone(error)
        self.assertEqual(calls["n"], 2)
        self.assertEqual([e["entry"] for e in entries], ["use", "barrier"])

        result = mcp_server.audit_sync_trace_entries(meta, entries)
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["declared_use_present"]["status"], "PASS")
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")


class DependencyAssociationTests(unittest.TestCase):
    """R7：schema 3 下 declared use 与 barrier 的逐对关联审计。

    只信证据：覆盖了才 PASS；只有 manual/external 或身份/区间/队列
    不可判定一律 UNKNOWN；证据完整却零 barrier 才是 FAIL。
    """

    def _audit(self, entries, **meta_overrides):
        result = mcp_server.audit_sync_trace_entries(
            _meta(**meta_overrides), entries)
        return {f["rule"]: f for f in result["findings"]}

    def test_covered_raw_pair_passes(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1),   # 消费者前置 barrier 在 use 声明之后
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_write_read_write_chain_covered(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1),
            _use("4", read_write="write", pass_id=2),
            _barrier("5", pass_id=2),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_multiple_readers_single_writer_barrier_passes(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1),
            _use("4", read_write="read", pass_id=2),
            _barrier("5", pass_id=2),   # 每个 reader pass 都有自己的前置 barrier
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_missing_barrier_between_hazard_fails(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=2),   # 后续 pass 的前置 barrier 不算覆盖
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "FAIL")
        self.assertEqual(by_rule["dependency_direction"]["event_ids"], [1, 2])

    def test_manual_only_coverage_is_unknown(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _barrier("2", origin="manual"),
            _use("3", read_write="read", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("manual_coverage_only",
                      by_rule["dependency_direction"]["detail"])

    def test_partial_range_barrier_does_not_cover(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, offset="0", size="64"),
            _use("2", read_write="read", pass_id=1, offset="32", size="64"),
            _barrier("3", pass_id=1, offset="0", size="40"),   # 交集是 [32,64)
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "FAIL")

    def test_full_range_barrier_covers_offset_intersection(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, offset="0", size="64"),
            _use("2", read_write="read", pass_id=1, offset="32", size="64"),
            _barrier("3", pass_id=1, offset="0", size="96"),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_whole_size_barrier_covers_any_range(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, offset="0", size="64"),
            _use("2", read_write="read", pass_id=1, offset="16", size="16"),
            _barrier("3", pass_id=1, whole_size=True),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_whole_size_use_range_is_unknown(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, whole_size=True),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("unknown_access_range",
                      by_rule["dependency_direction"]["detail"])

    def test_disjoint_ranges_are_not_hazards(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, offset="0", size="16"),
            _use("2", read_write="read", pass_id=1, offset="48", size="16"),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")
        self.assertIn("no buffer hazard pairs",
                      by_rule["dependency_direction"]["detail"])

    def test_same_pass_pair_is_unmodeled_not_guessed(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _barrier("2"),
            _use("3", read_write="read", pass_id=0),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("same_pass_unmodeled",
                      by_rule["dependency_direction"]["detail"])

    def test_different_generations_never_paired(self):
        by_rule = self._audit([
            _use("1", "10", "1", read_write="write", pass_id=0),
            _use("2", "10", "2", read_write="read", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")
        self.assertIn("no buffer hazard pairs",
                      by_rule["dependency_direction"]["detail"])

    def test_global_memory_barrier_is_indeterminate(self):
        # 全局 memory barrier 的作用域无法按资源身份/区间完整解释 => UNKNOWN
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, resource_kind=0, native_handle="0",
                     resource_id="0", generation="0"),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_pnext_unsupported_barrier_is_indeterminate(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, pnext_unsupported=True),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("indeterminate_barrier",
                      by_rule["dependency_direction"]["detail"])

    def test_truncated_barrier_is_indeterminate(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, truncated=True),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_cross_queue_barrier_is_indeterminate(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, src_queue_family=0, dst_queue_family=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_queue_family_ignored_transfer_still_indeterminate(self):
        # IGNORED 一端说明它是所有权的移交而非内存依赖，同样不可判定
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, src_queue_family=0,
                     dst_queue_family=0xFFFFFFFF),
        ])
        # src==0 != dst，但 dst==IGNORED => 按规划视作移交、不算覆盖证据
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_identity_unknown_barrier_is_indeterminate(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, identity_unknown=True),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_external_use_on_identity_blocks_fail_verdict(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _use("3", read_write="read", pass_id=2,
                 declaration_source="external"),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("undeclared_use_on_identity",
                      by_rule["dependency_direction"]["detail"])

    def test_dropped_events_block_fail_verdict(self):
        by_rule = self._audit(
            [
                _use("1", read_write="write", pass_id=0),
                _use("2", read_write="read", pass_id=1),
            ],
            dropped_event_count=1,
        )
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("dropped_events",
                      by_rule["dependency_direction"]["detail"])

    def test_schema2_capture_degrades_association_to_unknown(self):
        by_rule = self._audit(
            [
                _use("1", read_write="write", pass_id=0),
                _barrier("2"),
                _use("3", read_write="read", pass_id=1),
            ],
            schema_version=2,
        )
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("stable resource identity",
                      by_rule["dependency_direction"]["detail"])


class LayoutContinuityTests(unittest.TestCase):
    """R8：layout 链按稳定身份与精确重叠子资源维护。"""

    def status_of(self, entries, schema=3):
        result = mcp_server.audit_sync_trace_entries(
            _meta(schema=schema, dropped=0), entries)
        rule = next(f for f in result["findings"]
                    if f["rule"] == "layout_continuity")
        return rule["status"]

    def test_different_mip_bars_do_not_conflict(self):
        # mip0(0→8) / mip1(0→7) / mip0(8→4)：两条链各自连续
        entries = [
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     base_mip=0, level_count=1),
            _barrier("3", resource_kind=2, old_layout=0, new_layout=7,
                     base_mip=1, level_count=1),
            _barrier("4", resource_kind=2, old_layout=8, new_layout=4,
                     base_mip=0, level_count=1),
        ]
        self.assertEqual("PASS", self.status_of(entries))

    def test_same_mip_real_breakage_fails(self):
        entries = [
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     base_mip=0),
            _barrier("3", resource_kind=2, old_layout=5, new_layout=4,
                     base_mip=0),
        ]
        self.assertEqual("FAIL", self.status_of(entries))

    def test_partial_subresource_overlap_is_unknown(self):
        entries = [
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     base_mip=0, level_count=2),
            _barrier("3", resource_kind=2, old_layout=5, new_layout=9,
                     base_mip=1, level_count=1),
        ]
        self.assertEqual("UNKNOWN", self.status_of(entries))

    def test_aspect_and_layer_are_separate_chains(self):
        entries = [
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     aspect_mask=1, base_layer=0, layer_count=1),
            _barrier("3", resource_kind=2, old_layout=0, new_layout=4,
                     aspect_mask=2, base_layer=0, layer_count=1),
            _barrier("4", resource_kind=2, old_layout=8, new_layout=4,
                     aspect_mask=1, base_layer=0, layer_count=1),
            _barrier("5", resource_kind=2, old_layout=4, new_layout=3,
                     aspect_mask=2, base_layer=0, layer_count=1),
        ]
        self.assertEqual("PASS", self.status_of(entries))

    def test_regeneration_splits_chains(self):
        # 同一 native_handle，不同 generation：不得互相判冲突
        entries = [
            _barrier("2", resource_kind=2, native_handle="100",
                     resource_id="10", generation="1",
                     old_layout=0, new_layout=8),
            _barrier("3", resource_kind=2, native_handle="100",
                     resource_id="11", generation="2",
                     old_layout=7, new_layout=4),
        ]
        self.assertEqual("PASS", self.status_of(entries))

    def test_missing_identity_or_range_is_unknown(self):
        self.assertEqual("UNKNOWN", self.status_of([
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     identity_unknown=True)]))
        self.assertEqual("UNKNOWN", self.status_of([
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     aspect_mask=None)]))
        self.assertEqual("UNKNOWN", self.status_of([
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8,
                     level_count=0xFFFFFFFF)]))

    def test_image_use_joins_chain(self):
        ok = [_use_image("1", layout=8),
              _barrier("2", resource_kind=2, old_layout=0, new_layout=8)]
        self.assertEqual("PASS", self.status_of(ok))
        bad = [_barrier("2", resource_kind=2, old_layout=0, new_layout=8),
               _use_image("3", layout=4)]
        self.assertEqual("FAIL", self.status_of(bad))

    def test_undefined_restart_remains_legal(self):
        entries = [
            _barrier("2", resource_kind=2, old_layout=0, new_layout=8),
            _barrier("3", resource_kind=2, old_layout=0, new_layout=4),
        ]
        self.assertEqual("PASS", self.status_of(entries))


class CaptureCompletenessTests(unittest.TestCase):
    """R9：partial / aborted / 截断 / pNext / 缺失 mask 不得静默可信。"""

    def rule(self, result, name):
        return next(f for f in result["findings"] if f["rule"] == name)

    def test_recorded_full_capture_passes(self):
        result = mcp_server.audit_sync_trace_entries(_meta(), [_use(), _barrier()])
        self.assertEqual("PASS", self.rule(result, "capture_completeness")["status"])

    def test_aborted_or_unfinalized_record_is_unknown(self):
        for status in ("aborted", "recording", None):
            meta = _meta()
            if status is None:
                meta.pop("record_status")
            else:
                meta["record_status"] = status
            result = mcp_server.audit_sync_trace_entries(meta, [_use(), _barrier()])
            finding = self.rule(result, "capture_completeness")
            self.assertEqual("UNKNOWN", finding["status"], status)

    def test_entry_flags_complete_meta_counters(self):
        # meta 计数为 0，但事件本身带 truncated / pnext 标志
        for flag in ("truncated", "pnext_unsupported"):
            entries = [_use(), _barrier(**{flag: True})]
            result = mcp_server.audit_sync_trace_entries(_meta(), entries)
            finding = self.rule(result, "capture_completeness")
            self.assertEqual("UNKNOWN", finding["status"], flag)
            self.assertIn("barrier", finding["detail"])

    def test_missing_mask_is_unknown_not_silent_zero(self):
        barrier = _barrier()
        del barrier["src_stage"]
        result = mcp_server.audit_sync_trace_entries(_meta(), [_use(), barrier])
        finding = self.rule(result, "dependency_direction")
        self.assertEqual("UNKNOWN", finding["status"])
        self.assertIn("missing or undecodable", finding["detail"])

    def test_invalid_mask_hex_is_unknown(self):
        barrier = _barrier()
        barrier["dst_stage"] = {"hex": "not-a-number", "names": []}
        result = mcp_server.audit_sync_trace_entries(_meta(), [_use(), barrier])
        self.assertEqual("UNKNOWN",
                         self.rule(result, "dependency_direction")["status"])

    def test_unknown_access_intent_never_guessed(self):
        # 同身份两次 use：意图未知 => 关联只能 UNKNOWN，不猜测 read
        entries = [
            _use("1", read_write="unknown"),
            _use("2", read_write="write"),
            _barrier("3"),
        ]
        result = mcp_server.audit_sync_trace_entries(_meta(), entries)
        finding = self.rule(result, "dependency_direction")
        self.assertEqual("UNKNOWN", finding["status"])
        self.assertIn("access_intent_unknown", finding["detail"])


class RecorderOrderSemanticsTests(unittest.TestCase):
    """真实录制顺序：SetPassIdentity → RecordPassUses → 前置 barrier → 执行。

    消费者的 use 声明先于其前置 barrier 被记录；审计必须按 GPU 执行语义
    关联，而不是「barrier 夹在两条 use 之间」的录制窗口，也不能把
    origin=automatic 当作覆盖证明——必须核对 stage/access 作用域。
    """

    def _audit(self, entries, **meta_overrides):
        result = mcp_server.audit_sync_trace_entries(
            _meta(**meta_overrides), entries)
        return {f["rule"]: f for f in result["findings"]}

    def test_consumer_use_before_prebarrier_associates(self):
        # producer-use → consumer-use → consumer-pre-barrier（真实顺序）
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_top_of_pipe_zero_access_between_uses_never_passes(self):
        # 旧实现伪 PASS 反例：TOP→TOP、src/dst access 全 0 的 automatic barrier
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _barrier("2", pass_id=0, src_stage=1, dst_stage=1,
                     src_access=0, dst_access=0),
            _use("3", read_write="read", pass_id=1),
        ])
        self.assertNotEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_top_of_pipe_zero_access_prebarrier_fails(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, src_stage=1, dst_stage=1,
                     src_access=0, dst_access=0),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "FAIL")

    def test_producer_prebarrier_does_not_cover_raw(self):
        # 生产者自身前置 barrier 先于其写入执行，不能覆盖 RAW；
        # 消费者没有前置 barrier => 真实可判定的同步缺失 FAIL
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _barrier("2", pass_id=0),
            _use("3", read_write="read", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "FAIL")

    def test_producer_prebarrier_scope_mismatch_is_unknown(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _barrier("2", pass_id=0, dst_stage=1, dst_access=0),
            _use("3", read_write="read", pass_id=1),
            _barrier("4", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("producer_prebarrier",
                      by_rule["dependency_direction"]["detail"])

    def test_wrong_src_access_is_not_pass(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, src_access=0),
        ])
        self.assertNotEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_wrong_dst_stage_is_not_pass(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, dst_stage=1),
        ])
        self.assertNotEqual(by_rule["dependency_direction"]["status"], "PASS")

    def test_partial_access_overlap_is_unknown(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, access_bit=0b110),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, src_access=0b010),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_multi_barrier_chain_is_unknown_not_pass(self):
        # W→R1→R2 三个不同 stage：没有单条 barrier 覆盖 W→R2，
        # 跨 barrier 链未建模 => UNKNOWN（不得伪 PASS 也不得伪 FAIL）
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0, stage_bit=2, access_bit=2),
            _use("2", read_write="read", pass_id=1, stage_bit=4, access_bit=4),
            _barrier("3", pass_id=1, src_stage=2, dst_stage=4,
                     src_access=2, dst_access=4),
            _use("4", read_write="read", pass_id=2, stage_bit=8, access_bit=8),
            _barrier("5", pass_id=2, src_stage=4, dst_stage=8,
                     src_access=4, dst_access=8),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_global_memory_barrier_is_indeterminate(self):
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _barrier("3", pass_id=1, resource_kind=0, native_handle="0",
                     resource_id="0", generation="0"),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_image_hazard_pairs_are_unmodeled_unknown(self):
        writer = _use_image("1", layout=8)
        writer["read_write"] = "write"
        reader = _use_image("2", layout=8)
        by_rule = self._audit([
            writer, reader,
            _barrier("3", pass_id=1, resource_kind=2,
                     old_layout=8, new_layout=8),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")
        self.assertIn("image", by_rule["dependency_direction"]["detail"])

    def test_missing_pass_identity_is_unknown(self):
        consumer = _use("2", read_write="read", pass_id=1)
        consumer["pass_id"] = None
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            consumer,
            _barrier("3", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_interleaved_pass_blocks_are_unknown(self):
        # pass 的 use 块互相交错：录制异常，执行顺序不可证明
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _use("2", read_write="read", pass_id=1),
            _use("3", read_write="write", pass_id=0),
            _barrier("4", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_manual_barrier_inside_producer_pass_blocks_fail(self):
        # producer pass 执行期间的 manual barrier：相对声明访问的位置不可证
        by_rule = self._audit([
            _use("1", read_write="write", pass_id=0),
            _barrier("2", pass_id=0, origin="manual"),
            _use("3", read_write="read", pass_id=1),
        ])
        self.assertEqual(by_rule["dependency_direction"]["status"], "UNKNOWN")

    def test_real_order_across_pages_audits_pass(self):
        original = mcp_server.call_engine
        calls = {"n": 0}

        def two_pages(method, params=None):
            page = _meta()
            calls["n"] += 1
            if calls["n"] == 1:
                page["events"] = [_use("1", read_write="write", pass_id=0),
                                  _use("2", read_write="read", pass_id=1)]
                page["next_cursor"] = "7:2"
            else:
                page["events"] = [_barrier("3", pass_id=1)]
                page["next_cursor"] = None
            return page

        try:
            mcp_server.call_engine = two_pages
            meta, entries, error = mcp_server.fetch_sync_trace_pages(
                {"capture_id": 7})
        finally:
            mcp_server.call_engine = original

        self.assertIsNone(error)
        result = mcp_server.audit_sync_trace_entries(meta, entries)
        by_rule = {f["rule"]: f for f in result["findings"]}
        self.assertEqual(by_rule["dependency_direction"]["status"], "PASS")


if __name__ == "__main__":
    unittest.main()
