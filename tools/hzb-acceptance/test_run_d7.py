#!/usr/bin/env python3
"""run_d7 有限帧化（W1）的最小回归测试。

覆盖：帧预算推导、CAF_FRAMES 不再有准无界常量、场景进程提前退出判 UNKNOWN。
不需要 GPU/引擎：提前退出用例用假进程替换 Popen。
"""
from __future__ import annotations

import sys
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools" / "ulre-mcp-server"))
sys.path.insert(0, str(HERE))

import run_d7  # noqa: E402


class ScenarioFrameBudget(unittest.TestCase):
    def test_default_budget_finite(self):
        budget = run_d7.scenario_frame_budget(400, None)
        expected = (run_d7.SCENARIO_WARMUP_FRAMES
                    + run_d7.SCENARIO_DIAG_FRAMES
                    + run_d7.SCENARIO_MARGIN_FRAMES)
        self.assertEqual(budget, expected)
        self.assertLessEqual(budget, 5000, "预算必须保持有限且小")

    def test_larger_frames_wins(self):
        self.assertEqual(run_d7.scenario_frame_budget(5000, None), 5000)

    def test_explicit_override(self):
        self.assertEqual(run_d7.scenario_frame_budget(400, 1500), 1500)

    def test_zero_override_falls_back(self):
        self.assertEqual(run_d7.scenario_frame_budget(400, 0),
                         run_d7.scenario_frame_budget(400, None))


class NoUnboundedFrames(unittest.TestCase):
    def test_source_has_no_quasi_unbounded_const(self):
        source = (HERE / "run_d7.py").read_text(encoding="utf-8")
        self.assertNotIn('"3000000"', source)
        self.assertNotIn("CAF_FRAMES = \"3000000\"", source)


class _FakeExitedProc:
    """模拟场景进程在就绪轮询前就已退出。"""

    def __init__(self, *args, **kwargs):
        self.returncode = 3

    def poll(self):
        return self.returncode

    def terminate(self):
        pass

    def wait(self, timeout=None):
        pass

    def kill(self):
        pass


class EarlyExitUnknown(unittest.TestCase):
    def test_process_exit_yields_unknown_not_pass(self):
        baseline = {"valid": True, "identities": [], "frame_serial": 1}
        with mock.patch.object(run_d7.subprocess, "Popen", _FakeExitedProc):
            result = run_d7.evaluate_scenario("E1", baseline, "none", 1200)
        self.assertEqual(result["status"], "UNKNOWN")
        self.assertEqual(result["reason"], "scenario_process_exited")
        self.assertEqual(result["scenario"], "E1")

    def test_identity_capture_exit_is_not_pass(self):
        with mock.patch.object(run_d7.subprocess, "Popen", _FakeExitedProc), \
                mock.patch.object(run_d7.Path, "exists", lambda self: True):
            result = run_d7.capture_identity(1200)
        self.assertFalse(result["valid"])
        self.assertEqual(result["error"], "identity_process_exited")


class WorldIdSource(unittest.TestCase):
    """world_id 必须取自 inspect_render_pipeline/get_render_health 顶层。

    旧实现读 audit_cache_invariants（其返回无 world_id）→ 永远 world_unavailable。
    """

    def test_pipeline_top_level_world_id(self):
        def fake(tool, params):
            return {"world_id": 1} if tool == "inspect_render_pipeline" else {}
        with mock.patch.object(run_d7.mcp_server, "call_engine", fake):
            self.assertEqual(run_d7._world_id(), 1)

    def test_fallback_to_render_health(self):
        def fake(tool, params):
            return {"world_id": 7} if tool == "get_render_health" else {}
        with mock.patch.object(run_d7.mcp_server, "call_engine", fake):
            self.assertEqual(run_d7._world_id(), 7)

    def test_missing_everywhere_returns_zero(self):
        with mock.patch.object(run_d7.mcp_server, "call_engine",
                               lambda tool, params: {"ok": True}):
            self.assertEqual(run_d7._world_id(), 0)

    def test_error_payload_rejected(self):
        def fake(tool, params):
            return {"world_id": 3, "error": "bridge_down"}
        with mock.patch.object(run_d7.mcp_server, "call_engine", fake):
            self.assertEqual(run_d7._world_id(), 0)


class FixtureEnv(unittest.TestCase):
    def test_pacing_and_mode_present(self):
        env = run_d7.fixture_env(1200, scenario="E3", debug_view="cull_identity")
        self.assertEqual(env["CAF_FRAMES"], "1200")
        self.assertEqual(env["CAF_FRAME_SLEEP_US"], str(run_d7.FRAME_PACING_US))
        self.assertEqual(env["ULRE_HZB_MODE"], "two_phase")
        self.assertEqual(env["CAF_SCENARIO"], "E3")
        self.assertEqual(env["CAF_DEBUG_VIEW"], "cull_identity")
        self.assertNotIn("ULRE_CULL_FAULT", env)

    def test_fault_forwarded(self):
        env = run_d7.fixture_env(1200, scenario="E1", fault="wrong_z_comparison")
        self.assertEqual(env["ULRE_CULL_FAULT"], "wrong_z_comparison")


if __name__ == "__main__":
    unittest.main()
