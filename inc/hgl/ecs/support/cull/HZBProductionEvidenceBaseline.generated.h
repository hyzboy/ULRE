#pragma once

#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>

namespace hgl::ecs::hzb_evidence
{
    /// 本文件由 `tools/hzb-acceptance/update_production_evidence.py` 自动生成，禁止手改。
    /// 门禁：五项证据全绿才允许 `SelectDefaultHZBMode` 切两阶段；否则全 false ⇒ Single。
    /// 生成时 HEAD：c8f2b57ec。逐项证据（值 ← 来源文件：状态/原因）：
    /// - hzb_mip_match = false ← out/d4.json（PASS：D4 gate=PASS 且全部位精确比对 match/mismatch=0）
    /// - reference_identity_match = false ← out/d7.json（UNKNOWN：D7 E1/E2 身份 未全绿（10/10）: diagnostic_capture_unavailable,frame_serial_mismatch）
    /// - zero_misculled = false ← out/d7.json（UNKNOWN：D7 E1–E5 未全绿（25/25）: diagnostic_capture_unavailable,frame_serial_mismatch）
    /// - dynamic_recovery_valid = false ← out/d7.json（UNKNOWN：D7 E3 动态恢复 未全绿（5/5）: frame_serial_mismatch）
    /// - performance_gain_valid = false ← out/bench.json（UNKNOWN：bench gate=UNKNOWN performance_gain_valid=False errors=insufficient_complete_samples）
    /// 门禁结论：CLOSED（UNKNOWN）—— 保持 Single；任一 UNKNOWN/FAIL 即五项全 false（保守口径）。
    inline constexpr HZBProductionEvidence kMeasuredEvidence = {
        /* hzb_mip_match            */ false,
        /* reference_identity_match */ false,
        /* zero_misculled           */ false,
        /* dynamic_recovery_valid   */ false,
        /* performance_gain_valid   */ false,
    };
}//namespace hgl::ecs::hzb_evidence
