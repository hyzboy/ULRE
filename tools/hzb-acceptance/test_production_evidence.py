#!/usr/bin/env python3
"""P3 证据生成器门禁单测（W7）：全绿才开门，任一 UNKNOWN/FAIL ⇒ 五项全 false。"""
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import update_production_evidence as upe


def _d4(gate="PASS", match=True):
    return {"gate": gate, "timings": [
        {"compare": {"match": match, "mismatch_count": 0 if match else 3}}]}


def _d7(status="PASS", reason=None):
    return {"gate": status, "results": [
        {"scenario": s, "status": status, "reason": reason}
        for s in ("E1", "E2", "E3", "E4", "E5")]}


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


if __name__ == "__main__":
    unittest.main()