import json
import struct
import tempfile
import time
import unittest
from pathlib import Path

import analyzer
import capture_manifest
import mcp_server


class MCPReviewFixTests(unittest.TestCase):
    def test_cull_diagnostic_tools_are_registered(self):
        response = mcp_server.handle({"id": 1, "method": "tools/list"})
        names = {tool["name"] for tool in response["result"]["tools"]}
        for name in (
            "start_cull_diagnostic",
            "get_cull_diagnostic",
            "capture_cull_diagnostic",
            "release_cull_diagnostic",
            "decode_cull_diagnostic",
            "compare_cull_diagnostic",
            "run_cull_acceptance",
        ):
            self.assertIn(name, names)

    def test_decode_cull_diagnostic_rejects_overflow_and_truncation(self):
        with tempfile.TemporaryDirectory() as directory:
            overflow_path = str(Path(directory) / "overflow.raw")
            Path(overflow_path).write_bytes(struct.pack("<IIII", 1, 1, 4096, 42))
            overflow = mcp_server.decode_cull_diagnostic(overflow_path)
            self.assertFalse(overflow["valid"])
            self.assertEqual(overflow["error"], "overflow")

            truncated_path = str(Path(directory) / "truncated.raw")
            Path(truncated_path).write_bytes(struct.pack("<IIII", 1, 0, 4096, 43) + b"\0" * 63)
            truncated = mcp_server.decode_cull_diagnostic(truncated_path)
            self.assertFalse(truncated["valid"])
            self.assertEqual(truncated["error"], "truncated_records")

    def test_decode_cull_diagnostic_reads_rejected_record(self):
        record = struct.pack(
            "<13IffI",
            3, 2, 7, 4, 20, 0, 32, 4294967295,
            2, 10, 20, 40, 50, 0.75, 0.82, 1,
        )
        with tempfile.TemporaryDirectory() as directory:
            path = str(Path(directory) / "diagnostic.raw")
            Path(path).write_bytes(struct.pack("<IIII", 1, 0, 4096, 44) + record)
            decoded = mcp_server.decode_cull_diagnostic(path)
            self.assertTrue(decoded["valid"])
            self.assertEqual(decoded["count"], 1)
            self.assertEqual(decoded["rejected_count"], 1)
            self.assertEqual(decoded["records"][0]["first_reject_stage"], 5)
            self.assertEqual(decoded["records"][0]["cull_phase"], "single")

    def test_decode_cull_diagnostic_reads_cull_phase(self):
        for phase, name in ((1, "early"), (2, "late")):
            packed = 1 | (phase << 8)
            record = struct.pack(
                "<13IffI",
                3, 2, 7, 4, 20, 0, 0, 4294967295,
                2, 10, 20, 40, 50, 0.75, 0.82, packed,
            )
            with tempfile.TemporaryDirectory() as directory:
                path = str(Path(directory) / f"phase_{phase}.raw")
                Path(path).write_bytes(struct.pack("<IIII", 1, 0, 4096, 45) + record)
                decoded = mcp_server.decode_cull_diagnostic(path)
            self.assertTrue(decoded["valid"])
            self.assertEqual(decoded["records"][0]["cull_phase"], name)
            self.assertEqual(decoded["records"][0]["phase_code"], phase)
            self.assertEqual(decoded["records"][0]["hzb"]["sampled"], 1)

    def test_build_acceptance_decisions_maps_phase_and_rejection(self):
        decoded = {"valid": True, "frame_serial": 45, "records": [
            {"entity_index": 3, "entity_generation": 2, "template_id": 7,
             "part_row": 4, "meshlet_row": 9, "geometry_id": 20,
             "cull_phase": "early", "rejected_stage_mask": 32},
            {"entity_index": 3, "entity_generation": 2, "template_id": 7,
             "part_row": 4, "meshlet_row": 9, "geometry_id": 20,
             "cull_phase": "late", "rejected_stage_mask": 0},
        ]}
        built = mcp_server.build_acceptance_decisions(decoded)
        self.assertTrue(built["valid"])
        self.assertEqual(built["frame_serial"], 45)
        self.assertEqual(len(built["decisions"]), 2)
        self.assertEqual(built["decisions"][0]["cull_phase"], "early")
        self.assertTrue(built["decisions"][0]["rejected"])
        self.assertFalse(built["decisions"][1]["rejected"])
        self.assertEqual(built["rejected_count"], 1)

    def test_build_acceptance_decisions_rejects_missing_phase(self):
        decoded = {"valid": True, "frame_serial": 45, "records": [
            {"entity_index": 3, "entity_generation": 2, "template_id": 7,
             "part_row": 4, "meshlet_row": 9, "geometry_id": 20,
             "cull_phase": "unknown", "rejected_stage_mask": 32},
        ]}
        built = mcp_server.build_acceptance_decisions(decoded)
        self.assertFalse(built["valid"])
        self.assertEqual(built["error"], "unknown_cull_phase")
        self.assertFalse(
            mcp_server.build_acceptance_decisions({"valid": True, "records": []})["valid"])

    def test_run_cull_acceptance_requires_decisions_or_capture(self):
        response = mcp_server.handle({
            "id": 1,
            "method": "tools/call",
            "params": {"name": "run_cull_acceptance", "arguments": {
                "baseline_world_id": 1, "rejected_world_id": 1,
                "baseline_frame_serial": 45, "rejected_frame_serial": 45,
                "candidate_count": 1, "passed_count": 0, "rejected_count": 1,
                "not_evaluated_count": 0, "overflow_count": 0,
                "identity_coverage_complete": True, "baseline_visible": [],
            }},
        })
        text = response["result"]["content"][0]["text"]
        self.assertEqual(json.loads(text)["error"],
                         "missing_decisions_or_capture_path")

    def test_deprecated_dump_tools_do_not_call_engine(self):
        for tool_name in ("dump_buffer", "dump_render_target"):
            response = mcp_server.handle({
                "id": 1,
                "method": "tools/call",
                "params": {"name": tool_name, "arguments": {"name": "ignored"}},
            })
            text = response["result"]["content"][0]["text"]
            self.assertIn('"error": "deprecated_dump_api"', text)
            self.assertIn('"valid": false', text)

    def test_audit_missing_fields_is_unknown_not_pass(self):
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: {
            "valid": True,
            "cache_state": {},
            "funnel": {},
            "drops": {},
        }
        try:
            response = mcp_server.handle({
                "id": 2,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        text = response["result"]["content"][0]["text"]
        self.assertIn('"status": "UNKNOWN"', text)
        self.assertIn('"missing_fields"', text)
        self.assertNotIn('"status": "PASS"', text)

    def test_audit_forwards_snapshot_selectors(self):
        original = mcp_server.call_engine
        captured = {}

        def fake_call(method, params=None):
            captured["method"] = method
            captured["params"] = params
            return {"valid": False, "error": "pipeline_snapshot_not_found"}

        mcp_server.call_engine = fake_call
        try:
            mcp_server.handle({
                "id": 3,
                "method": "tools/call",
                "params": {
                    "name": "audit_cache_invariants",
                    "arguments": {"world_id": 17, "frame_serial": 23},
                },
            })
        finally:
            mcp_server.call_engine = original

        self.assertEqual(captured["method"], "inspect_render_pipeline")
        self.assertEqual(captured["params"], {"world_id": 17, "frame_serial": 23})

    def test_audit_reports_unknown_for_evicted_snapshot(self):
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: {
            "valid": False, "error": "pipeline_snapshot_not_found"}
        try:
            response = mcp_server.handle({
                "id": 6,
                "method": "tools/call",
                "params": {
                    "name": "audit_cache_invariants",
                    "arguments": {"world_id": 1, "frame_serial": 99},
                },
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertTrue(result["valid"])
        self.assertEqual(result["status"], "UNKNOWN")
        self.assertEqual(result["reason"], "pipeline_snapshot_not_found")

    def test_audit_reports_unknown_for_replayed_collect(self):
        snapshot = {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": 9,
            "coverage": {"collect": {"available": True, "complete": False,
                                     "reason": "collect_fast_path_replay"}},
            "funnel": {"passed_can_render": 10, "collect_candidates": 10,
                       "collected_items": 10, "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": True, "last_collect_steady": False,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 4, "world_topology_rev": 4,
            },
            "drops": {},
        }
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": 4,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(result["status"], "UNKNOWN")
        collect_rule = next(rule for rule in result["rules"]
                            if rule["rule"] == "CollectFunnelMonotonicity")
        self.assertEqual(collect_rule["status"], "UNKNOWN")
        self.assertEqual(collect_rule["reason"], "collect_fast_path_replay")

    def test_audit_fails_non_monotonic_collect_counts(self):
        snapshot = {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": 10,
            "coverage": {"collect": {"available": True, "complete": True, "reason": None}},
            "funnel": {"passed_can_render": 5, "collect_candidates": 7,
                       "collected_items": 8, "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": False, "last_collect_steady": False,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 4, "world_topology_rev": 4,
            },
            "drops": {},
        }
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": 5,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(result["status"], "FAIL")
        collect_rule = next(rule for rule in result["rules"]
                            if rule["rule"] == "CollectFunnelMonotonicity")
        self.assertEqual(collect_rule["status"], "FAIL")

    def test_d16_and_d24_depth_decoding(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            d16 = root / "d16.raw"
            d16.write_bytes(struct.pack("<H", 32768))
            d16_result = analyzer.analyze_depth(str(d16), 1, 1, False, 1.0,
                                                2, None, "d16_unorm")
            self.assertAlmostEqual(d16_result["mean"], 32768 / 65535.0)

            d24 = root / "d24.raw"
            d24.write_bytes(struct.pack("<I", 8388607))
            d24_result = analyzer.analyze_depth(str(d24), 1, 1, False, 1.0,
                                                4, None, "d24_unorm_32")
            self.assertAlmostEqual(d24_result["mean"], 8388607 / 16777215.0)

    def test_offscreen_pixel_only_comparison_requires_explicit_opt_in(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            manifests = []
            for label, pixel in (("a", b"\x00\x00\x00\xff"), ("b", b"\xff\xff\xff\xff")):
                data = root / (label + ".raw")
                data.write_bytes(pixel)
                manifest = root / (label + ".json")
                manifest.write_text(json.dumps({
                    "schema": "ulre.capture.v1",
                    "request_id": 1,
                    "target_id": 2,
                    "frame_id": 3,
                    "source": "offscreen",
                    "debug_view_mode": "off",
                    "attachment": "color",
                    "capture_id": data.name,
                    "data_file": data.name,
                    "width": 1,
                    "height": 1,
                    "vk_format": 43,
                    "encoding": "rgba8",
                    "color_space": "srgb",
                    "byte_order": "little",
                    "samples": 1,
                    "mip": 0,
                    "layer": 0,
                    "pixel_size": 4,
                    "row_pitch": 4,
                    "byte_count": 4,
                    "mask": "unavailable",
                    "viewport": None,
                    "camera_status": "unavailable",
                    "camera": None,
                }), encoding="utf-8")
                manifests.append(manifest)

            with self.assertRaises(ValueError):
                capture_manifest.compare_captures(
                    str(manifests[0]), str(manifests[1]),
                    heatmap_dir=str(root),
                    allow_unverified_context=True)

            result = capture_manifest.compare_captures(
                str(manifests[0]), str(manifests[1]),
                heatmap_dir=str(root),
                allow_unverified_context=True,
                allow_pixel_only_unverified=True)
            self.assertEqual(result["context"]["comparison_kind"], "pixel_only")

    def test_engine_pipe_call_has_bounded_timeout(self):
        original = mcp_server._call_engine_once

        def slow_call(method, params=None):
            time.sleep(4.0)
            return {"valid": True}

        mcp_server._call_engine_once = slow_call
        started = time.monotonic()
        try:
            result = mcp_server.call_engine("get_render_health")
        finally:
            mcp_server._call_engine_once = original

        self.assertFalse(result["valid"])
        self.assertEqual(result["error"], "ULRE bridge call timeout")
        self.assertLess(time.monotonic() - started, 3.5)

    def test_audit_vram_readback_violation(self):
        snapshot = {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": 12,
            "coverage": {"collect": {"available": True, "complete": True, "reason": None}},
            "funnel": {"passed_can_render": 10, "collect_candidates": 10,
                       "collected_items": 10, "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": True, "last_collect_steady": True,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 1, "world_topology_rev": 1,
                "vram_readback_count": 5,
                "collect_cache_replay_us": 120,
            },
            "drops": {},
        }
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": 10,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(result["status"], "FAIL")
        rule = next(r for r in result["rules"] if r["rule"] == "VramReadbackViolation")
        self.assertEqual(rule["status"], "FAIL")
        self.assertEqual(rule["reason"], "vram_readback_detected_during_render")
        self.assertEqual(rule["evidence"]["vram_readback_count"], 5)

    def test_audit_collect_cache_replay_latency_violation(self):
        snapshot = {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": 13,
            "coverage": {"collect": {"available": True, "complete": True, "reason": None}},
            "funnel": {"passed_can_render": 10, "collect_candidates": 10,
                       "collected_items": 10, "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": True, "last_collect_steady": True,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 1, "world_topology_rev": 1,
                "vram_readback_count": 0,
                "collect_cache_replay_us": 15000,
            },
            "drops": {},
        }
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": 11,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(result["status"], "FAIL")
        rule = next(r for r in result["rules"] if r["rule"] == "CollectCacheReplayLatency")
        self.assertEqual(rule["status"], "FAIL")
        self.assertEqual(rule["reason"], "collect_cache_replay_latency_too_high")

    def test_get_cpu_metrics_tool_forwarding(self):
        original = mcp_server.call_engine
        captured = {}

        def fake_call(method, params=None):
            captured["method"] = method
            captured["params"] = params
            return {"valid": True, "collect_phase_us": 40, "batch_phase_us": 80}

        mcp_server.call_engine = fake_call
        try:
            response = mcp_server.handle({
                "id": 12,
                "method": "tools/call",
                "params": {"name": "get_cpu_metrics", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        self.assertEqual(captured["method"], "get_cpu_metrics")
        result = json.loads(response["result"]["content"][0]["text"])
        self.assertTrue(result["valid"])
        self.assertEqual(result["collect_phase_us"], 40)

    def test_audit_vram_readback_phase_details(self):
        snapshot = {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": 14,
            "coverage": {"collect": {"available": True, "complete": True, "reason": None}},
            "funnel": {"passed_can_render": 10, "collect_candidates": 10,
                       "collected_items": 10, "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": True, "last_collect_steady": True,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 1, "world_topology_rev": 1,
                "vram_readback_count": 8,
                "vram_readback_collect": 6,
                "vram_readback_batch": 2,
                "vram_readback_other": 0,
            },
            "drops": {},
        }
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": 13,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(result["status"], "FAIL")
        rule = next(r for r in result["rules"] if r["rule"] == "VramReadbackViolation")
        self.assertEqual(rule["status"], "FAIL")
        self.assertEqual(rule["evidence"]["vram_readback_count"], 8)
        self.assertEqual(rule["evidence"]["collect"], 6)
        self.assertEqual(rule["evidence"]["batch"], 2)

    def test_audit_multi_phase_latency_rules(self):
        snapshot = {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": 15,
            "coverage": {"collect": {"available": True, "complete": True, "reason": None}},
            "funnel": {"passed_can_render": 10, "collect_candidates": 10,
                       "collected_items": 10, "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": False, "last_collect_steady": True,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 1, "world_topology_rev": 1,
                "vram_readback_count": 0,
            },
            "timings": {
                "pre_begin_frame_ms": 35.5,
                "batch_phase_ms": 25.0,
                "frame_sync_ms": 1.2,
            },
            "drops": {},
        }
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": 14,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original

        result = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(result["status"], "FAIL")
        pre_rule = next(r for r in result["rules"] if r["rule"] == "PreBeginFrameLatency")
        self.assertEqual(pre_rule["status"], "FAIL")
        self.assertEqual(pre_rule["evidence"]["pre_begin_frame_ms"], 35.5)

        batch_rule = next(r for r in result["rules"] if r["rule"] == "BatchPhaseLatency")
        self.assertEqual(batch_rule["status"], "FAIL")

        sync_rule = next(r for r in result["rules"] if r["rule"] == "FrameSyncLatency")
        self.assertEqual(sync_rule["status"], "PASS")


    def test_audit_zero_generation_violation(self):
        snapshot = self._clean_audit_snapshot()
        snapshot["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": True,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 3,
        }
        snapshot["cull_streams"] = {
            "available": True, "early_draw_count": 300,
            "late_draw_count": 0, "shadow_draw_count": 10,
        }
        result = self._audit(snapshot, 31)
        self.assertEqual(result["status"], "FAIL")
        rule = next(r for r in result["rules"]
                    if r["rule"] == "ActiveEntityZeroGenerationViolation")
        self.assertEqual(rule["status"], "FAIL")
        self.assertEqual(rule["evidence"]["zero_generation_entities_count"], 3)
        starvation = next(r for r in result["rules"]
                          if r["rule"] == "TwoPhaseHistoryStarvation")
        self.assertEqual(starvation["status"], "PASS")

    def test_audit_zero_generation_from_trace_samples(self):
        snapshot = self._clean_audit_snapshot()
        snapshot["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": True,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 0,
        }
        snapshot["cull_streams"] = {
            "available": True, "early_draw_count": 300,
            "late_draw_count": 0, "shadow_draw_count": 10,
        }
        snapshot["entity_trace"] = {"samples": [
            {"name": "stale_entity", "entity_id": 7, "generation": 0},
            {"name": "live_entity", "entity_id": 8, "generation": 2},
        ]}
        result = self._audit(snapshot, 32)
        rule = next(r for r in result["rules"]
                    if r["rule"] == "ActiveEntityZeroGenerationViolation")
        self.assertEqual(rule["status"], "FAIL")
        self.assertIn("stale_entity", rule["evidence"]["violating_samples"])

    def test_audit_two_phase_history_starvation(self):
        snapshot = self._clean_audit_snapshot()
        snapshot["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": True,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 0,
        }
        snapshot["cull_streams"] = {
            "available": True, "early_draw_count": 0,
            "late_draw_count": 300, "shadow_draw_count": 10,
        }
        result = self._audit(snapshot, 33)
        self.assertEqual(result["status"], "FAIL")
        rule = next(r for r in result["rules"]
                    if r["rule"] == "TwoPhaseHistoryStarvation")
        self.assertEqual(rule["status"], "FAIL")
        self.assertEqual(rule["evidence"]["early_draw_count"], 0)
        self.assertEqual(rule["evidence"]["late_draw_count"], 300)

    def test_audit_two_phase_fixed_counts_pass(self):
        snapshot = self._clean_audit_snapshot()
        snapshot["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": True,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 0,
            "hzb_build": {
                "available": True, "width": 1280, "height": 720,
                "mip_count": 11, "reversed_z": True, "build_mask": 3,
                "reduce_count": 2, "early_built": True, "final_built": True,
                "single_built": False,
            },
        }
        snapshot["cull_streams"] = {
            "available": True, "early_draw_count": 300,
            "late_draw_count": 0, "shadow_draw_count": 10,
        }
        result = self._audit(snapshot, 34)
        self.assertEqual(result["status"], "PASS")
        for name in ("ActiveEntityZeroGenerationViolation",
                     "TwoPhaseHistoryStarvation",
                     "TwoPhaseHZBBuildIncomplete"):
            rule = next(r for r in result["rules"] if r["rule"] == name)
            self.assertEqual(rule["status"], "PASS")

    def test_audit_two_phase_hzb_build_coverage(self):
        snapshot = self._clean_audit_snapshot()
        snapshot["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": True,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 0,
            "hzb_build": {
                "available": True, "width": 1280, "height": 720,
                "mip_count": 11, "reversed_z": True, "build_mask": 3,
                "reduce_count": 2, "early_built": True, "final_built": True,
                "single_built": False,
            },
        }
        snapshot["cull_streams"] = {
            "available": True, "early_draw_count": 300,
            "late_draw_count": 0, "shadow_draw_count": 10,
        }
        result = self._audit(snapshot, 38)
        rule = next(r for r in result["rules"]
                    if r["rule"] == "TwoPhaseHZBBuildIncomplete")
        self.assertEqual(rule["status"], "PASS")
        self.assertEqual(rule["evidence"]["mip_count"], 11)

        snapshot["part_history"]["hzb_build"].update({
            "final_built": False, "build_mask": 1, "reduce_count": 1})
        result = self._audit(snapshot, 39)
        rule = next(r for r in result["rules"]
                    if r["rule"] == "TwoPhaseHZBBuildIncomplete")
        self.assertEqual(rule["status"], "FAIL")
        self.assertEqual(rule["evidence"]["build_mask"], 1)
        self.assertEqual(rule["evidence"]["reduce_count"], 1)

        del snapshot["part_history"]["hzb_build"]
        result = self._audit(snapshot, 40)
        rule = next(r for r in result["rules"]
                    if r["rule"] == "TwoPhaseHZBBuildIncomplete")
        self.assertEqual(rule["status"], "UNKNOWN")
        self.assertEqual(rule["reason"], "hzb_build_metrics_unavailable")

    def test_audit_two_phase_cold_start_and_unavailable_counts(self):
        cold = self._clean_audit_snapshot()
        cold["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": False,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 0,
        }
        cold["cull_streams"] = {"available": False, "reason": "counts_not_synchronized"}
        result = self._audit(cold, 35)
        rule = next(r for r in result["rules"]
                    if r["rule"] == "TwoPhaseHistoryStarvation")
        self.assertEqual(rule["status"], "PASS")
        self.assertEqual(rule["reason"], "cold_start_history_invalid")

        synced = self._clean_audit_snapshot()
        synced["part_history"] = {
            "available": True, "hzb_mode": "TwoPhase", "history_valid": True,
            "read_index": 0, "write_index": 1, "zero_generation_entities": 0,
        }
        synced["cull_streams"] = {"available": False, "reason": "counts_not_synchronized"}
        result = self._audit(synced, 36)
        rule = next(r for r in result["rules"]
                    if r["rule"] == "TwoPhaseHistoryStarvation")
        self.assertEqual(rule["status"], "UNKNOWN")
        self.assertEqual(rule["reason"], "counts_not_synchronized")

        legacy = self._clean_audit_snapshot()
        result = self._audit(legacy, 37)
        for name in ("ActiveEntityZeroGenerationViolation",
                     "TwoPhaseHistoryStarvation"):
            rule = next(r for r in result["rules"] if r["rule"] == name)
            self.assertEqual(rule["status"], "UNKNOWN")

    @staticmethod
    def _clean_audit_snapshot(frame_serial=30):
        return {
            "valid": True,
            "schema_version": 2,
            "world_id": 1,
            "frame_serial": frame_serial,
            "coverage": {"collect": {"available": True, "complete": True,
                                     "reason": None}},
            "funnel": {"passed_can_render": 10, "collect_candidates": 10,
                       "collected_items": 10, "batched_items": 10,
                       "batch_count": 1, "gpu_draw_count": None,
                       "gpu_draw_count_available": False},
            "cache_state": {
                "fast_path_engaged": False, "last_collect_steady": True,
                "has_pending_resources": False, "snapshot_ready": True,
                "snapshot_topology_rev": 1, "world_topology_rev": 1,
                "vram_readback_count": 0, "collect_cache_replay_us": 100,
            },
            "drops": {},
        }

    def _audit(self, snapshot, request_id):
        original = mcp_server.call_engine
        mcp_server.call_engine = lambda method, params=None: snapshot
        try:
            response = mcp_server.handle({
                "id": request_id,
                "method": "tools/call",
                "params": {"name": "audit_cache_invariants", "arguments": {}},
            })
        finally:
            mcp_server.call_engine = original
        return json.loads(response["result"]["content"][0]["text"])


if __name__ == "__main__":
    unittest.main()
