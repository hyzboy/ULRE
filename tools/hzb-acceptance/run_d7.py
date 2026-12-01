#!/usr/bin/env python3
"""D7 零误剔除门禁（P5-B）：E1-E5 × {未注入, 四种故障}。

判定链严格按证据走，缺任何一环都只能得 UNKNOWN：

  1. 启动 `CullAcceptanceFixture`（有限帧，`CAF_DEBUG_VIEW=cull_identity`）；
  2. 抓 `cull_identity` 视图 → Baseline 可见身份（R32G32B32A32_UINT，16 B/像素，
     0xFFFFFFFF 为背景）；
  3. 发起 two_phase 诊断 → 抓记录缓冲 → 解码相位化决策；
  4. 调 `run_cull_acceptance` 做两阶段联合判定。

退出码：0 = 全部 PASS（且故障注入全部检出）；1 = 有 FAIL；2 = 证据不足（UNKNOWN）。

用法：
    python tools/hzb-acceptance/run_d7.py --frames 400 --json out/d7.json
    python tools/hzb-acceptance/run_d7.py --skip-faults
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ulre-mcp-server"))

import mcp_server  # noqa: E402

SCENARIOS = ("E1", "E2", "E3", "E4", "E5")
FAULTS = ("wrong_z_comparison", "shrink_bounds", "reverse_cone", "force_hzb_miss")
BACKGROUND = 0xFFFFFFFF

# D7 证据合同版本：消费方（update_production_evidence）据此校验完整 25 键矩阵。
# v2 = 正常/负例判定分离 + 参考场景身份 + 保留 runner 原始证据（W1/W4）。
CONTRACT_VERSION = 2
# 完整生产矩阵 = 5 场景 ×（1 未注入 + 4 故障）= 25 个唯一 (scenario, fault) 键。
NORMAL_FAULT = "none"

# 场景进程有限帧预算（原 `CAF_FRAMES=3000000` 为准无界，违反验收约束）：
# 预算 = 热身（覆盖原 sleep(8) 窗口，≈8s@60fps）+ 诊断帧（frame_limit=60）+ 抓取余量。
# 预算耗尽场景进程自然退出 → 记 scenario_process_exited（UNKNOWN），不伪装通过。
SCENARIO_READY_TIMEOUT_S = 20.0
SCENARIO_WARMUP_FRAMES = 480
SCENARIO_DIAG_FRAMES = 60
SCENARIO_MARGIN_FRAMES = 660
# 台架全速时 240 帧仅 ~5ms，纯帧预算撑不出桥接窗口；按 ~60fps 节流后
# 帧预算 ≈ 墙钟窗口（480 帧热身 ≈ 原 sleep(8) 语义）。
FRAME_PACING_US = 16000
IDENTITY_READY_TIMEOUT_S = 30.0


def fixture_env(frames: int, scenario: str | None = None,
                fault: str | None = None, debug_view: str | None = None,
                hzb_mode: str | None = "two_phase"):
    """台架进程统一环境：有限帧 + 帧节流 + HZB 模式（None=引擎默认）。"""
    env = dict(os.environ)
    env["CAF_FRAMES"] = str(frames)
    env["CAF_FRAME_SLEEP_US"] = str(FRAME_PACING_US)
    if hzb_mode:
        env["ULRE_HZB_MODE"] = hzb_mode
    else:
        env.pop("ULRE_HZB_MODE", None)
    # 显式清理继承污染：参数为空时必须 pop，否则父进程残留的
    # CAF_SCENARIO/ULRE_CULL_FAULT/CAF_DEBUG_VIEW 会泄入子进程（W1）。
    if scenario:
        env["CAF_SCENARIO"] = scenario
    else:
        env.pop("CAF_SCENARIO", None)
    if fault:
        env["ULRE_CULL_FAULT"] = fault
    else:
        env.pop("ULRE_CULL_FAULT", None)
    if debug_view:
        env["CAF_DEBUG_VIEW"] = debug_view
    else:
        env.pop("CAF_DEBUG_VIEW", None)
    return env


def scenario_frame_budget(frames: int, scenario_frames: int | None) -> int:
    """场景进程帧预算：显式覆盖优先，否则取 max(每场景帧数, 预算下限)。"""
    if scenario_frames is not None and scenario_frames > 0:
        return scenario_frames
    return max(frames,
               SCENARIO_WARMUP_FRAMES + SCENARIO_DIAG_FRAMES
               + SCENARIO_MARGIN_FRAMES)


def decode_identity_pixels(path: str):
    """把 `cull_identity` 原始帧解成 Baseline 可见身份（去重、跳过背景）。"""
    try:
        data = Path(path).read_bytes()
    except OSError as exc:
        return {"valid": False, "error": "identity_read_failed", "detail": str(exc)}
    if len(data) < 16 or len(data) % 16 != 0:
        return {"valid": False, "error": "identity_size_invalid",
                "bytes": len(data)}

    identities = []
    seen = set()
    for offset in range(0, len(data), 16):
        entity, generation, part_row, meshlet_row = struct.unpack_from(
            "<IIII", data, offset)
        if entity == BACKGROUND and generation == BACKGROUND:
            continue
        key = (entity, generation, part_row, meshlet_row)
        if key in seen:
            continue
        seen.add(key)
        identities.append({
            "entity_index": entity,
            "entity_generation": generation,
            "template_id": 0,
            "part_row": part_row,
            "meshlet_row": meshlet_row,
            "geometry_id": 1,      # 参考布局哨兵：几何未知（与 C++ 解码同口径）
        })
    return {"valid": bool(identities), "identities": identities,
            "error": None if identities else "no_visible_identities"}


def launch_fixture(exe, env, log_path):
    """启动台架并把 stdout/stderr 收进日志文件（引擎诊断日志随控制台输出）。"""
    log_path.parent.mkdir(parents=True, exist_ok=True)
    logf = open(log_path, "w", encoding="utf-8", errors="replace")
    try:
        return subprocess.Popen(
            [str(exe)], cwd=str(ROOT), env=env,
            stdout=logf, stderr=subprocess.STDOUT), logf
    except BaseException:
        logf.close()
        raise


def capture_identity(frames: int, timeout_s: float = 30.0,
                     scenario: str | None = None, out_dir=None):
    """启动台架 → 等 `cull_identity` 目标出现 → 抓一帧 → 解码身份。

    `scenario` 显式传入当前场景（W1）：参考身份必须与被测场景同场景，
    否则默认 E1/继承环境会抓错参考。返回里记录参考场景/配置身份。
    `out_dir` 隔离日志输出，避免覆盖用户历史证据。
    """
    out_dir = Path(out_dir) if out_dir else ROOT / "out"
    reference = {"reference_scenario": scenario,
                 "reference_hzb_mode": "legacy",
                 "reference_debug_view": "cull_identity"}
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    if not exe.exists():
        return {"valid": False, "error": "fixture_not_built", **reference}

    # 身份通道与 HZB 两阶段解耦：用引擎默认（legacy）HZB 会话抓 Baseline 身份。
    # 注：two_phase + cull_identity 组合下设备实测零覆盖（部件历史按 P4-C 设计
    # 不经身份帧发布），作为独立发现留待 W3/R4 复核，不在本步掩饰。
    env = fixture_env(frames, scenario=scenario, debug_view="cull_identity",
                      hzb_mode=None)
    log_name = f"d7-identity-{scenario}.log" if scenario else "d7-identity.log"
    process, logf = launch_fixture(exe, env, out_dir / log_name)
    try:
        deadline = time.time() + timeout_s
        target_id = 0
        while time.time() < deadline:
            if process.poll() is not None:
                return {"valid": False, "error": "identity_process_exited",
                        "detail": f"exit={process.returncode} frames={frames}",
                        **reference}
            view = mcp_server.call_engine("get_debug_view", {})
            if (isinstance(view, dict) and view.get("valid")
                    and view.get("target_id")
                    and view.get("mode") == "cull_identity"
                    and view.get("batches")):
                target_id = int(view["target_id"])
                time.sleep(0.5)   # 让身份绘制稳定落进下一帧附件
                break
            time.sleep(0.5)
        if not target_id:
            return {"valid": False, "error": "no_cull_identity_target",
                    "detail": "debug view target never appeared", **reference}

        queued = mcp_server.call_engine(
            "capture_frame", {"target_id": target_id, "attachment": "color"})
        request_id = queued.get("request_id") if isinstance(queued, dict) else None
        if not request_id:
            return {"valid": False, "error": "capture_unavailable",
                    "detail": queued, **reference}

        while time.time() < deadline:
            if process.poll() is not None:
                return {"valid": False, "error": "identity_process_exited",
                        "detail": f"exit={process.returncode} during capture",
                        **reference}
            status = mcp_server.call_engine(
                "get_capture_status", {"request_id": request_id})
            state = (status or {}).get("state") or (status or {}).get("status")
            if state in ("succeeded", "Succeeded", "failed", "Failed", "cancelled"):
                if state.lower() != "succeeded":
                    return {"valid": False, "error": "capture_failed",
                            "detail": status, **reference}
                path = (status.get("path") or status.get("file")
                        or status.get("dump_path"))
                if not path:
                    return {"valid": False, "error": "capture_path_missing",
                            "detail": status, **reference}
                decoded = decode_identity_pixels(path)
                # 帧身份必须来自引擎真实采集盖章（第 9 项 SetFrameSource），
                # 不得回退为常量。source_frame_serial/source_world_id 为真实域。
                decoded["frame_serial"] = (status.get("source_frame_serial")
                                           or status.get("frame_serial")
                                           or status.get("frame_id"))
                decoded["world_id"] = (status.get("source_world_id")
                                       or status.get("world_id"))
                decoded["capture_id"] = request_id
                decoded.update(reference)
                return decoded
            time.sleep(0.3)
        return {"valid": False, "error": "capture_timeout", **reference}
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
        logf.close()


def _base_entry(scenario: str, fault: str) -> dict:
    """统一证据条目骨架：正常/负例都带 kind 与 runner 原始字段位（W4）。"""
    return {
        "scenario": scenario,
        "fault": fault,
        "kind": "normal" if fault == NORMAL_FAULT else "fault",
        "status": "UNKNOWN",
        "reason": None,
        "runner_status": None,
        "runner_reason": None,
        "misculled_count": None,
    }


def _fault_verdict(raw: dict) -> dict:
    """负例三态（W4）：故障被检出才是 PASS，方向与正常场景相反。

    保留 runner 原始 status/reason/misculled_count；判定：
      - runner UNKNOWN/缺证据 → 覆盖不完整 → UNKNOWN（不伪装检出/未检出）；
      - runner FAIL → 比较器检出注入故障造成的剔除缺陷 → PASS（负例成立）；
      - runner PASS（无缺陷）→ 注入故障未被检出 → FAIL（负例失败，旧实现误判 PASS）；
      - 其余 → UNKNOWN。
    injection_applied 仅在看到故障效应（检出）时确认，避免无证据伪报已注入。
    """
    rs = raw.get("status")
    coverage_complete = rs in ("PASS", "FAIL")
    if not coverage_complete:
        return {"status": "UNKNOWN", "detected": False,
                "injection_applied": False, "coverage_complete": False,
                "reason": raw.get("reason") or rs or "insufficient_evidence"}
    if rs == "FAIL":
        return {"status": "PASS", "detected": True,
                "injection_applied": True, "coverage_complete": True,
                "reason": "fault_detected"}
    return {"status": "FAIL", "detected": False,
            "injection_applied": False, "coverage_complete": True,
            "reason": "fault_not_detected"}


def evaluate_scenario(scenario: str, baseline: dict, fault: str,
                      scenario_frames: int, out_dir=None):
    """跑一次 two_phase 诊断并把证据交给 `run_cull_acceptance`。

    返回统一证据条目（W4）：保留 runner 原始 status/reason/misculled_count，
    正常场景按 runner 判定，负例按「检出=PASS」的反向三态判定。
    """
    out_dir = Path(out_dir) if out_dir else ROOT / "out"
    entry = _base_entry(scenario, fault)
    entry["reference_scenario"] = baseline.get("reference_scenario") or scenario

    def _unknown(reason, **extra):
        entry.update(status="UNKNOWN", reason=reason, **extra)
        return entry

    if not baseline.get("valid"):
        return _unknown(baseline.get("error"))

    # 诊断运行需要活动世界：重新起一个有限帧会话，在会话里发起并抓取记录。
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    env = fixture_env(scenario_frames, scenario=scenario,
                      fault=fault if fault != NORMAL_FAULT else None)
    log_name = f"d7-{scenario}-{fault}.log"
    process, logf = launch_fixture(exe, env, out_dir / log_name)
    try:
        # 轮询世界就绪（带 deadline）替代固定 sleep；进程提前退出如实记 UNKNOWN。
        deadline = time.time() + SCENARIO_READY_TIMEOUT_S
        world_id = 0
        while time.time() < deadline:
            if process.poll() is not None:
                return _unknown("scenario_process_exited",
                                detail=f"exit={process.returncode} frames={scenario_frames}")
            world_id = _world_id()
            if world_id:
                break
            time.sleep(0.5)
        if not world_id:
            return _unknown("world_unavailable")
        started = mcp_server.call_engine("start_cull_diagnostic", {
            "execution": "cumulative", "cull_mode": "two_phase",
            "world_id": world_id, "stage_mask": 1 << 8,
            "frame_limit": 60,
        })
        run_id = (started or {}).get("run_id")
        if not run_id:
            return _unknown("diagnostic_start_failed", detail=started)

        deadline = time.time() + 30.0
        captured = None
        while time.time() < deadline:
            if process.poll() is not None:
                return _unknown("scenario_process_exited",
                                detail=f"exit={process.returncode} during capture")
            snapshot = mcp_server.call_engine("get_cull_diagnostic", {"run_id": run_id})
            if (snapshot or {}).get("available"):
                captured = mcp_server.call_engine(
                    "capture_cull_diagnostic", {"run_id": run_id})
                if (captured or {}).get("available"):
                    break
            time.sleep(0.5)
        if not captured or not captured.get("available"):
            return _unknown("diagnostic_capture_unavailable", detail=captured)

        capture = captured.get("capture") or {}
        capture_path = (capture.get("dump_path") or capture.get("path")
                        or captured.get("dump_path") or captured.get("path"))
        if not capture_path:
            return _unknown("diagnostic_path_missing", detail=captured)

        decoded = mcp_server.decode_cull_diagnostic(capture_path)
        built = mcp_server.build_acceptance_decisions(decoded)
        if not built.get("valid"):
            return _unknown(built.get("error"), detail=built)

        identity_list = baseline["identities"]
        # 同帧同世界关联凭据全部取自引擎真实采集盖章（第 9 项 SetFrameSource），
        # 绝不回退为常量冒充同帧（移除旧 `int(... or 1)` 成功形状回退）。
        baseline_frame = baseline.get("frame_serial")
        baseline_world = baseline.get("world_id")
        rejected_frame = (decoded.get("frame_serial")
                          or capture.get("source_frame_serial"))
        rejected_world = capture.get("source_world_id") or world_id
        entry["baseline_frame_serial"] = baseline_frame
        entry["rejected_frame_serial"] = rejected_frame
        entry["baseline_world_id"] = baseline_world
        entry["rejected_world_id"] = rejected_world
        # 覆盖凭据：参考身份必须来自真实完整采集（有效身份 + 引擎盖章帧序号/世界），
        # 不再硬编码 identity_coverage_complete=True。
        coverage_complete = bool(baseline.get("valid") and identity_list
                                 and baseline_frame and baseline_world)
        entry["identity_coverage_complete"] = coverage_complete
        # 生产门禁要求的同帧同世界关联凭据（非仅 runner PASS）。
        entry["same_frame_correlation"] = bool(
            baseline_frame and rejected_frame and baseline_world and rejected_world
            and baseline_frame == rejected_frame
            and baseline_world == rejected_world)

        if not (baseline_frame and rejected_frame
                and baseline_world and rejected_world):
            return _unknown("missing_frame_correlation",
                            baseline_frame_serial=baseline_frame,
                            rejected_frame_serial=rejected_frame,
                            baseline_world_id=baseline_world,
                            rejected_world_id=rejected_world)

        # 跨进程采集（baseline=legacy 会话、诊断=two_phase 会话）帧序号天然不同：
        # 把真实帧序号/世界交给 runner，由其诚实判 frame_serial_mismatch UNKNOWN，
        # 本步不伪造同帧。架构无法证明同帧时保持 UNKNOWN（修复计划第 10 项）。
        raw = mcp_server.call_engine("run_cull_acceptance", {
            "baseline_world_id": int(baseline_world),
            "rejected_world_id": int(rejected_world),
            "baseline_frame_serial": int(baseline_frame),
            "rejected_frame_serial": int(rejected_frame),
            "candidate_count": int(decoded.get("count", 0)),
            "passed_count": int(decoded.get("passed_count", 0)),
            "rejected_count": int(decoded.get("rejected_count", 0)),
            "not_evaluated_count": 0,
            "overflow_count": int(decoded.get("overflow", 0)),
            "identity_coverage_complete": coverage_complete,
            "baseline_visible": identity_list,
            "decisions": built["decisions"],
        })
        raw = dict(raw) if isinstance(raw, dict) else {"valid": False}
        # 保留 runner 原始证据（W4），再叠加验收判定。
        entry["runner_status"] = raw.get("status")
        entry["runner_reason"] = raw.get("reason")
        entry["misculled_count"] = raw.get("misculled_count")
        for k, v in raw.items():
            if k not in entry:
                entry[k] = v
        if fault == NORMAL_FAULT:
            entry["status"] = raw.get("status") or "UNKNOWN"
            entry["reason"] = raw.get("reason")
        else:
            entry.update(_fault_verdict(raw))
        return entry
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
        logf.close()


def _world_id():
    """`world_id` 从桥接管线快照拿：`inspect_render_pipeline` 顶层带 `world_id`。

    （audit_cache_invariants 的返回里没有该字段——旧实现因此永远拿不到世界，
    全部场景被误判 world_unavailable。）
    """
    for payload in (
        mcp_server.call_engine("inspect_render_pipeline", {}),
        mcp_server.call_engine("get_render_health", {}),
    ):
        value = payload.get("world_id") if isinstance(payload, dict) else None
        if isinstance(value, int) and value > 0 and not payload.get("error"):
            return value
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=400,
                        help="每个场景的定帧数（有限帧，默认 400）")
    parser.add_argument("--scenario-frames", type=int, default=0,
                        help="诊断场景进程帧预算（默认由 --frames 推导："
                             "max(frames, 热身+诊断+余量)）")
    parser.add_argument("--json", default="", help="结果 JSON 落盘路径")
    parser.add_argument("--out-dir", default="",
                        help="日志隔离输出目录（默认 out/；验收时用专用目录避免覆盖历史证据）")
    parser.add_argument("--skip-faults", action="store_true",
                        help="只跑未注入场景（非完整生产矩阵，证据门禁不会据此开门）")
    args = parser.parse_args()

    budget = scenario_frame_budget(args.frames, args.scenario_frames or None)
    out_dir = Path(args.out_dir) if args.out_dir else ROOT / "out"
    results = []
    for scenario in SCENARIOS:
        baseline = capture_identity(args.frames, scenario=scenario, out_dir=out_dir)
        results.append(evaluate_scenario(scenario, baseline, NORMAL_FAULT,
                                         budget, out_dir))
        if not args.skip_faults:
            for fault in FAULTS:
                results.append(evaluate_scenario(scenario, baseline, fault,
                                                 budget, out_dir))

    passed = [r for r in results if r.get("status") == "PASS"]
    failed = [r for r in results if r.get("status") == "FAIL"]
    unknown = [r for r in results if r.get("status") not in ("PASS", "FAIL")]

    # 完整生产矩阵 = 25 个唯一 (scenario, fault) 键，缺一不可（W3 消费方据此开门）。
    expected_keys = ({(s, NORMAL_FAULT) for s in SCENARIOS}
                     | {(s, f) for s in SCENARIOS for f in FAULTS})
    actual_keys = [(r.get("scenario"), r.get("fault")) for r in results]
    matrix_complete = (not args.skip_faults
                       and len(actual_keys) == len(expected_keys)
                       and len(set(actual_keys)) == len(actual_keys)
                       and set(actual_keys) == expected_keys)

    summary = {
        "contract_version": CONTRACT_VERSION,
        "frames": args.frames,
        "scenario_frames": budget,
        "skip_faults": bool(args.skip_faults),
        "matrix_complete": matrix_complete,
        "results": results,
        "counts": {"pass": len(passed), "fail": len(failed),
                   "unknown": len(unknown)},
        "gate": "PASS" if len(passed) == len(results) else (
            "FAIL" if failed else "UNKNOWN"),
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    if args.json:
        Path(args.json).parent.mkdir(parents=True, exist_ok=True)
        Path(args.json).write_text(
            json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")

    if failed:
        return 1
    if unknown:
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
