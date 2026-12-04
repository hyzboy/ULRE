#include <hgl/vk/ResourceTelemetryJson.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/util/json/JsonTool.h>

namespace hgl::graph
{
    namespace
    {
        /// 资源大类的稳定文本名（协议字段，勿随枚举重排而变）
        const char *GetResourceKindName(const ResourceKind kind)
        {
            switch (kind)
            {
                case ResourceKind::Geometry:       return "geometry";
                case ResourceKind::Texture:        return "texture";
                case ResourceKind::MaterialRecipe: return "material_recipe";
                case ResourceKind::ModelTemplate:  return "model_template";
                case ResourceKind::Pipeline:       return "pipeline";
                case ResourceKind::Font:           return "font";
                case ResourceKind::Primitive:      return "primitive";
                default:                           return "invalid";
            }
        }
    }//namespace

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
