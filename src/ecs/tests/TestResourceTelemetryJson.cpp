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
//
// 依赖 ULRE_ENABLE_DEBUG_BRIDGE（协议实现编在该门控内），关闭时不注册本目标。

#include <hgl/vk/ResourceTelemetryJson.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/util/json/JsonTool.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;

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
        Check(compare_keys(audit, schema_keys, 4, "J7 审计文档"),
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

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceTelemetryJson: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceTelemetryJson: %d 项全部通过 ===", g_passed);
    return 0;
}
