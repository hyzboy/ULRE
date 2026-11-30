#!/usr/bin/env python3
"""D4 双时机 HZB 真实深度对拍（W2）。

证明 GPU HZB 归约核（`hzb_reduce.comp`）在真实设备深度上与 CPU 诊断 oracle
（`HZBDiagnosticOracle::Build`）逐 texel 位精确一致。early/final 两个调度时机
共用同一归约核（仅源深度不同），故对归约核的位精确证明同时覆盖两个时机的数学；
时机间的调度/同步差异属 R4/W5 范畴，本门禁不伪造分离时机抓帧。

证据链（缺一环只能 UNKNOWN）：

  1. 启动 `CullAcceptanceFixture`（有限帧 + 帧节流，DebugBridge 已由
     仓库根 `ULRE_DEBUG.toml` 的 `debugbridge=true` 开启）；
  2. `list_capture_buffers` 找到 `GPUCullSystem.HZBDepth`（r32f_ssbo，
     ceil_half_mip_chain，带 width/height/mip_count/reversed_z）；
  3. `capture_buffer` 分块（单次 ≤4MiB）读回整条 mip 链 → 拼接原始 float dump；
     缓冲抓帧带 `source_frame_serial`，保证全 mip 同帧；
  4. 调 `HZBOracleCompare.exe <dump> <w> <h> <mips> <reversed_z> <json>`：
     以 mip0 为 oracle 源重建金字塔，逐 mip/texel 按 IEEE-754 位模式比对。

合成负例门禁：`HZBOracleCompare --selftest`（5×3 奇数分辨率金字塔，注入
wrong-mip / NaN / 奇数末级 / 尺寸自洽 四类负例，全部须被检出）。

退出码：0 = 全部 match（含 selftest 通过）；1 = 有位不一致；2 = 证据不足。

用法：
    python tools/hzb-acceptance/run_d4.py --frames 400 --json out/d4.json
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(ROOT / "tools" / "ulre-mcp-server"))

import mcp_server  # noqa: E402
from run_d7 import (  # noqa: E402
    fixture_env, launch_fixture, _world_id, scenario_frame_budget,
)

HZB_BUFFER_NAME = "GPUCullSystem.HZBDepth"
FIXTURE_EXE = ROOT / "build" / "out" / "Windows_64_Release" / "CullAcceptanceFixture.exe"
COMPARATOR_EXE = ROOT / "build" / "out" / "Windows_64_Release" / "HZBOracleCompare.exe"
CAPTURE_CHUNK_BYTES = 4194304          # capture_buffer 单次 size 上限（mcp_server）
BUFFER_READY_TIMEOUT_S = 30.0
CAPTURE_TIMEOUT_S = 30.0
WORLD_READY_TIMEOUT_S = 20.0


def _resolve_dump(path: str) -> Path:
    p = Path(path)
    if p.is_absolute():
        return p
    cand = ROOT / p
    return cand if cand.exists() else p


def run_selftest() -> dict:
    """合成负例门禁：comparator --selftest 须 exit 0（四类负例全检出）。"""
    if not COMPARATOR_EXE.exists():
        return {"status": "UNKNOWN", "error": "comparator_not_built"}
    proc = subprocess.run([str(COMPARATOR_EXE), "--selftest"],
                          capture_output=True, text=True, cwd=str(ROOT))
    return {
        "status": "PASS" if proc.returncode == 0 else "FAIL",
        "exit_code": proc.returncode,
        "stdout": proc.stdout.strip()[-2000:],
        "stderr": proc.stderr.strip()[-2000:],
    }


def find_hzb_buffer(timeout_s: float) -> dict:
    """轮询 list_capture_buffers 直到 HZBDepth 可用（available=true）。"""
    deadline = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < deadline:
        payload = mcp_server.call_engine("list_capture_buffers", {})
        buffers = payload.get("buffers") if isinstance(payload, dict) else None
        if isinstance(buffers, list):
            for buf in buffers:
                if buf.get("name") == HZB_BUFFER_NAME:
                    last = buf
                    if buf.get("available") and buf.get("mip_count"):
                        return {"valid": True, "buffer": buf}
        time.sleep(0.2)
    return {"valid": False, "error": "hzb_buffer_unavailable", "last": last}


def _wait_capture(request_id: int, timeout_s: float) -> dict:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        payload = mcp_server.call_engine("get_capture_status",
                                         {"request_id": request_id})
        if not isinstance(payload, dict):
            time.sleep(0.1)
            continue
        state = payload.get("state")
        if state == "succeeded":
            return {"valid": True, "result": payload}
        if state in ("failed", "cancelled", "empty"):
            return {"valid": False, "error": f"capture_{state}",
                    "detail": payload.get("error")}
        time.sleep(0.1)
    return {"valid": False, "error": "capture_timeout"}


def capture_hzb_dump(resource_id: int, size: int, out_bin: Path) -> dict:
    """分块读回整条 HZB mip 链并拼接为单一原始 float dump。"""
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    chunks = []
    frame_serials = set()
    offset = 0
    while offset < size:
        length = min(CAPTURE_CHUNK_BYTES, size - offset)
        req = mcp_server.call_engine("capture_buffer", {
            "resource_id": resource_id, "offset": offset, "size": length})
        if not isinstance(req, dict) or not req.get("request_id"):
            return {"valid": False, "error": "capture_request_failed",
                    "detail": req}
        waited = _wait_capture(int(req["request_id"]), CAPTURE_TIMEOUT_S)
        if not waited["valid"]:
            return waited
        result = waited["result"]
        dump = result.get("dump_path")
        if not dump:
            return {"valid": False, "error": "capture_no_dump_path"}
        data = _resolve_dump(dump).read_bytes()
        if len(data) != length:
            return {"valid": False, "error": "capture_chunk_size_mismatch",
                    "expected": length, "actual": len(data)}
        chunks.append(data)
        serial = result.get("source_frame_serial")
        if isinstance(serial, int):
            frame_serials.add(serial)
        offset += length
    blob = b"".join(chunks)
    if len(blob) != size:
        return {"valid": False, "error": "capture_total_size_mismatch",
                "expected": size, "actual": len(blob)}
    out_bin.write_bytes(blob)
    return {"valid": True, "bytes": len(blob),
            "source_frame_serials": sorted(frame_serials),
            "same_frame": len(frame_serials) <= 1}


def run_comparator(dump: Path, width: int, height: int, mip_count: int,
                   reversed_z: bool, json_out: Path) -> dict:
    if not COMPARATOR_EXE.exists():
        return {"status": "UNKNOWN", "error": "comparator_not_built"}
    proc = subprocess.run(
        [str(COMPARATOR_EXE), str(dump), str(width), str(height),
         str(mip_count), "1" if reversed_z else "0", str(json_out)],
        capture_output=True, text=True, cwd=str(ROOT))
    parsed = None
    if json_out.exists():
        try:
            parsed = json.loads(json_out.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            return {"status": "UNKNOWN", "error": "comparator_json_invalid",
                    "detail": str(exc), "exit_code": proc.returncode}
    if parsed is None:
        return {"status": "UNKNOWN", "error": "comparator_json_missing",
                "exit_code": proc.returncode}
    if proc.returncode == 0:
        status = "PASS"
    elif proc.returncode == 1:
        status = "FAIL"
    else:
        status = "UNKNOWN"
    return {"status": status, "exit_code": proc.returncode, "compare": parsed,
            "stderr": proc.stderr.strip()[-1000:]}


def evaluate_timing(mode: str, label: str, frames: int, budget: int,
                    out_dir: Path, early: bool = False,
                    resolution: tuple = (1024, 576)) -> dict:
    """单时机：启动台架 → 找 HZB 缓冲 → 抓帧 → oracle 位精确比对。

    分辨率默认 1024×576（整链 ≈3.0MB ≤4MiB），保证单次 buffer 抓帧即一帧原子
    读回，避免分块跨帧；奇数分辨率场景用 1023×575 覆盖 ceil-half 末级 clamp。
    """
    result = {"scenario": label, "hzb_mode": mode, "status": "UNKNOWN",
              "requested_resolution": list(resolution)}
    if not FIXTURE_EXE.exists():
        result["error"] = "fixture_not_built"
        return result
    env = fixture_env(budget, scenario="E1", hzb_mode=mode)
    env["CAF_STATIC"] = "1"
    env["CAF_WIDTH"] = str(resolution[0])
    env["CAF_HEIGHT"] = str(resolution[1])
    log_path = out_dir / f"d4_{label}.log"
    process, logf = launch_fixture(FIXTURE_EXE, env, log_path)
    try:
        deadline = time.monotonic() + WORLD_READY_TIMEOUT_S
        world = 0
        while time.monotonic() < deadline:
            if process.poll() is not None:
                result["error"] = "fixture_exited_before_world_ready"
                return result
            world = _world_id()
            if world:
                break
            time.sleep(0.2)
        if not world:
            result["error"] = "world_unavailable"
            return result
        result["world_id"] = world

        # first_frame 边例：不热身立即找缓冲；首帧深度未就绪 → 缓冲未登记 → UNKNOWN。
        if not early:
            time.sleep(2.0)
        found = find_hzb_buffer(BUFFER_READY_TIMEOUT_S if not early else 3.0)
        if not found["valid"]:
            result["error"] = found.get("error")
            result["detail"] = found.get("last")
            return result
        buf = found["buffer"]
        width = int(buf["width"])
        height = int(buf["height"])
        mip_count = int(buf["mip_count"])
        reversed_z = bool(buf.get("reversed_z"))
        size = int(buf["size"])
        result.update({"width": width, "height": height,
                       "mip_count": mip_count, "reversed_z": reversed_z,
                       "buffer_bytes": size})

        dump = out_dir / f"d4_{label}_hzb.bin"
        cap = capture_hzb_dump(int(buf["resource_id"]), size, dump)
        if not cap["valid"]:
            result["error"] = cap.get("error")
            result["detail"] = cap.get("detail")
            return result
        result["source_frame_serials"] = cap["source_frame_serials"]
        result["same_frame"] = cap["same_frame"]
        if not cap["same_frame"]:
            result["error"] = "capture_cross_frame"
            return result

        json_out = out_dir / f"d4_{label}_compare.json"
        comp = run_comparator(dump, width, height, mip_count, reversed_z,
                              json_out)
        result["comparator_exit"] = comp.get("exit_code")
        result["compare"] = comp.get("compare")
        if comp.get("error"):
            result["error"] = comp["error"]
            result["detail"] = comp.get("detail")
            return result
        result["status"] = comp["status"]
        return result
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
        logf.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=400)
    parser.add_argument("--scenario-frames", type=int, default=0)
    parser.add_argument("--json", default="")
    parser.add_argument("--out-dir", default="out/d4")
    args = parser.parse_args()

    budget = scenario_frame_budget(args.frames, args.scenario_frames or None)
    out_dir = ROOT / args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    selftest = run_selftest()
    timings = [
        evaluate_timing("single", "single_normal", args.frames, budget,
                        out_dir, resolution=(1024, 576)),
        evaluate_timing("two_phase", "two_phase_normal", args.frames, budget,
                        out_dir, resolution=(1024, 576)),
        evaluate_timing("single", "odd_resolution", args.frames, budget,
                        out_dir, resolution=(1023, 575)),
        evaluate_timing("single", "first_frame_edge", args.frames, budget,
                        out_dir, early=True, resolution=(1024, 576)),
    ]

    # first_frame 边例的预期就是 UNKNOWN（首帧深度未就绪），不计入门禁失败。
    gated = [t for t in timings if t["scenario"] != "first_frame_edge"]
    all_results = [selftest] + gated
    failed = [r for r in all_results if r.get("status") == "FAIL"]
    unknown = [r for r in all_results if r.get("status") == "UNKNOWN"]
    passed = [r for r in all_results if r.get("status") == "PASS"]

    summary = {
        "frames": args.frames,
        "scenario_frames": budget,
        "selftest": selftest,
        "timings": timings,
        "counts": {"pass": len(passed), "fail": len(failed),
                   "unknown": len(unknown)},
        "gate": "PASS" if len(passed) == len(all_results) else (
            "FAIL" if failed else "UNKNOWN"),
        "note": ("early/final 共用同一归约核，位精确证明覆盖两时机数学；"
                 "奇数分辨率末级 clamp 由 selftest(5×3) 与 "
                 "TestHZBDiagnosticOracle 单元级覆盖；时机调度差异属 R4/W5。"),
    }
    text = json.dumps(summary, indent=2, ensure_ascii=False)
    print(text)
    if args.json:
        jp = Path(args.json)
        if not jp.is_absolute():
            jp = ROOT / jp
        jp.parent.mkdir(parents=True, exist_ok=True)
        jp.write_text(text, encoding="utf-8")

    if failed:
        return 1
    if unknown:
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())