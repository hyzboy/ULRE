"""六条资源读侧工具的实机端到端验证（rh10-tool-e2e）。

离线契约（test_tool_engine_contract.py）证明的是「文档 / 引擎源码 / 读侧校验器」
三方字段清单一致；本模块证明的是「活引擎真的按这份契约回话」：真实命名管道、
真实 GPU、真实落盘基线文件。两者缺一不可——源码一致不等于运行时一致。

门控：ULRE_RESOURCE_E2E_EXE + ULRE_RESOURCE_E2E_ARTIFACT_DIR，由
scripts/ci/run-resource-e2e.ps1 设置。缺省整类 skip（与 test_debug_coverage 同口径）；
包装脚本对 skip 做 fail-closed，skip 不得充当通过证据。

断言口径（重要）：fixture 持续渲染，**跨两次调用的计数会漂移**。因此
  · 数值一致性只在同一份文档内部断言（JSON 行 ↔ 同文档 canonical 文本）；
  · 跨调用只比结构：schema 名/版本/hash、字段清单、行键集合、kind 名集合。
把两次调用要求逐字节相等会造出必然失败的假门禁。

两条实机现状（本模块如实反映，不掩盖）：
  · 来源账本没有生产登记方，`get_resource_sources` 的 rows/kinds 为空集，
    因此只断言内部自洽，不断言非空；
  · fixture 收到 WM_CLOSE 后在 GraphicsContext::Close 完成之后的销毁尾段
    以 0xC0000005 退出（既有缺陷，归 rh11-multiworld-close）。退出码只记录
    进 resource-e2e-fixture.json，不作为本模块的门禁条件。
"""

import ctypes
from ctypes import wintypes
import json
import os
import re
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import mcp_server
import render_regression
import resource_telemetry as rt

# 工具名 → 引擎 method（权威表见 doc/resource-handle-tool-contract.md §2）。
# save_resource_baseline 会写盘面，不参与「别名等价」比对，单独走落盘复核。
METHOD_BY_TOOL = {
    "get_resource_metrics": "resource.get_metrics",
    "get_resource_profile": "resource.get_profile",
    "get_resource_snapshot": "resource.get_snapshot",
    "get_resource_sources": "resource.get_sources",
    "audit_resource_dangling": "resource.audit_dangling",
    "save_resource_baseline": "resource.save_baseline",
}

# canonical 行键 → JSON 行字段（顺序即 ResourceTelemetryBaseline.h 的冻结顺序）。
SNAPSHOT_ROW_TO_JSON = (
    ("kind", "kind"), ("live", "live"), ("peak", "peak"), ("cap", "capacity"),
    ("acq", "total_acquired"), ("rel", "total_released"),
    ("stale", "stale_resolve"), ("wrap", "generation_wrap"),
    ("rej", "rejected"), ("bytes", "estimated_bytes"),
    ("borrowed", "borrowed_slots"), ("ba", "borrow_acquired"), ("br", "borrow_released"),
    ("brj", "borrow_rejected"), ("brj_stale", "borrow_rejected_stale"),
    ("brj_closing", "borrow_rejected_closing"),
    ("blocked", "blocked_release"), ("deferred", "deferred_released"),
    ("pending", "pending_releases"), ("peek", "unleased_peek"),
    ("reserved", "reserved_slots"), ("reg_rej", "registration_rejected"),
)
SNAPSHOT_TOTAL_TO_JSON = (
    ("total_live", "total_live"), ("stale", "total_stale_resolve"),
    ("wrap", "total_generation_wrap"), ("pending", "total_pending_releases"),
    ("borrowed", "total_borrowed_slots"), ("pub_rej", "publisher_rejected"),
    ("refresh", "snapshot_refresh_count"), ("publishers", "snapshot_refreshable_publishers"),
    ("breach", "breach_close"),
)

_DEVICE_RE = re.compile(r"PhysicalDevice\[([^\]]+?)\s+v\d")
_READY_TIMEOUT_SECONDS = 120


def _structural_signature(document):
    """跨调用可比的结构性指纹：不含任何随帧变化的计数。"""
    signature = {
        "schema": document.get("schema"),
        "schema_version": document.get("schema_version"),
        "schema_hash": document.get("schema_hash"),
    }
    for key in rt.FIELD_LIST_KEYS:
        if key in document:
            signature[key] = document[key]
    for key in ("rows", "kinds", "suspects", "dangling_sites"):
        if isinstance(document.get(key), list):
            signature[key + "_keys"] = sorted(
                {tuple(sorted(row)) for row in document[key]})
            signature[key + "_kinds"] = sorted(
                {row["kind"] for row in document[key] if "kind" in row})
    return signature


@unittest.skipUnless(os.environ.get("ULRE_RESOURCE_E2E_EXE"),
                     "requires the live Vulkan diagnostics fixture")
class ResourceTelemetryLiveEngineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.exe = Path(os.environ["ULRE_RESOURCE_E2E_EXE"]).resolve(strict=True)
        cls.artifacts = Path(os.environ["ULRE_RESOURCE_E2E_ARTIFACT_DIR"]).resolve(strict=True)
        # 管道是全局单例：别的引擎占着它时，本类读到的就不是自己启动的进程。
        probe = mcp_server.call_engine("get_debug_view")
        if probe.get("error") != "ULRE bridge unavailable":
            raise RuntimeError("another engine already owns the debug pipe: %r" % (probe,))

        cls.work = Path(tempfile.mkdtemp(prefix="resource_e2e_", dir=str(cls.artifacts)))
        render_regression._prepare(cls.work)
        cls.log = cls.artifacts / "resource-e2e-fixture.log"

        env = dict(os.environ)
        for key in list(env):
            if key.upper().startswith("ULRE_"):
                del env[key]

        cls.fixture_info = {"exe": str(cls.exe), "workdir": str(cls.work)}
        with cls.log.open("wb") as sink:
            cls.process = subprocess.Popen([str(cls.exe)], cwd=str(cls.work), env=env,
                                           stdout=sink, stderr=subprocess.STDOUT)
            cls.fixture_info["pid"] = cls.process.pid
            started = time.monotonic()
            try:
                render_regression._wait_ready(cls.process, cls.log, "off",
                                              _READY_TIMEOUT_SECONDS)
            except BaseException:
                # setUpClass 抛错时 unittest 不会调 tearDownClass，进程必须在这里收掉。
                cls.process.terminate()
                cls.process.wait(timeout=10)
                raise
            cls.fixture_info["warmup_seconds"] = round(time.monotonic() - started, 1)

    @classmethod
    def tearDownClass(cls):
        info = cls.fixture_info
        try:
            windows = cls._post_close(cls.process)
            info["windows_closed"] = len(windows)
            # 退出码只记录不门禁：关闭尾段的 0xC0000005 是既有缺陷（rh11-multiworld-close）。
            try:
                info["exit_code"] = cls.process.wait(timeout=30)
            except subprocess.TimeoutExpired:
                cls.process.terminate()
                info["exit_code"] = cls.process.wait(timeout=10)
                info["terminated"] = True
        except Exception as exc:                      # 清理失败也要留下记录
            info["close_error"] = repr(exc)
        text = cls.log.read_text(encoding="utf-8", errors="replace")
        match = _DEVICE_RE.search(text)
        info["device"] = match.group(1).strip() if match else ""
        info["log"] = str(cls.log)
        (cls.artifacts / "resource-e2e-fixture.json").write_text(
            json.dumps(info, ensure_ascii=False, indent=1), encoding="utf-8")

    @staticmethod
    def _post_close(process):
        user32 = ctypes.windll.user32
        callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        user32.EnumWindows.argtypes = (callback, wintypes.LPARAM)
        user32.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
        user32.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT,
                                        wintypes.WPARAM, wintypes.LPARAM)
        windows = []

        @callback
        def collect(window, _):
            pid = wintypes.DWORD()
            user32.GetWindowThreadProcessId(window, ctypes.byref(pid))
            if pid.value == process.pid:
                windows.append(window)
            return True

        user32.EnumWindows(collect, 0)
        for window in windows:
            user32.PostMessageW(window, 0x0010, 0, 0)
        return windows

    def _read(self, tool):
        document = rt.read_resource(tool, {}, mcp_server.call_engine)
        self.assertTrue(document.get("valid"), (tool, document))
        return document

    def test_six_tools_answer_with_contract_documents(self):
        for tool in rt.RESOURCE_READ_TOOLS:
            with self.subTest(tool=tool):
                document = self._read(tool)
                self.assertEqual(document["schema"], rt.CONTRACTS[tool]["schema"])
                self.assertEqual(document["schema_version"], rt.SCHEMA_VERSION)
                self.assertIsInstance(document["schema_hash"], int)

        metrics = self._read("get_resource_metrics")
        self.assertTrue(metrics["rows"], "活引擎至少要登记一个资源大类")
        self.assertGreater(metrics["total_live"], 0)
        self.assertEqual(metrics["total_live"], sum(row["live"] for row in metrics["rows"]))
        self.assertTrue(metrics["healthy"])

        profile = self._read("get_resource_profile")
        self.assertEqual(profile["kind_count"], len(profile["kinds"]))

        sources = self._read("get_resource_sources")
        # 来源账本目前没有生产登记方（RegisterSource 只出现在 src/ecs/tests 里），
        # 活引擎上 rows/kinds 为空是真实状态，不能断言非空；这里只验内部自洽。
        self.assertEqual(sources["total_sources"],
                         sum(kind["sources"] for kind in sources["kinds"]))
        self.assertEqual(sources["total_live"], sum(row["live"] for row in sources["rows"]))
        self.assertTrue(sources["healthy"], sources)

        audit = self._read("audit_resource_dangling")
        self.assertIsInstance(audit["healthy"], bool)
        self.assertTrue(audit["scope"])
        self.assertTrue(audit["limitation"])

    def test_tool_name_and_engine_method_agree_structurally(self):
        for tool, method in METHOD_BY_TOOL.items():
            if tool == "save_resource_baseline":
                continue                              # 写盘面，单独复核
            with self.subTest(tool=tool):
                alias = self._read(tool)
                canonical = mcp_server.call_engine(method)
                self.assertTrue(canonical.get("valid"), (method, canonical))
                self.assertEqual(_structural_signature(alias),
                                 _structural_signature(canonical))

    def test_extra_arguments_rejected_before_touching_engine(self):
        def forbidden(tool):
            self.fail("read_resource must not call the engine when arguments are present")

        for tool in rt.RESOURCE_READ_TOOLS:
            with self.subTest(tool=tool):
                rejected = rt.read_resource(tool, {"limit": 1}, forbidden)
                self.assertFalse(rejected["valid"])
                self.assertEqual(rejected["error"], "unexpected_arguments")

    def test_snapshot_canonical_matches_its_own_rows(self):
        snapshot = self._read("get_resource_snapshot")
        # snapshot 的 canonical 是**无段头的单段文本**（引擎
        # BuildResourceSnapshotCanonicalText：首行总数 + 按 kind 数值升序的行），
        # 三段齐全的 parse_canonical 只适用于 baseline 落盘文本，这里复用它的
        # 冻结键序与字段解析器逐行解出本段。
        lines = rt.split_lines(snapshot["canonical"])
        self.assertTrue(lines, "canonical 不能为空")
        totals, problem = rt._parse_line(rt.SNAPSHOT_SECTION, lines[0],
                                         rt.SNAPSHOT_TOTAL_KEYS, "totals")
        self.assertIsNone(problem, problem)
        text_rows = []
        for line in lines[1:]:
            row, problem = rt._parse_line(rt.SNAPSHOT_SECTION, line,
                                          rt.SNAPSHOT_ROW_KEYS, "row")
            self.assertIsNone(problem, (line, problem))
            text_rows.append(row)

        for text_key, json_key in SNAPSHOT_TOTAL_TO_JSON:
            self.assertEqual(totals[text_key], snapshot[json_key], text_key)
        self.assertEqual(len(text_rows), len(snapshot["rows"]))
        # 行序规则：canonical 按 kind 数值升序，JSON 按发布者注册顺序，
        # 因此只能比「行的集合」，不能按下标对齐；kind 在文本里是枚举值、
        # 在 JSON 里是文本名，也不可直接比。
        kinds = [row["kind"] for row in text_rows]
        self.assertEqual(kinds, sorted(kinds))
        self.assertEqual(len(set(kinds)), len(kinds))

        text_keys = [key for key, _ in SNAPSHOT_ROW_TO_JSON if key != "kind"]
        json_keys = [key for _, key in SNAPSHOT_ROW_TO_JSON if key != "kind"]
        self.assertEqual(sorted(tuple(row[key] for key in text_keys) for row in text_rows),
                         sorted(tuple(row[key] for key in json_keys)
                                for row in snapshot["rows"]))

    def test_baseline_file_roundtrip_and_structural_stability(self):
        first = self._read("save_resource_baseline")
        self.assertFalse(first["error"], first)
        self.assertTrue(first["path"])
        first_path = Path(first["path"])
        if not first_path.is_absolute():
            first_path = self.work / first_path
        self.assertTrue(first_path.is_file(), first_path)

        loaded = rt.load_baseline(str(first_path))
        self.assertTrue(loaded.get("valid"), loaded)
        self.assertEqual(loaded["bytes"], first["bytes"])
        self.assertEqual(loaded["line_count"], first["line_count"])
        self.assertEqual(loaded["text"], first["canonical"])

        time.sleep(0.2)                               # 让两次落盘之间真的过去若干帧
        second = self._read("save_resource_baseline")
        second_path = Path(second["path"])
        if not second_path.is_absolute():
            second_path = self.work / second_path
        self.assertTrue(second_path.is_file(), second_path)
        self.assertNotEqual(first["path"], second["path"])

        diff = rt.compare_resource_baseline(str(first_path), str(second_path))
        self.assertTrue(diff.get("valid"), diff)
        # 计数会随帧漂移，但段结构、行数与 kind 序列必须稳定。
        left = rt.parse_canonical(loaded["text"])
        right = rt.parse_canonical(rt.load_baseline(str(second_path))["text"])
        self.assertTrue(left["valid"] and right["valid"])
        self.assertEqual(tuple(left["sections"]), tuple(right["sections"]))
        self.assertEqual(diff["expected_lines"], diff["actual_lines"])
        for name in rt.CANONICAL_SECTIONS:
            self.assertEqual([row["kind"] for row in left["sections"][name]["rows"]],
                             [row["kind"] for row in right["sections"][name]["rows"]])
        if not diff["same"]:
            self.assertNotIn(diff["expected"], rt.CANONICAL_SECTIONS)
            self.assertNotIn(diff["actual"], rt.CANONICAL_SECTIONS)

    def test_dangling_audit_reports_clean_fixture(self):
        audit = self._read("audit_resource_dangling")
        self.assertTrue(audit["healthy"], audit)
        self.assertFalse(audit["reference_truncated"])
        self.assertEqual(audit["dangling_sites"], [])
        self.assertEqual(audit["reference_dangling"], 0)
        # healthy 只看第 1 层（身份痕迹）：suspects 里允许出现借用/推迟释放这类
        # 正常中间态，但绝不能有 stale_resolve / generation_wrap 非零的行。
        for suspect in audit["suspects"]:
            self.assertEqual(suspect["stale_resolve"], 0, suspect)
            self.assertEqual(suspect["generation_wrap"], 0, suspect)


if __name__ == "__main__":
    unittest.main()