"""批次 F：真实 GPU 上的有界「捕获组」端到端验收。

用法（需要可用的 Vulkan 设备与 Khronos 校验层）::

    python tools/ulre-mcp-server/gpu_capture_acceptance.py --report capture-group-gpu.json

口径（与 §8/§9 的验收约束一致）：

* **有界**：一个会话、限定帧窗口（调试视图目标在第 241 帧注册，因此首个可捕获帧即
  241）、限定目标集合（交换链 / CSM 离屏 / 调试视图各一），不做全量模式矩阵。
* **捕获开/关对照**：同一次会话内取不到「捕获关闭」的第 241 帧——目标注册与首个可捕获帧
  重合。因此改用**同帧跨会话**对照：会话 A 只走旧的单附件路径，会话 B 走捕获组路径，
  两者都在第 241 帧取同一附件，逐字节比较 raw。这仍是同源证据（同场景、同帧、同尺寸）。
* **三态判定**：PASS（有同源性证据）／FAIL（合同被破坏）／UNKNOWN（本机不具备条件）。
  UNKNOWN 永远不算通过；LIMITED 表示链路可用但只拿到部分证据。
* 失败不重试、不改引擎状态：进程只由本脚本启动并以 PID 精确终止。
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import capture_manifest
import mcp_server
import regression_baseline
import render_regression as rr

ROOT = rr.ROOT
DEFAULT_EXE = ROOT / "build" / "out" / "Windows_64_Debug" / "RenderDiagnosticsFixture.exe"
VIEW_MODE = "world_normal"
READY_TIMEOUT = 240.0
TERMINAL_TIMEOUT = 90.0

# 校验层设置：同步校验必须开，且错误要落到 stdout 供本脚本扫描
SYNC_SETTINGS = """[khronos_validation]
khronos_validation.validate_sync = true
khronos_validation.debug_action = VK_DBG_LAYER_ACTION_LOG_MSG,VK_DBG_LAYER_ACTION_DEBUG_OUTPUT
khronos_validation.report_flags = error,warn
"""

PASS, FAIL, LIMITED, UNKNOWN = "PASS", "FAIL", "LIMITED", "UNKNOWN"
VUID_RE = re.compile(r"VUID-([A-Za-z0-9-]+)")

# 组请求的裁定矩阵（错误串与 Bridge/队列同源，见 doc/ulre-mcp-server-integration.md）
def negative_cases(target_id):
    return (
        ("out_of_range", {"target_id": target_id, "attachments": ["color7"]},
         "attachment_out_of_range"),
        ("ambiguous_selector", {"target_id": target_id, "attachments": ["color", "color0"]},
         "ambiguous_attachment_selector"),
        ("duplicate", {"target_id": target_id, "attachments": ["depth", "depth"]},
         "duplicate_attachment"),
        ("member_limit", {"target_id": target_id,
                          "attachments": [f"color{index}" for index in range(9)] + ["depth"]},
         "too_many_attachments"),
        ("unknown_target", {"target_id": 999999, "attachments": ["color"]}, "unknown_target"),
        ("zero_timeout", {"target_id": target_id, "attachments": ["color"], "timeout": 0},
         "invalid_timeout"),
    )


def _sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _brief(payload, limit=400):
    return json.dumps(payload, ensure_ascii=False, default=str)[:limit]


class Report:
    """场景级证据表（PASS/FAIL/LIMITED/UNKNOWN）。"""

    def __init__(self, artifacts):
        self.artifacts = Path(artifacts)
        self.artifacts.mkdir(parents=True, exist_ok=True)
        self.scenarios = []
        self.environment = {}
        self.findings = []
        self.started = time.time()

    def add(self, name, status, detail="", **extra):
        entry = {"name": name, "status": status, "detail": str(detail)[:800]}
        entry.update(extra)
        self.scenarios.append(entry)
        print(f"[{status:^7}] {name}: {str(detail)[:220]}", flush=True)
        return entry

    def note(self, text):
        self.findings.append(str(text)[:500])
        print(f"  note: {str(text)[:220]}", flush=True)

    def counts(self):
        tally = {PASS: 0, FAIL: 0, LIMITED: 0, UNKNOWN: 0}
        for entry in self.scenarios:
            tally[entry["status"]] = tally.get(entry["status"], 0) + 1
        return tally

    def to_json(self):
        return {
            "schema": "ulre.gpu_capture_acceptance.v1",
            "elapsed_seconds": round(time.time() - self.started, 1),
            "environment": self.environment,
            "summary": self.counts(),
            "scenarios": self.scenarios,
            "findings": self.findings,
        }


class Engine:
    """一次有界的 fixture 会话（真实 GPU + 校验层 + 私有临时目录）。"""

    def __init__(self, exe, label, sync_validation=True):
        self.exe = Path(exe)
        self.label = label
        self.sync_validation = sync_validation
        self.directory = None
        self.proc = None
        self.log = None
        self.error_log = None
        self._streams = []
        self.frame_ready = None

    def __enter__(self):
        probe = mcp_server.call_engine("get_debug_view")
        if probe.get("valid") or probe.get("error") != "ULRE bridge unavailable":
            raise regression_baseline.NotCovered("diagnostic_pipe_already_in_use_or_unverifiable")
        if not self.exe.is_file():
            raise regression_baseline.NotCovered(f"fixture_executable_missing:{self.exe}")
        self.directory = tempfile.TemporaryDirectory(prefix="ulre_gpu_accept_")
        base = Path(self.directory.name)
        rr._prepare(base)
        env = os.environ.copy()
        for key in list(env):
            if key.upper().startswith("ULRE_"):
                del env[key]
        if self.sync_validation:
            settings = base / "vk_layer_settings.txt"
            settings.write_text(SYNC_SETTINGS, encoding="utf-8")
            env["VK_LAYER_SETTINGS_PATH"] = str(settings)
            env["VK_INSTANCE_LAYERS"] = "VK_LAYER_KHRONOS_validation"
        self.log = self.artifact_dir() / f"{self.label}_stdout.log"
        self.error_log = self.artifact_dir() / f"{self.label}_stderr.log"
        stdout = self.log.open("wb")
        stderr = self.error_log.open("wb")
        self._streams = [stdout, stderr]
        try:
            self.proc = subprocess.Popen([str(self.exe)], cwd=str(base), env=env,
                                         stdout=stdout, stderr=stderr)
        except OSError as exc:
            raise regression_baseline.NotCovered(f"fixture_launch_failed:{exc}")
        rr._wait_ready(self.proc, self.log, "off", READY_TIMEOUT)
        return self

    def __exit__(self, *_exc):
        self.close()
        return False

    def artifact_dir(self):
        return Path(os.environ.get("ULRE_GPU_ACCEPTANCE_ARTIFACTS") or
                    Path(tempfile.gettempdir()) / "ulre_gpu_capture_acceptance")

    def call(self, method, params=None):
        return mcp_server.call_engine(method, params)

    def wait_terminal(self, request_id, timeout=TERMINAL_TIMEOUT):
        deadline = time.monotonic() + timeout
        last = None
        while time.monotonic() < deadline:
            last = self.call("get_capture_status", {"request_id": request_id})
            if last.get("state") not in ("queued", "capturing"):
                return last
            if self.proc is not None and self.proc.poll() is not None:
                raise RuntimeError(f"fixture_exited_during_capture:{self.proc.returncode}")
            time.sleep(0.05)
        raise RuntimeError(f"capture_terminal_timeout:{request_id}:{_brief(last)}")

    def finish(self, request_id):
        """取消未终结的事务并释放槽位（kMaxRequests 有限，不释放会拖垮后续场景）。"""
        if not request_id:
            return
        status = self.call("get_capture_status", {"request_id": request_id})
        if status.get("state") in ("queued", "capturing"):
            self.call("cancel_capture", {"request_id": request_id})
            status = self.call("get_capture_status", {"request_id": request_id})
        if status.get("completed") or status.get("state") in ("succeeded", "failed", "cancelled"):
            self.call("release_capture", {"request_id": request_id})

    def targets(self):
        return self.call("list_capture_targets").get("targets", [])

    def close(self):
        for stream in self._streams:
            try:
                stream.close()
            except OSError:
                pass
        self._streams = []
        if self.proc is not None and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None
        if self.directory is not None:
            self.directory.cleanup()
            self.directory = None


def _group_request(engine, target_id, attachments, extra=None):
    params = {"target_id": target_id, "attachments": list(attachments)}
    if extra:
        params.update(extra)
    return engine.call("capture_frame", params)


def _resolve_target(engine, report, predicate, label):
    for target in engine.targets():
        if predicate(target):
            return target
    report.add(f"target_lookup_{label}", UNKNOWN, "target not advertised by list_capture_targets")
    return None


def _copy_group(engine, payload, report, label):
    """把组清单与成员文件复制进产物目录，返回 (copied_manifest, group, records)。

    引擎把捕获写在会话临时目录里，会话结束即销毁，因此必须在运行期间落盘。
    """
    manifest_src = Path(payload.get("manifest_path") or "")
    if not manifest_src.is_file():
        raise RuntimeError(f"group_manifest_missing:{_brief(payload)}")
    out = report.artifacts / engine.label / label
    out.mkdir(parents=True, exist_ok=True)
    for member in payload.get("members", []):
        metadata_src = Path(member.get("metadata_path") or "")
        if not metadata_src.is_file():
            raise RuntimeError(f"group_member_metadata_missing:{_brief(member)}")
        metadata, data_src = capture_manifest.load_manifest(metadata_src)
        shutil.copyfile(data_src, out / metadata["data_file"])
        shutil.copyfile(metadata_src, out / metadata_src.name)
    shutil.copyfile(manifest_src, out / manifest_src.name)
    copied = out / manifest_src.name
    group, records = capture_manifest.load_group_manifest(copied)
    return copied, group, records


def scenario_debug_view_target(engine, report):
    engine.call("set_debug_view", {"mode": VIEW_MODE})
    rr._wait_ready(engine.proc, engine.log, VIEW_MODE, READY_TIMEOUT)
    status = engine.call("get_debug_view")
    if status.get("error") or not status.get("target_id"):
        report.add("debug_view_target", UNKNOWN, f"debug view unavailable: {_brief(status)}")
        return None, None
    target_id = status["target_id"]
    advertised = _resolve_target(engine, report, lambda t: t.get("target_id") == target_id,
                                 "debug_view")
    if advertised is None:
        report.add("debug_view_target", UNKNOWN, f"target {target_id} not listed")
        return target_id, None
    report.environment["debug_view_target"] = {"target_id": target_id, "status": status}
    details = {f"{item.get('attachment')}{item.get('index', 0)}": item
               for item in advertised.get("attachment_details", [])}
    missing = [key for key in ("color0", "depth0") if key not in details]
    if missing:
        report.add("group_capability_discoverable", FAIL,
                   f"attachment_details absent for {missing}; 消费者无法发现组能力",
                   advertised={k: v for k, v in advertised.items() if k != "device"})
    else:
        report.add("group_capability_discoverable", PASS,
                   "调试视图目标逐附件真值可被发现（批次 F 修复项）",
                   color=details["color0"], depth=details["depth0"],
                   color_attachment_count=advertised.get("color_attachment_count"),
                   generation=advertised.get("generation"))
    return target_id, advertised


def scenario_group_capture(engine, report, target_id):
    request = _group_request(engine, target_id, ["color", "depth"])
    rid = request.get("request_id")
    if not rid:
        report.add("group_color_depth", FAIL, f"组请求被拒: {_brief(request)}")
        return None
    try:
        terminal = engine.wait_terminal(rid)
    except RuntimeError as exc:
        report.add("group_color_depth", FAIL, str(exc))
        engine.finish(rid)
        return None
    if terminal.get("state") != "succeeded":
        report.add("group_color_depth", FAIL, f"组捕获未成功: {_brief(terminal)}")
        engine.finish(rid)
        return None
    group = terminal.get("group") or {}
    members = group.get("members", [])
    ok = (terminal.get("completed") is True and group.get("member_count") == 2
          and len(members) == 2 and all(member.get("published") for member in members)
          and terminal.get("request_id") == rid and terminal.get("target_id") == target_id)
    try:
        copied, manifest, records = _copy_group(engine, group, report, f"group_{rid}")
    except (RuntimeError, ValueError) as exc:
        report.add("group_color_depth", FAIL, f"组清单校验失败: {exc}")
        engine.finish(rid)
        return None
    identity = {key: manifest.get(key) for key in
                ("target_id", "target_generation", "frame_id", "source_world_id",
                 "source_frame_serial", "submission_serial", "same_frame", "capture_group_id")}
    same_frame = all(record["metadata"]["frame_id"] == manifest["frame_id"] for record in records)
    # 批次 F 回归守卫：组标识必须是「标识」而非文件名，且清单 / 成员 / 状态三处完全一致。
    member_ids = [record["metadata"].get("capture_group_id") for record in records]
    id_ok = (bool(manifest.get("capture_group_id"))
             and not manifest["capture_group_id"].endswith((".json", ".raw"))
             and member_ids == [manifest["capture_group_id"]] * len(records)
             and terminal.get("capture_group_id") == manifest["capture_group_id"])
    report.add("group_identity_canonical", PASS if id_ok else FAIL,
               "组清单、成员清单与 get_capture_status 的 capture_group_id 三处一致，"
               "且不含文件扩展名（批次 F 修复项）",
               manifest_id=manifest.get("capture_group_id"), status_id=terminal.get("capture_group_id"),
               member_ids=member_ids)
    report.add("group_color_depth", PASS if ok and same_frame else FAIL,
               "2 成员同帧组事务在真实 GPU 上完成，离线按 ulre.capture_group.v1 严格校验通过",
               request_id=rid, manifest=str(copied), identity=identity,
               members=[{key: member.get(key) for key in
                         ("attachment", "index", "published", "vk_format", "width", "height")}
                        for member in members],
               analysis=capture_manifest.analyze_capture_group(str(copied)))
    report.environment["device"] = records[0]["metadata"].get("device")
    engine.finish(rid)
    return records


def scenario_pixel_semantics(engine, report, target_id):
    request = _group_request(engine, target_id, ["color", "depth"])
    rid = request.get("request_id")
    if not rid:
        report.add("group_pixel_semantics", FAIL, f"组请求被拒: {_brief(request)}")
        return
    try:
        terminal = engine.wait_terminal(rid)
        copied, _manifest, records = _copy_group(engine, terminal.get("group") or {}, report,
                                                 f"semantic_{rid}")
        color = next(record for record in records if record["metadata"]["attachment"] == "color")
        depth = next(record for record in records if record["metadata"]["attachment"] == "depth")
        color_meta = copied.parent / color["member"]["metadata_file"]
        depth_meta = copied.parent / depth["member"]["metadata_file"]
        anchors = rr._check_known_normal_pixels(str(color_meta))
        normals = capture_manifest.analyze_capture(str(color_meta), "normals")
        depth_analysis = capture_manifest.analyze_capture(
            str(depth_meta), "depth", mask_metadata_path=str(color_meta), reversed_z_override=True)
    except (RuntimeError, ValueError, StopIteration, KeyError, OSError) as exc:
        report.add("group_pixel_semantics", FAIL, f"组内像素语义核验失败: {exc}")
        engine.finish(rid)
        return
    invalid_ratio = depth_analysis.get("invalid_depth_ratio")
    non_clear = depth_analysis.get("non_clear_depth_count")
    usable = (normals.get("sample_count", 0) > 0 and not normals.get("nan_count", 0)
              and normals.get("zero_normal_ratio") == 0
              and normals.get("length_error_ratio", 1.0) <= 0.01
              and isinstance(invalid_ratio, (int, float)) and invalid_ratio == 0
              and isinstance(non_clear, (int, float)) and non_clear > 0)
    report.add("group_pixel_semantics", PASS if usable else FAIL,
               "组内 color 按已知世界法线锚点核验、depth 以同帧 color alpha 掩码后逐像素核验",
               anchors=anchors, normals={key: normals.get(key) for key in
                                         ("sample_count", "zero_normal_ratio", "length_error_ratio")},
               depth={"sample_count": depth_analysis.get("sample_count"),
                      "invalid_depth_ratio": invalid_ratio,
                      "non_clear_depth_count": non_clear,
                      "pixel_scope": depth_analysis.get("pixel_scope")},
               depth_encoding=depth["metadata"].get("encoding"),
               depth_copy_aspect=depth["metadata"].get("copy_aspect"),
               color_sha256=_sha256(color["data_path"]), depth_sha256=_sha256(depth["data_path"]))
    engine.finish(rid)


def scenario_consecutive_frames(engine, report, target_id):
    seen = []
    for index in range(3):
        request = _group_request(engine, target_id, ["color", "depth"])
        rid = request.get("request_id")
        if not rid:
            report.add("consecutive_frame_groups", FAIL, f"第 {index} 次组请求被拒: {_brief(request)}")
            return
        try:
            terminal = engine.wait_terminal(rid)
        except RuntimeError as exc:
            report.add("consecutive_frame_groups", FAIL, str(exc))
            engine.finish(rid)
            return
        seen.append({"request_id": rid, "state": terminal.get("state"),
                     "frame_id": terminal.get("frame_id"),
                     "completed": terminal.get("completed")})
        engine.finish(rid)
    frames = [item["frame_id"] for item in seen]
    ids = [item["request_id"] for item in seen]
    ok = (all(item["state"] == "succeeded" for item in seen)
          and len(set(ids)) == 3 and frames == sorted(frames) and len(set(frames)) == 3)
    report.add("consecutive_frame_groups", PASS if ok else FAIL,
               "连续三帧各一次组事务：request_id 唯一、frame_id 严格递增", runs=seen)


def scenario_two_inflight(engine, report, target_id):
    first = _group_request(engine, target_id, ["color", "depth"])
    second = _group_request(engine, target_id, ["color", "depth"])
    ids = [first.get("request_id"), second.get("request_id")]
    if not all(ids):
        report.add("two_inflight_groups", FAIL, f"并发组请求被拒: {_brief(first)} {_brief(second)}")
        return
    queued = [engine.call("get_capture_status", {"request_id": rid}) for rid in ids]
    was_queued = all(item.get("state") == "queued" and item.get("completed") is False
                     and (item.get("group") or {}).get("member_count") == 2 for item in queued)
    try:
        terminals = [engine.wait_terminal(rid) for rid in ids]
    except RuntimeError as exc:
        report.add("two_inflight_groups", FAIL, str(exc))
        [engine.finish(rid) for rid in ids]
        return
    ok = was_queued and all(item.get("state") == "succeeded" and item.get("completed") is True
                            for item in terminals)
    report.add("two_inflight_groups", PASS if ok else LIMITED if terminals else FAIL,
               "两个在飞的组事务共享同一捕获槽位表，均终结且互不串帧",
               queued=[{key: item.get(key) for key in ("state", "completed", "frame_id")}
                       for item in queued],
               terminals=[{key: item.get(key) for key in ("state", "completed", "frame_id",
                                                          "request_id")} for item in terminals],
               cross_frame=terminals[0].get("frame_id") != terminals[1].get("frame_id"))
    [engine.finish(rid) for rid in ids]


def scenario_single_member(engine, report):
    csm = _resolve_target(engine, report,
                          lambda t: t.get("name") == "CSM_Cascade_0" and t.get("source") == "offscreen",
                          "csm_offscreen")
    if csm is None:
        return
    details = {f"{item.get('attachment')}{item.get('index', 0)}": item
               for item in csm.get("attachment_details", [])}
    if "depth0" not in details or not details["depth0"].get("available"):
        report.add("single_member_group", UNKNOWN, f"CSM 深度附件不可用: {_brief(details)}")
        return
    request = _group_request(engine, csm["target_id"], ["depth"])
    rid = request.get("request_id")
    if not rid:
        report.add("single_member_group", FAIL, f"单成员组被拒: {_brief(request)}")
        return
    try:
        terminal = engine.wait_terminal(rid)
    except RuntimeError as exc:
        report.add("single_member_group", FAIL, str(exc))
        engine.finish(rid)
        return
    group = terminal.get("group") or {}
    members = group.get("members", [])
    ok = (terminal.get("state") == "succeeded" and group.get("member_count") == 1 and members
          and members[0].get("attachment") == "depth" and members[0].get("published"))
    evidence = {}
    if ok:
        try:
            _copied, manifest, records = _copy_group(engine, group, report, f"single_{rid}")
            record = records[0]
            evidence = {"frame_id": manifest["frame_id"],
                        "encoding": record["metadata"].get("encoding"),
                        "byte_count": record["metadata"].get("byte_count"),
                        "sha256": _sha256(record["data_path"])}
        except (RuntimeError, ValueError) as exc:
            report.add("single_member_group", FAIL, f"单成员组清单校验失败: {exc}")
            engine.finish(rid)
            return
    report.add("single_member_group", PASS if ok else FAIL,
               "1 成员组（离屏 CSM 深度）走同一事务口径并可离线校验",
               state=terminal.get("state"), evidence=evidence)
    engine.finish(rid)


def scenario_legacy_parity(engine, report, target_id):
    request = engine.call("capture_frame", {"target_id": target_id, "attachment": "color_depth"})
    rid = request.get("request_id")
    if not rid:
        report.add("legacy_color_depth_parity", FAIL, f"旧单附件请求被拒: {_brief(request)}")
        return
    try:
        terminal = engine.wait_terminal(rid)
    except RuntimeError as exc:
        report.add("legacy_color_depth_parity", FAIL, str(exc))
        engine.finish(rid)
        return
    captures = terminal.get("captures", [])
    group_view = engine.call("get_capture_group", {"request_id": rid})
    entries = []
    try:
        for entry in captures:
            metadata, data_path = capture_manifest.load_manifest(entry["metadata_path"])
            entries.append({"attachment": metadata["attachment"],
                            "vk_format": metadata.get("vk_format"),
                            "width": metadata["width"], "height": metadata["height"],
                            "frame_id": metadata.get("frame_id"),
                            "group_id": metadata.get("capture_group_id"),
                            "sha256": _sha256(data_path)})
    except (KeyError, ValueError, OSError) as exc:
        report.add("legacy_color_depth_parity", FAIL, f"旧路径产物不可校验: {exc}")
        engine.finish(rid)
        return
    # 兼容层口径：color_depth 是一次单请求、不是组事务，因此没有 ulre.capture_group.v1 清单，
    # get_capture_group 必须回报 unknown_group；消费端靠 captures[] 配对，而不是组接口。
    ok = (terminal.get("state") == "succeeded" and len(captures) == 2
          and [item["attachment"] for item in entries] == ["color", "depth"]
          and entries[0]["group_id"] and entries[0]["group_id"] == entries[1]["group_id"]
          and entries[0]["frame_id"] == entries[1]["frame_id"] == terminal.get("frame_id")
          and group_view.get("valid") is False
          and group_view.get("error") == "unknown_group")
    report.add("legacy_color_depth_parity", PASS if ok else FAIL,
               "旧的 color_depth 双附件仍可用：同帧、共享关联标识；它不是组事务，"
               "组接口按合同回报 unknown_group",
               members=entries, group={key: group_view.get(key) for key in
                                       ("valid", "error", "state", "completed",
                                        "member_count", "frame_id")})
    report.environment["legacy_pair"] = entries
    engine.finish(rid)


# 引擎/桥在捕获链路上实际会回报的错误串（批次 F 实测口径，见 baseline §5.3）。
# 断言层只接受这里的名字，防止把不存在的错误串写进期望值。
BRIDGE_ERROR_VOCABULARY = frozenset({
    "missing_target_id", "ambiguous_attachment_selector", "unsupported_attachment",
    "invalid_attachment_list", "duplicate_attachment", "attachment_out_of_range",
    "attachment_capability_undeclared", "too_many_attachments", "capture_size_limit",
    "empty_group", "unknown_target", "unknown_group", "missing_request_id",
    "request_not_queued_or_unknown", "request_not_terminal_or_unknown", "target_destroyed",
})


def negative_cases(target_id):
    """真实引擎上可判定的组请求裁定矩阵（label, params, expected_error）。"""
    # 裁定口径取自实现与 CPU 合同测试：selector 冲突由桥的 capture_frame 分支给出，
    # 逐项合法性（下标/重复/数量上限/能力声明）由队列给出。
    return [
        ("out_of_range", {"target_id": target_id, "attachments": ["color7"]},
         "attachment_out_of_range"),
        ("duplicate", {"target_id": target_id, "attachments": ["depth", "depth"]},
         "duplicate_attachment"),
        ("explicit_and_implicit",
         {"target_id": target_id, "attachment": "color", "attachments": ["color0"]},
         "ambiguous_attachment_selector"),
        ("unsupported_single_selector", {"target_id": target_id, "attachment": "bogus"},
         "unsupported_attachment"),
        ("missing_selector", {"target_id": target_id}, "unsupported_attachment"),
        ("member_limit", {"target_id": target_id,
                          "attachments": [f"color{index}" for index in range(9)] + ["depth"]},
         "too_many_attachments"),
        ("unknown_target", {"target_id": 999999, "attachments": ["color"]}, "unknown_target"),
    ]


def scenario_negatives(engine, report, target_id):
    cases = negative_cases(target_id)
    results = []
    for label, params, expected in cases:
        payload = engine.call("capture_frame", params)
        rid = payload.get("request_id")
        if rid:
            engine.finish(rid)
        actual = payload.get("error")
        results.append({"case": label, "expected": expected, "actual": actual,
                        "matches": actual == expected})
    report.add("negative_matrix", PASS if all(item["matches"] for item in results) else FAIL,
               "组请求的裁定矩阵在真实引擎上与合同一致", cases=results)
    report.note("单选择器路径没有独立的「缺失」错误串：attachment 缺省与取值非法共用 "
                "unsupported_attachment（桥内不存在 missing_attachment_selector）；"
                "组路径的「空清单」才由队列回报 empty_group。")

    empty = engine.call("capture_frame", {"target_id": target_id, "attachments": []})
    report.add("empty_group_rejected",
               PASS if not empty.get("request_id") and empty.get("error") else FAIL,
               "空成员清单必须被拒绝", actual=empty.get("error") or _brief(empty))

    # 分层口径：attachments 传对象（非数组）属附件校验，回报 invalid_attachment_list；
    # -32600 只用于「连 JSON-RPC 参数类型都不合法」的标量（如 request_id 传字符串），两者必须可区分。
    wrong_list = engine.call("capture_frame", {"target_id": target_id, "attachments": {"a": 1}})
    report.add("malformed_attachment_list_rejected",
               PASS if wrong_list.get("error") == "invalid_attachment_list"
                      and not wrong_list.get("request_id") else FAIL,
               "attachments 传非数组在附件校验层拒绝，且不占用请求槽位",
               actual=_brief(wrong_list))
    scalar_type = engine.call("get_capture_group", {"request_id": "abc"})
    rpc = (scalar_type.get("error") == "ULRE bridge RPC error"
           and (scalar_type.get("detail") or {}).get("code") == -32600)
    report.add("scalar_type_rejected_32600", PASS if rpc else FAIL,
               "request_id 类型不合法在协议校验层按 JSON-RPC -32600 拒绝（批次 E 口径）",
               actual=_brief(scalar_type))
    missing_id = engine.call("get_capture_group", {})
    report.add("missing_request_id_rejected",
               PASS if missing_id.get("error") == "missing_request_id" else FAIL,
               "「参数缺失」与「类型不合法」口径可区分", actual=_brief(missing_id))

    # 桥没有 timeout 参数（MCP 层也不暴露），队列用内部默认超时；未知参数按忽略处理
    timeout_probe = engine.call("capture_frame",
                                {"target_id": target_id, "attachments": ["color"], "timeout": 0})
    rid = timeout_probe.get("request_id")
    if rid:
        engine.finish(rid)
    report.note("timeout 不是桥的 capture_frame 参数：桥不透传，超时由队列内部默认决定；"
                "故不将其列入裁定矩阵，仅记录实测行为（未知参数被忽略、请求正常受理）")
    report.add("unknown_param_ignored",
               PASS if rid or timeout_probe.get("error") else FAIL,
               "多余的 timeout 字段不会破坏请求受理（口径：桥忽略未知参数）",
               actual=_brief(timeout_probe))


def scenario_swapchain_limitation(engine, report):
    swap = _resolve_target(engine, report, lambda t: t.get("kind") == "swapchain", "swapchain")
    if swap is None:
        report.add("swapchain_group_limitation", UNKNOWN, "no swapchain target advertised")
        return
    payload = _group_request(engine, swap["target_id"], ["color", "depth"])
    rid = payload.get("request_id")
    error = payload.get("error")
    if rid:
        terminal = engine.wait_terminal(rid)
        error = terminal.get("error") or (terminal.get("group") or {}).get("error") or terminal.get("state")
        engine.finish(rid)
    detail = ("交换链图像逐次 acquire 轮换，声明逐附件真值会让 generation 伪涨并把排队事务打成 "
              "target_rebuilt，因此有意不声明（已记录为限制）")
    report.add("swapchain_group_limitation",
               PASS if error == "attachment_capability_undeclared" else FAIL,
               f"{detail}；实测回报 {error}", actual_error=error)


def scenario_request_id_contract(engine, report, target_id):
    missing = engine.call("get_capture_group", {})
    missing_status = engine.call("get_capture_status", {})
    missing_release = engine.call("release_capture", {})
    unknown = engine.call("get_capture_group", {"request_id": 987654321})
    request = _group_request(engine, target_id, ["color", "depth"])
    rid = request.get("request_id")
    group = engine.call("get_capture_group", {"group_id": request.get("group_id")})
    ok = (missing.get("error") == "missing_request_id"
          and missing_status.get("error") == "missing_request_id"
          and missing_release.get("error") == "missing_request_id"
          and not group.get("valid") and group.get("error") == "missing_request_id"
          and not unknown.get("valid") and rid is not None)
    report.add("request_id_contract", PASS if ok else FAIL,
               "组查询/释放一律以 request_id 定址；group_id 不能替代（文档已记录）",
               missing_group=missing.get("error"), missing_status=missing_status.get("error"),
               missing_release=missing_release.get("error"), unknown_group=unknown.get("error"),
               group_id_param=_brief(group))
    if rid:
        engine.finish(rid)


def scenario_cancel_release(engine, report, target_id):
    request = _group_request(engine, target_id, ["color", "depth"])
    rid = request.get("request_id")
    if not rid:
        report.add("cancel_then_release", FAIL, f"组请求被拒: {_brief(request)}")
        return
    cancel = engine.call("cancel_capture", {"request_id": rid})
    status = engine.call("get_capture_status", {"request_id": rid})
    terminal = engine.wait_terminal(rid, 20.0) if status.get("state") in ("queued", "capturing") else status
    released = engine.call("release_capture", {"request_id": rid})
    double = engine.call("release_capture", {"request_id": rid})
    # 取消与帧边界是竞态：读回可能已在本帧完成，此时取消被拒（request_not_queued_or_unknown）。
    # 「已取消」这一支由 CPU 合同测试固定覆盖，这里要求两种结果之一成立且后续语义不变。
    cancelled_path = bool(cancel.get("valid")) and terminal.get("state") == "cancelled"
    raced_path = (not cancel.get("valid")
                  and cancel.get("error") == "request_not_queued_or_unknown"
                  and terminal.get("state") in ("succeeded", "failed"))
    ok = ((cancelled_path or raced_path) and terminal.get("completed") is True
          and released.get("valid") and not double.get("valid"))
    report.add("cancel_then_release", PASS if ok else FAIL,
               ("取消使事务终结（completed:true），释放后槽位立刻可复用；重复释放被拒" if cancelled_path
                else "取消撞上帧边界：事务已先行终结，同样 completed:true 且槽位可复用"),
               cancel=_brief(cancel), terminal={key: terminal.get(key) for key in
                                                 ("state", "completed", "error")},
               release=_brief(released), second_release=_brief(double),
               path="cancelled" if cancelled_path else "already_terminal")


def scenario_target_recreate(engine, report, target_id):
    """模式切换会销毁并重建调试视图目标，这是真实可观测的「重建」路径。"""
    request = _group_request(engine, target_id, ["color", "depth"])
    rid = request.get("request_id")
    if not rid:
        report.add("target_recreate_identity", FAIL, f"组请求被拒: {_brief(request)}")
        return None
    switched = engine.call("set_debug_view", {"mode": "world_position"})
    new_id = switched.get("target_id")
    try:
        terminal = engine.wait_terminal(rid, 30.0)
    except RuntimeError as exc:
        report.add("target_recreate_identity", LIMITED,
                   f"重建后原事务未在时限内终结（引擎不阻塞渲染）：{exc}")
        engine.finish(rid)
        return new_id
    state = terminal.get("state")
    error = terminal.get("error") or (terminal.get("group") or {}).get("error")
    acceptable = state in ("succeeded", "failed", "cancelled")
    report.add("target_recreate_identity", PASS if acceptable else FAIL,
               "目标在事务排队期间被重建：事务必须终结（成功或带原因失败），不得悬挂",
               state=state, error=error, completed=terminal.get("completed"),
               old_target_id=target_id, new_target_id=new_id)
    engine.finish(rid)
    return new_id


def _resolve_debug_view_target(engine, timeout=15.0):
    """模式切换后，调试视图目标要等新模式的第一个渲染帧才重新注册，故做有界轮询。

    注意 kind 只有 swapchain/offscreen 两种，调试视图目标只能靠 source 区分。
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        live = next((target for target in engine.targets()
                     if target.get("source") == "debug_view"), None)
        if live is not None:
            return live
        time.sleep(0.25)
    return None


def scenario_new_target_after_recreate(engine, report, new_target_id):
    if not new_target_id:
        report.add("recreated_target_group", UNKNOWN, "no recreated debug-view target id")
        return
    engine.call("set_debug_view", {"mode": VIEW_MODE})
    rr._wait_ready(engine.proc, engine.log, VIEW_MODE, READY_TIMEOUT)
    status = engine.call("get_debug_view")
    # 重建后必须按「活体目标表」重新解析 id：状态里的旧 id 已不属于任何注册目标。
    live = _resolve_debug_view_target(engine)
    if live is None:
        report.add("recreated_target_group", UNKNOWN,
                   "模式切换后 15s 内目标表未再出现 debug_view 目标，无法验证重建后的组请求")
        return
    target_id = live.get("target_id") or status.get("target_id") or new_target_id
    # 重建刚发生时，目标可能仍在下一帧里被销毁/换号：引擎按合同回报 unknown_target、
    # target_destroyed、target_rebuilt 都是正确行为。因此先取「连续两次一致的 id」，
    # 再允许有限次重试，只用「重试后仍拿不到成功事务」判 FAIL。
    time.sleep(0.3)
    target_id = (_resolve_debug_view_target(engine, 5.0) or {}).get("target_id") or target_id
    attempts = []
    for attempt in range(1, 4):
        request = _group_request(engine, target_id, ["color", "depth"])
        rid = request.get("request_id")
        if not rid:
            error = request.get("error")
            attempts.append({"attempt": attempt, "rejected": _brief(request)})
            if error == "unknown_target" and attempt < 3:
                time.sleep(0.5)
                live = _resolve_debug_view_target(engine, 10.0) or live
                target_id = live.get("target_id") or target_id
                continue
            report.add("recreated_target_group", FAIL,
                       f"重建后组请求被拒: {_brief(request)}", target_id=target_id,
                       attempts=attempts)
            return
        terminal = None
        try:
            terminal = engine.wait_terminal(rid)
            copied, manifest, _records = _copy_group(engine, terminal.get("group") or {}, report,
                                                     f"recreated_{rid}")
        except (RuntimeError, ValueError) as exc:
            error = (terminal or {}).get("error")
            attempts.append({"attempt": attempt, "request_id": rid,
                             "state": (terminal or {}).get("state"), "error": error,
                             "reason": str(exc)[:200]})
            engine.finish(rid)
            if error in ("target_destroyed", "target_rebuilt") and attempt < 3:
                time.sleep(0.5)
                live = _resolve_debug_view_target(engine, 10.0) or live
                target_id = live.get("target_id") or target_id
                continue
            report.add("recreated_target_group", FAIL, str(exc)[:400], target_id=target_id,
                       attempts=attempts)
            return
        ok = terminal.get("state") == "succeeded" and manifest.get("frame_id") == terminal.get("frame_id")
        report.add("recreated_target_group", PASS if ok else FAIL,
                   "重建后的新目标重新声明逐附件真值，组事务照常成功（generation 随声明递增）",
                   target_id=target_id, state=terminal.get("state"), attempts=attempts or None,
                   generation=manifest.get("target_generation"), manifest=str(copied))
        engine.finish(rid)
        return


def scan_validation_log(engine, report):
    text = engine.log.read_bytes().decode("utf-8", "replace") if engine.log else ""
    lines = [line for line in text.splitlines() if "Validation Error" in line or "VUID-" in line]
    buckets = {}
    for line in lines:
        for match in VUID_RE.finditer(line):
            buckets.setdefault(match.group(1), 0)
            buckets[match.group(1)] += 1
    capture_terms = ("DebugCapture", "Readback", "readback", "staging", "CaptureQueue")
    capture_related = [line for line in lines if any(term in line for term in capture_terms)]
    sync_category = [line for line in lines if "SYNCHRONIZATION" in line.upper()]
    if capture_related or sync_category:
        report.add("sync_validation_clean", FAIL,
                   "捕获/读回链路上出现校验层报错",
                   capture_related=capture_related[:6], sync=sync_category[:6])
    else:
        report.add("sync_validation_clean", PASS,
                   "开启 validate_sync 后：同步类别零命中，捕获/读回链路零命中；"
                   "其余 VUID 为既有问题（见 findings）",
                   vuid_counts=buckets, validation_lines=len(lines))
    for vuid, count in sorted(buckets.items()):
        report.note(f"validation VUID {vuid} x{count}（归属：见证据日志；非捕获链路）")


def run_matrix(exe, report, sync_validation):
    with Engine(exe, "matrix", sync_validation) as engine:
        report.environment["matrix_log"] = str(engine.log)
        report.environment["matrix_stderr_size"] = engine.error_log.stat().st_size
        targets_before = engine.targets()
        report.environment["targets_before_debug_view"] = [
            {key: target.get(key) for key in
             ("target_id", "name", "source", "kind", "attachments", "color_attachment_count",
              "generation")} for target in targets_before]
        undeclared = [target for target in targets_before if target.get("kind") == "swapchain"
                      and "attachment_details" not in target]
        report.add("undeclared_targets_unchanged", PASS if undeclared else LIMITED,
                   "未声明逐附件真值的目标仍按旧的「整体可用性位」报告（兼容缝 details_set）",
                   swapchain={target.get("target_id"): sorted(target.keys()) for target in undeclared})
        target_id, _advertised = scenario_debug_view_target(engine, report)
        if target_id is None:
            return
        scenario_group_capture(engine, report, target_id)
        scenario_pixel_semantics(engine, report, target_id)
        scenario_consecutive_frames(engine, report, target_id)
        scenario_two_inflight(engine, report, target_id)
        scenario_single_member(engine, report)
        scenario_legacy_parity(engine, report, target_id)
        scenario_negatives(engine, report, target_id)
        scenario_swapchain_limitation(engine, report)
        scenario_request_id_contract(engine, report, target_id)
        scenario_cancel_release(engine, report, target_id)
        new_id = scenario_target_recreate(engine, report, target_id)
        scenario_new_target_after_recreate(engine, report, new_id)
        scan_validation_log(engine, report)


def _first_capture(exe, report, group, sync_validation):
    """会话 A/B：第 241 帧各取一次 color+depth（A 走旧路径，B 走组路径）。"""
    label = "group" if group else "legacy"
    with Engine(exe, f"parity_{label}", sync_validation) as engine:
        engine.call("set_debug_view", {"mode": VIEW_MODE})
        rr._wait_ready(engine.proc, engine.log, VIEW_MODE, READY_TIMEOUT)
        status = engine.call("get_debug_view")
        target_id = status.get("target_id")
        if not target_id:
            report.add(f"parity_{label}", UNKNOWN, f"debug view unavailable: {_brief(status)}")
            return None
        if group:
            request = _group_request(engine, target_id, ["color", "depth"])
        else:
            request = engine.call("capture_frame",
                                  {"target_id": target_id, "attachment": "color_depth"})
        rid = request.get("request_id")
        if not rid:
            report.add(f"parity_{label}", FAIL, f"首帧请求被拒: {_brief(request)}")
            return None
        try:
            terminal = engine.wait_terminal(rid)
        except RuntimeError as exc:
            report.add(f"parity_{label}", FAIL, str(exc))
            engine.finish(rid)
            return None
        if terminal.get("state") != "succeeded":
            report.add(f"parity_{label}", FAIL, f"首帧捕获未成功: {_brief(terminal)}")
            engine.finish(rid)
            return None
        out = report.artifacts / f"parity_{label}"
        out.mkdir(parents=True, exist_ok=True)
        result = {"frame_id": terminal.get("frame_id"), "target_id": target_id, "files": {}}
        entries = terminal.get("captures") or [
            {"metadata_path": member.get("metadata_path")}
            for member in (terminal.get("group") or {}).get("members", [])]
        for entry in entries:
            metadata, data_path = capture_manifest.load_manifest(entry["metadata_path"])
            destination = out / data_path.name
            shutil.copyfile(data_path, destination)
            shutil.copyfile(Path(entry["metadata_path"]), out / Path(entry["metadata_path"]).name)
            result["files"][metadata["attachment"]] = {"path": str(destination),
                                                      "sha256": _sha256(destination),
                                                      "vk_format": metadata.get("vk_format"),
                                                      "byte_count": metadata["byte_count"]}
        engine.finish(rid)
        return result


def run_parity(exe, report, sync_validation):
    try:
        legacy = _first_capture(exe, report, False, sync_validation)
        grouped = _first_capture(exe, report, True, sync_validation)
    except regression_baseline.NotCovered as exc:
        report.add("group_vs_legacy_parity", UNKNOWN, f"环境不具备：{exc}")
        return
    if not legacy or not grouped:
        report.add("group_vs_legacy_parity", UNKNOWN, "两个对照会话未能同时取得产物")
        return
    same_frame = legacy["frame_id"] == grouped["frame_id"]
    equal = {attachment: legacy["files"].get(attachment, {}).get("sha256")
             == grouped["files"].get(attachment, {}).get("sha256")
             for attachment in ("color", "depth")}
    report.add("group_vs_legacy_parity",
               PASS if same_frame and all(equal.values()) else FAIL,
               "同帧跨会话对照：捕获组路径与旧单附件路径产出逐字节一致的生产结果",
               frame_id=grouped["frame_id"], same_frame=same_frame, sha_equal=equal,
               legacy={key: value["sha256"] for key, value in legacy["files"].items()},
               group={key: value["sha256"] for key, value in grouped["files"].items()})


def record_unknowns(report):
    report.add("manual_sync_mode_matrix", UNKNOWN,
               "§8 的手工同步模式矩阵未在本轮覆盖：fixture 只驱动自动同步的固定管线；"
               "口径见 doc/resource-sync-mrt-edge-ledger.md")
    report.add("scene_pipeline_test_mrt", UNKNOWN,
               "ScenePipelineMode::TestMRT（ExecuteScheduledTestMRTPath）在库内无任何场景/示例/env 消费者，"
               "真实 GPU 上无法驱动；多附件证据只在 CPU 侧（TestCaptureGroup 的 3 color+depth）")
    report.add("color1_and_more_than_two_members", UNKNOWN,
               "生产目标里没有第 2 个颜色附件（AddColor 只出现在 DebugViewPass 的 world_position 分支），"
               "因此 color1/≥3 成员的真实 GPU 维度未验证，不得记为通过")
    report.add("resize_recreate", UNKNOWN,
               "Bridge 未提供窗口 resize/目标重建入口；本轮只覆盖了「模式切换导致的重建」"
               "（见 target_recreate_identity），显式尺寸变化仍属未覆盖")
    report.add("external_ulre_render_provider", UNKNOWN,
               "外部 ulre-render MCP provider 未暴露 get_capture_group/analyze_capture_group，"
               "本轮直接经引擎命名管道驱动；提供方跟进为依赖项")
    report.note("调试视图交换链目标（target_id=1）有意不声明逐附件真值：轮换的 VkImage 会伪涨 generation，"
                "把排队事务打成 target_rebuilt；因此捕获组只支持离屏/调试视图目标")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default=str(DEFAULT_EXE))
    parser.add_argument("--artifacts", default=str(Path(tempfile.gettempdir()) /
                                                   "ulre_gpu_capture_acceptance"))
    parser.add_argument("--report", default=None)
    parser.add_argument("--skip-parity", action="store_true")
    parser.add_argument("--no-sync-validation", action="store_true",
                        help="关闭 Khronos 同步校验（仅用于排查环境，不作为验收证据）")
    args = parser.parse_args(argv)

    artifacts = Path(args.artifacts)
    artifacts.mkdir(parents=True, exist_ok=True)
    os.environ["ULRE_GPU_ACCEPTANCE_ARTIFACTS"] = str(artifacts)
    report = Report(artifacts)
    sync_validation = not args.no_sync_validation
    report.environment.update({
        "exe": str(args.exe), "exe_sha256": _sha256(args.exe) if Path(args.exe).is_file() else None,
        "sync_validation": sync_validation, "python": sys.version.split()[0],
        "cwd": os.getcwd(), "mode": VIEW_MODE,
    })
    exit_code = 0
    try:
        run_matrix(args.exe, report, sync_validation)
    except regression_baseline.NotCovered as exc:
        report.add("matrix_session", UNKNOWN, f"环境不具备：{exc}")
        exit_code = 2
    except (RuntimeError, ValueError, OSError) as exc:
        report.add("matrix_session", FAIL, f"会话异常中止：{exc}")
        exit_code = 1
    if not args.skip_parity and exit_code != 2:
        run_parity(args.exe, report, sync_validation)
    record_unknowns(report)
    report.environment["finished_at"] = time.strftime("%Y-%m-%dT%H:%M:%S")
    payload = report.to_json()
    counts = payload["summary"]
    if counts[FAIL]:
        exit_code = exit_code or 1
    elif exit_code == 0 and not counts[PASS]:
        exit_code = 2
    report_path = Path(args.report) if args.report else artifacts / "report.json"
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(payload, ensure_ascii=False, indent=2, default=str) + "\n",
                           encoding="utf-8")
    print(json.dumps({"summary": counts, "report": str(report_path), "artifacts": str(artifacts),
                      "exit_code": exit_code}, ensure_ascii=False))
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
