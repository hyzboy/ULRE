# -*- coding: utf-8 -*-
"""gpu_capture_acceptance 报告层的离线单元测试（不启动引擎、不碰 GPU）。

覆盖三件事：
1. 报告 schema/摘要计数是稳定的机器可读口径（ulre.gpu_capture_acceptance.v1）。
2. record_unknowns() 只能产出 UNKNOWN——「未覆盖」永远不许伪装成 PASS。
3. 负例矩阵的标签唯一，且期望错误串全部落在实测词汇表内（防止断言不存在的错误）。
"""

import inspect
import re
import unittest

import gpu_capture_acceptance as gca


class _RecordingReport:
    """只记录 add/note 调用，避免真实写盘。"""

    def __init__(self):
        self.entries = []
        self.notes = []

    def add(self, name, status, detail="", **extra):
        self.entries.append((name, status, detail))
        return {"name": name, "status": status}

    def note(self, text):
        self.notes.append(text)


class ReportSchemaTests(unittest.TestCase):
    def setUp(self):
        import tempfile
        self._tmp = tempfile.TemporaryDirectory()
        self.report = gca.Report(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def test_json_has_stable_schema_and_counts(self):
        self.report.add("alpha", gca.PASS, "ok")
        self.report.add("beta", gca.FAIL, "bad")
        self.report.add("gamma", gca.UNKNOWN, "not covered")
        payload = self.report.to_json()
        self.assertEqual("ulre.gpu_capture_acceptance.v1", payload["schema"])
        self.assertEqual({"PASS": 1, "FAIL": 1, "LIMITED": 0, "UNKNOWN": 1}, payload["summary"])
        self.assertEqual(["alpha", "beta", "gamma"], [e["name"] for e in payload["scenarios"]])
        for key in ("elapsed_seconds", "environment", "findings"):
            self.assertIn(key, payload)

    def test_detail_and_note_are_bounded(self):
        self.report.add("long", gca.PASS, "x" * 5000)
        self.report.note("y" * 5000)
        payload = self.report.to_json()
        self.assertEqual(800, len(payload["scenarios"][0]["detail"]))
        self.assertEqual(500, len(payload["findings"][0]))

    def test_counts_tolerates_unexpected_status(self):
        self.report.add("weird", "LIMITED")
        self.assertEqual(1, self.report.counts()["LIMITED"])


class UnknownCoverageTests(unittest.TestCase):
    def test_record_unknowns_only_emits_unknown(self):
        report = _RecordingReport()
        gca.record_unknowns(report)
        self.assertTrue(report.entries)
        for name, status, detail in report.entries:
            self.assertEqual(gca.UNKNOWN, status, f"{name} 不得记为 {status}")
            self.assertTrue(detail.strip())
        names = [name for name, _, _ in report.entries]
        self.assertEqual(len(names), len(set(names)))
        for expected in ("manual_sync_mode_matrix", "scene_pipeline_test_mrt",
                         "color1_and_more_than_two_members", "resize_recreate",
                         "external_ulre_render_provider"):
            self.assertIn(expected, names)


class NegativeMatrixTests(unittest.TestCase):
    def test_labels_unique_and_errors_documented(self):
        cases = gca.negative_cases(13)
        labels = [label for label, _, _ in cases]
        self.assertEqual(len(labels), len(set(labels)))
        for label, params, expected in cases:
            self.assertIn(expected, gca.BRIDGE_ERROR_VOCABULARY, label)
            self.assertIn("target_id", params, label)
        # 「缺失选择器」与「非法选择器」共用同一错误串，这是实测口径
        by_label = {label: expected for label, _, expected in cases}
        self.assertEqual(by_label["missing_selector"], by_label["unsupported_single_selector"])

    def test_error_literals_in_harness_are_documented(self):
        source = inspect.getsource(gca)
        used = set(re.findall(r'get\("error"\)\s*==\s*"([a-z0-9_]+)"', source))
        used |= {expected for _, _, expected in gca.negative_cases(1)}
        self.assertTrue(used)
        self.assertEqual(set(), used - gca.BRIDGE_ERROR_VOCABULARY)


if __name__ == "__main__":
    unittest.main()
