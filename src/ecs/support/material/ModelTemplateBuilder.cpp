#include <hgl/common/RenderOptions.h>
#include <hgl/ecs/support/material/ModelTemplateBuilder.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/math/geometry/AABB.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/PtrArray.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    using namespace hgl::scene;

    namespace
    {
        struct InternalGroupInfo
        {
            MaterialRuntimeRowID runtime_row = INVALID_MATERIAL_RUNTIME_ROW_ID;
            ValueArray<uint32_t> slot_geometries;
            ValueArray<uint32_t> slot_counts;
            ValueArray<uint32_t> slot_meshlet_counts;
            bool casts_shadow = false;
            const scene::GeometryVertexFormat *vertex_format = nullptr;
            ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;
        };

        struct PartBuildInfo
        {
            hgl::math::Matrix4f local_matrix{1.0f};
            uint32_t geometry_id = 0;
            uint32_t meshlet_offset = 0;
            uint32_t meshlet_count = 0;
            uint32_t material_id = 0;
            uint32_t texture_id = 0;
            uint32_t group_index = 0;
            uint32_t bucket_slot = scene::ssbo::kModelPartBucketSlotNone;
            bool can_cast_shadow = true;
            bool is_opaque = true;
            hgl::math::Vector3f part_center{0.0f, 0.0f, 0.0f};
            hgl::math::Vector3f part_extent{0.0f, 0.0f, 0.0f};
            float part_radius = 0.0f;
        };
    }

    uint32_t BuildMultiMaterialModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                            ECSContext *context,
                                            const scene::ModelAssetContent &content,
                                            const MultiMaterialModelTemplateDesc &desc)
    {
        ValueArray<ModelTemplatePartInput> parts;
        for (const auto &node : content.nodes)
        {
            for (const int32_t pi : node.primitiveIndices)
            {
                if (pi < 0 || static_cast<size_t>(pi) >= content.assets.size())
                {
                    MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Invalid primitive index: {}", pi);
                    return 0;
                }
                const auto &asset = content.assets[static_cast<size_t>(pi)];
                const int material_index = desc.by_material_index
                    ? asset.GetMaterialIndex() : parts.GetCount();
                if (material_index < 0 || material_index >= desc.material_inputs.GetCount())
                {
                    MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Missing material input: {}", material_index);
                    return 0;
                }
                ModelTemplatePartInput part;
                part.geometry = asset.GetGeometry();
                // rh7-geometry-retire：资产来源的部件一定带几何身份，据此登记模板→几何边。
                part.geometry_handle = asset.GetGeometryHandle();
                part.primitive_type = asset.GetPrimitiveType();
                part.local_matrix = node.worldMatrix;
                part.local_bounds.Clear();
                if (node.boundsValid)
                    part.local_bounds = node.nodeBounds.aabb;
                part.material = desc.material_inputs[material_index];
                parts.Add(part);
            }
        }
        return BuildMultiMaterialModelTemplate(registry, context, parts.GetData(),
                                                static_cast<uint32_t>(parts.GetCount()));
    }

    uint32_t BuildMultiMaterialModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                            ECSContext *context,
                                            const ModelTemplatePartInput *parts,
                                            const uint32_t part_count,
                                            ModelTemplateBuildStatus *status,
                                            const bool uses_instance_material)
    {
        using scene::ssbo::ModelTemplateRow;
        using scene::ssbo::ModelPartRow;
        using scene::ssbo::kInvalidModelTemplateID;

        if (status)
            *status = ModelTemplateBuildStatus::Failed;

        if (!registry || !context || !parts || part_count == 0u)
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] registry 或 context 为空");
            return kInvalidModelTemplateID;
        }

        MaterialRuntimeTable *runtime_table = context->RenderData().RuntimeMaterials();
        ModelTemplateMaterialTable *mat_table = context->RenderData().TemplateMaterials();
        if (!runtime_table || !mat_table)
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Material tables unavailable");
            return kInvalidModelTemplateID;
        }
        auto *graphics = context->Environment().GetGraphicsContext();
        const auto *part_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelPartPool);
        if (!graphics || graphics->GetGlobalSSBOBufferRegistry() != registry
         || !part_pool || part_count >= part_pool->GetRowCapacity()
         || part_count > uint32_t(INT32_MAX))
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Invalid resource domain or part capacity={}", part_count);
            return kInvalidModelTemplateID;
        }

        // Validate the entire input before allocating any GPU rows.
        for (uint32_t p = 0; p < part_count; ++p)
        {
            // S2：模板行跨帧常驻并进 GPU，取行号只认「已发布」状态（不变量 I1）。
            const auto &input = parts[p];
            if (input.geometry && input.geometry->GetPublishedGeometryID() == 0u)
                input.geometry->EnsureMeshDrawParams(
                    registry, context->Environment().GetGPUDevice());
            const auto *row = uses_instance_material
                ? nullptr : runtime_table->Get(input.material.runtime_row);
            if (!uses_instance_material
                && input.material.runtime_row != INVALID_MATERIAL_RUNTIME_ROW_ID && !row)
            {
                MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Dead material row: part={} row={}",
                          p, input.material.runtime_row);
                return kInvalidModelTemplateID;
            }
            if (!input.geometry || input.geometry->GetPublishedGeometryID() == 0u
             || (!uses_instance_material && (!row || row->data_index_row == uint32_t(-1))))
            {
                if (status)
                    *status = ModelTemplateBuildStatus::Pending;
                return kInvalidModelTemplateID;
            }
            if (input.geometry->GetMeshDrawParamsRegistry() != registry
             || !registry->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams,
                                    input.geometry->GetPublishedGeometryID()))
            {
                MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Geometry belongs to an unavailable domain: part={}", p);
                return kInvalidModelTemplateID;
            }
        }

        PtrArray<InternalGroupInfo> groups;
        ValueArray<PartBuildInfo> part_infos;
        part_infos.Reserve(static_cast<int>(part_count));

        hgl::math::AABB merged_box;
        merged_box.Clear();
        bool any_bounds = false;

        for (uint32_t p = 0; p < part_count; ++p)
        {
            const ModelTemplatePartInput &input = parts[p];

            const bool bounds_ok = !input.local_bounds.IsEmpty();
            const hgl::math::Vector3f part_center = bounds_ok ? input.local_bounds.GetCenter()
                                                              : hgl::math::Vector3f(0.0f, 0.0f, 0.0f);
            const hgl::math::Vector3f part_extent = bounds_ok ? input.local_bounds.GetExtent()
                                                              : hgl::math::Vector3f(0.0f, 0.0f, 0.0f);
            const float part_radius = bounds_ok ? input.local_bounds.GetDiagonal() * 0.5f
                                                : scene::GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;

            if (bounds_ok)
            {
                merged_box.Merge(input.local_bounds.Transformed(input.local_matrix));
                any_bounds = true;
            }

            {
                scene::Geometry *geo = input.geometry;
                const MultiMaterialPartInput &part_input = input.material;

                uint32_t mat_id = uses_instance_material ? 0u : part_input.material_id;
                uint32_t tex_id = uses_instance_material ? 0u : part_input.texture_id;

                if (!uses_instance_material
                    && part_input.runtime_row != INVALID_MATERIAL_RUNTIME_ROW_ID && runtime_table)
                {
                    const MaterialRuntimeRow *r_row = runtime_table->Get(part_input.runtime_row);
                    if (r_row)
                    {
                        if (r_row->data_index_row != uint32_t(-1))
                            mat_id = r_row->data_index_row;
                        if (r_row->material_texture_configuration.IsValid())
                            tex_id = r_row->material_texture_configuration.row_index;
                    }
                }

                const uint32_t geo_id = geo ? geo->GetPublishedGeometryID() : 0u;

                // 2. 匹配或划分 Shading Group
                uint32_t group_idx = static_cast<uint32_t>(groups.GetCount());
                for (int g = 0; g < groups.GetCount(); ++g)
                {
                    const InternalGroupInfo &grp = groups[g];
                    if (grp.primitive_type != input.primitive_type)
                        continue;
                    if (grp.vertex_format->GetVertexInputHash()
                        != geo->GetGeometryVertexFormat().GetVertexInputHash())
                        continue;
                    if (uses_instance_material)
                    {
                        group_idx = static_cast<uint32_t>(g);
                        break;
                    }
                    if (part_input.runtime_row != INVALID_MATERIAL_RUNTIME_ROW_ID)
                    {
                        if (grp.runtime_row == part_input.runtime_row)
                        {
                            group_idx = static_cast<uint32_t>(g);
                            break;
                        }
                    }
                }

                if (uses_instance_material && groups.GetCount() >= 1
                    && (groups[0].primitive_type != input.primitive_type
                     || groups[0].vertex_format->GetVertexInputHash()
                        != geo->GetGeometryVertexFormat().GetVertexInputHash()))
                {
                    MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Instance-material template requires one geometry layout and topology");
                    return kInvalidModelTemplateID;
                }
                if (group_idx == static_cast<uint32_t>(groups.GetCount()))
                {
                    InternalGroupInfo new_grp;
                    new_grp.runtime_row = uses_instance_material ? INVALID_MATERIAL_RUNTIME_ROW_ID : part_input.runtime_row;
                    new_grp.casts_shadow = part_input.can_cast_shadow;
                    new_grp.vertex_format = &geo->GetGeometryVertexFormat();
                    new_grp.primitive_type = input.primitive_type;
                    groups.Add(new_grp);
                }

                InternalGroupInfo &target_grp = groups[static_cast<int>(group_idx)];
                if (part_input.can_cast_shadow)
                    target_grp.casts_shadow = true;

                // 3. 组内计算 bucket_slot
                uint32_t slot = scene::ssbo::kModelPartBucketSlotNone;
                if (geo_id != 0u)
                {
                    for (int s = 0; s < target_grp.slot_geometries.GetCount(); ++s)
                    {
                        if (target_grp.slot_geometries[s] == geo_id)
                        {
                            slot = static_cast<uint32_t>(s);
                            target_grp.slot_counts[s] += 1;
                            break;
                        }
                    }

                    if (slot == scene::ssbo::kModelPartBucketSlotNone)
                    {
                        slot = static_cast<uint32_t>(target_grp.slot_geometries.GetCount());
                        target_grp.slot_geometries.Add(geo_id);
                        target_grp.slot_counts.Add(1);
                        target_grp.slot_meshlet_counts.Add(geo->GetMeshletCount());
                    }
                }

                PartBuildInfo pinfo;
                pinfo.local_matrix = input.local_matrix;
                pinfo.geometry_id = geo_id;
                pinfo.meshlet_offset = geo->GetMeshletOffset();
                pinfo.meshlet_count = geo->GetMeshletCount();
                pinfo.material_id = mat_id;
                pinfo.texture_id = tex_id;
                pinfo.group_index = group_idx;
                pinfo.bucket_slot = slot;
                pinfo.can_cast_shadow = part_input.can_cast_shadow;
                pinfo.is_opaque = part_input.is_opaque;
                pinfo.part_center = part_center;
                pinfo.part_extent = part_extent;
                pinfo.part_radius = part_radius;

                part_infos.Add(pinfo);
            }
        }

        // 4. 统计素材桶总数
        uint32_t total_bucket_count = 0;
        for (int g = 0; g < groups.GetCount(); ++g)
        {
            total_bucket_count += static_cast<uint32_t>(groups[g].slot_geometries.GetCount());
        }

        // 5. 申请 GPU SSBO 行号
        const uint32_t template_id = registry->Acquire(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        if (template_id == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] ModelTemplatePool 发号失败");
            return kInvalidModelTemplateID;
        }

        const uint32_t part_first = registry->AcquireRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_count);
        if (part_first == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] ModelPartPool 发号失败，count={}", part_count);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // 6. 拼装 ModelPartRow 连续区间
        ValueArray<ModelPartRow> part_rows;
        part_rows.Reserve(static_cast<int>(part_count));

        for (int i = 0; i < part_infos.GetCount(); ++i)
        {
            const PartBuildInfo &info = part_infos[i];
            ModelPartRow row;
            row.local_matrix = info.local_matrix;
            row.aabb_center_radius = hgl::math::Vector4f(info.part_center.x, info.part_center.y, info.part_center.z, info.part_radius);
            row.aabb_extents = hgl::math::Vector4f(info.part_extent.x, info.part_extent.y, info.part_extent.z, 0.0f);
            row.geometry_id = info.geometry_id;
            row.meshlet_offset = info.meshlet_offset;
            row.meshlet_count = info.meshlet_count;
            row.material_id = info.material_id;
            row.texture_id = info.texture_id;
            row.shading_group = info.group_index;
            row.bucket_slot = info.bucket_slot;

            row.part_flags = uses_instance_material ? 0u : scene::ssbo::kModelPartFlagHasMaterial;
            if (info.geometry_id != 0u && info.can_cast_shadow)
                row.part_flags |= scene::ssbo::kModelPartFlagCanCastShadow;
            if (info.is_opaque)
                row.part_flags |= scene::ssbo::kModelPartFlagIsOpaque;

            part_rows.Add(row);
        }

        // 7. 写入 GPU 部件区间
        if (!registry->WriteRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, part_rows.GetData(), part_count))
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] ModelPartPool 写入失败");
            registry->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, part_count);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // 8. 拼装并写入 ModelTemplateRow
        ModelTemplateRow trow;
        trow.part_offset = part_first;
        trow.part_count = part_count;
        trow.part_bucket_count = total_bucket_count;
        trow.shading_group_count = uses_instance_material
            ? 1u : static_cast<uint32_t>(groups.GetCount() > 0 ? groups.GetCount() : 1);

        if (any_bounds)
        {
            const hgl::math::Vector3f c = merged_box.GetCenter();
            const hgl::math::Vector3f e = merged_box.GetExtent();
            trow.local_bound_center_radius = hgl::math::Vector4f(c.x, c.y, c.z, merged_box.GetDiagonal() * 0.5f);
            trow.local_bound_extents = hgl::math::Vector4f(e.x, e.y, e.z, 0.0f);
        }

        if (!registry->Write(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id, trow))
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] ModelTemplatePool 写入失败");
            registry->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, part_count);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // 9. 登记 TemplateRenderBinding 到 ModelTemplateMaterialTable
        TemplateRenderBinding binding;
        binding.template_id = template_id;
        // 创建时捕获权威代际身份（Acquire 刚发出本行），不是事后按行号猜测。
        binding.template_handle = registry->GetModelTemplateHandle(template_id);
        binding.owns_gpu_rows = true;
        binding.uses_instance_material = uses_instance_material;

        for (int g = 0; g < groups.GetCount(); ++g)
        {
            const InternalGroupInfo &grp = groups[g];
            TemplateShadingGroupDesc gdesc;
            gdesc.runtime_row = grp.runtime_row;
            gdesc.slot_geometry = grp.slot_geometries;
            gdesc.slot_count = grp.slot_counts;
            gdesc.slot_meshlet_counts = grp.slot_meshlet_counts;
            gdesc.casts_shadow = grp.casts_shadow;
            gdesc.vertex_format = grp.vertex_format;
            gdesc.primitive_type = grp.primitive_type;

            binding.groups.Add(gdesc);

            if (!uses_instance_material && grp.runtime_row != INVALID_MATERIAL_RUNTIME_ROW_ID)
            {
                if (!binding.owned_part_rows.Contains(grp.runtime_row))
                    binding.owned_part_rows.Add(grp.runtime_row);
            }
        }

        if (!mat_table->RegisterBinding(binding))
        {
            MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] Binding publication failed: template={}", template_id);
            registry->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, part_count);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // c44b：绑定登记成功 = 已发布。`ReleaseID` 的「构建失败回滚」语义到此为止。
        registry->MarkModelTemplatePublished(template_id);

        // rh7-geometry-retire（R5-c3 图强制）：模板行已把 geometry_id 烘进 VRAM，
        // 从这里起模板就是几何的直接依赖者 —— 几何退休普查（BeginRetire 的 PrepareSet）
        // 必须因这条边而 BlockedByDependents，顺序不变式不再靠调用方自觉。
        //
        // 逐部件登记：同一几何被多个部件引用时三元组 (dependent, dependency, reason) 相同，
        // Register 复用同一条边，无需去重。geometry_handle 无效 = 手工构造的同步来源
        // （不经资产表退休），跳过，行为与接入前逐字一致。
        // 只有 Rejected 是错误（图已绑、模板句柄有效却登记失败）：整体回滚，
        // 回滚经 InvalidateModelTemplateIdentity 自动摘掉此前已登记成功的边，对称干净。
        // Unavailable / NoIdentity 静默放过（未接图或测试环境，与既有裸指针路径同源）。
        hgl::UnorderedMap<hgl::GeometryHandle, uint8, hgl::ResourceHandleHasher> bound_geometries;
        try
        {
            if (part_count > 1u)
                bound_geometries.Reserve(part_count);
        }
        catch (...)
        {
        }

        for (uint32_t p = 0u; p < part_count; ++p)
        {
            if (!parts[p].geometry_handle.IsValid())
                continue;

            // 同一几何被多个部件引用时，依赖边 (template, geometry, reason) 相同；
            // 按句柄先去重，避免重复走 域/权威/幂等查找。
            if (bound_geometries.ContainsKey(parts[p].geometry_handle))
                continue;

            try
            {
                bound_geometries.Add(parts[p].geometry_handle, 1u);
            }
            catch (...)
            {
            }

            switch (registry->BindModelTemplateGeometry(template_id, parts[p].geometry_handle))
            {
                case scene::ModelTemplateGeometryBind::Rejected:
                    MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] 模板→几何依赖边登记失败: template={} part={}",
                              template_id, p);
                    if (!DestroyMultiMaterialModelTemplate(registry, context, template_id,
                                                           registry->GetModelTemplateHandle(template_id)))
                    {
                        MLogErrorF(ECSMaterial,"[BuildMultiMaterialModelTemplate] 依赖边失败的模板回滚未完成: template={}",
                                  template_id);
                    }
                    return kInvalidModelTemplateID;

                default:
                    break;
            }
        }

        if (status)
            *status = ModelTemplateBuildStatus::Ready;
        return template_id;
    }

    uint32_t BuildSinglePrimitiveModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                              ECSContext *context,
                                              uint32_t geometry_id,
                                              const hgl::math::AABB &local_aabb,
                                              const SinglePrimitiveModelTemplateDesc &desc,
                                              const uint32_t meshlet_offset,
                                              const uint32_t meshlet_count)
    {
        using scene::ssbo::ModelTemplateRow;
        using scene::ssbo::ModelPartRow;
        using scene::ssbo::kInvalidModelTemplateID;
        using scene::ssbo::kModelPartFlagCanCastShadow;
        using scene::ssbo::kModelPartFlagIsOpaque;

        if (!registry || !context || geometry_id == 0)
        {
            MLogErrorF(ECSMaterial, "[BuildSinglePrimitiveModelTemplate] 参数无效: registry={:p}, context={:p}, geometry_id={}",
                       static_cast<const void*>(registry), static_cast<const void*>(context), geometry_id);
            return kInvalidModelTemplateID;
        }

        ModelTemplateMaterialTable *mat_table = context->RenderData().TemplateMaterials();
        if (!mat_table)
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] context 未初始化 ModelTemplateMaterialTable");
            return kInvalidModelTemplateID;
        }

        // 检查缓存
        SinglePrimitiveTemplateKey cache_key;
        cache_key.geometry_id = geometry_id;
        cache_key.can_cast_shadow = desc.can_cast_shadow;
        cache_key.is_opaque = desc.is_opaque;
        cache_key.primitive_type = desc.primitive_type;

        const uint32_t existing_template_id = mat_table->FindSinglePrimitiveTemplate(cache_key);
        if (existing_template_id != kInvalidModelTemplateID)
        {
            return existing_template_id;
        }

        // 申请 GPU SSBO 行号
        const uint32_t template_id = registry->Acquire(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        if (template_id == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] ModelTemplatePool 发号失败");
            return kInvalidModelTemplateID;
        }

        const uint32_t part_first = registry->AcquireRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, 1);
        if (part_first == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] ModelPartPool 发号失败");
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        const bool bounds_ok = !local_aabb.IsEmpty();
        const hgl::math::Vector3f part_center = bounds_ok ? local_aabb.GetCenter()
                                                          : hgl::math::Vector3f(0.0f, 0.0f, 0.0f);
        const hgl::math::Vector3f part_extent = bounds_ok ? local_aabb.GetExtent()
                                                          : hgl::math::Vector3f(0.0f, 0.0f, 0.0f);
        const float part_radius = bounds_ok ? local_aabb.GetDiagonal() * 0.5f
                                            : scene::GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;

        // 拼装 ModelPartRow
        ModelPartRow part_row;
        part_row.local_matrix = hgl::math::Identity4f;
        part_row.aabb_center_radius = hgl::math::Vector4f(part_center.x, part_center.y, part_center.z, part_radius);
        part_row.aabb_extents = hgl::math::Vector4f(part_extent.x, part_extent.y, part_extent.z, 0.0f);
        part_row.geometry_id = geometry_id;
        part_row.meshlet_offset = meshlet_offset;
        part_row.meshlet_count = meshlet_count;
        part_row.material_id = 0;
        part_row.texture_id = 0;
        part_row.shading_group = 0;
        part_row.bucket_slot = 0;
        part_row.part_flags = 0;
        if (desc.can_cast_shadow)
            part_row.part_flags |= kModelPartFlagCanCastShadow;
        if (desc.is_opaque)
            part_row.part_flags |= kModelPartFlagIsOpaque;

        if (!registry->WriteRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, &part_row, 1))
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] ModelPartPool 写入失败");
            registry->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, 1);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // 拼装 ModelTemplateRow
        ModelTemplateRow tmpl_row;
        tmpl_row.part_offset = part_first;
        tmpl_row.part_count = 1;
        tmpl_row.part_bucket_count = 1;
        tmpl_row.shading_group_count = 1;
        tmpl_row.local_bound_center_radius = hgl::math::Vector4f(part_center.x, part_center.y, part_center.z, part_radius);
        tmpl_row.local_bound_extents = hgl::math::Vector4f(part_extent.x, part_extent.y, part_extent.z, 0.0f);

        if (!registry->Write(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id, tmpl_row))
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] ModelTemplatePool 写入失败");
            registry->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, 1);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // 注册 TemplateRenderBinding
        TemplateRenderBinding binding;
        binding.template_id = template_id;
        // 创建时捕获权威代际身份（Acquire 刚发出本行），缓存命中时据此核对 ABA。
        binding.template_handle = registry->GetModelTemplateHandle(template_id);
        binding.owns_gpu_rows = true;
        binding.uses_instance_material = true;

        TemplateShadingGroupDesc grp;
        grp.casts_shadow = desc.can_cast_shadow;
        grp.primitive_type = desc.primitive_type;
        grp.slot_geometry.Add(geometry_id);
        grp.slot_count.Add(1);
        grp.slot_meshlet_counts.Add(meshlet_count);
        binding.groups.Add(grp);

        if (!mat_table->RegisterBinding(binding))
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] RegisterBinding 失败");
            registry->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ModelPartPool, part_first, 1);
            registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            return kInvalidModelTemplateID;
        }

        // c44b：绑定登记成功 = 已发布。此后 `ReleaseID` 不再允许把它当构建失败回滚，
        // 只能走退休入口（「此刻没有份额」不等于「从未发布」）。
        registry->MarkModelTemplatePublished(template_id);

        mat_table->RegisterSinglePrimitiveTemplate(cache_key, template_id);
        return template_id;
    }

    uint32_t BuildSinglePrimitiveModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                              ECSContext *context,
                                              scene::Geometry *geo,
                                              const SinglePrimitiveModelTemplateDesc &desc)
    {
        if (!geo)
            return scene::ssbo::kInvalidModelTemplateID;

        // S2：模板行跨帧常驻并进 GPU，取行号只认「已发布」状态（不变量 I1）。
        if (geo->GetPublishedGeometryID() == 0 && registry && context)
        {
            geo->EnsureMeshDrawParams(registry, context->Environment().GetGPUDevice());
        }

        const uint32_t geometry_id = geo->GetPublishedGeometryID();
        const hgl::math::AABB local_aabb = geo->GetBoundingVolumes().aabb;
        return BuildSinglePrimitiveModelTemplate(registry, context, geometry_id, local_aabb, desc,
                                                 geo->GetMeshletOffset(), geo->GetMeshletCount());
    }

    uint32_t BuildSinglePrimitiveModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                              ECSContext *context,
                                              const scene::PrimitiveAsset *asset,
                                              const SinglePrimitiveModelTemplateDesc &desc)
    {
        if (!asset)
            return scene::ssbo::kInvalidModelTemplateID;

        auto asset_desc = desc;
        asset_desc.primitive_type = asset->GetPrimitiveType();

        // rh7-geometry-retire（R5-c3 图强制）：这是全仓**唯一**能同时拿到两端身份的入口
        // —— 裸 Geometry* 重载拿不到 GeometryAsset 反向指针，几何行号也无法反推句柄。
        // 句柄必须在构建前先抄一份：构建过程本身不改动资产，但把「取身份」和「用身份」
        // 放在同一处，避免出现构建后资产已被退休的窗口。
        const hgl::GeometryHandle geometry_handle = asset->GetGeometryHandle();

        const uint32_t template_id =
            BuildSinglePrimitiveModelTemplate(registry, context, asset->GetGeometry(), asset_desc);
        if (template_id == scene::ssbo::kInvalidModelTemplateID || !registry)
            return template_id;

        switch (registry->BindModelTemplateGeometry(template_id, geometry_handle))
        {
            case scene::ModelTemplateGeometryBind::Bound:
            case scene::ModelTemplateGeometryBind::Unavailable:   // 未接入依赖图 ⇒ 维持接入前行为
            case scene::ModelTemplateGeometryBind::NoIdentity:    // 同步手工来源，不经资产表退休
                return template_id;

            case scene::ModelTemplateGeometryBind::Rejected:
                break;
        }

        // 依赖图在场却登记失败：此时模板引用着一条无法被退休流程看见的几何行，
        // 顺序不变式既不成立也无法事后补。宁可让本次构建失败（调用方按「无模板」处理），
        // 也不能留下一个不受保护的模板。
        MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] template.geometry 依赖边登记失败，回滚模板 row={}",
                  template_id);
        if (!DestroyMultiMaterialModelTemplate(registry, context, template_id,
                                              registry->GetModelTemplateHandle(template_id)))
        {
            MLogErrorF(ECSMaterial,"[BuildSinglePrimitiveModelTemplate] 回滚失败，模板 row={} 仍驻留", template_id);
        }
        return scene::ssbo::kInvalidModelTemplateID;
    }

    bool DestroyMultiMaterialModelTemplate(scene::GlobalSSBOBufferRegistry *registry,
                                          ECSContext *context,
                                          uint32_t template_id,
                                          hgl::ModelTemplateHandle expected_handle)
    {
        if (template_id == 0)
            return false;

        if (!registry || !context)
        {
            MLogErrorF(ECSMaterial,"[DestroyMultiMaterialModelTemplate] Missing registry/context");
            return false;
        }
        // 身份守卫（模型模板身份 P0）：调用方携带原始句柄时，必须仍解析到本行才允许退休。
        // 行号已被别的模板复用（句柄失效 / 解析到别处）⇒ 拒绝，避免旧销毁误杀新模板。
        if (expected_handle.IsValid()
         && registry->ResolveModelTemplateID(expected_handle) != template_id)
        {
            MLogErrorF(ECSMaterial,"[DestroyMultiMaterialModelTemplate] Stale template identity for row={}; refuse to retire reused row",
                      template_id);
            return false;
        }
        bool referenced = false;
        context->ForEachAliveEntity([&](const Entity *entity)
        {
            const auto *ref = entity->GetComponent<GPUModelRefComponent>();
            referenced |= ref && ref->GetTemplateID() == template_id;
        });
        if (referenced)
        {
            MLogErrorF(ECSMaterial,"[DestroyMultiMaterialModelTemplate] Template still has live instances: {}", template_id);
            return false;
        }
        auto *table = context->RenderData().TemplateMaterials();
        const bool has_binding = table && table->HasBinding(template_id);

        const hgl::ModelTemplateHandle template_handle =
            registry->GetModelTemplateHandle(template_id);

        // ① 预检：模板行与全部部件行都必须走得通。走不通 ⇒ 一个字节都不改
        //    （绑定、份额、身份全保留），调用方可以稍后重试。
        if (!scene::ModelTemplateManager::CanRetireModelTemplate(registry, template_id))
            return false;

        // ② 还有**别的**消费者 ⇒ 同样什么都不动。
        //    先交份额再发现退不了，会留下「绑定仍在、却没有份额保护」的窗口；
        //    份额机制不记录持有者，因此只能靠计数区分「我这 1 份」与「别人那份」。
        if (has_binding && registry->ModelTemplateShareCount(template_handle) > 1)
        {
            MLogErrorF(ECSMaterial,"[DestroyMultiMaterialModelTemplate] Template {} still has other consumers; binding and share kept", template_id);
            return false;
        }

        // ③ 交本表份额（不发脾气：失败说明份额状态与预期不符，保持原样）。
        if (has_binding && !table->ReleaseTemplateShare(template_id))
        {
            MLogErrorF(ECSMaterial,"[DestroyMultiMaterialModelTemplate] Cannot release template share: {}", template_id);
            return false;
        }

        // owner 必须与 CollectRetiredTemplates 的回收域取同一个表达式：
        // 这里用 GetWorldIdentity() 而不是裸 context —— 今天二者相等只因为
        // ECSContext 构造 render_data 时把 this 当世界身份传了进去
        // （src/ecs/render/vulkan/Context.cpp）。写成同源表达式后，身份口径若被改动，
        // 退休与回收会一起漂移，不会静默留下无人清扫的域（= 永久 pin）。
        if (!scene::ModelTemplateManager::RetireModelTemplate(
                registry, template_id,
                scene::MaterialTextureConfigurationRetireEpoch(
                    context->RenderData().GetGraphicsSubmitSerial()),
                context->RenderData().GetWorldIdentity()))
        {
            // 预检已过、份额已降为 0，失败只可能来自行状态的时序变化：
            // 就地恢复本表份额，绝不留一个没有保护的活绑定。
            if (has_binding && !table->AcquireTemplateShare(template_id))
                MLogErrorF(ECSMaterial,"[DestroyMultiMaterialModelTemplate] Retire failed AND share restore failed for template {} (binding is unprotected)", template_id);

            return false;
        }
        if (has_binding)
            return table->UnregisterBinding(template_id);
        return true;
    }
}
