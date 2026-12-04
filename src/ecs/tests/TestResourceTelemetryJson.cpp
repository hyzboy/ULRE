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

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceTelemetryJson: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceTelemetryJson: %d 项全部通过 ===", g_passed);
    return 0;
}
