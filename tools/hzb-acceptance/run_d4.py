#!/usr/bin/env python3
"""D4 双时机 HZB 独立源真实深度对拍（W2）。

证明 GPU HZB 归约核（`hzb_reduce.comp`）在真实设备深度上与 CPU 诊断 oracle
（`HZBDiagnosticOracle::Build`）逐 texel 位精确一致。**oracle 源是独立抓取的真实
场景深度附件，而非被测 HZB 链自身的 mip0**——旧做法用被测 mip0 重建其余层，只能
证明链内自洽，mip0 整体偏离真实深度时仍会误 PASS；现以独立源构造 oracle 并与整条
捕获链（含 mip0）逐位比对，mip0 偏离会被检出。

early/final 是两个**独立调度时机**，各自抓帧并绑定真实 frame_serial / world_id /
资源代际（resource_generation）；不再以「共用归约核」论述替代分离时机证据。缺任何
帧关联、跨帧/跨世界/跨代、或独立源不可得，只能 UNKNOWN。

证据链（缺一环只能 UNKNOWN）：

  1. 启动 `CullAcceptanceFixture`（有限帧 + 帧节流，DebugBridge 已由
     仓库根 `ULRE_DEBUG.toml` 的 `debugbridge=true` 开启）；
  2. `list_capture_buffers` 找到 `GPUCullSystem.HZBDepth`（r32f_ssbo，
     ceil_half_mip_chain，带 width/height/mip_count/reversed_z）；
  3. `capture_buffer` 分块（单次 ≤4MiB）读回整条 mip 链 → 拼接原始 float dump；
     每块须带有效且一致的 source_frame_serial / source_world_id / resource_generation；
  4. `capture_frame`(depth) 抓真实场景深度附件（独立源），按原生 VkFormat 解包为
     线性 float；其帧身份须与 HZB 链同帧同世界；
  5. 调 `HZBOracleCompare.exe <dump> <source> <w> <h> <mips> <reversed_z> <json>`：
     以独立源构造 oracle 金字塔，与捕获链逐 mip/texel 按 IEEE-754 位模式比对。

合成负例门禁：`HZBOracleCompare --selftest`（5×3 奇数分辨率金字塔，注入
wrong-mip / NaN / 奇数末级 / 尺寸自洽 / 独立源偏离 等负例，全部须被检出）。

退出码：0 = 全部 match（含 selftest 通过且 early/final 双时机独立 PASS）；
1 = 有位不一致；2 = 证据不足。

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
# early 调度时机的独立 HZB 缓冲名。当前引擎每帧只归约一次 final HZB（单一
# GPUCullSystem.HZBDepth），不暴露分离的 early HZB；故 early 时机找不到该缓冲
# 时只能 UNKNOWN，不得用 final HZB 冒充 early 证据。
HZB_EARLY_BUFFER_NAME = "GPUCullSystem.HZBDepth.Early"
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


def find_hzb_buffer(timeout_s: float, name: str = HZB_BUFFER_NAME) -> dict:
    """轮询 list_capture_buffers 直到指定 HZB 缓冲可用（available=true）。"""
    deadline = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < deadline:
        payload = mcp_server.call_engine("list_capture_buffers", {})
        buffers = payload.get("buffers") if isinstance(payload, dict) else None
        if isinstance(buffers, list):
            for buf in buffers:
                if buf.get("name") == name:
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
    world_ids = set()
    generations = set()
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
        # 每块都必须携带有效且一致的帧身份；零记录/缺失/跨帧/跨世界/跨代均不可证明同帧。
        serial = result.get("source_frame_serial")
        world = result.get("source_world_id")
        generation = result.get("resource_generation")
        if not isinstance(serial, int) or serial <= 0:
            return {"valid": False, "error": "capture_missing_frame_serial"}
        if not isinstance(world, int) or world <= 0:
            return {"valid": False, "error": "capture_missing_world_id"}
        if not isinstance(generation, int) or generation <= 0:
            return {"valid": False, "error": "capture_missing_resource_generation"}
        frame_serials.add(serial)
        world_ids.add(world)
        generations.add(generation)
        offset += length
    blob = b"".join(chunks)
    if len(blob) != size:
        return {"valid": False, "error": "capture_total_size_mismatch",
                "expected": size, "actual": len(blob)}
    same_frame = (len(frame_serials) == 1 and len(world_ids) == 1
                  and len(generations) == 1)
    if not same_frame:
        return {"valid": False, "error": "capture_frame_identity_inconsistent",
                "frame_serials": sorted(frame_serials),
                "world_ids": sorted(world_ids),
                "resource_generations": sorted(generations)}
    out_bin.write_bytes(blob)
    return {"valid": True, "bytes": len(blob),
            "source_frame_serials": sorted(frame_serials),
            "same_frame": True,
            "frame_serial": next(iter(frame_serials)),
            "world_id": next(iter(world_ids)),
            "resource_generation": next(iter(generations))}


def _unpack_depth(raw: bytes, width: int, height: int, row_pitch: int,
                  pixel_size: int, vk_format: int):
    """把原生 VkFormat 深度附件 raw 解包为 width*height 线性 float（小端）。

    HZB 归约核以浮点采样深度附件，故独立源 oracle 须用同一线性深度值。
    支持 D32_SFLOAT / D32_SFLOAT_S8_UINT / D24_UNORM_S8_UINT / D16_UNORM(_S8)。
    """
    import struct
    if width <= 0 or height <= 0 or row_pitch < width * pixel_size:
        return None
    if len(raw) < row_pitch * height:
        return None
    values = []
    for y in range(height):
        base = y * row_pitch
        for x in range(width):
            off = base + x * pixel_size
            if vk_format in (126, 130):      # D32_SFLOAT / D32_SFLOAT_S8_UINT
                value = struct.unpack_from("<f", raw, off)[0]
            elif vk_format == 129:           # D24_UNORM_S8_UINT
                word = struct.unpack_from("<I", raw, off)[0]
                value = (word & 0xFFFFFF) / 16777215.0
            elif vk_format in (124, 125):    # D16_UNORM / D16_UNORM_S8_UINT
                value = struct.unpack_from("<H", raw, off)[0] / 65535.0
            else:
                return None
            values.append(value)
    return struct.pack("<%df" % len(values), *values)


def capture_source_depth(out_bin: Path, timeout_s: float) -> dict:
    """抓取真实场景深度附件（独立于被测 HZB 链）作为 oracle 源。

    附件捕获由引擎在真实渲染帧盖章 source_world_id/source_frame_serial，
    与 HZB 缓冲捕获共用同一帧序列号域，供同帧绑定。
    """
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    payload = mcp_server.call_engine("list_capture_targets", {})
    targets = payload.get("targets") if isinstance(payload, dict) else None
    target_id = None
    if isinstance(targets, list):
        for tgt in targets:
            if not isinstance(tgt, dict):
                continue
            attachments = tgt.get("attachments") or []
            if tgt.get("source") == "swapchain" and "depth" in attachments:
                target_id = tgt.get("target_id")
                break
    if not isinstance(target_id, int) or target_id <= 0:
        return {"valid": False, "error": "depth_target_unavailable"}
    req = mcp_server.call_engine("capture_frame",
                                 {"target_id": target_id, "attachment": "depth"})
    request_id = req.get("request_id") if isinstance(req, dict) else None
    if not isinstance(request_id, int):
        return {"valid": False, "error": "source_capture_not_queued", "detail": req}
    waited = _wait_capture(request_id, timeout_s)
    if not waited["valid"]:
        return waited
    result = waited["result"]
    dump = result.get("dump_path")
    if not dump:
        return {"valid": False, "error": "source_capture_no_dump_path"}
    width = result.get("width")
    height = result.get("height")
    row_pitch = result.get("row_pitch")
    pixel_size = result.get("pixel_size")
    vk_format = result.get("format")
    serial = result.get("source_frame_serial")
    world = result.get("source_world_id")
    if not all(isinstance(v, int) and v > 0 for v in
               (width, height, row_pitch, pixel_size, vk_format)):
        return {"valid": False, "error": "source_capture_bad_metadata", "detail": result}
    if not isinstance(serial, int) or serial <= 0:
        return {"valid": False, "error": "source_capture_missing_frame_serial"}
    if not isinstance(world, int) or world <= 0:
        return {"valid": False, "error": "source_capture_missing_world_id"}
    try:
        raw = _resolve_dump(dump).read_bytes()
    except OSError as exc:
        return {"valid": False, "error": "source_capture_read_failed", "detail": str(exc)}
    floats = _unpack_depth(raw, width, height, row_pitch, pixel_size, vk_format)
    if floats is None:
        return {"valid": False, "error": "unsupported_depth_format", "format": vk_format}
    out_bin.write_bytes(floats)
    return {"valid": True, "path": str(out_bin), "width": width, "height": height,
            "frame_serial": serial, "world_id": world, "format": vk_format}


def run_comparator(dump: Path, source: Path, width: int, height: int,
                   mip_count: int, reversed_z: bool, json_out: Path) -> dict:
    if not COMPARATOR_EXE.exists():
        return {"status": "UNKNOWN", "error": "comparator_not_built"}
    proc = subprocess.run(
        [str(COMPARATOR_EXE), str(dump), str(source), str(width), str(height),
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
                    resolution: tuple = (1024, 576), stage: str = "final") -> dict:
    """单时机：启动台架 → 抓独立源深度 + HZB 链 → 同帧绑定 → oracle 位精确比对。

    独立源 = 真实场景深度附件（非被测 HZB mip0）。oracle 由独立源构造，与整条
    捕获链（含 mip0）逐位比对，故 mip0 偏离真实源会被检出（修复链内自洽循环）。
    early/final 为两个独立调度时机，各自抓帧并绑定真实 frame/world/资源代际；
    缺任何关联或跨帧/跨代只能 UNKNOWN。分辨率默认 1024×576（整链 ≈3.0MB ≤4MiB）。
    """
    result = {"scenario": label, "hzb_mode": mode, "stage": stage,
              "status": "UNKNOWN", "requested_resolution": list(resolution)}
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
        # early 时机须用分离的 early HZB 缓冲；引擎当前不暴露 → UNKNOWN（不冒充）。
        buffer_name = HZB_EARLY_BUFFER_NAME if stage == "early" else HZB_BUFFER_NAME
        found = find_hzb_buffer(BUFFER_READY_TIMEOUT_S if not early else 3.0,
                                name=buffer_name)
        if not found["valid"]:
            result["error"] = found.get("error")
            result["detail"] = found.get("last")
            if stage == "early":
                result["error"] = "early_hzb_not_exposed"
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
        result["frame_serial"] = cap["frame_serial"]
        result["resource_generation"] = cap["resource_generation"]
        if not cap["same_frame"]:
            result["error"] = "capture_cross_frame"
            return result

        # 独立源深度（真实场景深度附件），与 HZB 链同帧绑定。
        source_bin = out_dir / f"d4_{label}_source.bin"
        src = capture_source_depth(source_bin, CAPTURE_TIMEOUT_S)
        if not src["valid"]:
            result["error"] = src.get("error")
            result["detail"] = src.get("detail")
            return result
        result["depth_source"] = "independent"
        result["source_format"] = src["format"]
        if (src["frame_serial"] != cap["frame_serial"]
                or src["world_id"] != cap["world_id"]):
            result["same_frame"] = False
            result["error"] = "source_hzb_cross_frame"
            result["detail"] = {"source_frame": src["frame_serial"],
                                "hzb_frame": cap["frame_serial"],
                                "source_world": src["world_id"],
                                "hzb_world": cap["world_id"]}
            return result
        if src["width"] != width or src["height"] != height:
            result["error"] = "source_hzb_resolution_mismatch"
            return result

        json_out = out_dir / f"d4_{label}_compare.json"
        comp = run_comparator(dump, source_bin, width, height, mip_count,
                              reversed_z, json_out)
        result["comparator_exit"] = comp.get("exit_code")
        result["compare"] = comp.get("compare")
        if comp.get("error"):
            result["error"] = comp["error"]
            result["detail"] = comp.get("detail")
            return result
        compare = comp.get("compare") or {}
        result["oracle_independent"] = compare.get("oracle_independent") is True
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
        evaluate_timing("single", "final_single", args.frames, budget,
                        out_dir, resolution=(1024, 576), stage="final"),
        evaluate_timing("two_phase", "final_two_phase", args.frames, budget,
                        out_dir, resolution=(1024, 576), stage="final"),
        evaluate_timing("two_phase", "early_two_phase", args.frames, budget,
                        out_dir, resolution=(1024, 576), stage="early"),
        evaluate_timing("single", "odd_resolution", args.frames, budget,
                        out_dir, resolution=(1023, 575), stage="final"),
        evaluate_timing("single", "first_frame_edge", args.frames, budget,
                        out_dir, early=True, resolution=(1024, 576), stage="final"),
    ]
    for t in timings:
        t["gate_included"] = t["scenario"] != "first_frame_edge"
        print(f"[d4] {t['scenario']} stage={t.get('stage')}: {t['status']} "
              f"({t.get('error') or 'ok'})")

    # first_frame 边例的预期就是 UNKNOWN（首帧深度未就绪），不计入门禁失败。
    gated = [t for t in timings if t["gate_included"]]
    all_results = [selftest] + gated
    failed = [r for r in all_results if r.get("status") == "FAIL"]
    unknown = [r for r in all_results if r.get("status") == "UNKNOWN"]
    passed = [r for r in all_results if r.get("status") == "PASS"]
    # D4 v2：early 与 final 两个独立调度时机都必须各自 PASS（独立源 + 同帧绑定）。
    stages_passed = {t.get("stage") for t in gated if t.get("status") == "PASS"}
    stages_covered = {"early", "final"} <= stages_passed
    gate = "PASS" if (len(passed) == len(all_results) and stages_covered) else (
        "FAIL" if failed else "UNKNOWN")

    summary = {
        "contract_version": 2,
        "frames": args.frames,
        "scenario_frames": budget,
        "selftest": selftest,
        "timings": timings,
        "counts": {"pass": len(passed), "fail": len(failed),
                   "unknown": len(unknown)},
        "stages_covered": sorted(stages_passed & {"early", "final"}),
        "gate": gate,
        "note": ("独立源 oracle：oracle 由真实场景深度附件（非被测 HZB mip0）构造，"
                 "与整条捕获链含 mip0 逐位比对，mip0 偏离真实源会被检出。"
                 "early/final 为两个独立调度时机，各自抓帧并绑定真实 "
                 "frame_serial/world_id/资源代际；缺关联或跨帧/跨代只能 UNKNOWN。"
                 "奇数分辨率末级 clamp 由 selftest(5×3) 与 "
                 "TestHZBDiagnosticOracle 单元级覆盖。"),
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