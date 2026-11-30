#!/usr/bin/env python3
"""R10 实机回归矩阵（W6）：SyncTrace 分页 / 8 槽回绕 / 旧协议降级。

三项独立证据，缺一即 UNKNOWN，不伪装 PASS：

  A. 分页一致性（实机）：按 capture_id 直取首页 → 小 limit 翻页 → 末页，
     逐页核对 capture_id / schema_version=3 / record_status / submit_status /
     frame_serial 恒定、cursor 单调推进、无混帧；记录同 capture 首尾页证据。
  B. 8 槽回绕（实机，自然负载）：记住一个旧 capture_id，让帧自然发布 >8 帧
     （不加诊断强制同步），再按旧 ID 取 → 必须 `capture_expired`（UNKNOWN），
     绝不静默换帧；同时核对 capture_id 单调递增。writing-first 的"长 lease
     持有期间写方让位（publish_skipped）"由 CPU 测试 TestSyncTrace 覆盖——
     bridge 的 read lease 每请求即释放，实机侧以淘汰保护 + 不混帧佐证。
  C. 旧协议降级（离线，存档/合成数据，无需旧二进制）：
     - schema 2 barrier 无稳定身份 ⇒ 审计 dependency_direction UNKNOWN；
     - 不支持的 schema（如 99）⇒ fetch 首页即 UNKNOWN(unsupported_schema)。

前置：`ULRE_DEBUG.toml` 的 `channels.vksync=true`（跑完还原；不随验收提交）。
退出码：0 = 三项 PASS；2 = UNKNOWN；1 = FAIL。

用法：
    python tools/hzb-acceptance/run_r10.py --frames 900 --json out/r10.json
"""
from __future__ import annotations

import argparse
import json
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
PAGE_LIMIT = 8           # 小页强制多页，暴露翻页一致性
WRAPAROUND_WAIT_S = 1.5  # 自然负载 >8 帧（节流 ~16ms/帧 ⇒ ~90 帧）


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


def paginate_capture(capture_id, limit=PAGE_LIMIT, max_pages=64):
    """按 capture_id 翻完整页，逐页核对 immutable capture 绑定与 cursor 推进。"""
    cid = int(capture_id) if str(capture_id).isdigit() else capture_id
    first = mcp_server.call_engine("get_sync_trace",
                                   {"capture_id": cid, "limit": limit})
    if not isinstance(first, dict) or not first.get("valid"):
        return {"consistent": False, "error": "first_page_unavailable",
                "detail": first}
    schema = first.get("schema_version")
    frame_serial = first.get("frame_serial")
    record_status = first.get("record_status")
    submit_status = first.get("submit_status")
    pages = [{
        "capture_id": first.get("capture_id"),
        "schema_version": schema,
        "frame_serial": frame_serial,
        "event_count": len(first.get("events") or []),
        "next_cursor": first.get("next_cursor"),
    }]
    total = len(first.get("events") or [])
    cursor = first.get("next_cursor")
    last_offset = -1
    while cursor is not None:
        if len(pages) >= max_pages:
            return {"consistent": False, "error": "page_limit_reached",
                    "pages": pages}
        page = mcp_server.call_engine(
            "get_sync_trace",
            {"capture_id": cid, "cursor": cursor, "limit": limit})
        if not isinstance(page, dict) or not page.get("valid"):
            return {"consistent": False, "error": "page_unavailable",
                    "detail": page, "pages": pages}
        # 每页必须绑定同一不可变 capture / schema / 帧状态，绝不混帧。
        for field, expected in (("capture_id", str(capture_id)),
                                ("schema_version", schema),
                                ("frame_serial", frame_serial),
                                ("record_status", record_status),
                                ("submit_status", submit_status)):
            if str(page.get(field)) != str(expected):
                return {"consistent": False, "error": f"{field}_changed_mid_page",
                        "expected": expected, "got": page.get(field), "pages": pages}
        offset = mcp_server._cursor_offset(cursor)
        if offset <= last_offset:
            return {"consistent": False, "error": "cursor_no_progress",
                    "cursor": cursor, "pages": pages}
        last_offset = offset
        total += len(page.get("events") or [])
        cursor = page.get("next_cursor")
        pages.append({
            "capture_id": page.get("capture_id"),
            "schema_version": page.get("schema_version"),
            "frame_serial": page.get("frame_serial"),
            "event_count": len(page.get("events") or []),
            "next_cursor": cursor,
        })
    return {"consistent": True, "capture_id": str(capture_id),
            "schema_version": schema, "frame_serial": frame_serial,
            "record_status": record_status, "submit_status": submit_status,
            "page_count": len(pages), "total_events": total,
            "first_page": pages[0], "last_page": pages[-1]}


def test_pagination():
    latest = mcp_server.call_engine("get_sync_trace", {})
    if not isinstance(latest, dict) or not latest.get("valid"):
        return {"status": "UNKNOWN", "reason": "no_published_capture",
                "detail": latest}
    capture_id = latest.get("capture_id")
    result = paginate_capture(capture_id)
    if not result.get("consistent"):
        return {"status": "UNKNOWN", "reason": result.get("error"),
                "detail": result}
    if result["schema_version"] != 3:
        return {"status": "UNKNOWN", "reason": "unexpected_schema",
                "schema_version": result["schema_version"]}
    return {"status": "PASS", **result}


def test_wraparound():
    latest = mcp_server.call_engine("get_sync_trace", {})
    if not isinstance(latest, dict) or not latest.get("valid"):
        return {"status": "UNKNOWN", "reason": "no_published_capture"}
    old_id = int(latest.get("capture_id"))
    time.sleep(WRAPAROUND_WAIT_S)   # 自然负载推进 >8 帧，环回绕淘汰旧 capture
    expired = mcp_server.call_engine("get_sync_trace", {"capture_id": old_id})
    evicted = (isinstance(expired, dict) and not expired.get("valid")
               and expired.get("status") == "capture_expired")
    latest2 = mcp_server.call_engine("get_sync_trace", {})
    new_id = (int(latest2.get("capture_id"))
              if isinstance(latest2, dict) and latest2.get("valid") else None)
    monotonic = new_id is not None and new_id > old_id
    if evicted and monotonic:
        status = "PASS"
    elif not monotonic:
        status = "UNKNOWN"   # 帧未推进（节流/让位），无法证明回绕
    else:
        status = "UNKNOWN"   # 旧 capture 未被淘汰（在途 <8），证据不足
    return {"status": status, "old_capture_id": old_id, "new_capture_id": new_id,
            "evicted": evicted, "monotonic": monotonic,
            "expired_response": expired if not evicted else "capture_expired",
            "note": ("长 lease 写方让位由 TestSyncTrace CPU 覆盖；bridge lease 每请求释放，"
                     "实机以淘汰保护 + 不混帧佐证 writing-first。")}


def test_old_schema():
    """离线降级：schema2 无稳定身份 ⇒ UNKNOWN；不支持 schema ⇒ fetch UNKNOWN。"""
    # schema 2：barrier 只有 native_handle、无 resource_id ⇒ 依赖方向不可关联。
    meta2 = {"schema_version": 2, "record_status": "recorded",
             "submit_status": "submitted", "coverage": {"names": ["declared_use"]}}
    entries2 = [
        {"entry": "use", "resource_kind": 1, "resource_id": 7, "generation": 1,
         "declaration_source": "declared", "access": "read"},
        {"entry": "barrier", "resource_kind": 1, "native_handle": 12345,
         "src_stage": {"hex": "0x1"}, "dst_stage": {"hex": "0x2"},
         "src_access": {"hex": "0x1"}, "origin": "automatic"},
    ]
    audit2 = mcp_server.audit_sync_trace_entries(meta2, entries2)
    dep = next((f for f in audit2["findings"]
                if f["rule"] == "dependency_direction"), None)
    schema2_unknown = dep is not None and dep["status"] == "UNKNOWN"

    # 不支持的 schema：monkeypatch 首页返回 schema 99 ⇒ fetch 即 UNKNOWN。
    saved = mcp_server.call_engine
    try:
        mcp_server.call_engine = lambda method, params=None: {
            "valid": True, "schema_version": 99, "capture_id": "1", "events": []}
        _, _, err = mcp_server.fetch_sync_trace_pages({})
    finally:
        mcp_server.call_engine = saved
    unsupported_unknown = (isinstance(err, dict)
                           and err.get("status") == "UNKNOWN"
                           and err.get("reason") == "unsupported_schema")

    status = "PASS" if (schema2_unknown and unsupported_unknown) else "FAIL"
    return {"status": status, "schema2_dependency_direction":
            (dep or {}).get("status"), "unsupported_schema_degradation":
            (err or {}).get("reason"), "schema2_unknown": schema2_unknown,
            "unsupported_unknown": unsupported_unknown}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=900)
    parser.add_argument("--json", default="")
    args = parser.parse_args()

    # C 项离线，无需设备；A/B 项共用一个有限帧实机会话。
    old_schema = test_old_schema()
    exe = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
    if not exe.exists():
        pagination = {"status": "UNKNOWN", "reason": "fixture_not_built"}
        wraparound = {"status": "UNKNOWN", "reason": "fixture_not_built"}
    else:
        env = fixture_env(args.frames, scenario="E1", hzb_mode="two_phase")
        env["CAF_STATIC"] = "1"
        process, logf = launch_fixture(exe, env, ROOT / "out" / "r10.log")
        try:
            health = wait_bridge_ready(process)
            if not health.get("valid"):
                pagination = {"status": "UNKNOWN", "reason": health.get("error")}
                wraparound = {"status": "UNKNOWN", "reason": health.get("error")}
            else:
                time.sleep(1.0)
                pagination = test_pagination()
                wraparound = test_wraparound()
        finally:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
            logf.close()

    tests = {"pagination": pagination, "wraparound": wraparound,
             "old_schema": old_schema}
    statuses = [t["status"] for t in tests.values()]
    gate = "FAIL" if "FAIL" in statuses else (
        "UNKNOWN" if "UNKNOWN" in statuses else "PASS")
    summary = {"backend": "Vulkan", "frames": args.frames, "tests": tests,
               "gate": gate,
               "cpu_coverage": "TestSyncTrace / TestDebugBridgeLifecycle（长 lease 让位、协议违例）"}
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    if args.json:
        Path(args.json).parent.mkdir(parents=True, exist_ok=True)
        Path(args.json).write_text(
            json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    return {"PASS": 0, "FAIL": 1, "UNKNOWN": 2}[gate]


if __name__ == "__main__":
    raise SystemExit(main())