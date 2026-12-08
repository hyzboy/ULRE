#include <hgl/vk/ResourceTelemetryJson.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/ResourceReferenceSnapshot.h>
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

    // rh8-dangling-audit：账本计数之外，再报「此刻谁握着已失效的句柄」。
    // `suspects` 仍是按大类聚合的历史痕迹；`dangling_sites` 是逐条持有者。
    static const char *const kDanglingTopFields[] = {
        "valid", "healthy", "scope", "limitation",
        "total_stale_resolve", "total_generation_wrap",
        "suspects",
        "reference_publishers", "reference_sites",
        "reference_dangling", "reference_truncated",
        "dangling_sites",
    };

    static const char *const kDanglingSiteFields[] = {
        "handle", "world", "holder", "site", "status", "kind",
    };

    // rh9-audit：每条 suspect 追加生命周期上下文（字段名与语义冻结于
    // doc/resource-handle-lifecycle-metrics-fields.md §5）。前四项是历史身份痕迹，
    // 后四项让读侧不必再发一次 get_metrics 就能判断「这条为什么被列出来」。
    static const char *const kDanglingSuspectFields[] = {
        "kind", "stale_resolve", "generation_wrap", "live",
        "borrowed_slots", "pending_releases", "blocked_release", "deferred_released",
    };

    // ── 资源画像（rh8-profile）────────────────────────────────────────────
    //
    // 报告什么：「本帧快照下，哪些资源大类的**回收链**最值得看」。
    // 排序口径固定为**瞬时**量之和：pending_releases（推迟表未收割）
    // + borrowed_slots（当前被借走）。
    //
    // 两条刻意的排除：
    //   · 不按 live 排序 —— 用量大只说明忙，说明不了有没有卡住；
    //   · 不把 blocked_release / deferred_released 计入分数 —— 那是**累计**计数，
    //     计入后分数永不归零，「已恢复正常」的大类会永远挂在画像顶部。
    //     它们仍随行输出，作为诊断上下文。
    static const char *const kProfileTopFields[] = {
        "valid", "healthy",
        "snapshot_refresh_count", "snapshot_refreshable_publishers",
        "kind_count", "pressure_total",
        "kinds",
    };

    static const char *const kProfileRowFields[] = {
        "kind", "pressure", "live", "borrowed_slots", "pending_releases",
        "blocked_release", "deferred_released", "unleased_peek",
    };

    /**
     * suspects 的收录判据分层（rh9-audit）。顺序冻结于
     * `doc/resource-handle-lifecycle-metrics-fields.md` §5，不得重排：
     *
     *   1. 代际失配 / 代际回绕 —— 身份被伪冒过，安全指标；
     *   2. blocked_release —— 释放曾被借用挡回，行级的 breach 痕迹；
     *   3. borrowed_slots 且 live 为 0 —— 全被借走，消费者可能长期持有；
     *   4. pending_releases —— 推迟表里还有没收割的载荷，回收链未推进。
     *
     * 返回 0 表示这条行没有任何值得列出的事实。第 2~4 层是**正常中间态**，
     * 按 §4 的冻结判据不参与 `healthy`，只作为诊断明细出现。
     */
    static int DanglingSuspectTierOf(const ResourceTelemetryLedger::Row &row)
    {
        if (row.stale_resolve > 0 || row.generation_wrap > 0)
            return 1;

        if (row.blocked_release > 0)
            return 2;

        if (row.borrowed_slots > 0 && row.live == 0)
            return 3;

        if (row.pending_releases > 0)
            return 4;

        return 0;
    }

    /// 单行的「回收链压力」分数：只累加**瞬时**量（累计计数会让分数永不归零）。
    static uint64 ProfilePressureOf(const ResourceTelemetryLedger::Row &row)
    {
        return static_cast<uint64>(row.pending_releases)
             + static_cast<uint64>(row.borrowed_slots);
    }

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
        // 三份清单（顶层 / 站点 / suspect）各占一项，乘子互不相同：
        // 只改 suspect 字段清单也必须让 hash 变化，否则前端察觉不到明细列变了。
        static const uint64 hash = HashFieldNames(kDanglingTopFields)
                                 ^ (HashFieldNames(kDanglingSiteFields) * 0x9E3779B97F4A7C15ull)
                                 ^ (HashFieldNames(kDanglingSuspectFields) * 0xC2B2AE3D27D4EB4Full);
        return hash;
    }

    uint64 GetResourceProfileSchemaHash()
    {
        static const uint64 hash = HashFieldNames(kProfileTopFields)
                                 ^ (HashFieldNames(kProfileRowFields) * 0x9E3779B97F4A7C15ull);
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
        // 全部取自同一份快照：行数据与健康计数必须来自同一时刻，不得再各自加锁读取。
        const bool healthy = snapshot.total_stale_resolve == 0
                          && snapshot.breach_close == 0
                          && snapshot.publish_rejected == 0;

        const nlohmann::json document{
            {"valid",true},
            {"healthy", healthy},
            {"total_live", snapshot.total_live},
            {"total_stale_resolve", snapshot.total_stale_resolve},
            {"total_generation_wrap", snapshot.total_generation_wrap},
            {"total_pending_releases", snapshot.total_pending_releases},
            {"total_borrowed_slots", snapshot.total_borrowed_slots},
            {"breach_close", snapshot.breach_close},
            {"publisher_rejected", snapshot.publish_rejected},
            {"snapshot_refresh_count", snapshot.refresh_all_count},
            {"snapshot_refreshable_publishers", snapshot.refreshable_publishers},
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

    AnsiString BuildResourceProfileJSON()
    {
        const auto snapshot = GetResourceTelemetryLedger().GetSnapshot();

        // ── 收集「有压力」的大类（插入排序：上限就是资源大类数，明确小于 32）─────
        ValueArray<ResourceTelemetryLedger::Row> ranked;
        uint64 pressure_total = 0;

        for (int i = 0; i < snapshot.rows.GetCount(); ++i)
        {
            const auto &row = snapshot.rows[i];

            if (ProfilePressureOf(row) == 0)
                continue;   // 没压力的不进画像：画像只回答「哪里卡着」

            const uint64 pressure = ProfilePressureOf(row);
            pressure_total += pressure;

            int at = ranked.GetCount();

            while (at > 0 && ProfilePressureOf(ranked[at - 1]) < pressure)
                --at;

            ranked.Insert(at, row);
        }

        nlohmann::json kinds = nlohmann::json::array();

        for (int i = 0; i < ranked.GetCount(); ++i)
        {
            const auto &row = ranked[i];

            kinds.push_back({
                {"kind", GetResourceKindName(row.kind)},
                {"pressure", ProfilePressureOf(row)},
                {"live", row.live},
                {"borrowed_slots", row.borrowed_slots},
                {"pending_releases", row.pending_releases},
                {"blocked_release", row.blocked_release},
                {"deferred_released", row.deferred_released},
                {"unleased_peek", row.unleased_peek}});
        }

        // 健康判据沿用指标口径（代际失配 / 违约关闭 / 账本丢数）；
        // 画像本身不新增判据 —— 它是排序视图，不是第二个健康定义。
        // 与指标一样只消费同一份快照，保证单次响应内部时刻一致。
        const bool healthy = snapshot.total_stale_resolve == 0
                          && snapshot.breach_close == 0
                          && snapshot.publish_rejected == 0;

        const nlohmann::json document{
            {"valid", true},
            {"healthy", healthy},
            {"snapshot_refresh_count", snapshot.refresh_all_count},
            {"snapshot_refreshable_publishers", snapshot.refreshable_publishers},
            {"kind_count", static_cast<uint32>(ranked.GetCount())},
            {"pressure_total", pressure_total},
            {"kinds", kinds},
            {"schema", kResourceProfileSchemaName},
            {"schema_version", kResourceProtocolSchemaVersion},
            {"schema_hash", GetResourceProfileSchemaHash()},
            {"fields", MakeFieldNameArray(kProfileTopFields,
                                          static_cast<int>(sizeof(kProfileTopFields) / sizeof(kProfileTopFields[0])))},
            {"row_fields", MakeFieldNameArray(kProfileRowFields,
                                              static_cast<int>(sizeof(kProfileRowFields) / sizeof(kProfileRowFields[0])))}};

        return AnsiString(document.dump().c_str());
    }

    AnsiString BuildResourceDanglingAuditJSON()
    {
        const auto snapshot = GetResourceTelemetryLedger().GetSnapshot();

        nlohmann::json suspects = nlohmann::json::array();
        bool safety_suspect = false;

        // 逐层扫描而不是排序：层内保持快照顺序（同一大类的行不会因排序而换位），
        // 也不需要为一份最多几十行的快照引入排序设施。
        for (int tier = 1; tier <= 4; ++tier)
        {
            for (int i = 0; i < snapshot.rows.GetCount(); ++i)
            {
                const auto &row = snapshot.rows[i];

                if (DanglingSuspectTierOf(row) != tier)
                    continue;

                if (tier == 1)
                    safety_suspect = true;

                suspects.push_back({
                    {"kind", GetResourceKindName(row.kind)},
                    {"stale_resolve", row.stale_resolve},
                    {"generation_wrap", row.generation_wrap},
                    {"live", row.live},
                    {"borrowed_slots", row.borrowed_slots},
                    {"pending_releases", row.pending_releases},
                    {"blocked_release", row.blocked_release},
                    {"deferred_released", row.deferred_released}});
            }
        }

        // ── 实体级扫描（rh8-dangling-audit）────────────────────────────────
        //
        // 账本只看得见「解析失败过」的句柄。一个从未被解析的悬挂持有者在账本上
        // 永远是 0，只有逐条问「你握的这个还活着吗」才能发现。判定走 IsLiveRaw：
        // 不取载荷、不累加 unleased_peek / stale_resolve，审计不改变被审计的量。
        const auto references = GetResourceReferenceBook().GetSnapshot();

        nlohmann::json dangling_sites = nlohmann::json::array();

        for (int i = 0; i < references.sites.GetCount(); ++i)
        {
            const auto &site = references.sites[i];

            const ResourceReferenceStatus status = ClassifyResourceReference(site.ref);

            if (!IsDanglingResourceReferenceStatus(status))
                continue;

            char handle_text[kResourceHandleHexBufferSize];

            if (!EncodeResourceHandleWords(site.ref.low, site.ref.high, handle_text, sizeof(handle_text)))
                continue;

            dangling_sites.push_back({
                {"handle", handle_text},
                {"world", site.world},
                {"holder", site.holder},
                {"site", site.site},
                {"status", GetResourceReferenceStatusName(status)},
                {"kind", GetResourceKindName(site.ref.Kind())}});
        }

        // 扫不全就不能声称干净：截断的快照里「没发现」不等于「没有」。
        // healthy 只看第 1 层（身份痕迹）：借用 / 推迟释放是正常中间态，
        // 把它们算成不健康会让任何正在渲染的进程永远报红（§4 冻结判据）。
        const bool healthy = !safety_suspect
                          && dangling_sites.empty()
                          && !references.truncated;

        const nlohmann::json document{
            {"valid",true},
            {"healthy", healthy},
            {"scope","ledger_counters_and_reference_snapshot"},
            {"limitation","entity_component_holders_only_system_and_table_holders_not_scanned"},
            {"total_stale_resolve", snapshot.total_stale_resolve},
            {"total_generation_wrap", snapshot.total_generation_wrap},
            {"suspects", suspects},
            {"reference_publishers", references.publishers},
            {"reference_sites", references.sites.GetCount()},
            {"reference_dangling", dangling_sites.size()},
            {"reference_truncated", references.truncated},
            {"dangling_sites", dangling_sites},
            {"schema", kResourceDanglingSchemaName},
            {"schema_version", kResourceProtocolSchemaVersion},
            {"schema_hash", GetResourceDanglingSchemaHash()},
            {"fields", MakeFieldNameArray(kDanglingTopFields,
                                          static_cast<int>(sizeof(kDanglingTopFields) / sizeof(kDanglingTopFields[0])))},
            {"site_fields", MakeFieldNameArray(kDanglingSiteFields,
                                               static_cast<int>(sizeof(kDanglingSiteFields) / sizeof(kDanglingSiteFields[0])))},
            {"suspect_fields", MakeFieldNameArray(kDanglingSuspectFields,
                                                  static_cast<int>(sizeof(kDanglingSuspectFields) / sizeof(kDanglingSuspectFields[0])))}};

        return AnsiString(document.dump().c_str());
    }
}//namespace hgl::graph
