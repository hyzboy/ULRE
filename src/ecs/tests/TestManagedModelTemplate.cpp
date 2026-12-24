#include <hgl/ecs/support/material/ManagedModelTemplate.h>
#include <hgl/ecs/support/material/ManagedMaterialRuntime.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/app/AppFramework.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <cstring>
#include <cstdint>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"TestManagedModelTemplate FAIL: %s", what);
        }
    }

    uint32_t CountEntities(ECSContext *world)
    {
        uint32_t count = 0u;
        if (world)
            world->ForEachAliveEntity([&count](const Entity *) { ++count; });
        return count;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestManagedModelTemplate"));
    AppFramework app(OS_TEXT("TestManagedModelTemplate"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过受管模型模板验收");
        (void)app.Close();
        return 77;
    }

    ECSContext *world = app.GetECSContext();
    GraphicsContext *graphics = world ? world->Environment().GetGraphicsContext() : nullptr;
    GeometryAssetRegistry *geometry_registry =
        graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
    GlobalSSBOBufferRegistry *registry =
        graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
    MaterialRuntimeTable *runtime =
        world ? world->RenderData().RuntimeMaterials() : nullptr;
    ModelTemplateMaterialTable *table =
        world ? world->RenderData().TemplateMaterials() : nullptr;
    Check(world && graphics && geometry_registry && registry && runtime && table,
          "managed model context/resources available");
    if (failed)
    {
        (void)app.Close();
        return 1;
    }

    const GeometryVertexFormat format{
        { VertexSemantic::Position, VF_V3F },
        { VertexSemantic::TexCoord, VF_V2F },
        { VertexSemantic::Normal,   VF_V3F },
    };
    GeometryAsset *asset = geometry_registry->GetOrLoadURI(
        OS_TEXT("geo:builtin:cube"), &format);
    const GeometryHandle geometry_handle =
        asset ? geometry_registry->HandleOf(asset) : GeometryHandle{};
    Check(asset && asset->GetGeometry() && geometry_handle.IsValid(),
          "managed geometry fixture ready");
    if (failed)
    {
        (void)app.Close();
        return 1;
    }

    MaterialRuntimeKey key{};
    key.program_build_context = 11u;
    key.recipe_hash = 22u;
    key.data_index_row = 7u;
    const MaterialRuntimeRowID row = runtime->Intern(key);
    Check(row != INVALID_MATERIAL_RUNTIME_ROW_ID && runtime->Get(row) != nullptr
          && runtime->Get(row)->data_index_row == uint32_t(-1),
          "unmaterialized material row starts pending");

    ManagedModelPartInput parts[2]{};
    parts[0].geometry_handle = geometry_handle;
    parts[0].local_matrix = math::Matrix4f(1.0f);
    parts[0].material.runtime_row = row;
    parts[0].material.can_cast_shadow = true;
    parts[0].material.is_opaque = true;
    parts[0].primitive_type = PrimitiveType::Triangles;
    parts[1].geometry_handle = geometry_handle;
    parts[1].local_matrix = hgl::math::Identity4f;
    parts[1].local_matrix[3][0] = 1.5f;
    parts[1].material.runtime_row = row;
    parts[1].material.can_cast_shadow = false;
    parts[1].material.is_opaque = true;
    parts[1].primitive_type = PrimitiveType::Lines;

    const uint32_t entities_before = CountEntities(world);
    const uint32_t bindings_before = table->GetCount();
    auto *template_pool = registry->GetPool(GlobalSSBOType::ModelTemplatePool);
    Check(template_pool != nullptr, "model template pool available");
    if (!template_pool)
    {
        (void)app.Close();
        return 1;
    }
    const uint32_t active_before = template_pool->GetActiveCount();

    ManagedModelTemplate pending;
    Check(PrepareManagedModelTemplate(world, parts, 2u, pending)
              == ModelTemplateBuildStatus::Pending
              && !pending.IsReady() && !pending.handle.IsValid()
              && template_pool->GetActiveCount() == active_before
              && table->GetCount() == bindings_before
              && CountEntities(world) == entities_before,
          "unmaterialized material waits without allocating or seeding");

    runtime->GetMutable(row)->data_index_row = key.data_index_row;
    ManagedModelTemplate ready;
    Check(PrepareManagedModelTemplate(world, parts, 2u, ready)
              == ModelTemplateBuildStatus::Ready
              && ready.IsReady() && ready.handle.IsValid()
              && ready.template_id != scene::ssbo::kInvalidModelTemplateID
              && ready.world_identity == world->RenderData().GetWorldIdentity()
              && registry->ResolveModelTemplateID(ready.handle) == ready.template_id
              && table->HasBinding(ready.template_id)
              && CountEntities(world) == entities_before,
          "ready definition publishes a generational handle without a seed entity");

    const TemplateRenderBinding *binding =
        ready.IsReady() ? table->FindBinding(ready.template_id) : nullptr;
    Check(binding && binding->template_handle == ready.handle
          && binding->groups.GetCount() == 2
          && binding->groups[0].primitive_type == PrimitiveType::Triangles
          && binding->groups[1].primitive_type == PrimitiveType::Lines
          && binding->groups[0].slot_geometry.GetCount() == 1
          && binding->groups[1].slot_geometry.GetCount() == 1
          && binding->groups[0].casts_shadow
          && !binding->groups[1].casts_shadow,
          "mixed PrimitiveType keeps separate shading groups and per-part flags");
    const scene::ssbo::ModelTemplateRow *template_row = ready.IsReady()
        ? registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
              GlobalSSBOType::ModelTemplatePool, ready.template_id) : nullptr;
    Check(template_row && template_row->part_count == 2u
          && template_row->shading_group_count == 2u,
          "template row reflects two parts/groups");

    const uint32_t live_tid = ready.template_id;
    const ModelTemplateHandle live_handle = ready.handle;
    ECSContext other_world("ManagedModelOtherWorld");
    Check(!ReleaseManagedModelTemplate(&other_world, ready)
              && ready.IsReady() && table->HasBinding(live_tid)
              && registry->ResolveModelTemplateID(live_handle) == live_tid,
          "wrong-world release is rejected without touching binding");

    Check(ReleaseManagedModelTemplate(world, ready)
              && !ready.IsReady() && !ready.handle.IsValid()
              && !table->HasBinding(live_tid)
              && registry->ResolveModelTemplateID(live_handle)
                     == scene::ssbo::kInvalidModelTemplateID
              && !registry->IsModelTemplatePublished(live_tid)
              && !ReleaseManagedModelTemplate(world, ready),
          "managed release retires identity and clears the value");

    const uint32_t entities_after_release = CountEntities(world);
    const uint32_t active_after_release = template_pool->GetActiveCount();

    ManagedModelPartInput board_parts[3]{};
    for (uint32_t p = 0u; p < 3u; ++p)
    {
        board_parts[p] = parts[0];
        board_parts[p].material.runtime_row = INVALID_MATERIAL_RUNTIME_ROW_ID;
        board_parts[p].uses_instance_material = true;
        board_parts[p].local_matrix = hgl::math::Identity4f;
        board_parts[p].local_matrix[3][0] = static_cast<float>(p) * 2.0f;
    }
    ManagedModelTemplate board_template;
    Check(PrepareManagedModelTemplate(world, board_parts, 3u, board_template)
              == ModelTemplateBuildStatus::Ready && board_template.IsReady()
              && table->HasBinding(board_template.template_id),
          "multi-part instance-material definition prepares without runtime rows");
    const TemplateRenderBinding *board_binding = board_template.IsReady()
        ? table->FindBinding(board_template.template_id) : nullptr;
    Check(board_binding && board_binding->uses_instance_material
          && board_binding->groups.GetCount() == 1
          && board_binding->groups[0].runtime_row == INVALID_MATERIAL_RUNTIME_ROW_ID
          && board_binding->groups[0].slot_geometry.GetCount() == 1
          && board_binding->groups[0].slot_count.GetCount() == 1
          && board_binding->groups[0].slot_count[0] == 3u
          && board_binding->owned_part_rows.IsEmpty(),
          "instance-material binding groups three parts on one geometry bucket");
    bool board_parts_use_host_material = board_template.IsReady();
    if (board_parts_use_host_material)
    {
        const auto *board_row = registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
            GlobalSSBOType::ModelTemplatePool, board_template.template_id);
        board_parts_use_host_material = board_row && board_row->part_count == 3u;
        for (uint32_t p = 0u; board_parts_use_host_material && p < 3u; ++p)
        {
            const auto *part_row = registry->GetTypedRow<scene::ssbo::ModelPartRow>(
                GlobalSSBOType::ModelPartPool, board_row->part_offset + p);
            board_parts_use_host_material = part_row
                && (part_row->part_flags & scene::ssbo::kModelPartFlagHasMaterial) == 0u
                && part_row->material_id == 0u && part_row->texture_id == 0u;
        }
    }
    Check(board_parts_use_host_material,
          "instance-material parts leave material binding to the host entity");
    const uint32_t board_template_id = board_template.template_id;
    Check(ReleaseManagedModelTemplate(world, board_template)
              && !table->HasBinding(board_template_id),
          "instance-material template retires through managed release");
    const uint32_t active_after_board_release = template_pool->GetActiveCount();

    ::hgl::mtl::MaterialRecipe material_recipe{};
    material_recipe.recipe_name = "TestManagedMaterialRuntime";
    material_recipe.domain = ::hgl::mtl::MaterialDomain::UnlitSolid;
    ManagedMaterialInput material_input{};
    material_input.recipe = &material_recipe;
    material_input.vertex_format = &format;
    material_input.primitive_type = PrimitiveType::Triangles;
    ManagedMaterialRuntime material_a;
    const uint32_t entities_before_material = CountEntities(world);
    Check(PrepareManagedMaterial(world, material_input, material_a)
              == ManagedMaterialStatus::Ready && material_a.IsReady()
              && runtime->Get(material_a.row) != nullptr
              && runtime->Get(material_a.row)->data_index_row == 0u
              && runtime->Get(material_a.row)->cached_effective_recipe.recipe_name
                     == material_recipe.recipe_name
              && CountEntities(world) == entities_before_material,
          "managed material prepares a shared runtime row without a seed entity");
    ManagedMaterialRuntime material_b;
    Check(PrepareManagedMaterial(world, material_input, material_b)
              == ManagedMaterialStatus::Ready && material_b.row == material_a.row
              && runtime->GetRefCount(material_a.row) == 2u,
          "managed material reuses the same runtime row and retains its own reference");
    const uint32_t material_row = material_a.row;
    ECSContext material_other_world("ManagedMaterialOtherWorld");
    Check(!ReleaseManagedMaterial(&material_other_world, material_a)
              && material_a.IsReady() && runtime->Get(material_row) != nullptr,
          "managed material wrong-world release is rejected");
    Check(ReleaseManagedMaterial(world, material_a)
              && ReleaseManagedMaterial(world, material_b)
              && !material_a.IsReady() && !material_b.IsReady()
              && runtime->Get(material_row) == nullptr,
          "managed material release returns the runtime row after the last reference");
    ManagedMaterialInput invalid_material = material_input;
    invalid_material.recipe = nullptr;
    ManagedMaterialRuntime material_failed;
    Check(PrepareManagedMaterial(world, invalid_material, material_failed)
              == ManagedMaterialStatus::Failed && !material_failed.IsReady()
              && CountEntities(world) == entities_before_material,
          "invalid managed material input fails without allocation");

    ManagedModelPartInput invalid[2]{ parts[0], parts[1] };
    invalid[0].material.runtime_row = 0x7FFFFFFFu;
    ManagedModelTemplate failed_prepare;
    Check(PrepareManagedModelTemplate(world, invalid, 2u, failed_prepare)
              == ModelTemplateBuildStatus::Failed
              && !failed_prepare.IsReady() && !failed_prepare.handle.IsValid()
              && template_pool->GetActiveCount() == active_after_board_release
              && table->GetCount() == 0u
              && CountEntities(world) == entities_after_release,
          "dead material row fails without partial allocation");

    ManagedModelPartInput bad_handle[2]{ parts[0], parts[1] };
    bad_handle[1].geometry_handle = GeometryHandle{};
    Check(PrepareManagedModelTemplate(world, bad_handle, 2u, failed_prepare)
              == ModelTemplateBuildStatus::Failed
              && !failed_prepare.IsReady()
              && template_pool->GetActiveCount() == active_after_board_release
              && table->GetCount() == 0u
              && CountEntities(world) == entities_after_release,
          "invalid geometry identity fails before allocation");

    runtime->Release(row);
    (void)app.Close();
    if (failed == 0)
    {
        GLogInfo(u8"=== TestManagedModelTemplate: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestManagedModelTemplate: %d checks, %d failed ===", checks, failed);
    return 1;
}
