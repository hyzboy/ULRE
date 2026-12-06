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
                {"estimated_bytes", row.estimated_bytes},
                {"borrowed_slots", row.borrowed_slots},
                {"borrow_acquired", row.borrow_acquired},
                {"borrow_released", row.borrow_released},
                {"borrow_rejected", row.borrow_rejected},
                {"borrow_rejected_stale", row.borrow_rejected_stale},
                {"borrow_rejected_closing", row.borrow_rejected_closing},
                {"blocked_release", row.blocked_release},
                {"deferred_released", row.deferred_released},
                {"pending_releases", row.pending_releases},
                {"unleased_peek", row.unleased_peek},
                {"reserved_slots", row.reserved_slots},
                {"registration_rejected", row.registration_rejected}});
        }

        // 健康判据（B0.4 冻结）：代际失配 / 违约关闭 / 账本丢数 任一命中即不健康。
        // borrowed_slots 与 pending_releases 是正常中间态，不参与判据。
        const bool healthy = !GetResourceTelemetryLedger().HasStaleResolve()
                          && GetResourceBreachCloseTotal() == 0
                          && GetResourceTelemetryLedger().GetPublishRejected() == 0;

        const nlohmann::json document{
            {"valid",true},
            {"healthy", healthy},
            {"total_live", snapshot.total_live},
            {"total_stale_resolve", snapshot.total_stale_resolve},
            {"total_generation_wrap", snapshot.total_generation_wrap},
            {"total_pending_releases", snapshot.total_pending_releases},
            {"total_borrowed_slots", snapshot.total_borrowed_slots},
            {"breach_close", GetResourceBreachCloseTotal()},
            {"publisher_rejected", GetResourceTelemetryLedger().GetPublishRejected()},
            {"snapshot_refresh_count", GetResourceTelemetryLedger().GetRefreshAllCount()},
            {"snapshot_refreshable_publishers", GetResourceTelemetryLedger().GetRefreshablePublisherCount()},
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
