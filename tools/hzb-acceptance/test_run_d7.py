#!/usr/bin/env python3
"""run_d7 有限帧化（W1）的最小回归测试。

覆盖：帧预算推导、CAF_FRAMES 不再有准无界常量、场景进程提前退出判 UNKNOWN。
不需要 GPU/引擎：提前退出用例用假进程替换 Popen。
"""
from __future__ import annotations

import contextlib
import io
import sys
import tempfile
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
        with mock.patch.object(run_d7, "launch_fixture",
                               lambda *a, **k: (_FakeExitedProc(), mock.MagicMock())):
            result = run_d7.evaluate_scenario("E1", baseline, "none", 1200)
        self.assertEqual(result["status"], "UNKNOWN")
        self.assertEqual(result["reason"], "scenario_process_exited")
        self.assertEqual(result["scenario"], "E1")
        self.assertEqual(result["kind"], "normal")

    def test_identity_capture_exit_is_not_pass(self):
        with mock.patch.object(run_d7, "launch_fixture",
                               lambda *a, **k: (_FakeExitedProc(), mock.MagicMock())), \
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


class FixtureEnvHygiene(unittest.TestCase):
    """W1：参数为空时必须清理继承污染，不能泄入子进程。"""

    def test_inherited_pollution_cleared(self):
        polluted = {"CAF_SCENARIO": "E5", "ULRE_CULL_FAULT": "force_hzb_miss",
                    "CAF_DEBUG_VIEW": "stale"}
        with mock.patch.dict(run_d7.os.environ, polluted, clear=False):
            env = run_d7.fixture_env(1200)
        self.assertNotIn("CAF_SCENARIO", env)
        self.assertNotIn("ULRE_CULL_FAULT", env)
        self.assertNotIn("CAF_DEBUG_VIEW", env)

    def test_explicit_overrides_pollution(self):
        polluted = {"CAF_SCENARIO": "E5", "ULRE_CULL_FAULT": "force_hzb_miss"}
        with mock.patch.dict(run_d7.os.environ, polluted, clear=False):
            env = run_d7.fixture_env(1200, scenario="E1", fault="shrink_bounds")
        self.assertEqual(env["CAF_SCENARIO"], "E1")
        self.assertEqual(env["ULRE_CULL_FAULT"], "shrink_bounds")


class ReferenceScenarioForwarding(unittest.TestCase):
    """W1：参考身份抓取必须显式带当前场景，并记录参考身份。"""

    def test_capture_identity_forwards_scenario(self):
        captured = {}

        def fake_launch(exe, env, log_path):
            captured["env"] = env
            captured["log"] = log_path
            return _FakeExitedProc(), mock.MagicMock()

        with mock.patch.object(run_d7, "launch_fixture", fake_launch), \
                mock.patch.object(run_d7.Path, "exists", lambda self: True):
            result = run_d7.capture_identity(1200, scenario="E3",
                                             out_dir=tempfile.gettempdir())
        self.assertEqual(captured["env"]["CAF_SCENARIO"], "E3")
        self.assertEqual(result["reference_scenario"], "E3")
        self.assertIn("E3", Path(captured["log"]).name)


class FaultVerdictDirection(unittest.TestCase):
    """W4：负例方向——检出=PASS，未检出=FAIL，证据不足=UNKNOWN。"""

    def test_fail_means_detected_pass(self):
        v = run_d7._fault_verdict({"status": "FAIL", "misculled_count": 2})
        self.assertEqual(v["status"], "PASS")
        self.assertTrue(v["detected"])
        self.assertTrue(v["injection_applied"])

    def test_pass_means_not_detected_fail(self):
        v = run_d7._fault_verdict({"status": "PASS", "misculled_count": 0})
        self.assertEqual(v["status"], "FAIL")
        self.assertFalse(v["detected"])

    def test_unknown_means_unknown(self):
        v = run_d7._fault_verdict({"status": "UNKNOWN"})
        self.assertEqual(v["status"], "UNKNOWN")
        self.assertFalse(v["coverage_complete"])

    def test_missing_status_unknown(self):
        self.assertEqual(run_d7._fault_verdict({})["status"], "UNKNOWN")


class _FakeAliveProc:
    def poll(self):
        return None

    def terminate(self):
        pass

    def wait(self, timeout=None):
        pass

    def kill(self):
        pass


class ScenarioVerdictNormalization(unittest.TestCase):
    """W4：evaluate_scenario 保留 runner 原始证据并按 kind 分流判定。"""

    def _run(self, fault, runner, baseline=None):
        if baseline is None:
            baseline = {"valid": True, "identities": [{"entity_index": 1}],
                        "frame_serial": 1, "world_id": 1,
                        "reference_scenario": "E1"}
        seen = {}

        def fake_call(tool, params):
            if tool == "inspect_render_pipeline":
                return {"world_id": 1}
            if tool == "start_cull_diagnostic":
                return {"run_id": 9}
            if tool == "get_cull_diagnostic":
                return {"available": True}
            if tool == "capture_cull_diagnostic":
                return {"available": True, "capture": {"dump_path": "x"}}
            if tool == "run_cull_acceptance":
                seen["params"] = dict(params)
                return dict(runner)
            return {}

        with mock.patch.object(run_d7, "launch_fixture",
                               lambda *a, **k: (_FakeAliveProc(), mock.MagicMock())), \
                mock.patch.object(run_d7.mcp_server, "call_engine", fake_call), \
                mock.patch.object(run_d7.mcp_server, "decode_cull_diagnostic",
                                  lambda p: {"frame_serial": 2, "count": 3}), \
                mock.patch.object(run_d7.mcp_server, "build_acceptance_decisions",
                                  lambda d: {"valid": True, "decisions": []}):
            entry = run_d7.evaluate_scenario("E1", baseline, fault, 1200)
        entry["_seen"] = seen
        return entry

    def test_normal_keeps_runner_status(self):
        e = self._run("none", {"status": "PASS", "reason": "ok", "misculled_count": 0})
        self.assertEqual(e["kind"], "normal")
        self.assertEqual(e["status"], "PASS")
        self.assertEqual(e["runner_status"], "PASS")
        self.assertEqual(e["misculled_count"], 0)
        self.assertEqual(e["reference_scenario"], "E1")
        self.assertEqual(e["baseline_frame_serial"], 1)
        self.assertEqual(e["rejected_frame_serial"], 2)

    def test_fault_detected_is_pass(self):
        e = self._run("wrong_z_comparison",
                      {"status": "FAIL", "reason": "misculled", "misculled_count": 4})
        self.assertEqual(e["kind"], "fault")
        self.assertEqual(e["status"], "PASS")
        self.assertEqual(e["runner_status"], "FAIL")
        self.assertEqual(e["misculled_count"], 4)
        self.assertTrue(e["detected"])
        self.assertTrue(e["coverage_complete"])

    def test_fault_not_detected_is_fail(self):
        e = self._run("shrink_bounds",
                      {"status": "PASS", "reason": "ok", "misculled_count": 0})
        self.assertEqual(e["status"], "FAIL")
        self.assertFalse(e["detected"])
        self.assertEqual(e["runner_status"], "PASS")

    def test_fault_unknown_stays_unknown(self):
        e = self._run("reverse_cone",
                      {"status": "UNKNOWN", "reason": "frame_serial_mismatch"})
        self.assertEqual(e["status"], "UNKNOWN")
        self.assertFalse(e["coverage_complete"])

    def test_world_id_forwarded_no_fabrication(self):
        # 第 10 项：真实帧序号/世界交给 runner，不得回退为常量 1。
        e = self._run("none", {"status": "PASS", "reason": "ok", "misculled_count": 0})
        p = e["_seen"]["params"]
        self.assertEqual(p["baseline_world_id"], 1)
        self.assertEqual(p["rejected_world_id"], 1)
        self.assertEqual(p["baseline_frame_serial"], 1)
        self.assertEqual(p["rejected_frame_serial"], 2)  # 真实诊断帧号，非 1
        self.assertTrue(p["identity_coverage_complete"])  # 有身份+帧+世界 ⇒ 覆盖凭据
        self.assertFalse(e["same_frame_correlation"])     # 跨帧 ⇒ 关联不成立

    def test_missing_world_correlation_unknown(self):
        baseline = {"valid": True, "identities": [{"entity_index": 1}],
                    "frame_serial": 1, "reference_scenario": "E1"}  # 缺 world_id
        e = self._run("none", {"status": "PASS"}, baseline=baseline)
        self.assertEqual(e["status"], "UNKNOWN")
        self.assertEqual(e["reason"], "missing_frame_correlation")
        self.assertNotIn("params", e["_seen"])  # 缺凭据 ⇒ 不调 runner 伪造

    def test_missing_frame_serial_unknown(self):
        baseline = {"valid": True, "identities": [{"entity_index": 1}],
                    "frame_serial": None, "world_id": 1, "reference_scenario": "E1"}
        e = self._run("none", {"status": "PASS"}, baseline=baseline)
        self.assertEqual(e["status"], "UNKNOWN")
        self.assertEqual(e["reason"], "missing_frame_correlation")

    def test_coverage_credential_not_hardcoded(self):
        # 参考无可见身份 ⇒ 覆盖凭据 False（不再硬编码 True）。
        baseline = {"valid": True, "identities": [], "frame_serial": 1,
                    "world_id": 1, "reference_scenario": "E1"}
        e = self._run("none", {"status": "UNKNOWN", "reason": "no_baseline_visible"},
                      baseline=baseline)
        self.assertFalse(e["identity_coverage_complete"])
        self.assertFalse(e["_seen"]["params"]["identity_coverage_complete"])


class MatrixCompleteness(unittest.TestCase):
    """W3/W4：完整 25 键矩阵标志；--skip-faults 不构成生产证明。"""

    def _main(self, argv, entry_status="PASS"):
        def fake_capture(frames, scenario=None, out_dir=None):
            return {"valid": True, "identities": [], "frame_serial": 1,
                    "reference_scenario": scenario}

        def fake_eval(scenario, baseline, fault, budget, out_dir=None):
            e = run_d7._base_entry(scenario, fault)
            e["status"] = entry_status
            return e

        buf = io.StringIO()
        with mock.patch.object(run_d7, "capture_identity", fake_capture), \
                mock.patch.object(run_d7, "evaluate_scenario", fake_eval), \
                mock.patch.object(sys, "argv", argv), \
                contextlib.redirect_stdout(buf):
            code = run_d7.main()
        import json
        return code, json.loads(buf.getvalue())

    def test_full_matrix_complete(self):
        code, summary = self._main(["run_d7.py", "--frames", "400"])
        self.assertEqual(len(summary["results"]), 25)
        self.assertTrue(summary["matrix_complete"])
        self.assertEqual(summary["contract_version"], run_d7.CONTRACT_VERSION)
        self.assertEqual(summary["gate"], "PASS")
        self.assertEqual(code, 0)

    def test_skip_faults_not_complete(self):
        code, summary = self._main(["run_d7.py", "--skip-faults"])
        self.assertEqual(len(summary["results"]), 5)
        self.assertFalse(summary["matrix_complete"])
        self.assertTrue(summary["skip_faults"])


if __name__ == "__main__":
    unittest.main()
