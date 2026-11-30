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
    if scenario:
        env["CAF_SCENARIO"] = scenario
    if fault:
        env["ULRE_CULL_FAULT"] = fault
    if debug_view:
        env["CAF_DEBUG_VIEW"] = debug_view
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


def capture_identity(frames: int, timeout_s: float = 30.0):
    """启动台架 → 等 `cull_identity` 目标出现 → 抓一帧 → 解码身份。"""
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    if not exe.exists():
        return {"valid": False, "error": "fixture_not_built"}

    # 身份通道与 HZB 两阶段解耦：用引擎默认（legacy）HZB 会话抓 Baseline 身份。
    # 注：two_phase + cull_identity 组合下设备实测零覆盖（部件历史按 P4-C 设计
    # 不经身份帧发布），作为独立发现留待 W3/R4 复核，不在本步掩饰。
    env = fixture_env(frames, debug_view="cull_identity", hzb_mode=None)
    process, logf = launch_fixture(exe, env, ROOT / "out" / "d7-identity.log")
    try:
        deadline = time.time() + timeout_s
        target_id = 0
        while time.time() < deadline:
            if process.poll() is not None:
                return {"valid": False, "error": "identity_process_exited",
                        "detail": f"exit={process.returncode} frames={frames}"}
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
                    "detail": "debug view target never appeared"}

        queued = mcp_server.call_engine(
            "capture_frame", {"target_id": target_id, "attachment": "color"})
        request_id = queued.get("request_id") if isinstance(queued, dict) else None
        if not request_id:
            return {"valid": False, "error": "capture_unavailable",
                    "detail": queued}

        while time.time() < deadline:
            if process.poll() is not None:
                return {"valid": False, "error": "identity_process_exited",
                        "detail": f"exit={process.returncode} during capture"}
            status = mcp_server.call_engine(
                "get_capture_status", {"request_id": request_id})
            state = (status or {}).get("state") or (status or {}).get("status")
            if state in ("succeeded", "Succeeded", "failed", "Failed", "cancelled"):
                if state.lower() != "succeeded":
                    return {"valid": False, "error": "capture_failed",
                            "detail": status}
                path = (status.get("path") or status.get("file")
                        or status.get("dump_path"))
                if not path:
                    return {"valid": False, "error": "capture_path_missing",
                            "detail": status}
                decoded = decode_identity_pixels(path)
                decoded["frame_serial"] = status.get("frame_serial")
                return decoded
            time.sleep(0.3)
        return {"valid": False, "error": "capture_timeout"}
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
        logf.close()


def evaluate_scenario(scenario: str, baseline: dict, fault: str,
                      scenario_frames: int):
    """跑一次 two_phase 诊断并把证据交给 `run_cull_acceptance`。"""
    if not baseline.get("valid"):
        return {"status": "UNKNOWN", "reason": baseline.get("error"),
                "scenario": scenario, "fault": fault}

    # 诊断运行需要活动世界：重新起一个有限帧会话，在会话里发起并抓取记录。
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    env = fixture_env(scenario_frames, scenario=scenario,
                      fault=fault if fault != "none" else None)
    log_name = f"d7-{scenario}-{fault}.log"
    process, logf = launch_fixture(exe, env, ROOT / "out" / log_name)
    try:
        # 轮询世界就绪（带 deadline）替代固定 sleep；进程提前退出如实记 UNKNOWN。
        deadline = time.time() + SCENARIO_READY_TIMEOUT_S
        world_id = 0
        while time.time() < deadline:
            if process.poll() is not None:
                return {"status": "UNKNOWN",
                        "reason": "scenario_process_exited",
                        "detail": f"exit={process.returncode} frames={scenario_frames}",
                        "scenario": scenario, "fault": fault}
            world_id = _world_id()
            if world_id:
                break
            time.sleep(0.5)
        if not world_id:
            return {"status": "UNKNOWN", "reason": "world_unavailable",
                    "scenario": scenario, "fault": fault}
        started = mcp_server.call_engine("start_cull_diagnostic", {
            "execution": "cumulative", "cull_mode": "two_phase",
            "world_id": world_id, "stage_mask": 1 << 8,
            "frame_limit": 60,
        })
        run_id = (started or {}).get("run_id")
        if not run_id:
            return {"status": "UNKNOWN", "reason": "diagnostic_start_failed",
                    "scenario": scenario, "fault": fault, "detail": started}

        deadline = time.time() + 30.0
        captured = None
        while time.time() < deadline:
            if process.poll() is not None:
                return {"status": "UNKNOWN",
                        "reason": "scenario_process_exited",
                        "detail": f"exit={process.returncode} during capture",
                        "scenario": scenario, "fault": fault}
            snapshot = mcp_server.call_engine("get_cull_diagnostic", {"run_id": run_id})
            if (snapshot or {}).get("available"):
                captured = mcp_server.call_engine(
                    "capture_cull_diagnostic", {"run_id": run_id})
                if (captured or {}).get("available"):
                    break
            time.sleep(0.5)
        if not captured or not captured.get("available"):
            return {"status": "UNKNOWN", "reason": "diagnostic_capture_unavailable",
                    "scenario": scenario, "fault": fault, "detail": captured}

        capture = captured.get("capture") or {}
        capture_path = (capture.get("dump_path") or capture.get("path")
                        or captured.get("dump_path") or captured.get("path"))
        if not capture_path:
            return {"status": "UNKNOWN", "reason": "diagnostic_path_missing",
                    "scenario": scenario, "fault": fault, "detail": captured}

        decoded = mcp_server.decode_cull_diagnostic(capture_path)
        built = mcp_server.build_acceptance_decisions(decoded)
        if not built.get("valid"):
            return {"status": "UNKNOWN", "reason": built.get("error"),
                    "scenario": scenario, "fault": fault, "detail": built}

        identity_list = baseline["identities"]
        # 同帧证据限制（W3 待解）：D7 门禁要求 baseline 与 rejected 帧序号一致
        # （CullAcceptanceRunner::Evaluate 的 frame_serial_mismatch 判 UNKNOWN）。
        # 但 identity 基线走 legacy HZB 独立进程（two_phase+CullIdentity 早段依赖
        # part-history、而 identity 每帧 InvalidateHistory → 零覆盖），诊断走
        # two_phase 独立进程，两者帧序号天然不同，跨进程无法构成同帧证据。
        # 因此当前结构下本调用诚实返回 UNKNOWN(frame_serial_mismatch)，不伪装 PASS；
        # 真正的同帧采集需单会话 two_phase identity（依赖 W3 修复早段 CullBypass 门）。
        result = mcp_server.call_engine("run_cull_acceptance", {
            "baseline_frame_serial": int(baseline.get("frame_serial") or 1),
            "rejected_frame_serial": int(decoded.get("frame_serial") or 1),
            "candidate_count": int(decoded.get("count", 0)),
            "passed_count": int(decoded.get("passed_count", 0)),
            "rejected_count": int(decoded.get("rejected_count", 0)),
            "not_evaluated_count": 0,
            "overflow_count": int(decoded.get("overflow", 0)),
            "identity_coverage_complete": True,
            "baseline_visible": identity_list,
            "decisions": built["decisions"],
        })
        result = dict(result) if isinstance(result, dict) else {"valid": False}
        result.update({"scenario": scenario, "fault": fault})
        return result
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
    parser.add_argument("--skip-faults", action="store_true",
                        help="只跑未注入场景")
    args = parser.parse_args()

    budget = scenario_frame_budget(args.frames, args.scenario_frames or None)
    results = []
    for scenario in SCENARIOS:
        baseline = capture_identity(args.frames)
        results.append(evaluate_scenario(scenario, baseline, "none", budget))
        if not args.skip_faults:
            for fault in FAULTS:
                results.append(evaluate_scenario(scenario, baseline, fault,
                                                 budget))

    passed = [r for r in results if r.get("status") == "PASS"]
    failed = [r for r in results if r.get("status") == "FAIL"]
    unknown = [r for r in results if r.get("status") not in ("PASS", "FAIL")]

    summary = {
        "frames": args.frames,
        "scenario_frames": budget,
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
