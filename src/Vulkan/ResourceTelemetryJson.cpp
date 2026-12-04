#include <hgl/vk/ResourceTelemetryJson.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/util/json/JsonTool.h>

namespace hgl::graph
{
    // R1：资源大类的稳定文本名统一由 `hgl::GetResourceKindName` 提供，
    // 本文件不再维护第二份映射（枚举扩容后两份会静默分叉）。

    AnsiString BuildResourceMetricsJSON()
    {
        const auto snapshot = GetResourceTelemetryLedger().GetSnapshot();

        nlohmann::json rows = nlohmann::json::array();

        for (int i = 0; i < snapshot.rows.GetCount(); ++i)
        {
            const auto &row = snapshot.rows[i];

            rows.push_back({
                {"kind", GetResourceKindName(row.kind)},
                {"live", row.live},
                {"peak", row.peak},
                {"capacity", row.capacity},
                {"total_acquired", row.total_acquired},
                {"total_released", row.total_released},
                {"stale_resolve", row.stale_resolve},
                {"generation_wrap", row.generation_wrap},
                {"rejected", row.rejected},
                {"estimated_bytes", row.estimated_bytes}});
        }

        const nlohmann::json document{
            {"valid",true},
            {"healthy", !GetResourceTelemetryLedger().HasStaleResolve()},
            {"total_live", snapshot.total_live},
            {"total_stale_resolve", snapshot.total_stale_resolve},
            {"total_generation_wrap", snapshot.total_generation_wrap},
            {"rows", rows}};

        return AnsiString(document.dump().c_str());
    }

    AnsiString BuildResourceDanglingAuditJSON()
    {
        const auto snapshot = GetResourceTelemetryLedger().GetSnapshot();

        nlohmann::json suspects = nlohmann::json::array();

        for (int i = 0; i < snapshot.rows.GetCount(); ++i)
        {
            const auto &row = snapshot.rows[i];

            if (row.stale_resolve == 0 && row.generation_wrap == 0)
                continue;

            suspects.push_back({
                {"kind", GetResourceKindName(row.kind)},
                {"stale_resolve", row.stale_resolve},
                {"generation_wrap", row.generation_wrap},
                {"live", row.live}});
        }

        const nlohmann::json document{
            {"valid",true},
            {"healthy", suspects.empty()},
            {"scope","ledger_counters_only"},
            {"limitation","entity_level_handle_audit_requires_world_access"},
            {"suspects", suspects}};

        return AnsiString(document.dump().c_str());
    }
}//namespace hgl::graph
