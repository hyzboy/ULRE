#!/usr/bin/env python3
"""P5-C 三模式 GPU 基准（off / single / two_phase）。

跑法固定：`GPUModelChessboard` + `CB_STATIC=1` + `CB_HZB_BENCH=1` + 定帧，
解析 `[HZB_BENCH]` 行，算 `NetGain = T_single - T_two_phase` 与 fragment 降幅。

证据口径（**严格**）：
- 任一模式下出现 `[HZB_BENCH] unavailable` ⇒ 该项无证据，`valid=false`；
- `NetGain > 0` 且 two_phase fragment 调用数低于 single ⇒ 该项 `valid=true`。

用法：
    python tools/hzb-acceptance/bench.py --frames 60
    python tools/hzb-acceptance/bench.py --json out/bench.json
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EXE = ROOT / "build" / "out" / "Windows_64_Release" / "GPUModelChessboard.exe"
MODES = ("off", "single", "two_phase")

HEADER_RE = re.compile(
    r"^\[HZB_BENCH\] mode=(?P<mode>\S+) frames=(?P<frames>\d+) sample=(?P<sample>\d+) "
    r"total_gpu_ms=(?P<total>[0-9.]+) passes=(?P<passes>\d+) "
    r"partial=(?P<partial>\d+) dropped=(?P<dropped>\d+)$")
PASS_RE = re.compile(
    r"^\[HZB_BENCH\] pass=(?P<name>\S+) gpu_ms=(?P<gpu>[0-9.]+) "
    r"fragments=(?P<frag>\d+) compute=(?P<comp>\d+) task=(?P<task>\d+) mesh=(?P<mesh>\d+)$")


def run_mode(mode: str, frames: int):
    if not EXE.exists():
        return {"valid": False, "error": "example_not_built"}
    env = dict(os.environ)
    env.update({
        "CB_FRAMES": str(frames),
        "CB_HZB_BENCH": "1",
        "CB_STATIC": "1",
        "ULRE_HZB_MODE": mode,
    })
    completed = subprocess.run(
        [str(EXE)], cwd=str(ROOT), env=env, capture_output=True, text=True,
        timeout=max(120, frames * 4))
    lines = (completed.stdout or "") + (completed.stderr or "")
    result = {"valid": False, "mode": mode, "exit_code": completed.returncode,
              "passes": {}}
    for line in lines.splitlines():
        if "unavailable" in line and line.startswith("[HZB_BENCH]"):
            result["error"] = "no_gpu_history"
            return result
        header = HEADER_RE.match(line.strip())
        if header:
            result["frames"] = int(header.group("frames"))
            result["sample"] = int(header.group("sample"))
            result["total_gpu_ms"] = float(header.group("total"))
            result["pass_count"] = int(header.group("passes"))
            result["partial"] = int(header.group("partial"))
            result["dropped"] = int(header.group("dropped"))
            # 完整样本：窗口内无 partial 强收帧、无丢弃 pass（P2 严格口径）。
            result["complete"] = (result["partial"] == 0 and result["dropped"] == 0)
            result["valid"] = True
            continue
        entry = PASS_RE.match(line.strip())
        if entry:
            result["passes"][entry.group("name")] = {
                "gpu_ms": float(entry.group("gpu")),
                "fragments": int(entry.group("frag")),
                "compute": int(entry.group("comp")),
                "task": int(entry.group("task")),
                "mesh": int(entry.group("mesh")),
            }
    if not result["valid"] and "error" not in result:
        result["error"] = "no_bench_output"
    return result


def fragment_total(run):
    return sum(pass_metrics["fragments"] for pass_metrics in run["passes"].values())


def aggregate_samples(samples: list) -> dict:
    """对若干完整样本求均值（total_gpu_ms 与逐 pass 指标），作为该模式证据。"""
    n = len(samples)
    total = sum(s["total_gpu_ms"] for s in samples) / n
    pass_names = sorted({name for s in samples for name in s["passes"]})
    passes = {}
    for name in pass_names:
        vals = [s["passes"][name] for s in samples if name in s["passes"]]
        m = len(vals)
        passes[name] = {
            key: sum(v[key] for v in vals) / m
            for key in ("gpu_ms", "fragments", "compute", "task", "mesh")
        }
    return {"total_gpu_ms": total, "passes": passes, "pass_count": len(passes)}


def collect_mode(mode: str, frames: int, rounds: int, min_complete: int) -> dict:
    """跑 rounds 轮，只保留完整样本（partial==0 && dropped==0）；不足配额 → UNKNOWN。"""
    samples = [run_mode(mode, frames) for _ in range(rounds)]
    complete = [s for s in samples if s.get("valid") and s.get("complete")]
    if len(complete) < min_complete:
        return {"valid": False, "mode": mode, "passes": {},
                "error": "insufficient_complete_samples",
                "complete_samples": len(complete), "rounds": rounds,
                "min_complete": min_complete}
    agg = aggregate_samples(complete)
    agg.update({"valid": True, "mode": mode, "complete_samples": len(complete),
                "rounds": rounds})
    return agg


def evaluate(runs: dict):
    off, single, two_phase = (runs[mode] for mode in MODES)
    net_gain_ms = None
    fragment_drop = None
    if single.get("valid") and two_phase.get("valid"):
        net_gain_ms = single["total_gpu_ms"] - two_phase["total_gpu_ms"]
        base_fragments = fragment_total(single)
        if base_fragments > 0:
            fragment_drop = 1.0 - fragment_total(two_phase) / base_fragments
    return {
        "net_gain_ms": net_gain_ms,
        "fragment_drop_ratio": fragment_drop,
        "performance_gain_valid": bool(net_gain_ms is not None and net_gain_ms > 0.0),
        "evidence_complete": all(runs[mode].get("valid") for mode in MODES),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=60)
    parser.add_argument("--rounds", type=int, default=3,
                        help="每模式测量轮数（默认 3）")
    parser.add_argument("--min-complete", type=int, default=3,
                        help="每模式所需完整样本配额（默认 3，不足→UNKNOWN）")
    parser.add_argument("--json", default="")
    args = parser.parse_args()

    runs = {mode: collect_mode(mode, args.frames, args.rounds, args.min_complete)
            for mode in MODES}
    metrics = evaluate(runs)
    # 门禁三态：证据齐全且净收益>0 且 fragment 下降 → PASS；任一模式无完整证据 → UNKNOWN；
    # 证据齐全但无净收益/fragment 未降 → FAIL。
    if not metrics["evidence_complete"]:
        gate = "UNKNOWN"
    elif metrics["performance_gain_valid"] and (metrics["fragment_drop_ratio"] or 0) > 0:
        gate = "PASS"
    else:
        gate = "FAIL"
    summary = {
        "backend": "Vulkan",
        "resolution": "1280x720",
        "frames": args.frames,
        "rounds": args.rounds,
        "min_complete": args.min_complete,
        "runs": runs,
        "metrics": metrics,
        "gate": gate,
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    if args.json:
        Path(args.json).parent.mkdir(parents=True, exist_ok=True)
        Path(args.json).write_text(
            json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    return 0 if gate == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
