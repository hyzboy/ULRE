#!/usr/bin/env python3
"""P3 生产证据生成器与默认值门禁（W7）。

读 D7 / D4 / bench 三份结果 JSON，**五项证据全绿才**把
`HZBProductionEvidenceBaseline.generated.h` 写成全 true（门禁开 ⇒ 允许
`SelectDefaultHZBMode` 切两阶段）；任何一项 UNKNOWN/FAIL ⇒ **五项全 false**
（门禁关 ⇒ 保持 `Single`），并在头注释与报告里逐项输出原因。杜绝手改：
该头文件由本脚本独占生成。

五字段 → 证据映射（均按 v2 严格合同消费，子项 PASS 不能替代总证据）：
  hzb_mip_match            ← out/d4.json   D4 early/final 双时机独立源深度逐位 match（contract_version=2 + selftest）
  reference_identity_match ← out/d7.json   D7 完整 25 键矩阵合格（E1/E2 身份含于其中）
  zero_misculled           ← out/d7.json   D7 完整 25 键矩阵合格（E1–E5 正常零误剔）
  dynamic_recovery_valid   ← out/d7.json   D7 完整 25 键矩阵合格（E3 动态恢复含于其中）
  performance_gain_valid   ← out/bench.json bench metrics.performance_gain_valid 且 gate=PASS

保守口径：D4/D7 任一不满足完整合同（缺项/重复/跳过故障/旧链内自洽/顶层非 PASS）即五项全 false。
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

# D7 v2 生产合同：E1–E5 × {正常 + 四类故障} = 25 唯一键，缺一/重复/跳过均不开门。
D7_CONTRACT_VERSION = 2
D7_SCENARIOS = ("E1", "E2", "E3", "E4", "E5")
D7_FAULTS = ("none", "wrong_z_comparison", "shrink_bounds",
             "reverse_cone", "force_hzb_miss")
D7_EXPECTED_KEYS = {(s, f) for s in D7_SCENARIOS for f in D7_FAULTS}
# D4 v2 生产合同：early/final 双时机 + 独立真实源深度（非被测 HZB mip0）。
D4_CONTRACT_VERSION = 2
D4_REQUIRED_STAGES = ("early", "final")


def _load(path):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8")), None
    except FileNotFoundError:
        return None, "evidence_file_missing"
    except (json.JSONDecodeError, OSError, UnicodeDecodeError) as exc:
        return None, f"evidence_unreadable:{exc}"


def _d4_field(d4):
    """D4 v2 合同：early/final 双时机均以独立真实源深度构造 oracle 并逐位 match。

    旧「链内自洽」证据（无 contract_version=2 / 无独立源 / 单时机）一律 UNKNOWN，
    不得冒充源正确性开门。缺任何关联（serial/世界/代际/同帧）亦 UNKNOWN。
    """
    if d4 is None:
        return False, "UNKNOWN", "D4 证据缺失/不可读"
    if d4.get("contract_version") != D4_CONTRACT_VERSION:
        return False, "UNKNOWN", "D4 合同版本≠2（旧链内自洽证据不具备生产证明）"
    gate = d4.get("gate")
    if gate != "PASS":
        return False, gate or "UNKNOWN", f"D4 gate={gate}"
    selftest = d4.get("selftest") or {}
    if selftest.get("status") != "PASS":
        return False, "UNKNOWN", "D4 合成负例 selftest 未通过/缺失"
    timings = [t for t in (d4.get("timings") or []) if isinstance(t, dict)]
    covered = {}
    for t in timings:
        stage = t.get("stage")
        if stage not in D4_REQUIRED_STAGES:
            continue
        if t.get("depth_source") != "independent" or t.get("oracle_independent") is not True:
            return False, "UNKNOWN", f"D4 {stage} 时机非独立源深度（仅链内自洽）"
        if t.get("same_frame") is not True or not isinstance(t.get("frame_serial"), int):
            return False, "UNKNOWN", f"D4 {stage} 时机缺同帧/真实 frame serial 绑定"
        if not isinstance(t.get("world_id"), int) or not isinstance(t.get("resource_generation"), int):
            return False, "UNKNOWN", f"D4 {stage} 时机缺 world/资源代际绑定"
        cmp = t.get("compare")
        if not isinstance(cmp, dict) or cmp.get("match") is not True or cmp.get("mismatch_count", 1) != 0:
            return False, "UNKNOWN", f"D4 {stage} 时机缺位精确比对明细"
        if t.get("status") != "PASS":
            return False, t.get("status") or "UNKNOWN", f"D4 {stage} 时机 status={t.get('status')}"
        covered[stage] = True
    missing = [s for s in D4_REQUIRED_STAGES if s not in covered]
    if missing:
        return False, "UNKNOWN", f"D4 缺独立源时机: {','.join(missing)}"
    return True, "PASS", "D4 early/final 双时机独立源深度逐位 match（含 selftest）"


def _d7_correlation_ok(r):
    """第 10 项：同帧同世界关联凭据。生产门禁不得仅凭 runner PASS 开门——
    参考与诊断必须来自引擎真实盖章的同世界同帧（world_id/frame_serial 均 >0
    且一致），并带覆盖凭据。跨进程帧号、缺凭据或客户端自报覆盖一律不合格。"""
    def _pos_int(v):
        return isinstance(v, int) and not isinstance(v, bool) and v > 0
    bw, rw = r.get("baseline_world_id"), r.get("rejected_world_id")
    bf, rf = r.get("baseline_frame_serial"), r.get("rejected_frame_serial")
    return (_pos_int(bw) and _pos_int(rw) and bw == rw
            and _pos_int(bf) and _pos_int(rf) and bf == rf
            and r.get("same_frame_correlation") is True
            and r.get("identity_coverage_complete") is True)


def _validate_d7_matrix(d7):
    """校验 D7 v2 完整生产矩阵，返回 (ok, status, reason)。

    fail-closed：合同版本、顶层 gate、skip_faults、matrix_complete、25 唯一键
    完整性、每条状态、故障检出三标志、正常零误剔——任一不满足即不开门。
    """
    if d7 is None:
        return False, "UNKNOWN", "D7 证据缺失/不可读"
    if d7.get("contract_version") != D7_CONTRACT_VERSION:
        return False, "UNKNOWN", "D7 合同版本≠2（旧证据不具备生产证明）"
    if d7.get("skip_faults"):
        return False, "UNKNOWN", "D7 --skip-faults 非完整生产矩阵"
    if d7.get("matrix_complete") is not True:
        return False, "UNKNOWN", "D7 矩阵不完整（matrix_complete≠true）"
    gate = d7.get("gate")
    if gate != "PASS":
        return False, gate or "UNKNOWN", f"D7 顶层 gate={gate}"
    results = d7.get("results") or []
    keys = [(r.get("scenario"), r.get("fault", "none")) for r in results
            if isinstance(r, dict)]
    seen = {}
    dups = sorted({k for k in keys if keys.count(k) > 1})
    if dups:
        return False, "UNKNOWN", f"D7 重复项: {dups}"
    keyset = set(keys)
    missing = sorted(D7_EXPECTED_KEYS - keyset)
    if missing:
        return False, "UNKNOWN", f"D7 缺项({len(missing)}): {missing[:6]}"
    extra = sorted(keyset - D7_EXPECTED_KEYS)
    if extra:
        return False, "UNKNOWN", f"D7 未知项: {extra[:6]}"
    bad_status, bad_flags, bad_corr = [], [], []
    for r in results:
        if r.get("status") != "PASS":
            bad_status.append(str(r.get("reason") or r.get("status")))
            continue
        # 同帧同世界关联凭据（第 10 项）：正常与负例都必须可追溯同帧采集。
        if not _d7_correlation_ok(r):
            bad_corr.append(f"{r.get('scenario')}/{r.get('fault', 'none')}")
        fault = r.get("fault", "none")
        if fault != "none":
            if not (r.get("detected") is True and r.get("injection_applied") is True
                    and r.get("coverage_complete") is True):
                bad_flags.append(f"{r.get('scenario')}/{fault}:负例检出证据不足")
        else:
            if r.get("runner_status") != "PASS" or r.get("misculled_count", 1) != 0:
                bad_flags.append(f"{r.get('scenario')}/none:正常零误剔未证明")
    if bad_status:
        status = "FAIL" if any(r.get("status") == "FAIL" for r in results) else "UNKNOWN"
        return False, status, f"D7 未全绿: {','.join(sorted(set(bad_status))[:6])}"
    if bad_corr:
        return False, "UNKNOWN", f"D7 同帧关联凭据不足: {','.join(bad_corr[:6])}"
    if bad_flags:
        return False, "FAIL", f"D7 标志不合格: {','.join(bad_flags[:6])}"
    return True, "PASS", "D7 完整 25 键矩阵全 PASS（正常零误剔 + 负例有效检出）"


def _d7_field(d7, scenarios, label):
    """三个 D7 字段共享完整矩阵裁决：矩阵不合格则一律 false，不能用子集 PASS 开门。"""
    ok, status, reason = _validate_d7_matrix(d7)
    if not ok:
        return False, status, reason
    return True, "PASS", f"D7 {label} 全 PASS（完整 25 键矩阵已校验）"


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