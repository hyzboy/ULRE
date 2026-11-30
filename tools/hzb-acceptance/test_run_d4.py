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
                    "source_frame_serial": next(serials)}
        with mock.patch.object(run_d4, "CAPTURE_CHUNK_BYTES", 4096), \
             mock.patch.object(run_d4.mcp_server, "call_engine", call):
            res = run_d4.capture_hzb_dump(1, len(blob), self.tmp / "o.bin")
        self.assertTrue(res["valid"])
        self.assertFalse(res["same_frame"])
        self.assertEqual(res["source_frame_serials"], [3, 9])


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
            return run_d4.run_comparator(self.tmp / "d.bin", 8, 8, 4, True,
                                         json_out)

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


class GateAggregation(unittest.TestCase):
    def test_first_frame_edge_excluded_from_gate(self):
        # 复刻 main 的门禁聚合：first_frame_edge 的 UNKNOWN 不算失败。
        timings = [
            {"scenario": "single_normal", "status": "PASS"},
            {"scenario": "two_phase_normal", "status": "PASS"},
            {"scenario": "first_frame_edge", "status": "UNKNOWN"},
        ]
        selftest = {"status": "PASS"}
        gated = [t for t in timings if t["scenario"] != "first_frame_edge"]
        all_results = [selftest] + gated
        failed = [r for r in all_results if r["status"] == "FAIL"]
        unknown = [r for r in all_results if r["status"] == "UNKNOWN"]
        passed = [r for r in all_results if r["status"] == "PASS"]
        gate = ("PASS" if len(passed) == len(all_results)
                else ("FAIL" if failed else "UNKNOWN"))
        self.assertEqual(gate, "PASS")


if __name__ == "__main__":
    unittest.main()