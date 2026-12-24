// StaticMeshModelInstance.cpp — .model 场景 → 单根 ECS 实体 + GPU 模型模板

#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/material/ModelTemplateBuilder.h>
#include <hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include <hgl/scene/vulkan/assets/MaterialRuntimeBinding.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/log/Log.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include <glm/gtc/quaternion.hpp>

#include<hgl/mtl/MtlIncludes.h>

DEFINE_LOGGER_MODULE(StaticMeshModel)
USE_MODULE_LOGGER(StaticMeshModel)

namespace hgl::ecs
{
    namespace
    {
        const math::Vector3f kUnitPosition(0.0f, 0.0f, 0.0f);
        const math::Quatf kUnitRotation(1.0f, 0.0f, 0.0f, 0.0f);
        const math::Vector3f kUnitScale(1.0f, 1.0f, 1.0f);

        ::hgl::mtl::ShaderProgramPurpose GetForwardPurpose(
            const scene::PrimitiveVariantPurpose purpose)
        {
            switch (purpose)
            {
            case scene::PrimitiveVariantPurpose::DepthOnly:
                return ::hgl::mtl::ShaderProgramPurpose::DepthOnly;
            case scene::PrimitiveVariantPurpose::ShadowCaster:
                return ::hgl::mtl::ShaderProgramPurpose::ShadowDepth;
            default:
                return ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
            }
        }
    }

    StaticMeshModelInstance::~StaticMeshModelInstance()
    {
        // 析构期无法重试 ⇒ 失败必须转交管理侧（c45b），不能带着登记一起消失。
        Release(false, true);
    }

    bool StaticMeshModelInstance::Release(const bool root_entity_is_destroying,
                                          const bool destructing)
    {
        if (world && root_entity.IsValid())
        {
            ecs::Entity *root = world->GetEntity(root_entity);
            if (root)
            {
                if (auto *model_ref = root->GetComponent<GPUModelRefComponent>())
                    if (model_ref->GetTemplateID() == model_template_id)
                        model_ref->SetTemplateBinding(0u);

                if (owns_root_entity)
                {
                    world->DestroyEntity(root_entity);
                }
                else if (!root_entity_is_destroying)
                {
                    if (ecs::IsValidTransformID(root_transform))
                        world->Spatial().DestroyTransform(root_transform);

                    const ecs::BoundingBoxAccessor bounds =
                        world->Spatial().GetBoundingBoxByEntity(root_entity);
                    if (bounds.IsValid())
                        world->Spatial().DestroyBoundingBox(bounds.GetID());
                }
            }
        }

        // 实体侧已经处置完 ⇒ 立刻失效，避免下面提前返回后被第二次 Release 重复销毁。
        root_entity = ecs::EntityID::Invalid();
        root_transform = ecs::INVALID_TRANSFORM_ID;
        owns_root_entity = false;

        // 模板必须先注销、**且确实注销成功**，才能放手几何资产。
        //
        // 为什么顺序不能含糊：模板的 `ModelPartRow.geometry_id` 是写进 VRAM 的行号，
        // 而 `owned_assets` 里只有 `PrimitiveAsset`（裸 `Geometry*` / 非拥有句柄），
        // 一旦 Clear 就等于放弃「这些几何还有人指着」的唯一凭据。若此时模板仍在表里，
        // 它的部件行会在有界退休（R5-c）回收掉那些行之后指向别人的 MeshDrawParams ——
        // 那是别名破坏，不是泄漏。
        //
        // 失败 ⇒ 保活（O1 = leak_and_report）：几何资产与 world/model_template_id 原样保留，
        // 由后续 Release 重试注销；这比「模板残留 + 几何已回收」安全得多。
        if (world && model_template_id != 0u)
        {
            scene::GraphicsContext *graphics =
                world->Environment().GetGraphicsContext();
            scene::GlobalSSBOBufferRegistry *registry =
                graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;

            if (!DestroyMultiMaterialModelTemplate(registry, world, model_template_id, model_template_handle))
            {
                FLogErrorF("Release: GPU 模型模板注销失败（template={}）⇒ 保留 {} 份几何资产与模板登记等待重试（先销毁模板再放几何，否则部件行会指向别人的行）",
                          model_template_id, owned_assets.GetCount());

                if (!destructing)
                    return false;

                // 析构期没有「下一次重试」：把退休责任移交给寿命足够的管理侧，
                // 实例只放弃所有权（c45b）。移交失败才保活登记并如实上报。
                const bool handed = scene::ModelTemplateManager::HandoffRetireOnOwnerLoss(
                    registry, model_template_id, model_template_handle,
                    scene::MaterialTextureConfigurationRetireEpoch(
                        world->RenderData().GetGraphicsSubmitSerial()),
                    world->RenderData().GetWorldIdentity());

                if (!handed)
                {
                    FLogErrorF("Release: 析构期模板退休移交失败（template={}）⇒ 保留登记，由关闭路径按残留处置", model_template_id);
                    return false;
                }

                FLogInfoF("Release: 析构期模板退休已移交管理侧（template={}）", model_template_id);
            }
            // 注销成功 ⇒ 清空身份，避免重复 Release 拿已失效句柄去退休被复用的行。
            model_template_id = 0u;
            model_template_handle = hgl::ModelTemplateHandle();
        }

        owned_assets.Clear();
        skeleton_bounds.Clear();
        skeleton_bounds_valid = false;
        source_node_count = 0;
        attached_primitive_count = 0;
        model_template_id = 0;
        world = nullptr;

        return true;
    }

    bool StaticMeshModelInstance::InstantiateSkeleton(
        ecs::ECSContext *ctx,
        const std::vector<scene::StaticMeshNode> &nodes,
        const std::vector<int32_t> &root_nodes,
        const SkeletonOptions &options,
        ecs::Entity *existing_root)
    {
        if (world)
        {
            FLogWarningF("InstantiateSkeleton: 实例已存在，请先 Release()");
            return false;
        }
        if (!ctx)
        {
            FLogErrorF("InstantiateSkeleton: ECSContext 为空");
            return false;
        }
        if (existing_root
            && ctx->GetEntity(existing_root->GetEntityID()) != existing_root)
        {
            FLogErrorF("InstantiateSkeleton: 外部根实体不属于该 ECS 世界");
            return false;
        }

        world = ctx;
        source_node_count = static_cast<int>(nodes.size());
        owns_root_entity = existing_root == nullptr;
        root_entity = existing_root
            ? existing_root->GetEntityID()
            : ecs::EntityID::Invalid();
        (void)root_nodes;

        if (!existing_root)
        {
            ecs::Entity *entity =
                world->CreateEntity<ecs::Entity>("StaticMeshModelRoot");
            if (!entity)
            {
                FLogErrorF("InstantiateSkeleton: 根实体创建失败");
                Release();
                return false;
            }
            root_entity = entity->GetEntityID();
        }

        root_transform = world->Spatial().GetTransformID(root_entity);
        const bool created_transform = !ecs::IsValidTransformID(root_transform);
        if (created_transform)
            root_transform = world->Spatial().CreateTransform(root_entity, ecs::Mobility::Movable);
        if (!ecs::IsValidTransformID(root_transform))
        {
            FLogErrorF("InstantiateSkeleton: 根 Transform 创建失败");
            Release();
            return false;
        }

        ecs::TransformAccessor transform = world->Spatial().GetTransform(root_transform);
        if (!transform.IsValid())
        {
            FLogErrorF("InstantiateSkeleton: 根 Transform 句柄无效");
            Release();
            return false;
        }
        if (created_transform || owns_root_entity)
            transform.SetLocalTRS(kUnitPosition, kUnitRotation, kUnitScale);
        transform.SetMobility(options.mobility);

        math::AABB merged_box;
        merged_box.Clear();
        bool any_box = false;
        for (const scene::StaticMeshNode &node : nodes)
        {
            if (!node.boundsValid || node.nodeBounds.aabb.IsEmpty())
                continue;

            merged_box.Merge(node.nodeBounds.aabb.Transformed(node.worldMatrix));
            any_box = true;
        }

        if (any_box)
        {
            skeleton_bounds.SetFromAABB(merged_box);
            skeleton_bounds_valid = true;
            world->Spatial().GetOrCreateBoundingBox(root_entity).SetLocalBounds(merged_box);
        }

        FLogInfoF("InstantiateSkeleton: 单根模型锚点就绪（模型节点 {}，包围盒 {}）",
                 nodes.size(), any_box ? "有效" : "缺失");
        return true;
    }

    bool StaticMeshModelInstance::BuildTemplate(
        const std::vector<scene::StaticMeshNode> &nodes,
        const Options &options)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementBuild), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementBuild, profile_context);

        if (!world || !root_entity.IsValid() || model_template_id != 0u)
            return false;

        scene::GraphicsContext *graphics =
            world->Environment().GetGraphicsContext();
        scene::GlobalSSBOBufferRegistry *registry =
            graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        scene::GeometryAssetRegistry *geometry_registry =
            graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        MaterialRuntimeTable *runtime_table = world->RenderData().RuntimeMaterials();
        MaterialVariantTable *variant_table = world->RenderData().Variants();
        if (!graphics || !registry || !runtime_table || !variant_table)
        {
            FLogErrorF("BuildTemplate: GraphicsContext 或材质运行期表未就绪");
            return false;
        }

        ValueArray<ModelTemplatePartInput> parts;
        ValueArray<MaterialRuntimeRowID> acquired_rows;
        uint32_t mount_order = 0;
        uint32_t meshlet_geometry_count = 0;
        uint64_t total_meshlet_count = 0;

        auto release_acquired_rows = [&]()
        {
            for (int i = 0; i < acquired_rows.GetCount(); ++i)
                runtime_table->Release(acquired_rows[i]);
            acquired_rows.Clear();
        };

        for (const scene::StaticMeshNode &node : nodes)
        {
            for (const int32_t primitive_index : node.primitiveIndices)
            {
                if (primitive_index < 0
                    || primitive_index >= owned_assets.GetCount())
                {
                    FLogErrorF("BuildTemplate: 图元索引越界（index={}）", primitive_index);
                    release_acquired_rows();
                    return false;
                }

                const scene::PrimitiveAsset *asset = owned_assets.GetElementPointerAtPosition(primitive_index);
                scene::Geometry *geometry = asset ? asset->GetGeometry() : nullptr;
                const scene::PrimitiveVariant *variant =
                    asset ? asset->GetDefaultVariant() : nullptr;
                if (!asset || !scene::IsPrimitiveGeometryReady(*asset, geometry_registry) || !geometry
                    || !variant || !variant->material_recipe)
                {
                    FLogWarningF("BuildTemplate: 图元几何或配方尚未就绪（index={}）",
                                primitive_index);
                    release_acquired_rows();
                    return false;
                }

                if (!geometry->EnsureMeshDrawParams(registry, graphics->GetDevice()))
                {
                    FLogErrorF("BuildTemplate: Geometry 全局池注册失败（index={}）",
                              primitive_index);
                    release_acquired_rows();
                    return false;
                }
                if (geometry->GetMeshletCount() != 0u)
                {
                    ++meshlet_geometry_count;
                    total_meshlet_count += geometry->GetMeshletCount();
                }

                ::hgl::mtl::MaterialRecipe recipe = *variant->material_recipe;
                scene::GlobalSSBOBinding material_binding{};
                if (options.material_rows && options.material_row_count > 0)
                {
                    const uint32_t row_index =
                        ResolveMaterialRowIndex(*asset, options, mount_order);
                    material_binding = options.material_rows[row_index];
                }

                const uint32_t data_index = material_binding.IsValid()
                    ? material_binding.data_index
                    : 0u;
                const AnsiString &ambient_provider =
                    world->Environment().GetAmbientProviderName();
                const char *ambient_name = ambient_provider.IsEmpty()
                    ? ::hgl::mtl::kAmbientLightProviderNone
                    : ambient_provider.c_str();
                const uint64_t build_context =
                    ::hgl::mtl::HashMaterialProgramBuildContext(
                        asset->GetPrimitiveType(),
                        ::hgl::scene::ProjectMaterialVertexInputFacts(geometry->GetGeometryVertexFormat()),
                        graphics->GetPhysicalDeviceProfile(),
                        GetForwardPurpose(variant->purpose),
                        ambient_name);
                const uint64_t recipe_hash =
                    scene::HashMaterialRuntimeRecipe(recipe, material_binding);
                const MaterialRuntimeKey key{
                    build_context, recipe_hash, data_index};
                const MaterialRuntimeRowID row_id = runtime_table->Intern(key);
                if (row_id == INVALID_MATERIAL_RUNTIME_ROW_ID)
                {
                    FLogErrorF("BuildTemplate: MaterialRuntimeTable 容量不足");
                    release_acquired_rows();
                    return false;
                }
                acquired_rows.Add(row_id);

                MaterialRuntimeRow *runtime_row = runtime_table->GetMutable(row_id);
                if (!runtime_row)
                {
                    FLogErrorF("BuildTemplate: MaterialRuntimeRow 登记后不可读取");
                    release_acquired_rows();
                    return false;
                }
                runtime_row->material_ssbo_binding = material_binding;
                if (runtime_row->cached_effective_recipe_hash == 0u)
                {
                    runtime_row->recipe_hash = recipe_hash;
                    runtime_row->cached_normalized_recipe = recipe;
                    runtime_row->cached_effective_recipe = recipe;
                    runtime_row->cached_effective_recipe_hash = recipe_hash;
                }
                if (runtime_row->data_index_row == uint32_t(-1))
                    runtime_row->data_index_row = data_index;

                ModelTemplatePartInput part;
                part.geometry = geometry;
                // rh7-geometry-retire：资产来源部件带上几何身份，供构建成功后登记模板→几何边。
                part.geometry_handle = asset ? asset->GetGeometryHandle() : hgl::GeometryHandle();
                part.primitive_type = asset->GetPrimitiveType();
                part.local_matrix = node.worldMatrix;
                if (node.boundsValid)
                    part.local_bounds = node.nodeBounds.aabb;
                else
                    part.local_bounds.Clear();
                part.material.runtime_row = row_id;
                part.material.material_id = data_index;
                part.material.texture_id =
                    runtime_row->material_texture_configuration.IsValid()
                        ? runtime_row->material_texture_configuration.row_index
                        : 0u;
                part.material.can_cast_shadow = true;
                part.material.is_opaque = true;
                parts.Add(part);
                ++mount_order;
            }
        }

        if (parts.IsEmpty())
        {
            FLogErrorF("BuildTemplate: 模型没有可绘制图元");
            release_acquired_rows();
            return false;
        }

        ModelTemplateBuildStatus status = ModelTemplateBuildStatus::Failed;
        const uint32_t template_id = BuildMultiMaterialModelTemplate(
            registry, world, parts.GetData(),
            static_cast<uint32_t>(parts.GetCount()), &status);
        release_acquired_rows();
        if (template_id == scene::ssbo::kInvalidModelTemplateID)
        {
            FLogErrorF("BuildTemplate: 多材质 GPU 模型模板构建失败（status={}）",
                      static_cast<uint32_t>(status));
            return false;
        }

        ecs::Entity *root = world->GetEntity(root_entity);
        GPUModelRefComponent *model_ref =
            root ? root->GetComponent<GPUModelRefComponent>() : nullptr;
        if (!model_ref && root)
            model_ref = root->AddComponent<GPUModelRefComponent>();
        if (!model_ref)
        {
            FLogErrorF("BuildTemplate: 根实体无法挂载 GPUModelRefComponent");
            DestroyMultiMaterialModelTemplate(registry, world, template_id);
            return false;
        }

        model_template_id = template_id;
        model_template_handle = registry->GetModelTemplateHandle(template_id);
        model_ref->SetTemplateBinding(model_template_id);
        attached_primitive_count = parts.GetCount();
        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           attached_primitive_count, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           total_meshlet_count, reinterpret_cast<uint64_t>(this));
        }
        FLogInfoF("BuildTemplate: 单根实体绑定 GPU 模型（template={}, parts={}, meshlet_geometries={}, meshlets={}）",
                 model_template_id, attached_primitive_count, meshlet_geometry_count,
                 static_cast<unsigned long long>(total_meshlet_count));
        return true;
    }

    bool StaticMeshModelInstance::AttachGeometries(
        const std::vector<scene::PrimitiveAsset> &assets,
        const std::vector<scene::StaticMeshNode> &nodes,
        const Options &options)
    {
        if (!world || !root_entity.IsValid())
        {
            FLogErrorF("AttachGeometries: 根实体未就绪，请先 InstantiateSkeleton()");
            return false;
        }
        if (nodes.size() != static_cast<size_t>(source_node_count))
        {
            FLogErrorF("AttachGeometries: 节点数与骨架不一致（骨架 {} / 入参 {}）",
                      source_node_count, nodes.size());
            return false;
        }
        if (model_template_id != 0u)
            return false;

        for (int i = owned_assets.GetCount(); i < static_cast<int>(assets.size()); ++i)
        {
            if (!owned_assets.Create(assets[static_cast<size_t>(i)]))
            {
                FLogErrorF("AttachGeometries: 资产副本分配失败（index={}）", i);
                return false;
            }
        }

        scene::GraphicsContext *attach_graphics = world->Environment().GetGraphicsContext();
        scene::GeometryAssetRegistry *geometry_registry =
            attach_graphics ? attach_graphics->GetGeometryAssetRegistry() : nullptr;

        bool all_geometry_ready = true;
        for (const scene::StaticMeshNode &node : nodes)
        {
            for (const int32_t primitive_index : node.primitiveIndices)
            {
                if (primitive_index < 0
                    || primitive_index >= owned_assets.GetCount())
                {
                    FLogErrorF("AttachGeometries: 图元索引越界（index={}）",
                              primitive_index);
                    return false;
                }

                const scene::PrimitiveAsset *asset = owned_assets.GetElementPointerAtPosition(primitive_index);
                if (!asset || !scene::IsPrimitiveGeometryReady(*asset, geometry_registry))
                {
                    all_geometry_ready = false;
                    continue;
                }
            }
        }

        if (!all_geometry_ready)
            return false;

        return BuildTemplate(nodes, options);
    }

    bool StaticMeshModelInstance::AttachMaterials(const Options &options)
    {
        (void)options;
        return world && root_entity.IsValid() && model_template_id != 0u;
    }

    bool StaticMeshModelInstance::Instantiate(
        ecs::ECSContext *ctx,
        const std::vector<scene::PrimitiveAsset> &assets,
        const std::vector<scene::StaticMeshNode> &nodes,
        const std::vector<int32_t> &root_nodes,
        const Options &options)
    {
        SkeletonOptions skeleton_options;
        skeleton_options.mobility = options.mobility;
        if (!InstantiateSkeleton(ctx, nodes, root_nodes, skeleton_options))
            return false;

        if (!AttachGeometries(assets, nodes, options))
        {
            FLogErrorF("Instantiate: GPU 模型模板未能构建");
            Release();
            return false;
        }

        if (!AttachMaterials(options))
        {
            FLogErrorF("Instantiate: 模型模板材质绑定未完成");
            Release();
            return false;
        }

        FLogInfoF("Instantiate: 单根模型实例化完成（节点 {}，图元 {}，template={}）",
                 source_node_count, attached_primitive_count, model_template_id);
        return true;
    }

    uint32_t StaticMeshModelInstance::ResolveMaterialRowIndex(
        const scene::PrimitiveAsset &asset,
        const Options &options,
        const uint32_t mount_order)
    {
        if (options.material_row_count == 0)
            return 0u;

        if (options.rows_by_material_index)
        {
            const int32_t material_index = asset.GetMaterialIndex();
            if (material_index >= 0
                && static_cast<uint32_t>(material_index) < options.material_row_count)
                return static_cast<uint32_t>(material_index);
        }

        return mount_order % options.material_row_count;
    }
}
