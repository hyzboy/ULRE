#!/usr/bin/env python3
"""P3 证据生成器门禁单测（W7）：全绿才开门，任一 UNKNOWN/FAIL ⇒ 五项全 false。"""
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import update_production_evidence as upe


def _d4_timing(stage, match=True, independent=True, status="PASS"):
    return {"stage": stage, "scenario": f"{stage}_normal",
            "depth_source": "independent" if independent else "hzb_mip0",
            "oracle_independent": independent,
            "same_frame": True, "frame_serial": 7, "world_id": 1,
            "resource_generation": 3, "status": status,
            "compare": {"match": match, "mismatch_count": 0 if match else 3}}


def _d4(gate="PASS", match=True, contract_version=2, independent=True,
        stages=("early", "final"), selftest="PASS"):
    return {"contract_version": contract_version, "gate": gate,
            "selftest": {"status": selftest},
            "timings": [_d4_timing(s, match, independent) for s in stages]}


def _d7_entry(scenario, fault, status="PASS", reason=None):
    e = {"scenario": scenario, "fault": fault,
         "kind": "normal" if fault == "none" else "fault",
         "status": status,
         "reason": reason or ("ok" if status == "PASS" else "defect"),
         "reference_scenario": scenario,
         "baseline_world_id": 1, "rejected_world_id": 1,
         "baseline_frame_serial": 1, "rejected_frame_serial": 1,
         "same_frame_correlation": True, "identity_coverage_complete": True}
    if fault != "none":
        detected = status == "PASS"
        e["detected"] = detected
        e["injection_applied"] = detected
        e["coverage_complete"] = detected
        e["runner_status"] = "FAIL" if detected else status
        e["runner_reason"] = reason or ("misculled" if detected else "ok")
        e["misculled_count"] = 4 if detected else 0
    else:
        e["runner_status"] = status
        e["runner_reason"] = reason or "ok"
        e["misculled_count"] = 0
    return e


def _d7(status="PASS", reason=None, **over):
    results = [_d7_entry(s, f, status, reason)
               for s in upe.D7_SCENARIOS for f in upe.D7_FAULTS]
    d = {"contract_version": 2, "skip_faults": False, "matrix_complete": True,
         "gate": status, "results": results,
         "counts": {"pass": len(results), "fail": 0, "unknown": 0}}
    d.update(over)
    return d


def _bench(gain=True, gate="PASS"):
    return {"gate": gate, "metrics": {"performance_gain_valid": gain},
            "runs": {"single": {"error": "insufficient_complete_samples"}}}


class ProductionEvidenceGate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def _write(self, name, obj):
        p = self.dir / name
        if obj is not None:
            p.write_text(json.dumps(obj), encoding="utf-8")
        return str(p)

    def _eval(self, d4, d7, bench):
        return upe.evaluate(self._write("d4.json", d4),
                            self._write("d7.json", d7),
                            self._write("bench.json", bench))

    def test_all_green_opens_gate(self):
        r = self._eval(_d4(), _d7(), _bench())
        self.assertEqual(r["gate"], "OPEN")
        self.assertTrue(r["gate_open"])
        self.assertEqual(r["default_hzb_mode"], "TwoPhase")
        self.assertTrue(all(r["values"].values()))

    def test_d4_green_but_d7_unknown_keeps_all_false(self):
        # 保守口径：D4 单独绿不足以开门。
        r = self._eval(_d4(), _d7("UNKNOWN", "frame_serial_mismatch"), _bench())
        self.assertEqual(r["gate"], "UNKNOWN")
        self.assertFalse(r["gate_open"])
        self.assertEqual(r["default_hzb_mode"], "Single")
        self.assertFalse(any(r["values"].values()))
        self.assertEqual(r["fields"]["hzb_mip_match"]["status"], "PASS")
        self.assertEqual(r["fields"]["zero_misculled"]["status"], "UNKNOWN")

    def test_bench_unknown_keeps_all_false(self):
        r = self._eval(_d4(), _d7(), _bench(False, "UNKNOWN"))
        self.assertEqual(r["gate"], "UNKNOWN")
        self.assertFalse(any(r["values"].values()))
        self.assertEqual(r["fields"]["performance_gain_valid"]["status"], "UNKNOWN")

    def test_any_fail_closes_gate_as_fail(self):
        r = self._eval(_d4("FAIL"), _d7(), _bench())
        self.assertEqual(r["gate"], "FAIL")
        self.assertFalse(any(r["values"].values()))

    def test_missing_file_is_unknown_not_pass(self):
        r = self._eval(None, _d7(), _bench())
        self.assertEqual(r["gate"], "UNKNOWN")
        self.assertFalse(any(r["values"].values()))
        self.assertEqual(r["fields"]["hzb_mip_match"]["status"], "UNKNOWN")

    def test_d4_pass_without_compare_detail_is_unknown(self):
        r = self._eval({"gate": "PASS", "timings": []}, _d7(), _bench())
        self.assertEqual(r["fields"]["hzb_mip_match"]["status"], "UNKNOWN")
        self.assertFalse(r["gate_open"])

    def test_header_keeps_symbol_and_all_false_when_closed(self):
        r = self._eval(_d4(), _d7("UNKNOWN", "frame_serial_mismatch"), _bench())
        text = upe.render_header(r, "abc1234")
        self.assertIn("namespace hgl::ecs::hzb_evidence", text)
        self.assertIn("kMeasuredEvidence", text)
        self.assertIn("HZBProductionEvidence", text)
        self.assertIn("abc1234", text)
        self.assertIn("禁止手改", text)
        # 门禁关 ⇒ 五个字段全 false。
        body = text.split("kMeasuredEvidence = {")[1]
        self.assertEqual(body.count("false,"), 5)
        self.assertNotIn("true,", body)

    def test_header_all_true_when_open(self):
        r = self._eval(_d4(), _d7(), _bench())
        text = upe.render_header(r, "abc1234")
        body = text.split("kMeasuredEvidence = {")[1]
        self.assertEqual(body.count("true,"), 5)


class FailClosedCounterexamples(unittest.TestCase):
    """第 3 项反例：任何不完整/不合格证据都不能开门（旧实现会伪 OPEN）。"""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def _eval(self, d4, d7, bench):
        def w(name, obj):
            p = self.dir / name
            if obj is not None:
                p.write_text(json.dumps(obj), encoding="utf-8")
            return str(p)
        return upe.evaluate(w("d4.json", d4), w("d7.json", d7), w("bench.json", bench))

    def _closed(self, r):
        self.assertNotEqual(r["gate"], "OPEN")
        self.assertFalse(r["gate_open"])
        self.assertEqual(r["default_hzb_mode"], "Single")
        self.assertFalse(any(r["values"].values()))

    def test_top_gate_fail_with_full_pass_matrix_does_not_open(self):
        d = _d7()
        d["gate"] = "FAIL"          # 顶层 FAIL，即便 25 条都 PASS 也不能开门
        self._closed(self._eval(_d4(), d, _bench()))

    def test_partial_matrix_only_e1_e3_does_not_open(self):
        d = _d7()
        d["results"] = [_d7_entry("E1", "none"), _d7_entry("E3", "none")]
        self._closed(self._eval(_d4(), d, _bench()))

    def test_missing_fault_dimension_does_not_open(self):
        d = _d7()
        d["results"] = [_d7_entry(s, "none") for s in upe.D7_SCENARIOS]
        self._closed(self._eval(_d4(), d, _bench()))

    def test_duplicate_entry_does_not_open(self):
        d = _d7()
        d["results"].append(_d7_entry("E1", "none"))
        self._closed(self._eval(_d4(), d, _bench()))

    def test_skip_faults_does_not_open(self):
        self._closed(self._eval(_d4(), _d7(skip_faults=True), _bench()))

    def test_matrix_complete_false_does_not_open(self):
        self._closed(self._eval(_d4(), _d7(matrix_complete=False), _bench()))

    def test_unknown_extra_item_does_not_open(self):
        d = _d7()
        d["results"].append(_d7_entry("E9", "none"))
        self._closed(self._eval(_d4(), d, _bench()))

    def test_d7_contract_version_mismatch_does_not_open(self):
        self._closed(self._eval(_d4(), _d7(contract_version=1), _bench()))

    def test_fault_not_detected_flag_closes(self):
        d = _d7()
        for r in d["results"]:
            if r["fault"] == "wrong_z_comparison":
                r["detected"] = False     # status 仍 PASS 但检出证据不足
        r = self._eval(_d4(), d, _bench())
        self._closed(r)
        self.assertEqual(r["fields"]["zero_misculled"]["status"], "FAIL")

    def test_normal_misculled_closes(self):
        d = _d7()
        for r in d["results"]:
            if r["scenario"] == "E2" and r["fault"] == "none":
                r["misculled_count"] = 2  # 正常场景有误剔却标 PASS
        self._closed(self._eval(_d4(), d, _bench()))

    def test_d7_cross_frame_correlation_closes(self):
        # 第 10 项：仅 runner PASS 不够；跨帧（参考帧≠诊断帧）⇒ 不开门。
        d = _d7()
        d["results"][0]["rejected_frame_serial"] = 2
        r = self._eval(_d4(), d, _bench())
        self._closed(r)
        self.assertEqual(r["fields"]["zero_misculled"]["status"], "UNKNOWN")

    def test_d7_missing_world_id_closes(self):
        d = _d7()
        d["results"][0]["baseline_world_id"] = 0
        self._closed(self._eval(_d4(), d, _bench()))

    def test_d7_world_mismatch_closes(self):
        d = _d7()
        d["results"][0]["rejected_world_id"] = 2
        self._closed(self._eval(_d4(), d, _bench()))

    def test_d7_coverage_credential_false_closes(self):
        d = _d7()
        d["results"][0]["identity_coverage_complete"] = False
        self._closed(self._eval(_d4(), d, _bench()))

    def test_d7_same_frame_flag_false_closes(self):
        d = _d7()
        d["results"][0]["same_frame_correlation"] = False
        self._closed(self._eval(_d4(), d, _bench()))

    def test_old_d4_chain_self_consistent_does_not_open(self):
        old_d4 = {"gate": "PASS", "timings": [
            {"compare": {"match": True, "mismatch_count": 0}}]}
        r = self._eval(old_d4, _d7(), _bench())
        self._closed(r)
        self.assertEqual(r["fields"]["hzb_mip_match"]["status"], "UNKNOWN")

    def test_d4_single_stage_does_not_open(self):
        self._closed(self._eval(_d4(stages=("early",)), _d7(), _bench()))

    def test_d4_non_independent_source_does_not_open(self):
        r = self._eval(_d4(independent=False), _d7(), _bench())
        self._closed(r)
        self.assertEqual(r["fields"]["hzb_mip_match"]["status"], "UNKNOWN")

    def test_d4_selftest_missing_does_not_open(self):
        self._closed(self._eval(_d4(selftest="UNKNOWN"), _d7(), _bench()))

    def test_complete_qualified_evidence_opens(self):
        r = self._eval(_d4(), _d7(), _bench())
        self.assertEqual(r["gate"], "OPEN")
        self.assertTrue(all(r["values"].values()))


if __name__ == "__main__":
    unittest.main()