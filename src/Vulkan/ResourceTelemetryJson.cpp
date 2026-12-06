#include <hgl/vk/ResourceTelemetryJson.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/util/json/JsonTool.h>
#include <cstring>

namespace hgl::graph
{
    // R1：资源大类的稳定文本名统一由 `hgl::GetResourceKindName` 提供，
    // 本文件不再维护第二份映射（枚举扩容后两份会静默分叉）。

    // ── 字段名清单（rh9-schema）────────────────────────────────────────────
    //
    // 这两个清单是**契约本体**：`schema_hash` 由它算出，响应里也把它原样输出，
    // 因此「加了字段忘了登记」会被测试直接抓住，而不是等前端读出异常值。
    // 顺序即输出顺序，不得随意重排（会改变 hash 与人类审阅的基线）。
    static const char *const kMetricsTopFields[] = {
        "valid", "healthy",
        "total_live", "total_stale_resolve", "total_generation_wrap",
        "total_pending_releases", "total_borrowed_slots",
        "breach_close", "publisher_rejected",
        "snapshot_refresh_count", "snapshot_refreshable_publishers",
        "rows",
    };

    static const char *const kMetricsRowFields[] = {
        "kind", "live", "peak", "capacity",
        "total_acquired", "total_released",
        "stale_resolve", "generation_wrap", "rejected", "estimated_bytes",
        "borrowed_slots", "borrow_acquired", "borrow_released",
        "borrow_rejected", "borrow_rejected_stale", "borrow_rejected_closing",
        "blocked_release", "deferred_released", "pending_releases",
        "unleased_peek", "reserved_slots", "registration_rejected",
    };

    static const char *const kDanglingTopFields[] = {
        "valid", "healthy", "scope", "limitation",
        "total_stale_resolve", "total_generation_wrap",
        "suspects",
    };

    template<int N>
    static uint64 HashFieldNames(const char *const (&fields)[N])
    {
        hgl::hash::FNV1aHasher64 hasher;

        for (int i = 0; i < N; ++i)
        {
            hasher.AppendBytes(fields[i], static_cast<int>(strlen(fields[i])));
            hasher.AppendBytes("|", 1);       // 分隔符：避免 ["ab","c"] 与 ["a","bc"] 同 hash
        }

        return hasher.Result();
    }

    uint64 GetResourceMetricsSchemaHash()
    {
        static const uint64 hash = HashFieldNames(kMetricsTopFields)
                                 ^ (HashFieldNames(kMetricsRowFields) * 0x9E3779B97F4A7C15ull);
        return hash;
    }

    uint64 GetResourceDanglingSchemaHash()
    {
        static const uint64 hash = HashFieldNames(kDanglingTopFields);
        return hash;
    }

    static nlohmann::json MakeSchemaBlock(const char *name, const uint64 hash)
    {
        return nlohmann::json{
            {"schema", name},
            {"schema_version", kResourceProtocolSchemaVersion},
            {"schema_hash", hash}};
    }

    static nlohmann::json MakeFieldNameArray(const char *const *fields, const int count)
    {
        nlohmann::json array = nlohmann::json::array();

        for (int i = 0; i < count; ++i)
            array.push_back(fields[i]);

        return array;
    }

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
            {"rows", rows},
            // schema 块放最后：它自描述的字段清单列在 `fields` 里，
            // 读者先看数据、再看契约（顺序不影响 JSON 语义，只影响人读）。
            {"schema", kResourceMetricsSchemaName},
            {"schema_version", kResourceProtocolSchemaVersion},
            {"schema_hash", GetResourceMetricsSchemaHash()},
            {"fields", MakeFieldNameArray(kMetricsTopFields,
                                          static_cast<int>(sizeof(kMetricsTopFields) / sizeof(kMetricsTopFields[0])))},
            {"row_fields", MakeFieldNameArray(kMetricsRowFields,
                                              static_cast<int>(sizeof(kMetricsRowFields) / sizeof(kMetricsRowFields[0])))}};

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
            {"total_stale_resolve", snapshot.total_stale_resolve},
            {"total_generation_wrap", snapshot.total_generation_wrap},
            {"suspects", suspects},
            {"schema", kResourceDanglingSchemaName},
            {"schema_version", kResourceProtocolSchemaVersion},
            {"schema_hash", GetResourceDanglingSchemaHash()},
            {"fields", MakeFieldNameArray(kDanglingTopFields,
                                          static_cast<int>(sizeof(kDanglingTopFields) / sizeof(kDanglingTopFields[0])))}};

        return AnsiString(document.dump().c_str());
    }
}//namespace hgl::graph
