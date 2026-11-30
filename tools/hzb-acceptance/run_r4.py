#!/usr/bin/env python3
"""R4-GPU / U8 实机同步回归（W5）。

有限帧 two_phase 会话 → 取整帧 SyncTrace（R6 按 capture 翻页）→ 离线审计
（use 声明 vs 实际 barrier）+ render_health。目的：

  1. 确认 R1 翻转后，**已声明读**的 WAR 由计划真实发出（declared_use_present）；
  2. 确认采集完整（recorded / 无丢事件 / 无截断），提交状态如实；
  3. 记录 U8 缺口：part-history / indirect 的 BDA 隐式读**未声明**，计划不覆盖，
     手动/清零屏障按 range-model §7.5.4 结论**保留**（本 harness 不删屏障）。

shadow 路径与主路径同构、共享同一批 buffer（§7.5.4），同帧 SyncTrace 一并审计。

退出码：0 = 审计 PASS（声明覆盖完整、无 FAIL）；2 = UNKNOWN（证据不足）；1 = FAIL。
本项**不**以“无 validation 错误”冒充 U8 已证明——U8 跨帧 WAR 仍判 UNKNOWN（屏障保留）。

前置：SyncTrace 通道默认关闭，须临时置仓库根 `ULRE_DEBUG.toml` 的
`channels.vksync=true`（跑完还原；该开关不随验收提交）。否则审计报
`sync_trace_channel_disabled` ⇒ UNKNOWN。

用法：
    python tools/hzb-acceptance/run_r4.py --frames 600 --json out/r4.json
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ulre-mcp-server"))
sys.path.insert(0, str(ROOT / "tools" / "hzb-acceptance"))

import mcp_server  # noqa: E402
from run_d7 import fixture_env, launch_fixture  # noqa: E402

READY_TIMEOUT_S = 30.0


def wait_bridge_ready(process, timeout_s=READY_TIMEOUT_S):
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        if process.poll() is not None:
            return {"valid": False, "error": "process_exited",
                    "detail": f"exit={process.returncode}"}
        health = mcp_server.call_engine("get_render_health", {})
        if isinstance(health, dict) and health.get("valid"):
            return health
        time.sleep(0.5)
    return {"valid": False, "error": "bridge_not_ready"}


def audit_session(frames: int, scenario: str, log_name: str):
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    if not exe.exists():
        return {"status": "UNKNOWN", "reason": "fixture_not_built"}
    env = fixture_env(frames, scenario=scenario, hzb_mode="two_phase")
    env["CAF_STATIC"] = "1"
    process, logf = launch_fixture(exe, env, ROOT / "out" / log_name)
    try:
        health = wait_bridge_ready(process)
        if not health.get("valid"):
            return {"status": "UNKNOWN", "reason": health.get("error"),
                    "detail": health.get("detail")}
        # 让若干帧自然提交后再取最新帧 SyncTrace（录制成功≠GPU 退休，审计如实标注）。
        time.sleep(1.0)
        meta, entries, error = mcp_server.fetch_sync_trace_pages({})
        if error is not None:
            return {"status": "UNKNOWN", "reason": "sync_trace_unavailable",
                    "detail": error}
        audit = mcp_server.audit_sync_trace_entries(meta, entries)
        findings = audit.get("findings", [])
        gate = audit.get("status", "UNKNOWN")
        return {
            "status": gate,
            "scenario": scenario,
            "capture_id": meta.get("capture_id"),
            "schema_version": meta.get("schema_version"),
            "record_status": meta.get("record_status"),
            "submit_status": meta.get("submit_status"),
            "entry_count": len(entries),
            "use_count": audit.get("use_count"),
            "barrier_count": audit.get("barrier_count"),
            "findings": findings,
            "render_health": health,
        }
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
        logf.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=600)
    parser.add_argument("--json", default="")
    args = parser.parse_args()

    # 主视图（E1 静态）+ 动态遮挡（E3，含 shadow scope 同帧补画）各一审。
    sessions = {
        "main_E1": audit_session(args.frames, "E1", "r4-main.log"),
        "dynamic_E3": audit_session(args.frames, "E3", "r4-e3.log"),
    }
    statuses = [s["status"] for s in sessions.values()]
    if "FAIL" in statuses:
        gate = "FAIL"
    elif "UNKNOWN" in statuses:
        gate = "UNKNOWN"
    else:
        gate = "PASS"
    summary = {
        "backend": "Vulkan",
        "frames": args.frames,
        "sessions": sessions,
        "gate": gate,
        "u8_disposition": "barriers_retained",
        "u8_note": ("part-history/indirect 的 BDA 隐式读未声明，跨帧 WAR/RAW 未证明"
                    "（range-model §7.5.4）；手动/清零屏障保留，修复菜单待 GPU 验收择一验证。"),
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    if args.json:
        Path(args.json).parent.mkdir(parents=True, exist_ok=True)
        Path(args.json).write_text(
            json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    return {"PASS": 0, "FAIL": 1, "UNKNOWN": 2}[gate]


if __name__ == "__main__":
    raise SystemExit(main())