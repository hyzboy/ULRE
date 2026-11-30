#!/usr/bin/env python3
"""P3 生产证据生成器与默认值门禁（W7）。

读 D7 / D4 / bench 三份结果 JSON，**五项证据全绿才**把
`HZBProductionEvidenceBaseline.generated.h` 写成全 true（门禁开 ⇒ 允许
`SelectDefaultHZBMode` 切两阶段）；任何一项 UNKNOWN/FAIL ⇒ **五项全 false**
（门禁关 ⇒ 保持 `Single`），并在头注释与报告里逐项输出原因。杜绝手改：
该头文件由本脚本独占生成。

五字段 → 证据映射：
  hzb_mip_match            ← out/d4.json   D4 位精确 HZB oracle（gate=PASS 且全部比对 match）
  reference_identity_match ← out/d7.json   D7 E1/E2 身份场景全 PASS
  zero_misculled           ← out/d7.json   D7 E1–E5 全场景全 PASS（无误剔）
  dynamic_recovery_valid   ← out/d7.json   D7 E3 动态恢复场景全 PASS
  performance_gain_valid   ← out/bench.json bench metrics.performance_gain_valid 且 gate=PASS

保守口径：D4 单独绿不足以开门——只要 D7/bench 任一 UNKNOWN/FAIL，五项一律 false。
退出码：0 = 门禁开（全绿）；2 = 门禁关（含 UNKNOWN）；1 = 门禁关（含 FAIL）。

用法：
    python tools/hzb-acceptance/update_production_evidence.py \
        --d4 out/d4.json --d7 out/d7.json --bench out/bench.json --json out/p3.json
    python tools/hzb-acceptance/update_production_evidence.py --dry-run
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_HEADER = ROOT / "inc" / "hgl" / "ecs" / "support" / "cull" / "HZBProductionEvidenceBaseline.generated.h"

FIELDS = (
    "hzb_mip_match",
    "reference_identity_match",
    "zero_misculled",
    "dynamic_recovery_valid",
    "performance_gain_valid",
)
FIELD_SOURCE = {
    "hzb_mip_match": "d4",
    "reference_identity_match": "d7",
    "zero_misculled": "d7",
    "dynamic_recovery_valid": "d7",
    "performance_gain_valid": "bench",
}


def _load(path):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8")), None
    except FileNotFoundError:
        return None, "evidence_file_missing"
    except (json.JSONDecodeError, OSError, UnicodeDecodeError) as exc:
        return None, f"evidence_unreadable:{exc}"


def _d4_field(d4):
    if d4 is None:
        return False, "UNKNOWN", "D4 证据缺失/不可读"
    gate = d4.get("gate")
    if gate != "PASS":
        return False, gate or "UNKNOWN", f"D4 gate={gate}"
    compared = [t for t in (d4.get("timings") or [])
                if isinstance(t.get("compare"), dict)]
    if compared and all(t["compare"].get("match") is True
                        and t["compare"].get("mismatch_count", 1) == 0
                        for t in compared):
        return True, "PASS", "D4 gate=PASS 且全部位精确比对 match/mismatch=0"
    return False, "UNKNOWN", "D4 gate=PASS 但缺位精确比对明细"


def _d7_field(d7, scenarios, label):
    if d7 is None:
        return False, "UNKNOWN", "D7 证据缺失/不可读"
    sel = [r for r in (d7.get("results") or [])
           if r.get("scenario") in scenarios]
    if not sel:
        return False, "UNKNOWN", f"D7 无 {label} 场景结果"
    if all(r.get("status") == "PASS" for r in sel):
        return True, "PASS", f"D7 {label} 全 PASS（{len(sel)} 项）"
    bad = [r for r in sel if r.get("status") != "PASS"]
    status = "FAIL" if any(r.get("status") == "FAIL" for r in bad) else "UNKNOWN"
    reasons = sorted({str(r.get("reason") or r.get("status")) for r in bad})
    return False, status, f"D7 {label} 未全绿（{len(bad)}/{len(sel)}）: {','.join(reasons)}"


def _bench_field(bench):
    if bench is None:
        return False, "UNKNOWN", "bench 证据缺失/不可读"
    metrics = bench.get("metrics") or {}
    gain = metrics.get("performance_gain_valid")
    gate = bench.get("gate")
    if gain is True and gate == "PASS":
        return True, "PASS", "bench performance_gain_valid=true 且 gate=PASS"
    errs = sorted({str(r.get("error")) for r in (bench.get("runs") or {}).values()
                   if isinstance(r, dict) and r.get("error")})
    detail = f"bench gate={gate} performance_gain_valid={gain}"
    if errs:
        detail += f" errors={','.join(errs)}"
    return False, ("FAIL" if gate == "FAIL" else "UNKNOWN"), detail


def evaluate(d4_path, d7_path, bench_path):
    d4, _ = _load(d4_path)
    d7, _ = _load(d7_path)
    bench, _ = _load(bench_path)
    fields = {
        "hzb_mip_match": _d4_field(d4),
        "reference_identity_match": _d7_field(d7, {"E1", "E2"}, "E1/E2 身份"),
        "zero_misculled": _d7_field(d7, {"E1", "E2", "E3", "E4", "E5"}, "E1–E5"),
        "dynamic_recovery_valid": _d7_field(d7, {"E3"}, "E3 动态恢复"),
        "performance_gain_valid": _bench_field(bench),
    }
    # 保守门禁：五项必须同时 PASS+true 才开门；任一 UNKNOWN/FAIL ⇒ 全 false。
    gate_open = all(val and status == "PASS"
                    for val, status, _reason in fields.values())
    statuses = [status for _val, status, _reason in fields.values()]
    gate = "OPEN" if gate_open else ("FAIL" if "FAIL" in statuses else "UNKNOWN")
    values = {f: bool(gate_open) for f in FIELDS}
    return {
        "gate": gate,
        "gate_open": gate_open,
        "default_hzb_mode": "TwoPhase" if gate_open else "Single",
        "values": values,
        "fields": {f: {"value": values[f], "status": fields[f][1],
                       "reason": fields[f][2], "source": FIELD_SOURCE[f]}
                   for f in FIELDS},
        "evidence_files": {"d4": str(d4_path), "d7": str(d7_path),
                           "bench": str(bench_path)},
    }


def _git_commit():
    try:
        out = subprocess.run(["git", "rev-parse", "--short", "HEAD"],
                             cwd=str(ROOT), capture_output=True, text=True, timeout=10)
        return out.stdout.strip() or "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def render_header(result, commit):
    lines = [
        "#pragma once",
        "",
        "#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>",
        "",
        "namespace hgl::ecs::hzb_evidence",
        "{",
        "    /// 本文件由 `tools/hzb-acceptance/update_production_evidence.py` 自动生成，禁止手改。",
        "    /// 门禁：五项证据全绿才允许 `SelectDefaultHZBMode` 切两阶段；否则全 false ⇒ Single。",
        f"    /// 生成时 HEAD：{commit}。逐项证据（值 ← 来源文件：状态/原因）：",
    ]
    src = result["evidence_files"]
    for f in FIELDS:
        info = result["fields"][f]
        raw = Path(src[info["source"]])
        try:
            path = raw.relative_to(ROOT).as_posix()
        except ValueError:
            path = raw.as_posix()
        lines.append(f"    /// - {f} = {str(info['value']).lower()} ← {path}"
                     f"（{info['status']}：{info['reason']}）")
    if result["gate_open"]:
        lines.append("    /// 门禁结论：OPEN —— 五项全绿，默认允许 TwoPhase。")
    else:
        lines.append(f"    /// 门禁结论：CLOSED（{result['gate']}）—— 保持 Single；"
                     "任一 UNKNOWN/FAIL 即五项全 false（保守口径）。")
    lines.append("    inline constexpr HZBProductionEvidence kMeasuredEvidence = {")
    for f in FIELDS:
        lines.append(f"        /* {f:<24} */ {str(result['values'][f]).lower()},")
    lines.append("    };")
    lines.append("}//namespace hgl::ecs::hzb_evidence")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--d4", default=str(ROOT / "out" / "d4.json"))
    parser.add_argument("--d7", default=str(ROOT / "out" / "d7.json"))
    parser.add_argument("--bench", default=str(ROOT / "out" / "bench.json"))
    parser.add_argument("--header", default=str(DEFAULT_HEADER))
    parser.add_argument("--commit", default="")
    parser.add_argument("--json", default="")
    parser.add_argument("--dry-run", action="store_true",
                        help="只评估并打印报告，不写头文件")
    args = parser.parse_args()

    result = evaluate(args.d4, args.d7, args.bench)
    commit = args.commit or _git_commit()
    result["commit"] = commit
    header_text = render_header(result, commit)

    if not args.dry_run:
        header = Path(args.header)
        header.parent.mkdir(parents=True, exist_ok=True)
        header.write_text(header_text, encoding="utf-8")
        result["header_written"] = str(header)
    else:
        result["header_written"] = None

    print(json.dumps(result, indent=2, ensure_ascii=False))
    if args.json:
        Path(args.json).parent.mkdir(parents=True, exist_ok=True)
        Path(args.json).write_text(
            json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    return {"OPEN": 0, "UNKNOWN": 2, "FAIL": 1}[result["gate"]]


if __name__ == "__main__":
    raise SystemExit(main())