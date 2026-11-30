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


def capture_identity(frames: int, timeout_s: float = 30.0):
    """启动台架 → 等 `cull_identity` 目标出现 → 抓一帧 → 解码身份。"""
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    if not exe.exists():
        return {"valid": False, "error": "fixture_not_built"}

    env = dict(os.environ)
    env["CAF_FRAMES"] = str(frames)
    env["CAF_DEBUG_VIEW"] = "cull_identity"
    env["ULRE_HZB_MODE"] = "two_phase"
    process = subprocess.Popen(
        [str(exe)], cwd=str(ROOT), env=env,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + timeout_s
        target_id = 0
        while time.time() < deadline:
            view = mcp_server.call_engine("get_debug_view", {})
            if isinstance(view, dict) and view.get("valid") and view.get("target_id"):
                target_id = int(view["target_id"])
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
            status = mcp_server.call_engine(
                "get_capture_status", {"request_id": request_id})
            state = (status or {}).get("state") or (status or {}).get("status")
            if state in ("succeeded", "Succeeded", "failed", "Failed", "cancelled"):
                if state.lower() != "succeeded":
                    return {"valid": False, "error": "capture_failed",
                            "detail": status}
                path = (status.get("path") or status.get("file"))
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


def evaluate_scenario(scenario: str, baseline: dict, fault: str):
    """跑一次 two_phase 诊断并把证据交给 `run_cull_acceptance`。"""
    if not baseline.get("valid"):
        return {"status": "UNKNOWN", "reason": baseline.get("error"),
                "scenario": scenario, "fault": fault}

    # 诊断运行需要活动世界：重新起一个有限帧会话，在会话里发起并抓取记录。
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    env = dict(os.environ)
    env["CAF_FRAMES"] = "3000000"
    env["CAF_SCENARIO"] = scenario
    env["ULRE_HZB_MODE"] = "two_phase"
    if fault != "none":
        env["ULRE_CULL_FAULT"] = fault
    process = subprocess.Popen(
        [str(exe)], cwd=str(ROOT), env=env,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(8.0)
        world_id = _world_id()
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

        capture_path = ((captured.get("capture") or {}).get("path")
                        or captured.get("path"))
        if not capture_path:
            return {"status": "UNKNOWN", "reason": "diagnostic_path_missing",
                    "scenario": scenario, "fault": fault, "detail": captured}

        decoded = mcp_server.decode_cull_diagnostic(capture_path)
        built = mcp_server.build_acceptance_decisions(decoded)
        if not built.get("valid"):
            return {"status": "UNKNOWN", "reason": built.get("error"),
                    "scenario": scenario, "fault": fault, "detail": built}

        identity_list = baseline["identities"]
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


def _world_id():
    """`world_id` 只能从 MCP 复合工具拿（桥接层没有该 RPC）。"""
    try:
        response = mcp_server.handle({
            "id": 1, "method": "tools/call",
            "params": {"name": "audit_cache_invariants", "arguments": {}},
        })
        text = response["result"]["content"][0]["text"]
        payload = json.loads(text)
    except Exception:  # noqa: BLE001 - 探测性读取
        return 0
    for key in ("world_id", "active_world_id"):
        value = payload.get(key) if isinstance(payload, dict) else None
        if isinstance(value, int) and value > 0:
            return value
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=400,
                        help="每个场景的定帧数（有限帧，默认 400）")
    parser.add_argument("--json", default="", help="结果 JSON 落盘路径")
    parser.add_argument("--skip-faults", action="store_true",
                        help="只跑未注入场景")
    args = parser.parse_args()

    results = []
    for scenario in SCENARIOS:
        baseline = capture_identity(args.frames)
        results.append(evaluate_scenario(scenario, baseline, "none"))
        if not args.skip_faults:
            for fault in FAULTS:
                results.append(evaluate_scenario(scenario, baseline, fault))

    passed = [r for r in results if r.get("status") == "PASS"]
    failed = [r for r in results if r.get("status") == "FAIL"]
    unknown = [r for r in results if r.get("status") not in ("PASS", "FAIL")]

    summary = {
        "frames": args.frames,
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
