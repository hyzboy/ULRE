// R32: material authoring declarations stay separate from runtime rows,
// pipeline caches and execution-side GPU bindings.
#include <hgl/ecs/render/MaterialAuthoringDeclaration.h>
#include <hgl/ecs/render/PresentationFacts.h>
#include <hgl/ecs/support/render/MaterialBindingAdapter.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/pipeline/BatchPlanning.h>
#include <hgl/ecs/support/pipeline/MaterialSelectionFacts.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestMaterialBindingBoundary 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }
        return ok;
    }

    MaterialDataResourceDeclaration MakeDeclaration(const hgl::scene::GlobalSSBOType type,
                                                    const uint32_t id,
                                                    const uint32_t row)
    {
        MaterialDataResourceDeclaration declaration{};
        declaration.ssbo_type = static_cast<uint32_t>(type);
        declaration.ssbo_id = id;
        declaration.data_index = row;
        return declaration;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialBindingBoundary"));

    static_assert(!std::is_same_v<MaterialDataResourceDeclaration,
                                  hgl::scene::GlobalSSBOBinding>,
                  "authoring declaration must not be the GPU binding type");

    MaterialBindingAdapter adapter;
    const EntityID first(1);
    const EntityID second(2);
    const auto valid = MakeDeclaration(hgl::scene::GlobalSSBOType::PBRSurface, 3u, 42u);

    Check(!adapter.Bind(EntityID(), valid) && adapter.GetBindingCount() == 0,
          "invalid entity must not bind a material row");
    Check(adapter.Bind(first, valid), "valid declaration must bind");
    const auto *stored = adapter.Find(first);
    Check(stored && stored->ssbo_type == hgl::scene::GlobalSSBOType::PBRSurface
       && stored->ssbo_id == 3u && stored->data_index == 42u
       && adapter.HasBinding(first) && adapter.GetBindingCount() == 1,
          "execution adapter must own the concrete GPU binding");

    MaterialDataResourceDeclaration invalid = valid;
    invalid.data_index = kInvalidMaterialDataResourceRow;
    Check(!adapter.Bind(second, invalid) && !adapter.HasBinding(second)
       && adapter.Find(first) && adapter.Find(first)->data_index == 42u,
          "invalid declaration must be rejected without disturbing other entities");
    invalid = valid;
    invalid.ssbo_type = 0xFFFFu;
    Check(!adapter.Bind(second, invalid),
          "unknown SSBO type must be rejected");

    Check(adapter.Bind(first, MakeDeclaration(hgl::scene::GlobalSSBOType::PBRSurface, 4u, 7u))
       && adapter.GetBindingCount() == 1 && adapter.Find(first)->data_index == 7u,
          "rebinding replaces the entity binding in place");
    Check(adapter.Bind(first, MaterialDataResourceDeclaration{})
       && !adapter.HasBinding(first) && adapter.GetBindingCount() == 0,
          "empty declaration clears the entity binding");
    Check(adapter.Bind(first, valid) && adapter.Bind(second, valid)
       && adapter.GetBindingCount() == 2,
          "multiple entities hold independent bindings");
    adapter.ClearAll();
    Check(adapter.GetBindingCount() == 0,
          "ClearAll must release every binding");

    {
        ECSContext context("MaterialBindingOwner");
        Entity *entity_a = context.CreateEntity();
        Entity *entity_b = context.CreateEntity();
        if (!Check(entity_a && entity_b, "context must create entities"))
            return 1;
        const EntityID id_a = entity_a->GetEntityID();
        const EntityID id_b = entity_b->GetEntityID();

        MaterialData *material_a = context.RenderData().GetOrCreateMaterialData(entity_a);
        if (!Check(material_a, "material authoring record must be created"))
            return 1;

        ::hgl::mtl::MaterialPipelineConfig config_a{};
        config_a.alpha_blend = true;
        ::hgl::mtl::MaterialPipelineConfig config_b{};
        config_b.wireframe = true;
        auto &pipelines = context.RenderData().GetMaterialRuntimePipelineTable();
        pipelines.Set(id_a, nullptr, nullptr, nullptr, config_a);
        pipelines.Set(id_b, nullptr, nullptr, nullptr, config_b);

        Check(pipelines.GetConfig(id_a, nullptr).alpha_blend
           && pipelines.GetConfig(id_b, nullptr).wireframe,
              "baseline per-entity pipeline cache entries must be observable");

        const uint32_t before = material_a->GetAuthoredGeneration();
        Check(material_a->SetDataResource(valid)
           && material_a->HasDataResource()
           && material_a->GetDataResourceBinding()
           && material_a->GetDataResourceBinding()->data_index == 42u
           && material_a->GetAuthoredGeneration() == before + 1,
              "authoring resource change must update adapter binding and generation");
        Check(!pipelines.GetConfig(id_a, nullptr).alpha_blend
           && pipelines.GetConfig(id_b, nullptr).wireframe,
              "material replacement must clear only the changed entity pipeline cache");

        Check(material_a->SetDataResource(MaterialDataResourceDeclaration{})
           && !material_a->HasDataResource()
           && material_a->GetAuthoredGeneration() == before + 2,
              "clearing resource declaration must clear adapter binding once");

        if (!Check(material_a->SetDataResource(valid)
               && context.RenderData().MaterialBindings().HasBinding(id_a)
               && context.RenderData().MaterialBindings().Bind(id_b, valid),
                   "rebinding before destroy must succeed"))
            return 1;
        context.DestroyEntity(id_a);
        Check(!context.RenderData().MaterialBindings().HasBinding(id_a)
           && context.RenderData().MaterialBindings().HasBinding(id_b),
              "entity destruction must clear only that entity's material binding");
        context.DestroyEntity(id_b);
    }

    {
        using namespace hgl::ecs::pass_prepare;
        const BatchTemplateGroupKey triangles{10u, 0u, 100u};
        const BatchTemplateGroupKey lines{
            10u, 0u, 100u, hgl::render::PrimitiveType::Lines};
        Check(!(triangles == lines)
           && triangles.primitive_type == hgl::render::PrimitiveType::Triangles,
              "batch template group key must distinguish primitive topology");

        SinglePrimitiveTemplateKey template_triangles{};
        template_triangles.geometry_id = 9u;
        SinglePrimitiveTemplateKey template_lines = template_triangles;
        template_lines.primitive_type = hgl::render::PrimitiveType::Lines;
        Check(!(template_triangles == template_lines)
           && SinglePrimitiveTemplateKeyHash{}(template_triangles)
                != SinglePrimitiveTemplateKeyHash{}(template_lines),
              "template key and hash must include primitive topology");

        MaterialSelectionFactInputs input{};
        input.entity_id = EntityID(5);
        input.material_source_present = true;
        input.runtime_row_present = true;
        input.runtime_row_id = 1u;
        input.recipe_hash = 11u;
        input.effective_recipe_hash = 11u;
        input.primitive_type = hgl::render::PrimitiveType::Triangles;
        const MaterialSelectionFacts triangle_facts = ProjectMaterialSelectionFacts(input);
        const MaterialSelectionRequestFacts triangle_request =
            ProjectMaterialSelectionRequestFacts(triangle_facts);
        input.primitive_type = hgl::render::PrimitiveType::Lines;
        const MaterialSelectionFacts line_facts = ProjectMaterialSelectionFacts(input);
        const MaterialSelectionRequestFacts line_request =
            ProjectMaterialSelectionRequestFacts(line_facts);
        Check(triangle_request.primitive_type == hgl::render::PrimitiveType::Triangles
           && line_request.primitive_type == hgl::render::PrimitiveType::Lines
           && triangle_request.primitive_type != line_request.primitive_type,
              "program request facts must preserve primitive topology");
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestMaterialBindingBoundary: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestMaterialBindingBoundary: %d 项全部通过 ===", g_passed);
    return 0;
}
