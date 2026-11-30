#pragma once

#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>

namespace hgl::ecs::hzb_evidence
{
    /// P5-C 实测证据基线（由 `tools/hzb-acceptance/bench.py` 与 D7 报告复跑核对）。
    ///
    /// **为什么五项全 false**：本机尚未取得任何一项可复现的生产证据 ⇒
    /// `SelectDefaultHZBMode` 保持 `Single`。只有五项全部实测为 true 才允许改这里。
    ///
    /// 实测（1280×720，AMD RX 6700 XT）：
    /// - `CB_HZB_BENCH=1` 在 `single` / `two_phase` 下输出
    ///   `[HZB_BENCH] unavailable mode=... reason=no_gpu_history`
    ///   （`GpuQueryProfiler` 历史未填充）⇒ `performance_gain_valid = false`；
    /// - D7 门禁因缺 `cull_identity` 真值全 UNKNOWN ⇒ `zero_misculled = false`；
    /// - 因此其余三项同样没有对照证据。
    ///
    /// 详见 `doc/phase5-performance-report.md` 与 `doc/phase5-d7-acceptance-report.md`。
    inline constexpr HZBProductionEvidence kMeasuredEvidence = {
        /* hzb_mip_match             */ false,
        /* reference_identity_match */ false,
        /* zero_misculled           */ false,
        /* dynamic_recovery_valid   */ false,
        /* performance_gain_valid   */ false,
    };
}//namespace hgl::ecs::hzb_evidence
