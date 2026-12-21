// TestResourceTelemetryJson.cpp —— P4-3：资源遥测协议的字段契约
//
// 协议字段是**对外契约**（`ulre-render` / 调试前端按名字取值），因此必须被钉住：
// 字段改名、类型变化、把计数器解释成别的东西，都会让下游静默读到错误数据。
//
// 判据：
//   J1 `resource.get_metrics` 必含 valid / healthy / 三项总量 / rows 数组。
//   J2 rows 的元素字段齐全且类型正确（数值字段必须是数字）。
//   J3 `healthy` 与 stale_resolve 一致（有失配就必须报 unhealthy）。
//   J4 `resource.audit_dangling` 必含健康度、能力边界说明与 suspects 数组。
//   J5 有失配时 suspects 必须列出对应大类；无失配时为空。
//   J6 schema 标识 / 版本 / hash 与导出常量一致，两份文档 hash 互不相同且稳定。
//   J7 实际输出的键与登记的字段清单完全一致（加字段忘登记即失败）。
//   J9 并发下每份指标响应内部自洽（行求和==总量、healthy⇔判据字段全零），
//      且读写窗口经握手保证真正重叠。
//   J10 suspects 按冻结判据分层收录、每条带 8 个字段，且正常中间态不翻 healthy。
//   J11 `resource.get_snapshot` 的行数组与 `resource.get_metrics` 逐字段同源，
//       并附带核心层规范文本（取自同一次快照，不是各自算一遍）。
//   J12 `resource.get_sources` 暴露来源账本：逐来源明细带名字、大类聚合按 kind 升序且不带名字；
//       行内 rejected 与 ledger_rejected 是两个口径，登记被拒只进后者。
//   J13 `resource.save_baseline` 真的把三段基线写进固定目录，回读逐字节相同，
//       文档里的 bytes / line_count 与规范文本自洽。
//
// 依赖 ULRE_ENABLE_DEBUG_BRIDGE（协议实现编在该门控内），关闭时不注册本目标。

#include <hgl/render/vulkan/ResourceTelemetryJson.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceTelemetryBaseline.h>
#include <hgl/core/ResourceSourceLedger.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/utf.h>
#include <hgl/util/json/JsonTool.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/sync/Atomic.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceTelemetryJson 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    struct Payload { int v = 0; };

    nlohmann::json Parse(const AnsiString &text)
    {
        return nlohmann::json::parse(text.c_str(), nullptr, false);
    }

    bool HasNumber(const nlohmann::json &node, const char *key)
    {
        const auto it = node.find(key);
        return it != node.end() && it->is_number();
    }

    // 字段清单必须与文档实际键**双向**一致：清单里的键必须存在，文档里的键必须登记。
    // 只校验「清单里的键都在」会漏掉新增输出键忘记登记的情况，而那正是对外契约破裂的形态。
    bool CheckFieldRegistry(const nlohmann::json &doc, const char *const *extra_schema_keys,
                            const int extra_count, const char *what)
    {
        const auto fields = doc.find("fields");
        if (fields == doc.end() || !fields->is_array())
            return false;

        int listed = 0;
        for (const auto &name : *fields)
        {
            if (!name.is_string())
                return false;
            if (doc.find(name.get<std::string>()) == doc.end())
                return false;
            ++listed;
        }

        int actual = 0;
        for (auto it = doc.begin(); it != doc.end(); ++it)
        {
            ++actual;
            const std::string &key = it.key();
            bool known = false;
            for (const auto &name : *fields)
                if (name.is_string() && name.get<std::string>() == key)
                {
                    known = true;
                    break;
                }
            for (int i = 0; !known && i < extra_count; ++i)
                if (key == extra_schema_keys[i])
                    known = true;
            if (!known)
            {
                GLogError(u8"%s: 输出键未登记进字段清单：%s", what, key.c_str());
                return false;
            }
        }
        return listed > 0 && actual == listed + extra_count;
    }

    // ── J9 读取线程：持续取完整指标响应并核对内部自洽 ──────────────────────
    //
    // 线程内不做断言（Check 不线程安全），只把违例记进原子量，由主线程判定。
    class MetricsReader : public hgl::Thread
    {
    public:

        hgl::atom<uint64> reads{0};
        hgl::atom_bool    torn{false};          ///< 行求和 != 总量 / 响应不可解析
        hgl::atom_bool    inconsistent{false};  ///< healthy 与同响应内的判据字段不自洽
        hgl::atom_bool    stop{false};

        bool Execute() override
        {
            while (!stop.load())
            {
                const nlohmann::json doc = Parse(BuildResourceMetricsJSON());

                if (doc.is_discarded() || !doc.value("valid", false))
                {
                    torn.store(true);
                    reads.fetch_add(1);
                    continue;
                }

                uint64 live = 0, stale = 0, wrap = 0, pending = 0, borrowed = 0;

                const auto rows = doc.find("rows");
                if (rows != doc.end() && rows->is_array())
                {
                    for (size_t i = 0; i < rows->size(); ++i)
                    {
                        const nlohmann::json &row = (*rows)[i];
                        live     += row.value("live", 0ull);
                        stale    += row.value("stale_resolve", 0ull);
                        wrap     += row.value("generation_wrap", 0ull);
                        pending  += row.value("pending_releases", 0ull);
                        borrowed += row.value("borrowed_slots", 0ull);
                    }
                }

                if (live     != doc.value("total_live", 0ull)
                    || stale    != doc.value("total_stale_resolve", 0ull)
                    || wrap     != doc.value("total_generation_wrap", 0ull)
                    || pending  != doc.value("total_pending_releases", 0ull)
                    || borrowed != doc.value("total_borrowed_slots", 0ull))
                    torn.store(true);

                // 健康判据必须与**同一响应**里的字段自洽。旧实现分行加锁读取：
                // 拒绝落在两次读取之间就会产出 healthy=true 且 publisher_rejected>0。
                const bool healthy = doc.value("healthy", false);
                const bool expect  = doc.value("total_stale_resolve", 0ull) == 0
                                  && doc.value("breach_close", 0u) == 0
                                  && doc.value("publisher_rejected", 0ull) == 0;

                if (healthy != expect)
                    inconsistent.store(true);

                reads.fetch_add(1);
            }

            return true;
        }
    };
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceTelemetryJson"));

    auto &ledger = GetResourceTelemetryLedger();
    ledger.Reset();

    // 造一份可预期的账本：几何 2 活跃 + 1 次代际失配
    GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    GenerationalSlotMap<TextureAssetTag, Payload>  tex;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        tex.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

    Payload a, b, c;
    const auto ha = geo.Acquire(&a);
    geo.Acquire(&b);
    tex.Acquire(&c);
    geo.Release(ha);
    (void)geo.PeekForDiagnostics(ha);   // 一次失配

    ledger.Publish(geo, 64);
    ledger.Publish(tex, 16);

    // ── J1/J2/J3：指标文档 ───────────────────────────────────────────────
    {
        const nlohmann::json doc = Parse(BuildResourceMetricsJSON());

        Check(!doc.is_discarded(), "P4-3 指标 JSON 必须可解析");
        Check(doc.value("valid", false), "P4-3 指标必须带 valid=true");
        Check(doc.find("healthy") != doc.end() && doc["healthy"].is_boolean(),
              "P4-3 指标必须带布尔 healthy");
        Check(HasNumber(doc, "total_live"), "P4-3 total_live 必须是数字");
        Check(HasNumber(doc, "total_stale_resolve"), "P4-3 total_stale_resolve 必须是数字");
        Check(HasNumber(doc, "total_generation_wrap"), "P4-3 total_generation_wrap 必须是数字");

        const auto rows = doc.find("rows");
        Check(rows != doc.end() && rows->is_array(), "P4-3 rows 必须是数组");
        Check(rows != doc.end() && rows->size() == 2, "P4-3 只包含发布过的大类（2 类）");

        if (rows != doc.end() && rows->is_array())
        {
            for (size_t i = 0; i < rows->size(); ++i)
            {
                const nlohmann::json &row = (*rows)[i];

                Check(row.find("kind") != row.end() && row["kind"].is_string(),
                      "P4-3 每行必须有字符串 kind");
                Check(HasNumber(row, "live"), "P4-3 每行必须有数字 live");
                Check(HasNumber(row, "peak"), "P4-3 每行必须有数字 peak");
                Check(HasNumber(row, "capacity"), "P4-3 每行必须有数字 capacity");
                Check(HasNumber(row, "total_acquired"), "P4-3 每行必须有数字 total_acquired");
                Check(HasNumber(row, "total_released"), "P4-3 每行必须有数字 total_released");
                Check(HasNumber(row, "stale_resolve"), "P4-3 每行必须有数字 stale_resolve");
                Check(HasNumber(row, "generation_wrap"), "P4-3 每行必须有数字 generation_wrap");
                Check(HasNumber(row, "rejected"), "P4-3 每行必须有数字 rejected");
                Check(HasNumber(row, "estimated_bytes"), "P4-3 每行必须有数字 estimated_bytes");
            }
        }

        Check(1ull == doc.value("total_stale_resolve", 0ull),
              "P4-3 失配总量必须与账本一致");
        Check(!doc.value("healthy", true),
              "P4-3 存在代际失配时必须报 unhealthy（安全指标是一票否决）");
        Check(2ull == doc.value("total_live", 0ull), "P4-3 活跃总量必须与账本一致");
    }

    // ── J4/J5：审计文档 ─────────────────────────────────────────────────
    {
        const nlohmann::json doc = Parse(BuildResourceDanglingAuditJSON());

        Check(!doc.is_discarded(), "P4-3 审计 JSON 必须可解析");
        Check(doc.value("valid", false), "P4-3 审计必须带 valid=true");
        Check(!doc.value("healthy", true), "P4-3 有失配时必须报 unhealthy");

        Check(doc.find("scope") != doc.end() && doc["scope"].is_string(),
              "P4-3 审计必须声明能力范围");
        Check(doc.find("limitation") != doc.end() && doc["limitation"].is_string(),
              "P4-3 审计必须声明能力边界（不得假装能做实体级扫描）");

        const auto suspects = doc.find("suspects");
        Check(suspects != doc.end() && suspects->is_array(), "P4-3 suspects 必须是数组");
        Check(suspects != doc.end() && suspects->size() == 1,
              "P4-3 只有一个大类有失配 ⇒ suspects 必须只有一条");

        if (suspects != doc.end() && suspects->is_array() && suspects->size() == 1)
        {
            const auto &s = (*suspects)[0];
            Check(s.value("kind", "") == std::string("geometry"),
                  "P4-3 失配必须归属到几何大类");
            Check(s.value("stale_resolve", 0ull) == 1ull, "P4-3 失配次数必须如实上抛");

            // rh9-audit：每条 suspect 必须自带生命周期上下文，读侧不必再发一次
            // get_metrics 才能判断这条为什么被列出来。
            Check(HasNumber(s, "borrowed_slots"), "J4 suspect 必须带数字 borrowed_slots");
            Check(HasNumber(s, "pending_releases"), "J4 suspect 必须带数字 pending_releases");
            Check(HasNumber(s, "blocked_release"), "J4 suspect 必须带数字 blocked_release");
            Check(HasNumber(s, "deferred_released"), "J4 suspect 必须带数字 deferred_released");
        }

        const auto suspect_fields = doc.find("suspect_fields");
        Check(suspect_fields != doc.end() && suspect_fields->is_array() && suspect_fields->size() == 8,
              "J4 审计必须输出 8 项 suspect 字段清单");

        if (suspects != doc.end() && suspects->is_array() && suspects->size() == 1
            && suspect_fields != doc.end() && suspect_fields->is_array())
        {
            const auto &s = (*suspects)[0];
            Check(static_cast<size_t>(s.size()) == suspect_fields->size(),
                  "J4 suspect 实际字段数必须与 suspect_fields 长度一致");

            bool listed_all = true;
            for (const auto &name : *suspect_fields)
                if (!name.is_string() || !s.contains(name.get<std::string>()))
                    listed_all = false;

            Check(listed_all, "J4 suspect_fields 登记的每个字段都必须真的出现");
        }
    }

    // ── 无失配时的干净结论 ───────────────────────────────────────────────
    {
        ledger.Reset();

        GenerationalSlotMap<TextureAssetTag, Payload> clean;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        clean.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));
        Payload p;
        clean.Acquire(&p);
        ledger.Publish(clean);

        const nlohmann::json metrics = Parse(BuildResourceMetricsJSON());
        const nlohmann::json audit   = Parse(BuildResourceDanglingAuditJSON());

        Check(metrics.value("healthy", false), "P4-3 无失配时指标必须报 healthy");
        Check(audit.value("healthy", false), "P4-3 无失配时审计必须报 healthy");
        Check(audit["suspects"].empty(), "P4-3 无失配时 suspects 必须为空");

        ledger.Reset();
    }

    // ── J6/J7：schema 契约（rh9-schema）────────────────────────────────────
    //
    // 这两个文档是前端的取值契约。字段改动过去只能靠读源码发现 ⇒ 前端要么静默读到
    // 旧字段，要么把「取值失败」当成「计数为 0」。下面钉住三件事：schema 标识与版本
    // 正确、hash 与字段清单稳定、**实际输出的键与登记的清单完全一致**（加了字段忘了
    // 登记会被抓住，而不是等前端读出异常值）。
    {
        const nlohmann::json metrics = Parse(BuildResourceMetricsJSON());
        const nlohmann::json audit   = Parse(BuildResourceDanglingAuditJSON());

        Check(metrics.value("schema", "") == std::string(kResourceMetricsSchemaName),
              "J6 指标文档必须声明自己的 schema 名");
        Check(metrics.value("schema_version", 0u) == kResourceProtocolSchemaVersion,
              "J6 指标文档 schema_version 必须与常量一致");
        Check(metrics.value("schema_hash", 0ull) == GetResourceMetricsSchemaHash(),
              "J6 指标文档 schema_hash 必须与导出函数一致");
        Check(metrics.value("schema_hash", 0ull) != 0ull, "J6 schema_hash 不得为 0");

        Check(audit.value("schema", "") == std::string(kResourceDanglingSchemaName),
              "J6 审计文档必须声明自己的 schema 名");
        Check(audit.value("schema_hash", 0ull) == GetResourceDanglingSchemaHash(),
              "J6 审计文档 schema_hash 必须与导出函数一致");
        Check(GetResourceMetricsSchemaHash() != GetResourceDanglingSchemaHash(),
              "J6 两份文档的字段集合不同 ⇒ hash 必须不同");

        // hash 稳定：同一字段清单连算两次必须一致（不是随机数）
        Check(GetResourceMetricsSchemaHash() == GetResourceMetricsSchemaHash(),
              "J6 schema_hash 必须稳定");

        // 实际键集合 ⇔ 登记的 fields（外加 schema 块自身）
        const auto compare_keys = [](const nlohmann::json &doc, const char *const *extra_schema_keys,
                                     const int extra_count, const char *what) -> bool
        {
            const auto fields = doc.find("fields");
            if (fields == doc.end() || !fields->is_array())
                return false;

            int listed = 0;

            for (const auto &name : *fields)
            {
                if (!name.is_string())
                    return false;

                if (doc.find(name.get<std::string>()) == doc.end())
                    return false;

                ++listed;
            }

            // doc 里的每个键要么在 fields 里，要么是 schema 块自身的键。
            int actual = 0;

            for (auto it = doc.begin(); it != doc.end(); ++it)
            {
                ++actual;

                const std::string &key = it.key();

                bool known = false;

                for (const auto &name : *fields)
                    if (name.is_string() && name.get<std::string>() == key)
                    {
                        known = true;
                        break;
                    }

                for (int i = 0; !known && i < extra_count; ++i)
                    if (key == extra_schema_keys[i])
                        known = true;

                if (!known)
                {
                    GLogError(u8"%s: 输出键未登记进字段清单：%s", what, key.c_str());
                    return false;
                }
            }

            return listed > 0 && actual == listed + extra_count;
        };

        const char *const schema_keys[] = { "schema", "schema_version", "schema_hash", "fields", "row_fields" };

        Check(compare_keys(metrics, schema_keys, 5, "J7 指标文档"),
              "J7 指标文档输出的键必须与登记的字段清单完全一致");
        // rh8-dangling-audit 起审计文档的 schema 块末位是 `site_fields`（逐条持有者的字段清单），
        // 不再是行清单 `row_fields`，故单独登记一份键名表。
        // rh9-audit 起再加一份 `suspect_fields`（suspects 每条明细的字段清单）。
        const char *const audit_schema_keys[] = { "schema", "schema_version", "schema_hash", "fields",
                                                  "site_fields", "suspect_fields" };

        Check(compare_keys(audit, audit_schema_keys, 6, "J7 审计文档"),
              "J7 审计文档输出的键必须与登记的字段清单完全一致");

        // 行字段清单也必须与实际行一致
        const auto row_fields = metrics.find("row_fields");
        Check(row_fields != metrics.end() && row_fields->is_array() && row_fields->size() > 0,
              "J7 行字段清单必须以非空数组输出");

        if (metrics.find("rows") != metrics.end() && metrics["rows"].is_array() && metrics["rows"].size() > 0)
        {
            const auto &row = metrics["rows"][0];
            Check(static_cast<size_t>(row.size()) == row_fields->size(),
                  "J7 行字段数必须与 row_fields 长度一致");
        }
    }

    // ── J8：资源画像（rh8-profile）──────────────────────────────────────────
    //
    // 画像只回答「哪里回收链卡着」：排序口径固定为
    // pending_releases + borrowed_slots + blocked_release，只列非 0 的大类。
    // 用 live 排序会让真正的阻塞被用量淹没，因此下面显式构造两种情形。
    {
        ledger.Reset();

        GenerationalSlotMap<GeometryAssetTag, Payload> busy;
        busy.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        GenerationalSlotMap<TextureAssetTag, Payload> calm;
        calm.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        Payload g0, g1, t0;
        const GeometryHandle hg0 = busy.Acquire(&g0);
        busy.Acquire(&g1);
        calm.Acquire(&t0);

        {
            ResourceBorrow<GeometryAssetTag, Payload> hold =
                ResourceBorrow<GeometryAssetTag, Payload>::Borrow(busy, hg0);

            Payload *handed = nullptr;
            busy.ReleaseSlot(hg0, handed);

            ledger.Publish(busy);
            // 纹理：只有存活、没有任何回收压力 ⇒ 应当**不**进画像
            ledger.Publish(calm);

            ledger.RefreshAll();

            const nlohmann::json profile = Parse(BuildResourceProfileJSON());

            Check(!profile.is_discarded(), "J8 画像 JSON 必须可解析");
            Check(profile.value("valid", false), "J8 画像必须带 valid=true");
            Check(profile.value("schema", "") == std::string(kResourceProfileSchemaName),
                  "J8 画像必须声明自己的 schema 名");
            Check(profile.value("schema_hash", 0ull) == GetResourceProfileSchemaHash(),
                  "J8 schema_hash 必须与导出函数一致");
            Check(profile.value("kind_count", 0) >= 1, "J8 至少列出有压力的大类");

            const auto kinds = profile.find("kinds");
            Check(kinds != profile.end() && kinds->is_array(), "J8 kinds 必须是数组");

            bool has_geometry = false;

            if (kinds != profile.end() && kinds->is_array())
            {
                for (size_t i = 0; i < kinds->size(); ++i)
                {
                    const nlohmann::json &k = (*kinds)[i];

                    Check(HasNumber(k, "pressure"), "J8 每行必须有数字 pressure");
                    Check(k.value("pressure", 0ull) > 0ull, "J8 画像不得列出零压力的大类");

                    if (k.value("kind", "") == std::string("geometry"))
                        has_geometry = true;

                    Check(k.value("kind", "") != std::string("texture"),
                          "J8 没有回收压力的大类不得进画像（不按 live 排序）");
                }
            }

            Check(has_geometry, "J8 有借用/被拒释放的几何大类必须出现在画像里");
            Check(profile.value("pressure_total", 0ull) >= 1ull,
                  "J8 pressure_total 必须与列出的大类一致");
        }

        // 借用归还 + 收割之后压力消失：画像不得再列出该大类。
        ValueArray<Payload *> pending;
        busy.TakePendingReleased(pending);
        ledger.RefreshAll();

        const nlohmann::json after = Parse(BuildResourceProfileJSON());
        Check(after.value("kind_count", -1) == 0,
              "J8 借用归还且载荷收割后压力清零，画像不得再列出该大类");

        ledger.Reset();
    }

    // 注销后指标、画像与审计仍须报告已发生的失配。
    {
        ledger.Reset();
        GenerationalSlotMap<GeometryAssetTag, Payload> retired;
        retired.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload p;
        const auto old = retired.Acquire(&p);
        retired.Release(old);
        ledger.Publish(retired);
        (void)retired.PeekForDiagnostics(old);
        ledger.Unpublish(&retired);

        const nlohmann::json metrics = Parse(BuildResourceMetricsJSON());
        const nlohmann::json profile = Parse(BuildResourceProfileJSON());
        const nlohmann::json audit = Parse(BuildResourceDanglingAuditJSON());
        Check(metrics.value("total_stale_resolve", 0ull) == 1ull
              && !metrics.value("healthy", true),
              "注销后指标必须保留失配并报告 unhealthy");
        Check(!profile.value("healthy", true), "注销后画像必须报告 unhealthy");
        Check(audit.value("total_stale_resolve", 0ull) == 1ull
              && !audit.value("healthy", true) && audit["suspects"].size() == 1,
              "注销后审计必须保留失配嫌疑");
        ledger.Reset();
    }

    // ── J9：协议并发一致（交接复核 ②③）─────────────────────────────────────
    //
    // 调试服务线程持续取完整指标 JSON，主线程同时发布/拒绝/帧边界重读。
    // 握手保证读写窗口真正重叠；每份响应必须内部自洽（行求和==总量、
    // healthy⇔判据字段全零）。只消费快照的实现恒满足；分行加锁的旧实现
    // 会在拒绝计数落在两次读取之间时产出撕裂响应，被第二判据直接抓住。
    {
        ledger.Reset();

        GenerationalSlotMap<GeometryAssetTag, Payload> geo;
        geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload p;
        geo.Acquire(&p);
        ledger.Publish(&geo, geo);

        MetricsReader reader;
        Check(reader.Start(), "J9 前置：读取线程必须能启动");

        bool started = false;
        for (int i = 0; i < 10000 && !started; ++i)
        {
            started = reader.reads.load() > 0;
            if (!started)
                hgl::SleepSecond(0.001);
        }
        Check(started, "J9 握手：写入开始前读取线程必须已产出首份响应");

        const uint64 reads_before = reader.reads.load();

        for (int i = 0; i < 2000; ++i)
        {
            ledger.Publish(nullptr, geo);   // 拒绝：只抬计数，不占发布者表
            ledger.RefreshAll();
            ledger.Publish(&geo, geo);

            if (0 == (i % 256))
            {
                ledger.Unpublish(&geo);
                ledger.Publish(&geo, geo);
            }
        }

        const uint64 reads_after = reader.reads.load();
        reader.stop.store(true);

        Check(reader.StopAndJoin(10.0), "J9 读取线程必须能退出");
        Check(reads_after > reads_before, "J9 写入期间读取必须持续发生（读写窗口真正重叠）");
        Check(!reader.torn.load(), "J9 响应内行求和必须与总量一致");
        Check(!reader.inconsistent.load(), "J9 healthy 必须与同一响应内的 stale/breach/rejected 自洽");

        ledger.Unpublish(&geo);
        ledger.Reset();
    }

    // ── J10：suspects 分层收录与生命周期上下文（rh9-audit）───────────────────
    //
    // 冻结判据（metrics-fields §5）：代际失配/回绕 → 释放被借用挡回 →
    // 全被借走 → 推迟表未收割。两条硬约束：
    //   · 排序按层，不按发布顺序 —— 否则身份痕迹会被回收噪声挤到后面；
    //   · 后三层是**正常中间态**，不得把 healthy 翻成假（§4），否则任何正在
    //     渲染的进程都会永远报红，真正的安全指标反而没人看。
    {
        ledger.Reset();

        GenerationalSlotMap<TextureAssetTag, Payload> held;
        held.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

        GenerationalSlotMap<GeometryAssetTag, Payload> breached;
        breached.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload t0, g0;
        const auto ht0 = held.Acquire(&t0);
        const auto hg0 = breached.Acquire(&g0);
        breached.Release(hg0);
        (void)breached.PeekForDiagnostics(hg0);   // 一次失配 ⇒ 第 1 层

        {
            ResourceBorrow<TextureAssetTag, Payload> hold =
                ResourceBorrow<TextureAssetTag, Payload>::Borrow(held, ht0);

            Payload *handed = nullptr;
            held.ReleaseSlot(ht0, handed);        // 释放被借用挡回 ⇒ 第 2 层

            // 刻意先发布「只有回收压力」的纹理：若实现按快照顺序输出，
            // 纹理会排在几何前面，下面的顺序断言就会失败。
            ledger.Publish(held);
            ledger.Publish(breached);
            ledger.RefreshAll();

            const nlohmann::json doc = Parse(BuildResourceDanglingAuditJSON());

            Check(!doc.is_discarded(), "J10 审计 JSON 必须可解析");
            Check(doc.value("schema", "") == std::string(kResourceDanglingSchemaName),
                  "J10 审计必须声明 rh9-audit 后的 schema 名");

            const auto suspects = doc.find("suspects");
            Check(suspects != doc.end() && suspects->is_array() && suspects->size() == 2,
                  "J10 身份痕迹与回收阻塞两个大类都必须被收录");

            if (suspects != doc.end() && suspects->is_array() && suspects->size() == 2)
            {
                const auto &first  = (*suspects)[0];
                const auto &second = (*suspects)[1];

                Check(first.value("kind", "") == std::string("geometry"),
                      "J10 第 1 层（代际失配）必须排在最前，不按发布顺序");
                Check(second.value("kind", "") == std::string("texture"),
                      "J10 第 2 层（释放被借用挡回）必须排在身份痕迹之后");

                Check(second.value("blocked_release", 0ull) == 1ull,
                      "J10 被挡回的释放次数必须如实上抛");
                Check(second.value("borrowed_slots", 0u) == 1u,
                      "J10 当前借用槽位数必须如实上抛");
                // 借用未归还时载荷还挂在槽位上，推迟表仍是空的（口径见
                // ResourceControlStore::CompletePendingRelease）。
                Check(second.value("pending_releases", 99u) == 0u,
                      "J10 借用未归还时推迟表必须仍为空，不得估算");
                Check(second.value("live", 99u) == 0u,
                      "J10 槽位已释放 ⇒ live 必须为 0（借用不等于存活）");
                Check(second.value("stale_resolve", 99ull) == 0ull,
                      "J10 回收阻塞不得被伪造成代际失配");
                Check(HasNumber(second, "deferred_released"),
                      "J10 尚未收割时 deferred_released 仍须以数字输出");
            }

            Check(!doc.value("healthy", true),
                  "J10 存在代际失配时必须报 unhealthy");
        }

        // 借用已归还：载荷进推迟表等待收割 ⇒ borrowed 归零、pending 抬到 1，
        // 而 blocked_release 是累计量，必须保留（这一行仍属第 2 层）。
        ledger.RefreshAll();
        {
            const nlohmann::json doc = Parse(BuildResourceDanglingAuditJSON());
            const auto suspects = doc.find("suspects");

            Check(suspects != doc.end() && suspects->is_array() && suspects->size() == 2,
                  "J10 借用归还但载荷未收割时两个大类仍须被收录");

            if (suspects != doc.end() && suspects->is_array() && suspects->size() == 2)
            {
                const auto &second = (*suspects)[1];

                Check(second.value("kind", "") == std::string("texture"),
                      "J10 归还后分层顺序不得改变");
                Check(second.value("borrowed_slots", 99u) == 0u,
                      "J10 归还后借用槽位数必须归零");
                Check(second.value("pending_releases", 0u) == 1u,
                      "J10 归还后推迟表未收割载荷数必须如实上抛");
                Check(second.value("blocked_release", 0ull) == 1ull,
                      "J10 blocked_release 是累计量，归还后不得清零");
            }
        }

        // 只剩回收压力（无任何身份痕迹、无悬挂持有者）⇒ 必须仍然 healthy。
        GetResourceTelemetryLedger().Reset();
        {
            GenerationalSlotMap<TextureAssetTag, Payload> only_pressure;
            only_pressure.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture)));

            Payload p;
            const auto h = only_pressure.Acquire(&p);

            ResourceBorrow<TextureAssetTag, Payload> hold =
                ResourceBorrow<TextureAssetTag, Payload>::Borrow(only_pressure, h);

            Payload *handed = nullptr;
            only_pressure.ReleaseSlot(h, handed);

            ledger.Publish(only_pressure);
            ledger.RefreshAll();

            const nlohmann::json doc = Parse(BuildResourceDanglingAuditJSON());

            Check(doc["suspects"].is_array() && doc["suspects"].size() == 1,
                  "J10 只有回收压力的大类也必须进 suspects（明细可见）");
            Check(doc.value("total_stale_resolve", 99ull) == 0ull,
                  "J10 前置：本场景没有任何代际失配");
            Check(doc.value("healthy", false),
                  "J10 借用/推迟释放是正常中间态，不得把 healthy 翻成假");
        }

        ledger.Reset();
    }

    // ── J11：resource.get_snapshot 与指标文档同源，并带核心层规范文本 ──────────────
    {
        ledger.Reset();

        GenerationalSlotMap<GeometryAssetTag, Payload> snap_geo;
        snap_geo.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        Payload sa, sb;
        snap_geo.Acquire(&sa);
        snap_geo.Acquire(&sb);
        ledger.Publish(snap_geo);

        const nlohmann::json doc     = Parse(BuildResourceSnapshotJSON());
        const nlohmann::json metrics = Parse(BuildResourceMetricsJSON());

        Check(!doc.is_discarded(), "J11 快照文档必须是合法 JSON");
        Check(!metrics.is_discarded(), "J11 前置：指标文档必须是合法 JSON");
        Check(doc.value("valid", false), "J11 valid 为真");
        Check(doc["rows"].is_array() && doc["rows"].size() == 1, "J11 只登记 Geometry 一行");
        Check(doc.value("total_live", 0ull) == 2ull, "J11 total_live 为 2");
        Check(doc.value("healthy", false), "J11 干净场景 healthy 为真");

        // 同源：行数组必须与指标文档逐字段相同，而不是各算一遍再碰巧相等。
        Check(doc["rows"] == metrics["rows"], "J11 rows 与指标文档逐字段同源");
        Check(doc.value("total_live", 0ull) == metrics.value("total_live", 99ull),
              "J11 total_live 与指标文档一致");
        Check(doc.value("healthy", false) == metrics.value("healthy", true),
              "J11 healthy 与指标文档一致");

        const std::string canonical = doc.value("canonical", std::string());
        Check(!canonical.empty(), "J11 canonical 非空");
        const auto snap = ledger.GetSnapshot();
        Check(canonical == std::string(BuildResourceSnapshotCanonicalText(snap).c_str()),
              "J11 canonical 与核心层规范文本逐字节相同");

        Check(doc.value("schema", std::string()) == std::string(kResourceSnapshotSchemaName),
              "J11 schema 名与导出常量一致");
        Check(doc.value("schema_version", 0u) == kResourceProtocolSchemaVersion,
              "J11 schema_version 与协议版本一致");
        const uint64 snap_hash = doc.value("schema_hash", 0ull);
        Check(snap_hash == GetResourceSnapshotSchemaHash(), "J11 schema_hash 与实现一致");
        Check(snap_hash != 0, "J11 schema_hash 非零");
        Check(snap_hash != GetResourceMetricsSchemaHash(), "J11 与指标 schema 摘要互不相同");
        Check(snap_hash != GetResourceSourcesSchemaHash(), "J11 与来源 schema 摘要互不相同");
        Check(snap_hash != GetResourceBaselineSchemaHash(), "J11 与基线 schema 摘要互不相同");
        Check(GetResourceSnapshotSchemaHash() == snap_hash, "J11 摘要稳定可复算");

        const char *const snapshot_schema_keys[] = {
            "schema", "schema_version", "schema_hash", "fields", "row_fields"
        };
        Check(CheckFieldRegistry(doc, snapshot_schema_keys, 5, "J11 快照文档"),
              "J11 实际键与登记清单完全一致");
        Check(doc["fields"].size() == 13, "J11 顶层字段清单 13 项");
        Check(doc["row_fields"].size() == 22, "J11 行字段清单 22 项");
        Check(doc["rows"][0].size() == doc["row_fields"].size(), "J11 行键数与 row_fields 一致");

        ledger.Reset();
    }

    // ── J12：resource.get_sources 暴露来源账本，两个 rejected 口径分开 ─────────────
    {
        auto &sources = GetResourceSourceLedger();
        sources.Reset();

        const uint32 ta = sources.RegisterSource(ResourceKind::Texture, "asset:/tex/a");
        const uint32 tb = sources.RegisterSource(ResourceKind::Texture, "asset:/tex/b");
        const uint32 gg = sources.RegisterSource(ResourceKind::Geometry, "asset:/geo/g");
        Check(ta != ResourceSourceLedger::kInvalidSource, "J12 来源 a 登记成功");
        Check(tb != ResourceSourceLedger::kInvalidSource, "J12 来源 b 登记成功");
        Check(gg != ResourceSourceLedger::kInvalidSource, "J12 来源 g 登记成功");
        Check(sources.RecordAcquire(ta, 2), "J12 a 获取 2");
        Check(sources.RecordAcquire(tb, 1), "J12 b 获取 1");
        Check(sources.RecordAcquire(gg, 1), "J12 g 获取 1");
        Check(sources.RecordRelease(gg, 1), "J12 g 归还 1");
        Check(sources.RecordRelease(tb, 3), "J12 b 超额归还 3");

        const nlohmann::json doc = Parse(BuildResourceSourcesJSON());
        Check(!doc.is_discarded(), "J12 来源文档必须是合法 JSON");
        Check(doc.value("valid", false), "J12 valid 为真");
        Check(doc["rows"].is_array() && doc["rows"].size() == 3, "J12 逐来源明细 3 行");
        Check(doc["kinds"].is_array() && doc["kinds"].size() == 2, "J12 大类聚合 2 行");
        Check(doc.value("total_sources", 0ull) == 3ull, "J12 total_sources 为 3");
        Check(doc.value("total_live", 0ull) == 2ull, "J12 total_live 为 2");
        Check(doc.value("total_over_release", 0ull) == 2ull, "J12 total_over_release 为 2");
        Check(doc.value("has_live_leak", false), "J12 仍有未归还来源，has_live_leak 为真");
        Check(!doc.value("healthy", true), "J12 有泄漏与超额归还，healthy 必须为假");

        // 大类聚合按 kind 数值升序：Geometry 在 Texture 之前。
        Check(doc["kinds"][0].value("kind", std::string()) ==
                  std::string(GetResourceKindName(ResourceKind::Geometry)),
              "J12 聚合首行是 Geometry");
        Check(doc["kinds"][1].value("kind", std::string()) ==
                  std::string(GetResourceKindName(ResourceKind::Texture)),
              "J12 聚合次行是 Texture");
        Check(doc["kinds"][0].value("sources", 0u) == 1u, "J12 Geometry 一个来源");
        Check(doc["kinds"][0].value("live", 1ull) == 0ull, "J12 Geometry 已全部归还");
        Check(doc["kinds"][1].value("sources", 0u) == 2u, "J12 Texture 两个来源");
        Check(doc["kinds"][1].value("acquired", 0ull) == 3ull, "J12 Texture 累计获取 3");
        Check(doc["kinds"][1].value("released", 0ull) == 3ull, "J12 Texture 累计归还 3");
        Check(doc["kinds"][1].value("live", 0ull) == 2ull, "J12 Texture 仍在用 2");
        Check(doc["kinds"][1].value("over_release", 0ull) == 2ull, "J12 Texture 超额归还 2");

        // 名字只出现在逐来源明细里；基线与大类聚合刻意不带名字（调用方可给任意文本）。
        Check(doc["rows"][0].size() == 8, "J12 来源行 8 字段");
        Check(doc["kinds"][0].size() == 7, "J12 大类行 7 字段");
        Check(doc["rows"][0].contains("name"), "J12 逐来源明细含来源名");
        Check(!doc["kinds"][0].contains("name"), "J12 大类聚合不含来源名");

        Check(doc.value("schema", std::string()) == std::string(kResourceSourcesSchemaName),
              "J12 schema 名与导出常量一致");
        Check(doc.value("schema_version", 0u) == kResourceProtocolSchemaVersion,
              "J12 schema_version 与协议版本一致");
        Check(doc.value("schema_hash", 0ull) == GetResourceSourcesSchemaHash(),
              "J12 schema_hash 与实现一致");

        const char *const sources_schema_keys[] = {
            "schema", "schema_version", "schema_hash", "fields", "row_fields", "kind_fields"
        };
        Check(CheckFieldRegistry(doc, sources_schema_keys, 6, "J12 来源文档"),
              "J12 实际键与登记清单完全一致");
        Check(doc["fields"].size() == 10, "J12 顶层字段清单 10 项");
        Check(doc["row_fields"].size() == 8, "J12 来源行字段清单 8 项");
        Check(doc["kind_fields"].size() == 7, "J12 大类行字段清单 7 项");

        // 行内 rejected 与账本级 rejected 是两个口径：登记被拒只进后者。
        Check(doc.value("total_rejected", 1ull) == 0ull, "J12 行内 rejected 汇总为 0");
        Check(doc.value("ledger_rejected", 1ull) == 0ull, "J12 尚无登记被拒");
        Check(sources.RegisterSource(ResourceKind::Invalid, "bad") == ResourceSourceLedger::kInvalidSource,
              "J12 非法大类登记被拒");
        const nlohmann::json again = Parse(BuildResourceSourcesJSON());
        Check(again.value("ledger_rejected", 0ull) == 1ull, "J12 登记被拒计入 ledger_rejected");
        Check(again.value("total_rejected", 1ull) == 0ull, "J12 登记被拒不进行内 rejected");

        sources.Reset();
    }

    // ── J13：resource.save_baseline 真的落盘，回读逐字节相同 ───────────────────────
    {
        const nlohmann::json doc = Parse(SaveResourceTelemetryBaselineJSON());
        Check(!doc.is_discarded(), "J13 基线文档必须是合法 JSON");
        Check(doc.value("valid", false), "J13 落盘成功");
        Check(doc.value("error", std::string("x")).empty(), "J13 成功时 error 为空串");

        const std::string path = doc.value("path", std::string());
        Check(!path.empty(), "J13 path 非空");
        Check(path.find(".ulre-captures") == 0, "J13 落盘目录固定为 .ulre-captures");
        Check(path.find("resource_baseline_") != std::string::npos, "J13 文件名带基线前缀");

        const std::string canonical = doc.value("canonical", std::string());
        Check(doc.value("bytes", 0ull) == static_cast<uint64>(canonical.size()),
              "J13 bytes 等于规范文本长度");
        AnsiStringList lines;
        SplitResourceBaselineLines(AnsiString(canonical.c_str()), lines);
        Check(doc.value("line_count", 0u) == static_cast<uint32>(lines.GetCount()),
              "J13 line_count 等于切分行数");
        Check(lines.GetCount() > 3, "J13 三段基线多于三行");
        Check(lines[0] == AnsiString("[snapshot]"), "J13 首段是 snapshot");

        const OSString disk_path = ToOSString(path.c_str());
        Check(filesystem::FileExist(disk_path), "J13 文件真的在磁盘上");
        AnsiString back;
        Check(ReadResourceTelemetryBaseline(disk_path, back), "J13 回读成功");
        Check(back == AnsiString(canonical.c_str()), "J13 回读与规范文本逐字节相同");
        Check(CompareResourceTelemetryBaseline(AnsiString(canonical.c_str()), back).same,
              "J13 自比对无差异");

        Check(doc.value("schema", std::string()) == std::string(kResourceBaselineSchemaName),
              "J13 schema 名与导出常量一致");
        Check(doc.value("schema_version", 0u) == kResourceProtocolSchemaVersion,
              "J13 schema_version 与协议版本一致");
        Check(doc.value("schema_hash", 0ull) == GetResourceBaselineSchemaHash(),
              "J13 schema_hash 与实现一致");

        const char *const baseline_schema_keys[] = {
            "schema", "schema_version", "schema_hash", "fields"
        };
        Check(CheckFieldRegistry(doc, baseline_schema_keys, 4, "J13 基线文档"),
              "J13 实际键与登记清单完全一致");
        Check(doc["fields"].size() == 6, "J13 顶层字段清单 6 项");
        Check(!doc.contains("row_fields"), "J13 基线文档没有行字段清单");

        Check(filesystem::FileDelete(disk_path), "J13 清理基线文件");
        Check(!filesystem::FileExist(disk_path), "J13 清理后文件不存在");
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceTelemetryJson: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceTelemetryJson: %d 项全部通过 ===", g_passed);
    return 0;
}
