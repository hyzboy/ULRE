#!/usr/bin/env python3
"""P2 基准 partial 过滤与完整样本配额单测（不依赖实机）。"""
from __future__ import annotations

import unittest

import bench


def sample(total, partial=0, dropped=0, frag=100):
    return {"valid": True, "complete": partial == 0 and dropped == 0,
            "partial": partial, "dropped": dropped, "total_gpu_ms": total,
            "pass_count": 1,
            "passes": {"Main": {"gpu_ms": total, "fragments": frag,
                                "compute": 0, "task": 0, "mesh": 0}}}


class HeaderParse(unittest.TestCase):
    def test_partial_dropped_fields(self):
        line = ("[HZB_BENCH] mode=single frames=60 sample=8 total_gpu_ms=1.5000 "
                "passes=3 partial=0 dropped=0")
        m = bench.HEADER_RE.match(line)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group("partial")), 0)
        self.assertEqual(int(m.group("dropped")), 0)

    def test_partial_line_still_matches(self):
        line = ("[HZB_BENCH] mode=single frames=60 sample=8 total_gpu_ms=1.5000 "
                "passes=3 partial=2 dropped=5")
        m = bench.HEADER_RE.match(line)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group("partial")), 2)
        self.assertEqual(int(m.group("dropped")), 5)


class CompleteFilter(unittest.TestCase):
    def setUp(self):
        self._orig = bench.run_mode

    def tearDown(self):
        bench.run_mode = self._orig

    def test_insufficient_complete_samples(self):
        # 3 轮里只有 1 个完整样本（其余 partial）→ 不足配额 → UNKNOWN。
        seq = [sample(1.0), sample(1.1, partial=1), sample(1.2, dropped=3)]
        bench.run_mode = lambda mode, frames: seq.pop(0)
        out = bench.collect_mode("single", 60, rounds=3, min_complete=3)
        self.assertFalse(out["valid"])
        self.assertEqual(out["error"], "insufficient_complete_samples")
        self.assertEqual(out["complete_samples"], 1)

    def test_complete_samples_aggregated(self):
        seq = [sample(1.0, frag=100), sample(2.0, frag=200), sample(3.0, frag=300)]
        bench.run_mode = lambda mode, frames: seq.pop(0)
        out = bench.collect_mode("single", 60, rounds=3, min_complete=3)
        self.assertTrue(out["valid"])
        self.assertEqual(out["complete_samples"], 3)
        self.assertAlmostEqual(out["total_gpu_ms"], 2.0)
        self.assertAlmostEqual(out["passes"]["Main"]["fragments"], 200.0)

    def test_partial_samples_excluded_from_mean(self):
        # partial 样本不得进入均值：完整样本 1.0/3.0，partial 9.9 被剔除。
        seq = [sample(1.0), sample(9.9, partial=1), sample(3.0)]
        bench.run_mode = lambda mode, frames: seq.pop(0)
        out = bench.collect_mode("single", 60, rounds=3, min_complete=2)
        self.assertTrue(out["valid"])
        self.assertAlmostEqual(out["total_gpu_ms"], 2.0)


class Gate(unittest.TestCase):
    def test_unknown_when_mode_incomplete(self):
        runs = {"off": sample(1.0), "single": sample(2.0),
                "two_phase": {"valid": False, "error": "insufficient_complete_samples",
                              "passes": {}}}
        m = bench.evaluate(runs)
        self.assertFalse(m["evidence_complete"])

    def test_pass_when_gain_and_fragment_drop(self):
        runs = {"off": sample(3.0, frag=300), "single": sample(2.0, frag=200),
                "two_phase": sample(1.0, frag=100)}
        m = bench.evaluate(runs)
        self.assertTrue(m["evidence_complete"])
        self.assertTrue(m["performance_gain_valid"])
        self.assertGreater(m["fragment_drop_ratio"], 0)


if __name__ == "__main__":
    unittest.main()