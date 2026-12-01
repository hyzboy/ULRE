#!/usr/bin/env python3
"""run_d4（W2 D4 对拍门禁）最小回归测试。

不需要 GPU/引擎：抓帧用假 call_engine + 临时 dump 文件，比对用假 subprocess。
覆盖：分块读回拼接与尺寸校验、跨帧检测、comparator 退出码映射、缓冲可用性
判定、first_frame 边例不计入门禁。
"""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools" / "ulre-mcp-server"))
sys.path.insert(0, str(HERE))

import run_d4  # noqa: E402


class ChunkedCapture(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def _fake_engine(self, chunk_bytes, serial=7):
        """capture_buffer 返回 request_id；get_capture_status 返回 succeeded +
        指向真实临时 dump 的 dump_path。"""
        state = {"offset": 0}

        def call(tool, args):
            if tool == "capture_buffer":
                offset = args["offset"]
                size = args["size"]
                dump = self.tmp / f"chunk_{offset}.bin"
                dump.write_bytes(chunk_bytes[offset:offset + size])
                state["offset"] = offset
                state["dump"] = str(dump)
                state["size"] = size
                return {"request_id": 100 + offset}
            if tool == "get_capture_status":
                return {"state": "succeeded", "dump_path": state["dump"],
                        "source_frame_serial": serial,
                        "source_world_id": 1, "resource_generation": 1,
                        "bytes": state["size"]}
            raise AssertionError(f"unexpected tool {tool}")
        return call

    def test_concatenates_chunks_and_validates_size(self):
        blob = bytes(range(256)) * 40   # 10240 B，跨多块（块上限调小）
        out = self.tmp / "hzb.bin"
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine",
                               self._fake_engine(blob)):
            res = run_d4.capture_hzb_dump(1, len(blob), out)
        self.assertTrue(res["valid"], res)
        self.assertEqual(out.read_bytes(), blob)
        self.assertTrue(res["same_frame"])
        self.assertEqual(res["source_frame_serials"], [7])
        self.assertEqual(res["frame_serial"], 7)
        self.assertEqual(res["world_id"], 1)
        self.assertEqual(res["resource_generation"], 1)

    def test_chunk_size_mismatch_is_invalid(self):
        blob = b"\x00" * 8192
        state = {}

        def call(tool, args):
            if tool == "capture_buffer":
                dump = self.tmp / "short.bin"
                dump.write_bytes(b"\x00" * 100)   # 故意短读
                state["dump"] = str(dump)
                return {"request_id": 1}
            return {"state": "succeeded", "dump_path": state["dump"],
                    "source_frame_serial": 1}
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_hzb_dump(1, len(blob), self.tmp / "o.bin")
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "capture_chunk_size_mismatch")

    def test_cross_frame_serials_flagged(self):
        blob = b"\x00" * 8192
        serials = iter([3, 9])
        state = {}

        def call(tool, args):
            if tool == "capture_buffer":
                dump = self.tmp / f"c_{args['offset']}.bin"
                dump.write_bytes(b"\x00" * args["size"])
                state["dump"] = str(dump)
                return {"request_id": 1}
            return {"state": "succeeded", "dump_path": state["dump"],
                    "source_frame_serial": next(serials),
                    "source_world_id": 1, "resource_generation": 1}
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_hzb_dump(1, len(blob), self.tmp / "o.bin")
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "capture_frame_identity_inconsistent")
        self.assertEqual(res["frame_serials"], [3, 9])

    def test_zero_records_missing_serial_invalid(self):
        # 零有效帧身份记录（serial 缺失/0）不得被判为同帧。
        blob = b"\x00" * 4096
        state = {}

        def call(tool, args):
            if tool == "capture_buffer":
                dump = self.tmp / "z.bin"
                dump.write_bytes(b"\x00" * args["size"])
                state["dump"] = str(dump)
                return {"request_id": 1}
            return {"state": "succeeded", "dump_path": state["dump"],
                    "source_world_id": 1, "resource_generation": 1}
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_hzb_dump(1, len(blob), self.tmp / "o.bin")
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "capture_missing_frame_serial")

    def test_cross_world_invalid(self):
        blob = b"\x00" * 8192
        worlds = iter([1, 2])
        state = {}

        def call(tool, args):
            if tool == "capture_buffer":
                dump = self.tmp / f"w_{args['offset']}.bin"
                dump.write_bytes(b"\x00" * args["size"])
                state["dump"] = str(dump)
                return {"request_id": 1}
            return {"state": "succeeded", "dump_path": state["dump"],
                    "source_frame_serial": 7,
                    "source_world_id": next(worlds), "resource_generation": 1}
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_hzb_dump(1, len(blob), self.tmp / "o.bin")
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "capture_frame_identity_inconsistent")
        self.assertEqual(res["world_ids"], [1, 2])

    def test_cross_generation_invalid(self):
        blob = b"\x00" * 8192
        gens = iter([4, 5])
        state = {}

        def call(tool, args):
            if tool == "capture_buffer":
                dump = self.tmp / f"g_{args['offset']}.bin"
                dump.write_bytes(b"\x00" * args["size"])
                state["dump"] = str(dump)
                return {"request_id": 1}
            return {"state": "succeeded", "dump_path": state["dump"],
                    "source_frame_serial": 7, "source_world_id": 1,
                    "resource_generation": next(gens)}
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_hzb_dump(1, len(blob), self.tmp / "o.bin")
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "capture_frame_identity_inconsistent")
        self.assertEqual(res["resource_generations"], [4, 5])


class ComparatorExitMapping(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def _run(self, returncode, payload):
        json_out = self.tmp / "cmp.json"
        if payload is not None:
            json_out.write_text(json.dumps(payload), encoding="utf-8")
        fake = mock.Mock(returncode=returncode, stdout="", stderr="")
        with mock.patch.object(run_d4, "COMPARATOR_EXE",
                               Path(sys.executable)), \
             mock.patch.object(run_d4.subprocess, "run", return_value=fake):
            return run_d4.run_comparator(self.tmp / "d.bin", self.tmp / "s.bin",
                                         8, 8, 4, True, json_out)

    def test_exit0_pass(self):
        res = self._run(0, {"valid": True, "match": True, "mismatch_count": 0})
        self.assertEqual(res["status"], "PASS")
        self.assertTrue(res["compare"]["match"])

    def test_exit1_fail(self):
        res = self._run(1, {"valid": True, "match": False, "mismatch_count": 3})
        self.assertEqual(res["status"], "FAIL")

    def test_exit2_unknown(self):
        res = self._run(2, {"valid": False})
        self.assertEqual(res["status"], "UNKNOWN")

    def test_missing_json_unknown(self):
        res = self._run(0, None)
        self.assertEqual(res["status"], "UNKNOWN")
        self.assertEqual(res["error"], "comparator_json_missing")


class BufferAvailability(unittest.TestCase):
    def test_requires_available_and_mip_count(self):
        buffers = [{"name": run_d4.HZB_BUFFER_NAME, "available": False,
                    "mip_count": 4, "width": 8, "height": 8, "size": 100}]
        with mock.patch.object(run_d4.mcp_server, "call_engine",
                               return_value={"buffers": buffers}), \
             mock.patch.object(run_d4.time, "monotonic",
                               side_effect=[0.0, 0.0, 100.0]):
            res = run_d4.find_hzb_buffer(1.0)
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "hzb_buffer_unavailable")

    def test_available_buffer_returned(self):
        buf = {"name": run_d4.HZB_BUFFER_NAME, "available": True,
               "mip_count": 4, "width": 8, "height": 8, "size": 100,
               "resource_id": 5, "reversed_z": True}
        with mock.patch.object(run_d4.mcp_server, "call_engine",
                               return_value={"buffers": [buf]}):
            res = run_d4.find_hzb_buffer(1.0)
        self.assertTrue(res["valid"])
        self.assertEqual(res["buffer"]["resource_id"], 5)

    def test_early_buffer_not_exposed(self):
        # 引擎只暴露 final HZB；early 时机找不到分离缓冲 → 不可用（不得冒充）。
        buf = {"name": run_d4.HZB_BUFFER_NAME, "available": True,
               "mip_count": 4, "width": 8, "height": 8, "size": 100,
               "resource_id": 5}
        with mock.patch.object(run_d4.mcp_server, "call_engine",
                               return_value={"buffers": [buf]}), \
             mock.patch.object(run_d4.time, "monotonic",
                               side_effect=[0.0, 0.0, 100.0]):
            res = run_d4.find_hzb_buffer(1.0, name=run_d4.HZB_EARLY_BUFFER_NAME)
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "hzb_buffer_unavailable")


class GateAggregation(unittest.TestCase):
    def _gate(self, timings):
        # 复刻 main 的 D4 v2 门禁聚合：first_frame_edge 排除；early/final 双时机须独立 PASS。
        for t in timings:
            t["gate_included"] = t["scenario"] != "first_frame_edge"
        gated = [t for t in timings if t["gate_included"]]
        all_results = [{"status": "PASS"}] + gated
        failed = [r for r in all_results if r["status"] == "FAIL"]
        passed = [r for r in all_results if r["status"] == "PASS"]
        stages_passed = {t.get("stage") for t in gated if t["status"] == "PASS"}
        stages_covered = {"early", "final"} <= stages_passed
        return ("PASS" if (len(passed) == len(all_results) and stages_covered)
                else ("FAIL" if failed else "UNKNOWN"))

    def test_first_frame_edge_excluded_from_gate(self):
        timings = [
            {"scenario": "final_single", "stage": "final", "status": "PASS"},
            {"scenario": "early_two_phase", "stage": "early", "status": "PASS"},
            {"scenario": "first_frame_edge", "stage": "final", "status": "UNKNOWN"},
        ]
        self.assertEqual(self._gate(timings), "PASS")

    def test_missing_early_stage_unknown(self):
        timings = [
            {"scenario": "final_single", "stage": "final", "status": "PASS"},
            {"scenario": "final_two_phase", "stage": "final", "status": "PASS"},
        ]
        self.assertEqual(self._gate(timings), "UNKNOWN")

    def test_early_unknown_blocks_gate(self):
        timings = [
            {"scenario": "final_single", "stage": "final", "status": "PASS"},
            {"scenario": "early_two_phase", "stage": "early", "status": "UNKNOWN"},
        ]
        self.assertEqual(self._gate(timings), "UNKNOWN")

    def test_any_fail_blocks_gate(self):
        timings = [
            {"scenario": "final_single", "stage": "final", "status": "PASS"},
            {"scenario": "early_two_phase", "stage": "early", "status": "FAIL"},
        ]
        self.assertEqual(self._gate(timings), "FAIL")


class SourceDepthUnpack(unittest.TestCase):
    def test_d32_sfloat_roundtrip(self):
        import struct
        vals = (0.0, 0.25, 0.5, 1.0)
        raw = struct.pack("<4f", *vals)
        out = run_d4._unpack_depth(raw, 2, 2, 8, 4, 126)
        self.assertEqual(struct.unpack("<4f", out), vals)

    def test_d24_unorm(self):
        import struct
        raw = struct.pack("<I", 0x800000)
        out = run_d4._unpack_depth(raw, 1, 1, 4, 4, 129)
        self.assertAlmostEqual(struct.unpack("<f", out)[0],
                               0x800000 / 16777215.0, places=6)

    def test_row_pitch_padding_ignored(self):
        import struct
        raw = struct.pack("<2f", 0.1, 0.9) + b"\x00" * 8   # row_pitch 16
        out = run_d4._unpack_depth(raw, 2, 1, 16, 4, 126)
        got = struct.unpack("<2f", out)
        self.assertAlmostEqual(got[0], 0.1, places=6)
        self.assertAlmostEqual(got[1], 0.9, places=6)

    def test_unsupported_format_none(self):
        self.assertIsNone(run_d4._unpack_depth(b"\x00" * 16, 2, 2, 8, 4, 999))

    def test_short_raw_none(self):
        self.assertIsNone(run_d4._unpack_depth(b"\x00" * 4, 2, 2, 8, 4, 126))


class SourceCaptureBinding(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)

    def test_source_capture_ok(self):
        import struct
        dump = self.tmp / "depth.bin"
        dump.write_bytes(struct.pack("<4f", 0.1, 0.2, 0.3, 0.4))

        def call(tool, args):
            if tool == "list_capture_targets":
                return {"targets": [{"target_id": 3, "source": "swapchain",
                                     "attachments": ["color", "depth"]}]}
            if tool == "capture_frame":
                self.assertEqual(args["attachment"], "depth")
                return {"request_id": 50}
            if tool == "get_capture_status":
                return {"state": "succeeded", "dump_path": str(dump),
                        "width": 2, "height": 2, "row_pitch": 8,
                        "pixel_size": 4, "format": 126,
                        "source_frame_serial": 7, "source_world_id": 1}
            raise AssertionError(f"unexpected tool {tool}")
        with mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_source_depth(self.tmp / "src.bin", 5.0)
        self.assertTrue(res["valid"], res)
        self.assertEqual(res["frame_serial"], 7)
        self.assertEqual(res["world_id"], 1)
        self.assertEqual(res["width"], 2)
        self.assertEqual(len((self.tmp / "src.bin").read_bytes()), 16)

    def test_no_depth_target_unavailable(self):
        with mock.patch.object(run_d4.mcp_server, "call_engine",
                               return_value={"targets": []}):
            res = run_d4.capture_source_depth(self.tmp / "s.bin", 1.0)
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "depth_target_unavailable")

    def test_missing_frame_serial_invalid(self):
        import struct
        dump = self.tmp / "depth.bin"
        dump.write_bytes(struct.pack("<f", 0.5))

        def call(tool, args):
            if tool == "list_capture_targets":
                return {"targets": [{"target_id": 3, "source": "swapchain",
                                     "attachments": ["depth"]}]}
            if tool == "capture_frame":
                return {"request_id": 50}
            return {"state": "succeeded", "dump_path": str(dump),
                    "width": 1, "height": 1, "row_pitch": 4, "pixel_size": 4,
                    "format": 126, "source_world_id": 1}
        with mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_source_depth(self.tmp / "s.bin", 5.0)
        self.assertFalse(res["valid"])
        self.assertEqual(res["error"], "source_capture_missing_frame_serial")


if __name__ == "__main__":
    unittest.main()